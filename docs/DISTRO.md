# Putting a distribution on Ranix

Ranix is a kernel. A distribution on Ranix is the Ranix kernel plus an
ordinary Linux userland: the same glibc or musl binaries, built for Linux, run
unchanged. Nothing in the userland has to be rebuilt for Ranix. This document
says how to assemble one and what is known to work. Build the kernel first
(`docs/BUILDING.md`).

Everything here is x86_64, the main target. Statements about what works are
backed by the test suite (`tests/ranix_test.sh`) or the source; where nothing
in the tree shows the answer, it says unknown.

## Parts

1. The kernel: `build/ranix.elf`, installed as `/boot/ranix-VERSION` by
   `make install`.
2. A userland: any glibc or musl root filesystem (Debian, Alpine, Arch, your
   own). The C library is built against the Linux 6.6 UAPI headers; Ranix
   reports `6.6.0-ranix` as its release (`uname -r`; change it with
   `ranix.linux_release=` on the command line).
3. A boot loader: GRUB 2, with `multiboot2`.
4. Optionally an initramfs, given to GRUB with `module2`.

Drivers are built in (`.config`); with `CONFIG_MODULE_LOAD`, off by default, modules
built for exactly this kernel load too (docs/MODULES.md). A distribution
needs no `.ko` files under `/lib/modules/VERSION`.
The module calls answer as Linux does for a module it cannot load:
`init_module` and `finit_module` say ENOEXEC ("Invalid module format"),
`delete_module` ENOENT, and all three EPERM without CAP_SYS_MODULE.

For `modprobe` and `systemd-modules-load` to call a module whose work Ranix
does built in "builtin" rather than "not found" (a `modules-load.d` entry
such as `loop`), install the list of those modules for the release `uname -r` reports, into
the image's root:

    make ARCH=x86_64 modules_install DESTDIR=/path/to/root

This writes `lib/modules/6.6.0-ranix/modules.builtin` and runs `depmod` when
it is there (else run `depmod 6.6.0-ranix` in the image). A release changed
with `ranix.linux_release=` needs the same directory under its name.
The same names appear as directories in `/sys/module`.

## Boot with GRUB

The kernel is a multiboot2 image. GRUB's `linux` and `initrd` commands cannot
load it; `multiboot2` and `module2` do:

    menuentry 'Ranix 0.9.5' {
        multiboot2 /boot/ranix-0.9.5 root=UUID=... ro
        module2    /boot/initramfs-ranix-0.9.5.cpio
    }

`scripts/grub/40_ranix` writes such entries. Install it as
`/etc/grub.d/40_ranix` (mode 0755) and run `update-grub` or
`grub-mkconfig -o /boot/grub/grub.cfg`. For every `/boot/ranix-VERSION` it
writes:

- `root=UUID=<uuid>` of the filesystem mounted on `/`, as Linux distributions
  do (`GRUB_DEVICE_UUID`, which grub-mkconfig gets from grub-probe), else
  `root=PARTUUID=`, else the device name; and `ro`
- `ranix.disk.rw=partuuid:<GUID>` for the root partition when it is a GPT
  partition (see Disks below); `GRUB_RANIX_ROOT_RW=false` in
  `/etc/default/grub` leaves it out
  (when grub-probe gives no partition GUID, as on a host running Ranix, the
  script asks `blkid`)
- `GRUB_CMDLINE_RANIX` from `/etc/default/grub`
- `module2 /boot/initramfs-ranix-VERSION.cpio` (or `.img`) when that file
  exists

For an installed Debian or Ubuntu, `make ARCH=x86_64 deb` makes a package that
does this, tries Ranix once, and goes away again (docs/PACKAGE.md).

## Command line

Options a distribution will meet (all in the tree at the time of writing):

| Option | Meaning |
|---|---|
| `init=PATH` | the first program; else `/sbin/init`, `/etc/init`, `/bin/init`, `/bin/sh`, in that order. A `#!` script works as init. |
| `quiet` | fewer kernel messages on the console |
| `ranix.disk.rw=LIST` | the disks that may be written: `serial:<drive serial>`, `gptdisk:<GUID>`, `partuuid:<GUID>`, comma separated; `all` for throwaway VMs |
| `ranix.noautomount`, `ranix.safe` | do not mount any disk at boot |
| `ranix.linux_release=R` | what `uname -r` says |
| `ranix.uname=linux` | `uname -s` and `/proc/sys/kernel/ostype` say `Linux` to init and all it starts. CMake, autoconf and many scripts choose by that name; without it they take the system for an unknown one. `40_ranix` adds it (`GRUB_RANIX_UNAME=ranix` in `/etc/default/grub` leaves it out) |
| `ranix.kbd=tr` | Turkish Q keyboard on the console |
| `ranix.splash=0` | no boot splash |

`root=`, `rootfstype=`, `rootwait`, `ro`/`rw` and the initramfs `/init` are
being added (Linux boot protocol, `tests/rootboot.sh`). Until that lands, the
kernel ignores `root=`: see "Root filesystem" for what happens today.

## Root filesystem

### From the initramfs

GRUB's `module2` file is unpacked into a RAM filesystem that becomes `/`. What
initramfs-tools, dracut and mkinitcpio make is read as it is:

- Any number of cpio archives in the `newc` format (`cpio -o -H newc`, magic
  `070701`, or `070702` with a sum over each file), one after another, with zero
  bytes between them (early microcode first). A name in a later archive replaces
  the same name of an earlier one.
- An archive may be compressed with gzip, zstd or xz (windows up to 128 MB) or with
  `lz4 -l`; one image may hold plain and compressed ones, as Debian's and Ubuntu's do.
- Files, directories, hard and symbolic links, device nodes, FIFOs and sockets
  keep their mode, owner and time.
- The image's memory is given back while it is read.
- In a damaged image, what comes before the fault is there, without the file the
  fault is in. The kernel says what is wrong and where, as in
  `initrd: cpio, byte 1059400 of 1059400: ends in the middle of a file; the last name read: /lib/x.ko`.
- With more than one `module2`, the last one is used.
- PID 1 is its `/init` (docs/BOOT.md).

Make one from a directory:

    cd rootfs && find . -print0 | cpio --null -o -H newc --owner=0:0 > ../initramfs.cpio

A whole small distribution can live in the initramfs: the test image does
(BusyBox, bash, dropbear, Alpine's apk, Debian's dpkg and apt, Arch's pacman).

### On a disk

Until `root=` lands, the kernel mounts the first filesystem it finds (ext2,
ext3, ext4, FAT or ISO 9660; partitions before whole disks) on `/mnt`, unless
the disk is read-only (below) or `ranix.noautomount` is given. Ranix's own test
init (`userspace/init.c`) then calls `pivot_root` into `/mnt` when
`/mnt/bin/init` exists and runs it (`tests/diskroot.sh` checks this). A
distribution that boots this way today needs an initramfs whose init does the
same: mount `/dev` (devtmpfs) and `/proc` on the new root, `pivot_root`, exec
the real init.

### Disks

Every disk is read-only under Ranix unless `ranix.disk.rw` names it. A root
filesystem that must be written needs its partition there, by its PARTUUID
(`partuuid:`, the GPT partition GUID or an MBR partition's `SSSSSSSS-PP`), drive
serial or GPT disk GUID; device names are not accepted. `40_ranix` adds the
root partition by default.

### Filesystems for `/`

ext4 is read and written with extents, 64-bit sizes and `metadata_csum`;
ext3's journal is replayed at mount. From `kernel/fs/ext2.c`: inline data,
`meta_bg`, `bigalloc` and quota are not supported, and adding a name to a
hashed (`dir_index`) directory that also has `metadata_csum` fails with
`EROFS`. A Debian `mkfs.ext4` sets both, and big directories such as
`/usr/bin` become hashed. Until that is fixed, make the root filesystem with

    mkfs.ext4 -O ^metadata_csum ROOTDEV       # or -O ^dir_index

(the source says a directory without `metadata_csum` loses its index on the
first new name, as Linux's ext2 does; not measured for this document).
Also in the tree: FAT (vfat), exFAT, NTFS, ISO 9660, tmpfs, overlayfs,
devtmpfs, procfs, sysfs.

## What works today

Checked by the test suite on x86_64 under QEMU/KVM:

- static and dynamic musl binaries; stock glibc binaries with their own
  `ld-linux-x86-64.so.2` (`c-glibc`, GNU coreutils `echo`)
- Debian bookworm: `dpkg -i` of a package, `apt-get install` from a local
  repository
- Arch Linux: `pacman -U` and `pacman -S` from a local repository, with Arch's
  own glibc
- Alpine: `apk add` of local packages into a new root
- bash, CPython 3.12, curl with TLS, dropbear ssh, strace

Unknown, being measured:

- systemd as PID 1
- a full Debian 13 (trixie) system booted from a disk

## Things a distribution will notice

- `uname -s` says `Ranix`. A process that has called
  `prctl(PR_RANIX_UNAME_LINUX, 1)` (`<ranix/ranix_prctl.h>`), and every
  process it starts, sees `Linux`. Scripts that test for `Linux` need that.
- Disks and partitions have Linux's names (`sda3`, `nvme0n1p2`, `vda1`). Refer
  to filesystems by UUID, PARTUUID or label all the same: which disk is `sda`
  depends on the order they are found in.
- No loadable modules; `/lib/modules/VERSION` holds only the built-in list.
- x86_64 needs a 64-bit CPU; aarch64 and mips32 are in the tree, but no
  distribution has been put on them.

## The debian-ranix images

`debian-ranix-headless` and `debian-ranix-graphics` are Debian with the Ranix
kernel and nothing changed in Debian: Debian 13 (trixie), made with
`debootstrap --variant=minbase`, Debian's default init (systemd), ssh and
network tools; the graphics one adds a desktop. They are being made now; the
scripts that build them are not in this tree yet, and whether they boot is
not known yet. When they are added, this section will name them.
