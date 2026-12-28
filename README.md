# Ranix

Ranix is a Unix-like kernel. It runs on x86_64 and on 32-bit MIPS; an aarch64
port starts on QEMU's `virt` machine and is at its beginning. Debian, Ubuntu, Arch,
Alpine and Void userlands run on it as their distributions ship them (docs/DISTRO.md).

Status: experimental. Expect bugs. Do not put it on a machine whose data you
cannot afford to lose.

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
