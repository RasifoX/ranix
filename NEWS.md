# Ranix release notes

## 0.9.5 (2026-12-28)

Windows programs, 3D on NVIDIA cards, a package for computers with Debian or
Ubuntu on them, and what a laptop needs. Below that, hundreds of changes that
make the kernel behave as programs written for Linux expect, take less memory
for itself, and scale better with many processes and connections. Still
experimental: do not run it on a machine whose data you cannot afford to lose.

### New

- **Windows programs.** 64-bit `.exe` files run beside Linux ones, on Windows
  libraries of Ranix's own: windows, Direct3D 11, OpenGL, sound, and console
  programs of .NET 8. 32-bit programs run too, installers among them, still without
  sound, 3D or network names. `docs/WINDOWS.md` says what does not work.
- **NVIDIA cards, Turing (GTX 16, RTX 20) and later,** with the core of NVIDIA's
  open kernel modules. Nothing of NVIDIA's is included; `ranix-nvidia` fetches and
  builds it with one command. Tried with one card, an RTX 4060 Laptop GPU, on
  Debian 13 and Arch (`docs/NVIDIA.md`).
- **One package to try it.** `ranix-try` starts Ranix once on the system that is
  already installed, and the start after that is the old kernel again
  (`docs/PACKAGE.md`).
- **Laptops.** I2C touchpads, tried with an ELAN07C8. HD Audio through `/dev/snd`
  and PipeWire, on by default. Wi-Fi with Intel's AX211, at up to 54 Mb/s for
  now. The brightness of screens on Intel graphics, and with `ranix.acpi_battery=1`
  the battery and the charger; both tried on an HP Victus 16. Closing its lid is
  not noticed.
- **Sleep** (`s2idle`), tried on that laptop: a key, the power button or an alarm wakes
  it. The firmware is told, so the lights of the keyboard and the fans go off; an NVIDIA
  card loses its power, and what is in its memory waits in RAM, or the sleep is refused
  when there is no room. The laptop takes 11 to 12 watts asleep, 25 awake: the processor
  does not reach its deepest state yet, so do not leave it asleep on battery for long.
- **Sandboxes of ordinary users.** In a user namespace of its own a program may mount
  tmpfs, proc, sysfs, devpts and mqueue and bind what it sees; what came from outside can
  be neither uncovered nor made writable. `bwrap --unshare-all` works, and
  `/proc/sys/user/max_user_namespaces` bounds what is made below, as `--disable-userns` needs. Flatpak was tried with one
  program, GNOME's calculator. No overlay, FUSE or
  cgroup2 there yet.
- **USB devices as files:** `/dev/bus/usb` and `/sys/bus/usb/devices`, for libusb and what
  is built on it (`lsusb`, programmers, debug probes). Serial adapters can be taken from
  their driver and given back; disks, keyboards and network adapters cannot, and there are
  no isochronous transfers (cameras, sound).
  Serial adapters are `/dev/ttyUSB0`..., of group 20 (`dialout` on Debian): a system without
  that group has to make one, or a rule for them. They are not in `/sys/class/tty` yet.
- Watching very many directories (`inotify`, as desktop file indexers do) no longer slows
  every other use of files.
- **The start-up files of Debian, Ubuntu and Arch** (initramfs) are read and reach
  the installed system. Plymouth's boot and shutdown screens work.
- Batteries, the clock, terminals and display connectors stand in `/sys` as Linux has
  them, so a desktop finds the battery; the light of Caps Lock follows the desktop.
- A screen without 3D has no render node, as on Linux: KWin's overview and the gestures
  that open it work there.
- On Intel graphics of the 11th to 13th generation copies to the screen follow the
  display's own timing (`ranix.nobeam` turns it off), and the screen goes dark in sleep.
- With `ranix.acpi_battery=1` the power button and the lid are heard where the laptop's
  embedded controller tells them, and that button ends a sleep.
- A program can be given 2 MB of arguments, a quarter of the stack's limit as on Linux.
- Firmware packed as `.zst` or `.xz` is read, as Arch Linux has it.
- What reads keyboards, mice and touchpads runs before programs.
- A double click on a Windows program starts it, or says in a window why it did not.
- Windows programs: HTTP and HTTPS by `winhttp.dll` with the system's certificates, fonts
  by DirectWrite (64-bit), services of the local network by `DnsServiceBrowse`, and the
  question for an administrator when a program starts another as one.
- `loglevel=3` keeps errors off the console, as on Linux.
- USB keyboards are read by their report descriptors where these say more than a plain
  keyboard's: gaming keyboards, and the receivers of gaming mice.
- After an update of the kernel the module for an NVIDIA card is made again by itself.
- On a computer that also has Windows the clock is right from the start: the hardware
  clock's local time is taken into account as on Linux.
- `/sys/power/pm_test`, as on Linux: at which step a sleep fails.
- 63 virtual terminals, and Ctrl+Alt+F1 to F6 between them and a desktop. On a
  virtio screen a panic is shown over the desktop too.
- `/sys/class/dmi/id`: the computer's maker and model.
- Loadable modules for this kernel (`docs/MODULES.md`). Linux's own `.ko` files do
  not load.

### Files

- POSIX access control lists on ext4 and ext2, `O_TMPFILE` on ext4 and in
  memory, the `*xattrat` calls, `RWF_SYNC` and `RWF_DSYNC`.
- iso9660 reads Rock Ridge and Joliet names and takes its mount options. Disk
  filesystems say why a mount was refused.
- ext4 writes take fewer locks and sum their metadata once a commit. ext2
  reads and writes by runs and syncs one file at a time.
- Partitions have Linux's numbers, logical ones included. Every disk of every
  AHCI and NVMe controller is found, and every virtio disk.
- A program that waits for a file lock (`F_SETLKW`, `flock`) sleeps instead of
  using a processor.
- `mount`, `umount` and `pivot_root` hold more of Linux's rules, and an
  `umount` no longer waits for walks elsewhere.

### Memory

- The page array takes 16 bytes a page, and tables follow the size of the RAM
  and the devices found. A tiny configuration boots with 8 MB.
- `munmap` clears a range in batches, a `fork` copies less, and only the CPUs
  that run an address space are interrupted for it.
- `/proc/PID/status` and `statm` say what a process's memory is for.

### Processes and time

- Sleepers, POSIX timers and timerfds are on time queues: a short sleep stays
  exact however many tasks sleep.
- `poll`, `select` and `epoll` wait on a list of each object: a wake goes to
  who waits for it. Futexes have a lock for each hash bucket.
- Under KVM a lock goes to whoever sees it free, so guests with more CPUs than
  the host has to give do not stall.
- User namespaces with maps of up to 340 lines, `/dev/uinput`, line
  disciplines, serial ports as terminals of their own.

### Network

- A TCP segment finds its socket by its ports. `TCP_CORK`, `TCP_INFO` and
  `TCP_MAXSEG` answer in Linux's terms.
- Programs keep their share of the CPU while packets come in without end.
- UDP over IPv4 carries its checksum. Network cards can be renamed, and several
  virtio-net and e1000 cards work side by side.

### Architectures

- aarch64 boots on QEMU's `virt` machine with GICv2 or v3, PCI, MSI and
  virtio. It has been tried there only.
- x86_64 boots without a boot loader through PVH.

### Experimental, off by default

- Drivers outside the kernel, started again when they break (`CONFIG_DOMAIN`).

### Security

- Security hardening.

### Known gaps

- Every disk but the system's is read-only until it is allowed, USB sticks too
  (`docs/DISTRO.md`). One without a serial number, a GPT or an MBR partition cannot be
  allowed while the system runs, and of one with only MBR partitions just those can.
- A Wayland desktop draws with an NVIDIA card that has no screen of its own only when it is
  told to (`docs/NVIDIA.md`). Screens wired to that card stay dark.
  With such a desktop, parts of a Chromium window can flicker on Wayland; not with
  `--ozone-platform=x11`.
- Receiving from the network in a virtual machine is far behind Linux.
- AVX-512 is not enabled. A program that picks its instructions by the CPU's
  model instead of asking what is enabled can stop with `SIGILL`.
- Loop devices stand at most 8 above one another.
- `setfont` cannot change the console's font.
- NTFS is read only. There is no Bluetooth, and Intel and AMD graphics draw
  without 3D acceleration.
- `docker run` does not work. `podman` runs a container with the host's network, if
  it is started with `--cgroups=disabled` or `--privileged`.
- On a file system that Linux left uncleanly and that uses ext4's `orphan_file`,
  the root stays read-only until `e2fsck` has run.
- Many parts are days old and have had little use.

## 0.9.4 (2026-12-21)

Two weeks of work since 0.9.3, most of it to run unchanged Linux
distributions: Debian 10 to 13, Arch Linux, Alpine and Void boot with
systemd or their own init to a login with no failed units, and Debian's XFCE
desktop starts. Still experimental: do not run it on a machine whose data you
cannot afford to lose. Bootable images are published separately (a try ISO,
debian-ranix-headless and arch-ranix), with the source of everything inside.

### Distributions

- A kernel booted with `root=` leaves the network to the distribution's own
  manager (NetworkManager, systemd-networkd, ifupdown); `ip=dhcp` keeps the
  kernel's own DHCP. rtnetlink reports carrier and up/down changes, IPv6
  addresses and routes; ethtool, `SIOCGIFNAME` and UDP socket filters work,
  so NetworkManager configures wired cards on real machines.
- A distribution booted with `root=` keeps the kernel's text console, as
  Linux does; the boot picture is for Ranix's own images (`ranix.splash=1`).
  The new mount API, `TIOCCONS`, six virtual terminals, VT switching and
  `termios2` behave as Linux.
- A root filesystem on a USB disk is found without `rootwait`; 4K-sector
  sticks with a 512-byte GPT are read. When no root or init can be found the
  boot stops with a screen that lists the disks it saw and what it tried.
- SATA, PATA and USB disks are `sda`, `sdb`... as Linux names them; SG_IO
  with SAT translation; disks, PCI functions and network interfaces sit under
  their device in `/sys/devices`; `/sys/module` and `modules.builtin`.

### Drivers and network

- Realtek RTL8105E and the 810x line, from a family table that follows the
  chip revision (as FreeBSD's re(4)); the 8168G, GU, D and E families.
- Wi-Fi groundwork: a Wi-Fi core with nl80211 over generic netlink,
  scanning and access-point mode, tested on virtual radios
  (`mac80211_hwsim.radios=N`). No Wi-Fi chip driver uses it yet.
- IPv6: raw ICMPv6 sockets, `/proc/sys/net/ipv6/conf`, routes over
  rtnetlink, per-socket hop limits; a new network namespace's loopback
  starts down, as Linux.

### Memory, processes, system calls

- cgroup v2: `memory.high` reclaims and throttles, `memory.min/low`,
  `swap.max`, `oom.group`, `cgroup.events` and pressure files.
- zram picks its compressor by name, LZ4 among them.
- New calls: rseq, futex2 (`futex_wake`, `futex_wait`, `futex_requeue`),
  mseal, cachestat, statmount and listmount, memfd_secret,
  process_madvise, `name_to_handle_at`, kexec_file_load, quotactl, the key
  retention service (`add_key`, `keyctl`), Landlock ABI 3, the LSM
  attribute calls; every x86_64 system call number is probed by a test.
- ELF segments keep their own permissions (W^X); priority-inheritance
  futexes; BSD process accounting; core dumps go to a new file only.

### Robustness

- Security hardening.
- The page and heap allocators no longer do per-page work under their locks;
  a looping kernel heap free list stops with a report instead of wedging
  every CPU; kernel log lines arrive whole and in order on the console.
- Gate checks now fail on patch and editor leftovers in the tree;
  `ranix-cmdline(7)` documents every kernel command-line option and
  `make test` checks it.

## 0.9.3 (2026-12-08)

Three weeks of work since 0.9.1 (0.9.2 was the same code under a new
licence notice). Still experimental: x86_64 is the main target, aarch64 and
32-bit MIPS are in the tree; do not run it on a machine whose data you cannot
afford to lose. A bootable image to try it in QEMU is published separately,
with the source of everything inside it.

### Filesystems

- ext4: read-write with `metadata_csum` (the `mkfs.ext4` defaults),
  extent-mapped files (write, truncate, fallocate, punch hole,
  SEEK_DATA/SEEK_HOLE), and jbd2 checksum v2/v3 journals written and
  replayed, so an ext4 Linux has mounted is safe to use.
- FAT12/16/32 with VFAT long names and exFAT: full read-write, FIBMAP and
  FIEMAP, swap files on them.
- Large directories in constant time (ext2/4, tmpfs, ramfs); `rename` with
  RENAME_EXCHANGE and RENAME_NOREPLACE in one step; O_PATH and O_CREAT keep
  a file that is removed before its open finishes.
- Mount flags, `/proc/mounts`, mountinfo and `statfs` as Linux writes them;
  bind and move mounts; read-only remount waits for writers.

### Memory and cgroups

- A cgroup at `memory.max` swaps its own pages instead of dying, with
  `memory.swap.current`; cgroup v2 `subtree_control`, delegation,
  `cgroup.kill`, `memory.stat` and CLONE_INTO_CGROUP.
- Swap: zram and swap files (also on preallocated ext4 blocks), 23 areas,
  pages come back by themselves when memory is plentiful again.
- VMAs in an address-ordered tree, region merging, MAP_GROWSDOWN,
  `remap_file_pages`, `/proc/PID/smaps`, `smaps_rollup` and `pagemap`.
- `/proc/meminfo` shows the kernel's own memory (Slab, KernelStack,
  PageTables, VmallocUsed).

### Processes, signals, IPC

- Privilege is a capability, not uid 0; `exec` passes only the ambient set.
- clone/clone3 exit signals, CLONE_PIDFD, CLONE_VM namespaces;
  `pidfd_getfd`; SysV semaphores with SEM_UNDO and `semtimedop`; message
  queues and shared memory sized as Linux.
- `sigwaitinfo`/`sigtimedwait` no longer miss a signal sent as they sleep;
  nice values weight the CPU share as CFS does.

### Network and drivers

- Intel e1000 (QEMU's and VirtualBox's default card), DHCP and IPv6 SLAAC
  on every card; netconsole; `/proc/sys/net/ipv4/conf` per namespace.
- Serial console input keeps its order with several CPUs (a pasted line
  came out shuffled).
- Up to 4096 pseudo-terminals made on demand; `/sys/block/*/queue`,
  STATX_DIOALIGN; `/sys/firmware/efi` on a UEFI boot.

### Robustness

- Found and fixed by an unprivileged syscall fuzzer running on real
  hardware, and by LTP: an unprivileged pipe loop that reset the machine,
  stale stack reads in backtraces, a vDSO deadlock at a leap second, and
  many smaller ones; every fix comes with a test (1,050 in the suite).
- Incremental builds rebuild assembly when its headers change and relink
  when the linker script does.
- `THANKS.md` lists people whose bug reports get fixed.

## 0.9.2 (2026-12-07)

The same code as 0.9.1. Ranix is now developed under Staz Labs: the licence,
notice and contribution files name it, and the project history was rewritten
so that they always have (every commit keeps its date and is signed again).
0.9.1 is withdrawn in its favour. The licensor is still RasifoX.

## 0.9.1 (2026-11-17)

Replaces 0.9.0, which was withdrawn: its source tree carried a developer's
sync script with private paths and a home-network address (no keys or
passwords). The history was rewritten without it. Still experimental:
x86_64 only, do not run it on a machine whose data you cannot afford to lose.

### Robustness (found by the syscall fuzzer)

- A zero-length read of a socket with data queued no longer spins in the
  kernel; sockets do not seek (`lseek`, `pread`, `pwrite` are `ESPIPE`).
- An AF_UNIX stream's unread data is bounded by the send buffer, and an
  AF_UNIX datagram receiver holds at most 512 messages.
- File data in the in-memory root filesystem (and memfd) stops at a
  free-memory reserve with `ENOSPC` instead of waking the OOM killer.
- `splice` needs a pipe at one end and `copy_file_range` regular files;
  long copies give the CPU up.
- `readdir` of a directory replaced by a file is `ENOTDIR` (was a panic).
- A `/dev/kmsg` write is one record of at most 1024 bytes.
- A directory can no longer be renamed under itself through a symlink or
  `..`, nor by two renames racing each other (was a cycle cut off from the
  tree and a panic in the path walk); renames are serialised.
- Unmapping memory shoots down the other CPUs once per batch of pages, not
  once per page: a threaded process giving back 1 GB of heap took 11 s in
  the kernel and could not be killed meanwhile, now 0.26 s.
- `DF` is cleared on every interrupt and exception entry; a page is freed
  only once no other CPU can still translate to it; pipe close no longer
  races its last reader; a forged RST or SYN no longer closes a connection.

### New

- `/dev/kvm` on Intel VT-x: an unmodified QEMU runs Linux guests with
  `-enable-kvm` (in-kernel local APICs, kvm-clock, dirty page logging).
- Suspend: s2idle and S3 (behind `ranix.s3=1`), `/sys/power`, RTC wake alarm.
- Swap to compressed RAM (zram), swap partitions and files.
- Networking: an IPv4 routing table with rtnetlink, `SO_BINDTODEVICE`,
  AF_PACKET, `SIOCSIFMTU`, two virtio-net NICs, a firewall policy.
- Timers on one-shot hardware: sleeps, poll/epoll timeouts, timerfd and
  POSIX timers end on `CLOCK_MONOTONIC` instants, never early.
- `/proc/pressure` (PSI), inotify events, pstore of the previous boot,
  virtio-gpu 2D, USB serial adapters and game controllers.

### Speed

- User copies, `memcpy` and pipes no longer move a byte at a time; idle CPUs
  that will wake soon stay in shallow states; TCP loopback avoids a thread
  hop. On the same laptop Ranix is faster than Linux 6.1 in 9 of 12
  micro-benchmarks (`tests/bench.py`); open/close, pipe and TCP round trip
  are still about 1.5x slower.

### For contributors

- `docs/CODING-STYLE.md` and `docs/LAYERS.md`; everything in the tree is
  English. `tools/gate.sh` checks style, language and that nothing private
  (keys, tokens, private paths or addresses) is in the tree.

## 0.9.0 (release candidate, 2026-11-09)

First release under the EUPL v1.2. Ranix is experimental: do not run it on a
machine whose data you cannot afford to lose. x86_64 only; the aarch64 port
is in the tree but does not work yet (the Raspberry Pi 4 kernel does not link).

### Licence

- `LICENSE` (official EUPL-1.2 text), `NOTICE` (third-party parts: ACPICA,
  i915 MIT parts, Spleen, LinuxKPI, FreeBSD rtwn and genet), `LICENSING.md`.
  Every Ranix source file carries an SPDX header. Contributions need a DCO
  sign-off (`CONTRIBUTING.md`).
- Code that was derived from GPL sources is gone: the Wi-Fi (RTL8723BE) and
  Raspberry Pi 4 Ethernet (GENET) drivers were rewritten clean-room from
  FreeBSD, and an unused Linux font was removed.

### Fixes and new behaviour since the last internal snapshot

- Security: `connect`/`sendto` read the socket address by its length;
  ptrace's resume signal number is bounded (a large value wrote past a kernel
  table); seccomp validates filter programs like Linux and `KILL_THREAD` ends
  one thread; `set*id` calls require `CAP_SETUID`/`CAP_SETGID`, with
  user-namespace limits; permission checks use fsuid/fsgid and the `CAP_DAC_*`
  capabilities; `rt_sigqueueinfo` cannot spoof `si_code`; TCP initial sequence
  numbers are random.
- Correctness: a regular file used as a parent directory returns `ENOTDIR`
  (it used to crash the kernel); path walks report `ENOTDIR`, `ELOOP` and
  `ENAMETOOLONG`; futexes on shared mappings work across processes; POSIX
  record locks split and merge; `writev` to a pipe is atomic up to `PIPE_BUF`;
  `recvmsg` fills every iovec and reports `MSG_TRUNC`; `MAP_SHARED` writes
  reach files on small-block ext2; a lost wakeup in POSIX timers is fixed;
  `/tmp` is mode 01777; `waitid`, `faccessat2`, `RLIMIT_MEMLOCK`, epoll error
  codes, `/proc/<pid>/maps` and `status` now match Linux.
- Most of the very long functions (syscall dispatch, signal delivery, mmap,
  boot, networking, scheduler, page faults and others) were split into helpers
  without behaviour change.
- Tests: the QEMU/KVM suite has 605 checks; all pass. One check (`apt-live`) is
  skipped because it depends on an outside Debian mirror.

### Known limitations

- **Raspberry Pi 4 Ethernet (`bcmgenet`) is not verified on hardware.** It
  compiles; QEMU has no model of the chip and no Pi 4 boot was done.
- **Wi-Fi data path not measured.** The new RTL8723BE driver associates (WPA2),
  gets a DHCP address and keeps running on the test laptop, but the ping tests
  went out over Ethernet because the cable was plugged in: Ranix has no
  routing table. Egress is the first network device with an address, and
  `ip link set ... down`, `ip route del` and `SO_BINDTODEVICE` are not
  supported. A routing table is planned for the next release.
- GPU: running 3D work on the live desktop has powered the test laptop off
  more than once; the cause is still being investigated. dma-buf sharing in
  the Fjord compositor stays off by default.
- No hardware watchdog on the test laptop; a hang only resets through
  `ranix.deadline`.
