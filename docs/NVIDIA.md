# NVIDIA graphics cards (experimental)

Ranix can drive NVIDIA cards of the Turing generation and later with the core of
NVIDIA's own open kernel modules, so NVIDIA's own user-space driver runs on it
unchanged. This is an early state. The driver is a module: a file you build once for
your kernel and load with `insmod`.

## What works, and where it was tried

Tried: one card, GeForce RTX 4060 Laptop GPU, with driver 620.85.02.

- In a virtual machine that was given the card (vfio): `nvidia-smi`, Vulkan and
  OpenGL programs off screen and in windows of an X server, Direct3D 11 programs
  through Ranix's own Windows libraries.
- On the laptop itself: the module loads and the card starts. Nothing longer has
  been tried there yet.

Expected to work, not tried: other cards of the Turing generation (GTX 16, RTX 20)
and later. The driver has nothing made for one card, but no other one has been seen
running. Cards before Turing (GTX 10 and older) cannot work: NVIDIA's open modules
do not support them. The kernel log says so, and the card is left alone.

The screen belongs to another driver. A window's picture is drawn by the card and
copied to the screen by the program or the X server.

What does not work yet:

- No screen that is wired to the card itself.
- No CUDA (`nvidia-uvm`).
- `vulkaninfo` crashes where it asks for displays.
- Wayland, suspend and long runs have not been tried.

Known fault: after a guest was killed, the card did not start in 2 of 60 following
guests, and one of those guests ended without a message. The card worked again in
the guest after that. A fault that probably caused the failed starts has been
mended, and 62 of 62 starts were good since. The guest that ended is not explained.

## Only for root, unless you say otherwise

The module makes five device files: `/dev/nvidiactl`, `/dev/nvidia0`,
`/dev/nvidia-modeset`, and a `card` and a `renderD` file in `/dev/dri`. Only a process
with `CAP_SYS_ADMIN` can open them. The driver asks at every open, so `chmod` or a
udev rule alone does not change it. A file that root has opened and passed on can be used
by the program that got it.

Programs that want the channel control words of the time before Volta mapped are
refused: several channels share a page there.

When a program frees memory of the card that it, or a child of it, still has mapped,
the pages leave every program before the memory can be given to another one. A touch
after that is `SIGBUS`.

On a computer of your own you can let your group in. Load the module with `users=1`;
then the owner and the mode of the files decide, and they still belong to root:

    insmod ~/nvidia/nvidia.ko users=1
    chgrp video /dev/nvidiactl /dev/nvidia0 /dev/nvidia-modeset
    chmod 660 /dev/nvidiactl /dev/nvidia0 /dev/nvidia-modeset

The files in `/dev/dri` get their group from udev. With `users=1` the card starts at
once and stays on. If it does not start, or the core has made one window over all its
memory, which is never taken back, the files stay root's and the kernel log says so.

The module is never loaded by itself, and `users=1` is never the default. These are the
reasons, all of them open:

- NVIDIA's core and this driver have not been examined with a hostile ordinary
  user in mind.
- Without an IOMMU, only the card's own page tables keep a program's work away from
  the machine's memory.
- Memory of the system that is held for the card, or for a program's use of it, is not
  counted against a memory cgroup or `RLIMIT_MEMLOCK`.
- A program that is let in can stop the card for everybody: it can take all its memory
  or keep it busy.
- A program waiting inside NVIDIA's core may not end at once when it is killed.

## What you need

Nothing of NVIDIA's comes with Ranix: no source, no firmware, no libraries.

1. **The core of the open kernel modules**, version 620.85.02. The script below
   downloads the source from NVIDIA's GitHub page, checks its SHA-256, changes four
   files (the script says what and why) and builds it.
   Its licence is MIT. It becomes part of the module: if you pass that file
   on, keep NVIDIA's copyright and licence text with it.
2. **NVIDIA's driver package of exactly the same version**, 620.85.02, installed on
   the system that runs on Ranix. It brings the libraries and the card's firmware.
   Ranix reads the firmware from `/lib/firmware/nvidia/620.85.02/`; the card above
   uses `gsp_ga10x.bin` and `ucodes_ga10x.bin`. Libraries and firmware are under
   NVIDIA's driver licence, which is not a free software licence. Read it before
   you install them.

## Building and loading it

The kernel must have been built with `CONFIG_MODULE_LOAD=y` ([MODULES.md](MODULES.md)).
`make module_kit_install` puts what a module is built with into
`/usr/src/ranix-VERSION`. There, or on another machine with `clang`, `lld`, `llvm`,
`make`, `gcc`, `g++` and `curl`:

    /usr/src/ranix-VERSION/nvidia-module.sh ~/nvidia

It downloads and builds NVIDIA's core, needs about 260 MB, and leaves
`~/nvidia/nvidia.ko`. **Run it again after every
kernel update**: the module fits only the kernel it was built for, and `insmod`
refuses it otherwise (the kernel log says why). The core is kept, so the second time
takes seconds. Then, as root:

    insmod ~/nvidia/nvidia.ko
    nvidia-smi

The module takes 14 MB and stays until the next start; `rmmod` says it is in use.

## When something is wrong

The kernel log has lines that begin with `nvidia:` (Ranix) and `NVRM:` (NVIDIA's
core). If the firmware is missing, the log names the file.

`RM Access Sys Cap creation failed: 0x56` at every start is harmless: the core looks
for the files with which NVIDIA divides server cards among users, and Ranix has none.

Options, given to `insmod` as `NAME=VALUE`, or on the kernel command line as
`nvidia.NAME=VALUE`:

- `debug=0`: all messages of the core.
- `users=1`: see above.
- the options of NVIDIA's own module, by their names there.
