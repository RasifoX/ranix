# Wi-Fi

Ranix runs unmodified Linux Wi-Fi userspace: NetworkManager, wpa_supplicant,
iwd, iw, hostapd. They all speak one ABI, **nl80211**, a generic netlink
family, plus a few sysfs and rfkill conventions. Ranix provides that ABI from
its own 802.11 layer; no Linux wireless code is used (Linux `net/wireless` and
`net/mac80211` are GPL; Ranix is EUPL). The attribute numbers come from the
public `linux/nl80211.h` header (ISC-style licence) and are restated in
`include/uapi/nl80211.h`. The layering follows FreeBSD net80211 and OpenBSD
net80211, which split a driver from the 802.11 state machine the same way.

## Layers

```
  NetworkManager  wpa_supplicant  iwd  iw  hostapd          (unmodified)
        |  generic netlink "nl80211"   |  PF_PACKET (EAPOL)   |  /dev/rfkill
  ------+------------------------------+----------------------+-----------
  kernel/net/genetlink.c   families, controller "nlctrl", groups
  kernel/net/nl80211.c     radios, interfaces, scans; nl80211_mlme.c: joining, keys,
                           peers, frames; the events
  kernel/net/wifi.c        the core: the interface, its carrier and its port
     wifi_scan.c           its thread, scans, the BSS table, beacons
     wifi_mlme.c           joining, the table of peers, frames' outcomes
     wifi_key.c wifi_aes.c keys, packet numbers, CCMP
     wifi_data.c           802.3 to 802.11 and back
  ------------------------------------------------------------------------
  driver (wiphy_ops_t)     tx one 802.11 frame, set channel, start/stop, and
                           what its firmware does itself
     kernel/net/wifi_hwsim.c  virtual radios (mac80211_hwsim.radios=N)
     drivers/net/rtw8723.c    RTL8723BE (not yet on the core, see below)
     drivers/net/mt7922*.c    MT7922 (firmware boots; not yet on the core)
     drivers/net/iwx/         Intel AX211 (from OpenBSD iwx): scans, joins, open and WPA2
```

One core, every driver plugs in the same way: a driver fills a `wiphy_t` and
calls `wiphy_register`. The core makes the interface (`wlanN`), answers nl80211
from the description, and drives the radio only through the ops. nl80211 never
looks at which driver is below; there is no per-chip code above the driver.

## What a driver gives and gets

All of it is in `include/kernel/net/wifi.h`. A driver fills a `wiphy_t`
(`addr`, `chans`, `nchans`, `iftypes`, `hw_flags`, `driver`, `ops`, `priv`; the
rest zero) and calls `wiphy_register` once the hardware and its firmware run.
It never sees 802.3 frames, netlink or the interface.

**Must have:** `tx`, `set_channel`; `start`/`stop` if the radio can be off.

**Context.** Every operation but `tx` runs in a task that holds `w->mtx`, one at
a time, and may sleep until the firmware answers. That task can be the core's
own thread, so the answer must be collected by the driver's interrupt or thread,
never by waiting for a callback of the core. `tx` must not sleep, and can be
called while another operation runs and by several CPUs at once (data comes from
one sender at a time and in order, management frames from anywhere): the driver
takes its ring lock. The callbacks (`wifi_rx`, `wifi_tx_status`, `wifi_tx_stop`,
`wifi_tx_wake`, `wifi_scan_done`, `wifi_conn_lost`) may be called anywhere, in an
interrupt and with the driver's own spinlocks held: they only queue and wake.

**The order of a join**, each step only if the driver has the operation:

| Step | Call |
|---|---|
| network chosen | `join(w, bss, ms)`: tune, set up the firmware's MAC and PHY context, hold the channel for `ms` (Intel: session protection); again before every retry. Without it: `set_channel` |
| the access point as a peer | `sta_state(sta, NONE, AUTH)`: add it to the station table, give it queues |
| authentication, association | `tx` with `WIFI_TX_MGMT`; answers through `wifi_rx` |
| associated | `sta_state(sta, AUTH, ASSOC)` with `aid`, `rates`, `qos` known, then `bss_changed` with `assoc = 1` |
| handshake | `tx` with `WIFI_TX_EAPOL`, in clear |
| keys | `set_key(sta, key, 1)`: pairwise (`key->pairwise`), then group with the same `sta` |
| port open | `sta_state(sta, ASSOC, AUTHORIZED)`: rate control, power save |
| leaving | `set_key(.., 0)` for each key, the station's states down one by one, `bss_changed` with `assoc = 0` if it was associated, `leave` |

A key is replaced by `set_key(old, 0)` then `set_key(new, 1)`; data waits
between them. `sta->drv` and `key->drv` are the driver's.

**CCMP.** `set_key` returns `-EOPNOTSUPP` (or is NULL): the core encrypts and
decrypts, `wifi_tx_t.key` is NULL and the frame is ready to go. Returns 0 with
`key->hw`:

- `HW_TX`: frames come with `t->key` set, the Protected bit set, the CCMP header
  in place (the core's packet number), body in clear, no MIC and no room for one.
- `HW_TX | HW_TX_HDR`: the same without the CCMP header; the hardware makes the
  header and counts. It must start above `key->tx_pn`, and `set_key(.., 0)`
  stores the last number used back in `key->tx_pn`. If the hardware cannot start
  at a given number, refuse a key whose `tx_pn` is not 0: software does it.
- `HW_RX`: for each frame the hardware decrypted, `wifi_rx` flags `DECRYPTED`,
  plus `NO_CCMP_HDR` (then `pn` and `keyid` are filled in) and `NO_MIC` if those
  bytes are gone. A frame without `DECRYPTED` is decrypted in software, so
  firmware may pass on what it did not recognise.

The core alone checks replays, duplicates and fragments, also for decrypted
frames. A driver with receive aggregation passes frames on in sequence order.

A key installed a second time never reaches the driver.

**Scanning.** With `scan`, the firmware does all of it; beacons and probe
responses go to `wifi_rx` with the frequency they were heard on, then
`wifi_scan_done(w, aborted)`, exactly once for every `scan` that returned 0.
Without it the core steps through the channels with `set_channel` and `tx`.

**Sending.** `t->sta` picks the queue, `t->tid` the access category (`16`: a
frame without QoS), `WIFI_TX_STATUS` asks for `wifi_tx_status(w, t->token,
acked)`. When the ring is nearly full, `wifi_tx_stop`; when it has room,
`wifi_tx_wake`; meanwhile the core queues (512 frames, then drops). Management
frames come through a stop. Rates are the driver's or its firmware's choice from
`sta->rates` (`bss->basic_rates` for management and groups); it may keep
`sta->tx_rate` up to date for GET_STATION.

**Losing the network.** `hw_flags` `WIFI_HW_WATCHES_BSS`: the firmware filters
beacons and calls `wifi_conn_lost`. Otherwise pass every beacon of the network
to `wifi_rx`; the core gives up after 3 s without one.

**Not there yet:** the core joins with the legacy rates only (no HT, VHT or HE
elements in the association request), so the access point starts no aggregation
and the channel is 20 MHz; no management frame protection, no power save.

## Inside the core

- **One thread, one mutex.** `wifi_rx` copies a frame into the radio's queue; the
  thread "wifi" takes it out with `w->mtx` held, which every nl80211 command
  about the radio holds too. So received frames, commands and timers never meet,
  and a frame is looked at in order. Only the send path runs beside them: it
  reads the peers and keys under `wif->lock` and takes a reference.
- **Sending.** The stack's frames wait in the interface's queue and one sender at
  a time takes them (`dev->flush`), so packet and sequence numbers leave in
  order. `wifi_hold` stops it: another channel (scan), a key or a peer changing.
- **Port.** Carrier comes with the association, data with `SET_STATION`
  AUTHORIZED; until then only EAPOL passes. An open network joined without
  `CONTROL_PORT` opens at once. The port of a protected network does not open
  without a pairwise key.
- **Keys.** CCMP-128 only. Once a network has a key, or asked for one in the
  association, nothing leaves or enters in clear but EAPOL before the key is
  there, and incoming EAPOL in clear to our own address (the peer may repeat a
  handshake message it sent before it had the key). DEL_KEY does not change that.
  Packet numbers belong to the key, not to its installation: a key installed
  again goes on where it was, also after DEL_KEY (the last 32 keys of each radio
  are remembered as salted hashes). Keys go with the network and are wiped.
- **Hostile frames.** See the list at the top of `wifi_data.c`; elements are
  walked only after `wifi_ies_ok`, answers count only from the network asked and
  while waited for.
- **No DHCP by the kernel** on a Wi-Fi interface: whatever joined the network
  (NetworkManager, or a script beside wpa_supplicant) has a client, and the
  kernel's own would take the supplicant's frames off the queue. The kernel asks
  for IPv6 routers when the port opens.
- **Namespaces.** `SET_WIPHY_NETNS` takes a radio with its interface to another
  network namespace (`iw phy phy1 set netns PID`), where it arrives down; when
  that namespace ends, it comes back to the first one.
- **Registrations** (`REGISTER_FRAME` and the like) end with the socket.
- `AUTHENTICATE` takes open system only: SAE (WPA3) needs protected management
  frames first. `CONNECT` is not offered.

## What userspace checks, and where Ranix answers it

| Check | By | Ranix |
|---|---|---|
| `/sys/class/net/X/uevent` has `DEVTYPE=wlan` | NM, udev, systemd | sysfs.c |
| `/sys/class/net/X/phy80211` link, `wireless/` dir | NM (`nm_wifi_utils_is_wifi`), iw | sysfs.c |
| `/sys/class/ieee80211/phyN/{index,name,macaddress}` | iw, udev, rfkill | sysfs.c |
| genl family `nl80211`, groups `config scan regulatory mlme vendor nan` | wpa_supplicant (`scan`, `mlme` are fatal) | genetlink.c, nl80211.c |
| `GET_WIPHY` by IFINDEX: WIPHY, WIPHY_BANDS with frequencies, SUPPORTED_COMMANDS with CONNECT or AUTHENTICATE and TRIGGER_SCAN, MAX_NUM_SCAN_SSIDS > 0, CIPHER_SUITES | NM (each one fatal), wpa_supplicant | nl80211.c |
| `GET_PROTOCOL_FEATURES` | wpa_supplicant | 0: the description is never split |
| `GET_INTERFACE` / `SET_INTERFACE` station | wpa_supplicant (fatal), NM | nl80211.c |
| no carrier until joined | NM (no DHCP on an idle radio), the kernel's own DHCP | wifi.c link_check |
| `GET_REG` | wpa_supplicant, iw reg get | world domain "00" |

A request for a command not answered yet gets `EOPNOTSUPP`, Linux's answer for
a command a driver lacks.

## Steps

1. **Seen as Wi-Fi** (done): the above. NetworkManager lists `wlan0` as type
   `wifi`, state `unavailable` (no supplicant) or `disconnected`, and runs no
   DHCP on it. Test: `userspace/test_nl80211.c` (suite `c-nl80211`; with
   `mac80211_hwsim.radios=2` it checks two radios end to end).
2. **Scan** (done): `TRIGGER_SCAN` (frequencies, SSIDs, extra IEs, FLUSH),
   the core's thread (`wifi_scan.c`) tunes each channel, sends probe requests
   where it may transmit (30 ms dwell; 110 ms passive), keeps a BSS table
   (beacons and probe responses heard during a scan, 30 s lifetime);
   `TRIGGER_SCAN`, `NEW_SCAN_RESULTS`, `SCAN_ABORTED` events on group `scan`;
   `ABORT_SCAN`; `GET_SCAN` dump with `NL80211_ATTR_BSS` (BSSID, frequency,
   TSF, interval, capability, IEs, beacon IEs, signal in mBm, age, boottime).
   Access-point beaconing came with it, because it is the test fixture and
   step 4 needs it: `SET_INTERFACE` to AP (when the radio offers it),
   `START_AP`/`STOP_AP` with hostapd's beacon head/tail, interval and
   frequency; the core sends the beacon every interval with its TSF. An AP
   interface has a carrier while it beacons. Probe requests are not answered
   by the core (hostapd answers them; see step 4),
   so a scan finds an AP by its beacons: a beacon interval longer than the
   30 ms dwell can be missed on an active scan until then.
   Test: `test_nl80211` with two radios makes the second an AP and scans
   with the first.
3. **Join** (done): the SME stays in wpa_supplicant: `AUTHENTICATE` and
   `ASSOCIATE` build the frames (three tries of 200 ms), the answers come back as
   events of the same name on `mlme` with the frame, or with `TIMED_OUT`;
   `DEAUTHENTICATE` and `DISASSOCIATE` both ways; the network is given up after
   3 s without a beacon. rtnetlink's `IFLA_LINKMODE` and `IFLA_OPERSTATE`
   (dormant, up) from the supplicant are kept and shown.
4. **WPA2 data path** (done): see "Inside the core". hostapd's side as far as a
   network needs it: `REGISTER_FRAME`, `FRAME` with `FRAME_TX_STATUS`,
   `NEW_/SET_/DEL_STATION`, `PROBE_CLIENT`, `UNEXPECTED_FRAME`, `SET_BEACON`; the
   core puts the TIM into the beacon and passes frames between stations.
   Test: `test_wifijoin`.
5. **rfkill**: `/dev/rfkill` (event records, soft block), `/sys/class/rfkill`;
   `nmcli radio wifi off` blocks the radio.
6. **Real radios**: move the RTL8723BE's 802.11 half (now in fjord-wifi in
   userspace, reached through `/dev/rtw0`) onto `wiphy_ops_t`: tx = the MGQ/BEQ
   rings, rx = `wifi_rx`, set_channel = its RF tuning. Then the MT7922 once its
   firmware path carries frames. After that a real laptop is the test.

## Testing

- Guest: `KCMD="mac80211_hwsim.radios=2" bash mini.sh ELF TREE 300 test_nl80211`.
- Debian 12 + NetworkManager + wpa_supplicant VM: a copy of the NM test image
  with `wpasupplicant iw hostapd rfkill` installed (packages go only into the
  copy), booted with `mac80211_hwsim.radios=2`; `nmcli dev`, `iw dev`,
  `wpa_cli status` and the NetworkManager journal are read after boot.

- `test_wifijoin` is the air itself: the simulator's own netlink family
  (`MAC80211_HWSIM`, as Linux's: REGISTER, FRAME) gives it every frame the station
  sends and lets it put any bytes into the station's ear.

## With the real programs

A Debian 13 guest with two virtual radios, `hostapd` 2.10 with one of them in a
network namespace of its own, `wpa_supplicant` 2.10 with the other (2026-12-26;
the same script on Debian's Linux 6.1 gives the same results): WPA2-PSK join,
address by DHCP (dnsmasq, dhclient), ping of 56 and 1400 bytes without a loss,
leave and join again, a new group key, a wrong password refused, an open network,
an access point that vanishes noticed, and NetworkManager 1.52 finding the
network, joining, leaving and joining again.

## Status in the Debian 12 VM (unmodified NetworkManager 1.42, wpa_supplicant 2.10, iw 5.19)

- `nmcli dev`: `wlan0:wifi:unavailable`, WPA2 yes, 2.4 and 5 GHz yes; no
  "wired connection" and no DHCP on it any more.
- wpa_supplicant initialises the nl80211 driver without error (capabilities,
  station mode, frame registrations, operstate dormant) and reaches
  DISCONNECTED.
- `iw dev wlan1 set type __ap` + `iw dev wlan1 ap start ...` beacons;
  `iw dev wlan0 scan`, `wpa_cli scan_results` and `nmcli dev wifi list` all
  show the network with its SSID, channel and signal.
- Open: NetworkManager keeps the device `unavailable` instead of
  `disconnected`. In one boot it logged "Couldn't initialize supplicant
  interface: Timeout was reached" (the VM runs under TCG and is slow); the
  wired `eth0` is also `unavailable` in the same image, so this is checked
  against the previous kernel before it is called a Wi-Fi fault. Also open:
  NetworkManager randomises the MAC for scans and setting a MAC address is not
  supported yet (`set-hw-addr: failed`, a warning).

## The Intel AX211 (`drivers/net/iwx`, 2026-12-27)

What was tried, all of it with one card (8086:51f1, subsystem 8086:0094) handed
to a guest with VFIO, and one access point, a Realtek RTL8723BE under Linux,
channel 6, 20 MHz. Never yet on a machine that boots Ranix itself. The programs
are Debian 12's `wpa_supplicant` 2.10 and `iw`.

- Scan of 2.4 and 5 GHz, again and again, and after the interface was down.
- Joining an open and a WPA2-PSK (CCMP) network, leaving, joining again; a wrong
  password is refused; an access point that goes is noticed, and joined again
  when it is back.
- Two uploads of 8 MB over TCP with the right checksum, 3.7 and 3.8 Mb/s. An echo
  of 16 KB blocks ran 355 s, over 19 MB each way without a wrong byte, then the
  access point's beacons were no longer heard and the connection ended.
- No such card: the driver says nothing and makes no interface. No firmware file:
  its name is in the log after ten seconds, there is no interface, the rest runs.

Open:

- That end after 355 s. Minutes later Linux did not hear the access point either,
  so it is the suspect; a run of ten minutes has not been completed.
- Broadcasts under WPA2 did not arrive when another station had used the access
  point since it was started in the other mode. The access point is the suspect
  here too; the same join with Linux as the station has not been compared.
- Firmware that dies while joined: the way back is written, only a crash during a
  scan was tried (made to crash: that scan ends as aborted, the next ones work).
- Built for x86_64 only. The other architectures leave the driver out.
- Legacy rates, one queue, no aggregation, no power save, no 6 GHz.

Firmware, not part of Ranix: `iwlwifi-so-a0-gf-a0-77.ucode` and
`iwlwifi-so-a0-gf-a0.pnvm` in `/lib/firmware`, from linux-firmware.

## Not done yet

- HT, VHT, HE and with them aggregation and wider channels: legacy rates only.
- Protected management frames (802.11w), so no WPA3 and no networks that require
  them; TKIP and WEP will not come.
- Power save: a station never sleeps, an access point buffers for nobody.
- rfkill (step 5). The RTL8723BE keeps working the old way meanwhile (wlan0 as
  an Ethernet device fed by fjord-wifi), which NetworkManager sees as wired.
