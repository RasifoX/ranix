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
  kernel/net/nl80211.c     commands and events, from the core's state
  kernel/net/wifi.c        the core: wiphys, interfaces, scan, MLME, data path
  ------------------------------------------------------------------------
  driver (wiphy_ops_t)     tx one 802.11 frame, set channel, start/stop
     kernel/net/wifi_hwsim.c  virtual radios (mac80211_hwsim.radios=N)
     drivers/net/rtw8723.c    RTL8723BE (not yet on the core, see below)
     drivers/net/mt7922*.c    MT7922 (firmware boots; not yet on the core)
```

One core, every driver plugs in the same way: a driver fills a `wiphy_t`
(address, channel list, interface types, `wiphy_ops_t`) and calls
`wiphy_register`. The core makes the interface (`wlanN`), answers nl80211 from
the description, and drives the radio only through the ops. nl80211 never
looks at which driver is below; there is no per-chip code above the driver.

The core is a SoftMAC layer: the driver moves whole 802.11 frames, the core
builds and parses them. That is what the RTL8723BE and the MT7922 are (Linux
drives both through mac80211), and what a simulated radio is.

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
   by the core (hostapd answers them once management frames reach it, step 4),
   so a scan finds an AP by its beacons: a beacon interval longer than the
   30 ms dwell can be missed on an active scan until then.
   Test: `test_nl80211` with two radios makes the second an AP and scans
   with the first.
3. **Join**: the SME stays in wpa_supplicant (the `AUTHENTICATE` path, which is
   also what WPA3-SAE needs): `AUTHENTICATE`/`ASSOCIATE` build the frames, the
   answers come back as `AUTHENTICATE`/`ASSOCIATE` events on `mlme` (with the
   frame), `DEAUTHENTICATE`/`DISASSOCIATE` both ways, `CONNECT` handled by an
   in-kernel SME for open and PSK networks for tools that use it (iw connect,
   iwd). Carrier comes up on association; rtnetlink `IF_OPER_DORMANT` then
   `UP` from the supplicant (RTM_SETLINK IFLA_OPERSTATE/LINKMODE) gates the
   port as Linux does.
4. **WPA2/WPA3 data path**: EAPOL over the data path to PF_PACKET
   (ETH_P_PAE, what wpa_supplicant's l2_packet uses), `NEW_KEY`/`SET_KEY`
   (pairwise, group, default), CCMP in software (AES from the core's own
   implementation), PN/replay counters, 802.3 to 802.11 data framing (LLC/SNAP)
   and back. Then NetworkManager joins a WPA2-PSK network and gets a DHCP lease.
   Test: hostapd on the second virtual radio (AP mode: `START_AP`, beacons from
   the template, `REGISTER_FRAME`/`FRAME` for management, `NEW_STATION`), the
   station radio under NetworkManager in the Debian 12 VM.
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

## Status in the Debian 12 VM (unmodified NetworkManager 1.42, wpa_supplicant 2.10, iw 5.19)

- `nmcli dev`: `wlan0:wifi:unavailable`, WPA2 yes, 2.4 and 5 GHz yes; no
  "wired connection" and no DHCP on it any more.
- wpa_supplicant initialises the nl80211 driver without error (capabilities,
  station mode, frame registrations, operstate dormant) and reaches
  DISCONNECTED; its key clearing at start gets EOPNOTSUPP (keys: step 4).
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

## Not done yet

Everything after step 2. Until steps 3 and 4 a station can be found, described
and scan, but cannot join a network. The
RTL8723BE keeps working the old way meanwhile (wlan0 as an Ethernet device fed
by fjord-wifi), which NetworkManager sees as wired.
