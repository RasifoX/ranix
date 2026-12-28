# The ranix-kernel package

For a computer with Debian or Ubuntu on it: try Ranix this evening, and have
Linux back whatever happens. The package puts the Ranix kernel beside the
installed Linux. Ranix then runs the system that is already there: the same
files, users and programs.

    sudo apt install ./ranix-kernel_0.9.5-1_amd64.deb
    sudo ranix-try            # the next start, and only that one, is Ranix
    systemctl reboot

Make the package with `make ARCH=x86_64 deb` (it needs `ar`, `tar` and `xz`
besides what the kernel needs; the result is in the build directory).

## What it needs

- a 64-bit PC that starts with GRUB, by BIOS or UEFI
- **Secure Boot off.** Ranix is not signed. With Secure Boot on, `ranix-try`
  says so and changes nothing; the entry in GRUB's menu says the same and starts
  the computer again, with Linux
- about 5 MB free in `/boot`; with less the package does not install
- `/` on ext4 on a plain partition, not on LVM, RAID or an encrypted disk
- `/boot` where GRUB can write (see below)

`ranix-try` checks these and says which one is missing before it changes
anything. It cannot know whether Ranix drives this computer's disk, screen or
network card. The try is what finds out.

Ranix works on the real root file system. What is written there during a try
stays written. Back up what you cannot lose, as before any new kernel. A `/home`
on a partition of its own is read-only under Ranix, and a desktop may then not
let you log in; `ranix-try` says so when it finds one.

Installing the package does not start Ranix, whatever `GRUB_DEFAULT` says. Its
entry is the last in the menu, behind `custom.cfg`, and starts by itself only
when `ranix-try` or `ranix-keep` asked for it. Chosen in any other way, by hand
too, it waits 10 seconds for the ESC key and otherwise starts the first entry
of the menu. (A `GRUB_DEFAULT` that is a number past the end of the menu means
the first entry to GRUB as well.)

## Commands

| Command | What it does |
|---|---|
| `ranix-try` | the next start is Ranix, the one after it Linux |
| `ranix-try -- OPTION...` | the same, with kernel options for that start, such as `ranix.splash=0` |
| `ranix-try --cancel` | the next start is Linux after all |
| `ranix-try --status` | what is set, and whether there is a report |
| `ranix-keep` | Ranix is the default from now on; refused until this very build has reached the login once |
| `ranix-keep --off` | `GRUB_DEFAULT` holds again |
| `ranix-nvidia` | sets up an NVIDIA card, from the GTX 16 and RTX 20 series on; run under Ranix ([NVIDIA.md](NVIDIA.md)) |
| `apt purge ranix-kernel` | takes everything away; `ranix-nvidia --remove` first, if it was used |

## When it does not start

| What happens | What brings Linux back |
|---|---|
| Ranix panics, or does not find `/` | it restarts after 10 seconds (`panic=10`) |
| Ranix hangs | the hardware watchdog, about a minute (`ranix.watchdog=60`), on the chipsets in docs/watchdog_pstore.md; elsewhere Ranix's own checks, which end in a panic |
| Ranix runs but nobody can log in | it restarts after 5 minutes (`ranix.deadline=300`); reaching the login turns this off |
| The whole computer stops, and it has no watchdog Ranix knows | nothing: hold the power button, and switch it on again. Linux starts |
| GRUB cannot load Ranix | the entry says so and restarts |

The next start is Linux (what `GRUB_DEFAULT` says) in every row, because GRUB takes back its order for
the one start before it follows it.

Linux then writes `/var/log/ranix-kernel/report.txt`: what was seen, the
computer's model, the versions, and the last 80 lines the kernel wrote. File system IDs,
serial numbers, network addresses, the computer's name and what programs wrote
into the kernel's log are taken out. It stays on the computer; nothing is sent.
Look through it before you pass it on.

The log comes from RAM. Ranix keeps it in one megabyte that a restart does not
clear on most computers; switching the power off does. A firmware that clears
memory at each start loses it too, and then the report says that it is gone.
Linux can only read that megabyte when it was started with it set aside
(`memmap=1M$0x20000000`). The package adds this for one start only, the first
Linux after a Ranix that did not end well. An entry of your own in `custom.cfg`
needs `$ranix_log` at the end of its `linux` line for that; without it the
report has no log.

After `ranix-keep`, a Ranix that stops without shutting down (a panic, a hang,
a power cut) also brings Linux once, with a report. If it had reached the
login, the start after that is Ranix again; if it had not, Linux stays the
default. An upgrade to another build ends `ranix-keep` too, until that build has
been tried.

## How one start is limited to one

`ranix-try` calls `grub-reboot`, which writes the entry's name into
`/boot/grub/grubenv`. GRUB reads the name, clears it, writes the file back, and
then starts the entry. `GRUB_DEFAULT=saved` is not needed: Debian's and
Ubuntu's `grub.cfg` look at the name first and at `GRUB_DEFAULT` only when there
is none.

This depends on GRUB being able to write the file. It cannot on LVM, RAID and
encrypted disks, nor on btrfs and ZFS. The name would stay, and the computer
would start Ranix every time. `ranix-try` and `ranix-keep` therefore refuse
there. A `/boot` partition of its own with ext4 is enough for GRUB, but `/` has
to be one Ranix can use as well.

## What is where

| File | |
|---|---|
| `/boot/ranix-VERSION`, `/boot/System.map-ranix-VERSION` | the kernel and its symbols |
| `/usr/lib/modules/6.6.0-ranix/` | the list of what is built in (docs/DISTRO.md) |
| `/etc/grub.d/42_ranix` | the menu entry (`scripts/grub/40_ranix`) |
| `/etc/grub.d/06_ranix` | whether `ranix-try` or `ranix-keep` asked for this start |
| `/etc/default/grub.d/99-ranix-kernel.cfg` | Ranix's options; `/etc/default/grub` is not touched. `GRUB_CMDLINE_RANIX=` there replaces them |
| `/usr/lib/systemd/system/ranix-boot-check.service` | notes on Ranix that the login was reached, writes the report on Linux |
| `/var/lib/ranix-kernel/`, `/var/log/ranix-kernel/` | its notes and the report |

`apt purge` removes all of them, takes Ranix's lines out of `grubenv` and runs
`update-grub`. `/boot`, `/etc` and the menu are then what they were, byte for
byte. `apt remove` leaves the files in `/etc` and the report, as Debian does.

Under Ranix, `/` and a `/boot` of its own can be written. Every other disk and
partition, the EFI one included, stays read-only (docs/DISTRO.md, Disks).

## Testing

`tests/debpkgboot.sh IMAGE bios|uefi PACKAGE.deb` runs all of this in a guest
on a cloud image from Debian or Ubuntu: install, one start, a panic, a wrong
`root=`, a hang, a start without a login, keep, off, upgrades, a number in
`GRUB_DEFAULT`, a missing and a damaged `grubenv`, a full `/boot`, and purge with
a comparison of every file. `tests/debpkg_scrub.sh` checks without a guest what
the report leaves out.
