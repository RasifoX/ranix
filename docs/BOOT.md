# Booting Ranix: the first program and the root file system

Ranix follows Linux's boot protocol (Linux `init/main.c`, `init/do_mounts.c`),
so a distribution's GRUB entry and initramfs work unchanged. The code is
`start_init` in `kernel/main.c` and `kernel/rootfs.c`.

## Order

1. **Initramfs `/init`.** When the initramfs (the multiboot2 module) has
   `rdinit=` (default `/init`), it runs as PID 1 and owns everything after:
   finding the real root, `switch_root`. `root=` is not touched by the kernel.
   If it exists but cannot run: `Failed to execute /init (error N)`, and the
   kernel goes on below.
2. **`root=`.** Without `/init` (or without an initramfs), `root=` names a
   disk; it is mounted on `/` and init comes from it.
3. **`init=`.** Runs from the root; if it cannot: a stop,
   `Requested init X failed (error N).`
4. **Defaults:** `/sbin/init`, `/etc/init`, `/bin/init`, `/bin/sh`, the first
   that runs. None: `No working init found.`, and the panic screen lists
   each path tried, what the initramfs held (or that the boot loader passed
   none, or that part of it did not fit in memory) and the two options that
   choose another program: `init=PATH` (root file system), `rdinit=PATH`
   (initramfs).

An init that starts with `#!` runs through its interpreter, as execve does.

## root= and its companions

| Parameter | Meaning |
|---|---|
| `root=/dev/vda1`, `/dev/sda2`, `/dev/nvme0n1p2`, `/dev/mmcblk0p2` | Linux's device names |
| `root=/dev/vblk0p0` | Ranix's own names work as well |
| `root=UUID=...`, `root=LABEL=...` | the file system's UUID or label (ext2/3/4, vfat, exfat UUID, ntfs UUID, iso9660) |
| `root=PARTUUID=...`, `root=PARTLABEL=...` | GPT partition GUID or name; MBR `SSSSSSSS-PP` |
| `root=8:1`, `root=0801` | device number |
| `rootfstype=ext4[,vfat]` | types to try; else the one found on the device |
| `rootflags=noatime,...` | generic mount options (`nosuid`, `nodev`, `noexec`, atime ones); others are ignored with a warning |
| `ro` (default) / `rw` | how `/` is mounted; the later one wins |
| `rootwait`, `rootwait=N` | poll until the device appears (for ever, or N seconds); without it the kernel still waits up to 15 s, so a USB stick that enumerates late is found |
| `rootdelay=N` | wait N seconds first |

Linux names map as Linux probes: virtio disks `vda`, `vdb`...; SATA, IDE and
USB disks `sda`, `sdb`... in the order Ranix found them; NVMe keeps
`nvme0n1`; the Pi's SD card is `mmcblk0`. A partition is the disk's name plus
its number (`p` between when the name ends in a digit).

After the mount the kernel prints `VFS: Mounted root (ext4 filesystem)
readonly on device 8:1.`, mounts devtmpfs on the new root's `/dev` (the root
needs an empty `/dev` directory, else init has no console), and runs init.
`/proc`, `/sys` and the rest are init's to mount, as on Linux. The disk is not
also automounted on `/mnt` when `root=` is given.

A device that is not found (after the wait above), or a file system that
cannot be mounted, stops the boot with Linux's words and the list of devices
to choose from. The panic screen repeats the list, since the panic clears
what was printed before it; on a Ventoy stick it says that the image's root
is a file inside the stick and that the image has to be written to a stick
directly (dd, Rufus DD mode): Ventoy's image boot relies on a Linux initramfs
hook that Ranix does not have.

    VFS: Cannot open root device "vdz" or unknown-block(0,0): error -6
    Please append a correct "root=" boot option; here are the available partitions:
    0800      32768 vda (vblk0) ext4 UUID=5b0e3c1a-...
    Kernel panic: VFS: Unable to mount root fs on unknown-block(0,0)

## Partition tables

GPT is read first and wins over any MBR on the same disk: a protective MBR
(one 0xEE entry) and a hybrid MBR (0xEE beside real entries) both leave the
partitions to the GPT, as Linux does. The entry array is read where the
header says it is, not at a fixed LBA. A GPT made with 512-byte sectors (every
image a build script makes) on a disk with 4 KB logical sectors is read in its
own 512-byte units (`gpt: sda: table in 512-byte sectors on a 4096-byte
sector disk`). Without a GPT, the MBR is used: its four entries and the logical
partitions of an extended one.

A partition's number is its place in the table, as on Linux: the GPT's entry
number, 1 to 4 for the MBR's own entries, 5 and up for the logical ones along
their chain (`sda5` is the swap partition of many BIOS installations). The names
older kernels gave (`/dev/sata0p0`, counted from 0 in the order found) still
work in `root=`. `tests/parttab_host/run.sh` compares the result with the running
Linux and with util-linux on 34 disks.

## Write protection

Every disk starts read-only unless `ranix.disk.rw` names it (by serial, GPT
disk GUID or partition UUID). The device `root=` names is the system disk,
and the command line that names it is the owner's decision as `ranix.disk.rw`
is, so **the root device takes writes** (`block: X writable as the root
device`). Only that device: the rest of its disk keeps its protection, so a
second OS beside it stays untouched.

With `ro` (the default) the file system is opened writable underneath and the
mount is marked read-only; `mount -o remount,rw /`, what every distribution's
boot does, then makes it writable. A journal left by a crash is replayed at
boot, as Linux does for a read-only root on a writable disk.

While `/` is read-only its ext4 log is at rest, so the `fsck` a distribution
runs on the live root at boot (fstab pass 1) finds a clean file system and may
write its verdict. Nothing is written until `/` is made writable. A disk the
driver cannot keep in order (a feature it does not know, a log it cannot
replay) stays read-only, whatever a later remount asks for; the log says why.

## Testing

`make rootboottest` (`tests/rootboot.sh`, x86_64, several short QEMU boots):
an ext4 disk by name, UUID, PARTUUID and LABEL, ro then remount rw, rw, an
initramfs `/init` that goes first, a wrong `root=` stopping the boot, a USB
stick (xHCI) with a hybrid-MBR GPT and a moved entry array, the same image on
a 4 KB sector stick, a stick plugged in while the kernel waits, the no-init
stop, a logical partition by name and by PARTUUID, and `root=` at the end of a
1500-byte command line (2048 are kept, as Linux does on x86).
`make hostpowertest` includes `tests/host_rootspec.c` (the `root=` parser,
Linux names, file system UUIDs and labels against mkfs images).
