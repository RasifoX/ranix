# Ranix

Ranix is a Unix-like kernel. It runs on x86_64 and on 32-bit MIPS; an aarch64
port starts on QEMU's `virt` machine and is at its beginning. Debian, Ubuntu, Arch,
Alpine and Void userlands run on it as their distributions ship them (docs/DISTRO.md).

![The StazOS desktop on Ranix, on a laptop: Linux programs, then Windows programs](https://ranix.org/media/ranix-readme.gif)

*StazOS on an HP Victus laptop, 29 December 2026, played at about 1.5 times the speed.*

Status: experimental. Expect bugs. Do not put it on a machine whose data you
cannot afford to lose. AI agents write most of the code; every change brings a
test that fails without it.

## Try it in five minutes

Nothing is installed. Download [the ISO](https://github.com/RasifoX/ranix-images/releases/download/ranix-try-0.9.5/ranix-try-0.9.5-x86_64.iso) (100 MB) and start it:

    qemu-system-x86_64 -accel kvm -accel tcg -cpu max -m 1G -smp 2 -cdrom ranix-try-0.9.5-x86_64.iso

Type `doom` for the game. For macOS, Windows, a USB stick, or a whole Debian or
Arch system: https://ranix.org/try/

For a desktop, take [StazOS](https://github.com/stazlabs/stazos): KDE Plasma and
Arch's packages on Ranix.

## What works

| Works | Partly | Not yet |
|---|---|---|
| Debian, Ubuntu, Arch Linux | Windows programs | Bluetooth, webcams |
| KDE Plasma, XFCE, Firefox | NVIDIA cards, GTX 16 and later | Secure Boot |
| Minecraft server, nginx | Wi-Fi, one Intel card | `docker run` |
| KVM virtual machines | Laptop parts, on one model | Writing to NTFS |

Every line with the day it was checked: https://ranix.org/works/

## Next to Linux

The same laptop (Core i5-7200U, 8 GB), the same Debian 12, 29 December 2026:

| | Ranix 0.9.5 | Linux 6.1 |
|---|---|---|
| Memory in use, 60 s after boot | 96 MB | 368 to 403 MB |
| Memory in use with a Minecraft server | 1,140 to 1,278 MB | 1,349 to 1,540 MB |
| LTP system call tests that run clean, of 1,552 | 1,175 | 1,342 |

Conditions and raw output: https://ranix.org/hardware/ and https://ranix.org/proof/

## Build (x86_64)

You need: `clang`, `ld.lld`, `make`, a musl cross compiler
(`x86_64-linux-musl-gcc`), `grub-mkrescue`, `qemu-system-x86_64`, and network
access on the first build (it downloads and builds userspace packages).

    make ARCH=x86_64 MUSL_CC_X86_64=/path/to/x86_64-linux-musl-gcc iso

Output: `build/ranix.elf` (kernel), `build/initramfs.cpio`, `ranix.iso`.

## Run in QEMU

    make ARCH=x86_64 qemu-iso      # boots ranix.iso, console on this terminal
    make ARCH=x86_64 test          # full test suite, prints PASS/FAIL lines

Quit QEMU with `Ctrl-A` then `X`.

## More

- Building the kernel alone, `make install`, headers: `docs/BUILDING.md`
- Putting a distribution on Ranix: `docs/DISTRO.md`
- NVIDIA graphics cards, experimental: `docs/NVIDIA.md`
- Kernel modules, experimental: `docs/MODULES.md`
- Sound: `docs/SOUND.md`
- Windows programs: `docs/WINDOWS.md`
- The package for Debian and Ubuntu: `docs/PACKAGE.md`
- Documentation: https://ranix.org/docs/ (building, running in QEMU, hardware)
- Releases and signed tarballs: https://ranix.org/releases/
- Bugs and questions: https://github.com/RasifoX/ranix/issues

## License

Copyright (c) 2026 RasifoX. Ranix is licensed under the EUPL v1.2 (`LICENSE`); see `LICENSING.md` for a
plain-language summary and `NOTICE` for third-party parts and their licences.
The names Ranix and Baron are not covered by the licence.
