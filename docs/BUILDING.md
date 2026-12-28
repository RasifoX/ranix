# Building and installing Ranix

This is the kernel build: how to compile Ranix, install it next to other
kernels in `/boot`, and export its headers. To put a distribution on top of
it, read `docs/DISTRO.md` after this.

## Requirements

For the kernel alone (`make kernel`):

- GNU make, a POSIX shell, `sed`, `awk`, `gzip`
- `clang` and `ld.lld` (the kernel is built with `clang --target=ARCH-none-elf`)
- `llvm-nm` (the build embeds a symbol table for panic messages)

Nothing is downloaded. Checked with clang 19.1 and the matching ld.lld.

The vDSO (a small user-mode shared object built into the kernel) is linked
with the musl cross compiler when `MUSL_CC_<ARCH>` names one that exists, and
with `clang --target=ARCH-linux-gnu -fuse-ld=lld` otherwise.

For the test userland and the ISO (`make initramfs`, `make all`, `make iso`,
`make test`), also:

- a musl C compiler for the target (`MUSL_CC_X86_64`, `MUSL_CC_AARCH64`,
  `MUSL_CC_MIPS32`; the defaults point at `~/opt/<arch>-linux-musl-cross`;
  on a musl host such as Alpine, `MUSL_CC_X86_64=gcc` works)
- a glibc `gcc` (x86_64; on a musl host the Makefile fetches a Debian glibc
  sysroot instead)
- `wget`, `tar`, `cpio`, `python3`, network access on the first run: the
  first build downloads and builds BusyBox, bash, curl, CPython, dropbear,
  strace, mbedTLS and Alpine, Debian and Arch packages into `.cache/`
- `grub-mkrescue` (with `xorriso`) for `make iso`
- `qemu-system-x86_64` (or `-aarch64`, `-mips`) to run it

## Configure

The build is configured by `.config` (`KEY=value` lines). A missing `.config`
is copied from `defconfig`, the full build.

    make defconfig      # .config <- defconfig (full build)
    make tinyconfig     # .config <- tinyconfig (minimal bootable core)

Edit `.config` by hand to change an option; there is no `menuconfig`. The next
build regenerates `include/generated/autoconf.h` from it.

`Kconfig` describes the options. The menu "Optional parts" lists what can be left
out of the build: write `# CONFIG_X is not set`, and the sources of that part
leave the kernel (the `OPT_X` lines of the Makefile say which) while the calls
the rest makes to it do nothing (`kernel/absent.c`, `arch/*/absent.c`). An option
that `.config` does not mention stays in. The menu "Size" has the options that
make the same kernel smaller. `tinyconfig` uses both: about 1 MB of code instead
of 2.2 MB. `llvm-size build/ranix.elf` prints what a change saved.

## Build the kernel

`ARCH` defaults to `aarch64`; give it on every command line.

    make ARCH=x86_64 kernel        # -> build/ranix.elf
    make ARCH=x86_64 -j$(nproc) kernel

`make kernel` builds `build/ranix.elf` and nothing else. `make` with no target
only generates the configuration header; ask for a target.

Other targets:

    make ARCH=x86_64 all           # initramfs + kernel
    make ARCH=x86_64 initramfs     # build/initramfs.cpio (test userland)
    make ARCH=x86_64 iso           # ranix.iso: GRUB + kernel + initramfs
    make help                      # the list of targets
    make kernelrelease             # the release, e.g. 0.9.5
    make clean

The kernel is a multiboot2 ELF. On x86_64 it is loaded by GRUB's `multiboot2`
command, not by `linux`: it has no Linux bzImage header and no EFI stub. A
virtual machine monitor can also start it without a boot loader, through its
PVH entry (Xen's direct boot ABI, `arch/x86_64/pvh.c`): `qemu -kernel` does.

## Install

    make ARCH=x86_64 kernel
    sudo make install

`make install` builds nothing and runs nothing (no `update-grub`, no
initramfs generator). It copies:

| File | From |
|---|---|
| `$(DESTDIR)$(INSTALL_PATH)/ranix-VERSION` | `build/ranix.elf` |
| `$(DESTDIR)$(INSTALL_PATH)/System.map-ranix-VERSION` | `llvm-nm -n build/ranix.elf` (or `nm`), skipped when neither reads the image |

`INSTALL_PATH` defaults to `/boot`, `DESTDIR` to empty. `VERSION` is
`make kernelrelease`. It fails if `build/ranix.elf` is not built.

To add a GRUB menu entry, install `scripts/grub/40_ranix` as
`/etc/grub.d/40_ranix` (mode 0755) and run `update-grub` (Debian) or
`grub-mkconfig -o /boot/grub/grub.cfg`. See `docs/DISTRO.md`.

## Headers

    make headers_install                         # -> ./usr/include/ranix/*.h
    make headers_install INSTALL_HDR_PATH=/usr   # -> /usr/include/ranix/*.h

Ranix keeps the Linux system call ABI (numbers, structures, ioctls, errno
values). A distribution builds glibc or musl, and everything else, against the
Linux 6.6 UAPI headers it already has (`linux-libc-dev` on Debian,
`linux-headers` on Alpine). Ranix does not replace them, and its
`headers_install` does not write a `linux/` directory.

`headers_install` exports only what Ranix adds or defines itself, from
`include/uapi`, as `<ranix/*.h>`:

| Header | Content |
|---|---|
| `ranix/asess.h` | agent sessions: the `asess` system call |
| `ranix/claim.h` | claims: which process uses which part of the machine |
| `ranix/ranix_prctl.h` | Ranix-only `prctl` options (the `0x5258xxxx` range), such as `PR_RANIX_UNAME_LINUX` |
| `ranix/rescue.h` | the kernel's rescue network channel |
| `ranix/vdso.h` | the vDSO data page layout |
| `ranix/limits.h` | Ranix's `PATH_MAX`, `NAME_MAX`, `ARG_MAX`, `MAX_ARG_STRLEN` |
| `ranix/kvm.h` | the part of the Linux KVM API Ranix implements (same numbers as `<linux/kvm.h>`) |
| `ranix/landlock.h` | Landlock, same as `<linux/landlock.h>` |

`include/uapi/types.h` is not exported (it is the kernel's own fixed-width
types and would clash with the C library's); the installed headers include
`<stdint.h>` instead, and each compiles on its own with a glibc or musl
compiler.

## Cross builds

The Makefile builds three architectures. All use the same clang; set `ARCH`
and, where there is more than one, `BOARD`:

| ARCH | BOARD | Output | State |
|---|---|---|---|
| `x86_64` | (one) | `build/ranix.elf` (multiboot2, PVH) | main target |
| `aarch64` | `raspi4` (default) | `build/ranix.elf`; `make image` -> `kernel8.img` | builds; not known to start |
| `aarch64` | `virt` | `build/ranix.elf` and `build/ranix.bin` | starts; at its beginning (README) |
| `mips32` | `malta` (default) | `build/ranix.elf` | in the tree |
| `mips32` | `bcm63168` | `build/ranix.elf` (started from RAM by a serial loader) | in the tree |

    make ARCH=aarch64 BOARD=virt kernel
    make ARCH=mips32 kernel

Objects of different architectures share `build/`: run `make clean` between
them, or give each its own directory with `BUILD_DIR=build-aarch64`.
`make kernel` was checked for `x86_64`, `aarch64` (`virt`, `raspi4`) and
`mips32` (`malta`); `bcm63168` was not built for this document.

## Test in QEMU

x86_64, with the test userland:

    make ARCH=x86_64 qemu-iso      # boots ranix.iso, console on this terminal
    make ARCH=x86_64 test          # the whole test suite, PASS/FAIL lines

Quit QEMU with `Ctrl-A` then `X`.

Your own kernel and initramfs, without a boot loader:

    qemu-system-x86_64 -enable-kvm -cpu host -m 2G -serial stdio \
        -kernel build/ranix.elf -initrd my-initramfs.cpio -append "quiet"

This starts faster and needs less memory than GRUB, but there is no
framebuffer: the console is the serial port. `tests/smallmemboot.sh` boots a
`make tinyconfig` kernel this way with 8 MB of memory.

The same through GRUB (as `make iso` does):

    mkdir -p iso/boot/grub
    cp build/ranix.elf iso/boot/ranix.elf
    cp my-initramfs.cpio iso/boot/initramfs.cpio
    cat > iso/boot/grub/grub.cfg <<'EOF'
    set timeout=0
    menuentry "Ranix" {
      multiboot2 /boot/ranix.elf
      module2 /boot/initramfs.cpio
    }
    EOF
    grub-mkrescue -o my.iso iso
    qemu-system-x86_64 -enable-kvm -cpu host -m 2G -serial stdio -cdrom my.iso

`-enable-kvm -cpu host` needs `/dev/kvm`; without it use `-cpu max` (slower).
The serial port is the kernel console. The initramfs format is described in
`docs/DISTRO.md`.

For aarch64 `virt` and mips32 `malta`, `make ARCH=... qemu` starts QEMU with
`-kernel` and `-initrd` (not checked for this document).
