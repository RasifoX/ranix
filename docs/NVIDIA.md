# NVIDIA graphics cards (experimental)

Ranix can drive NVIDIA cards of the Turing generation and later with the core of
NVIDIA's own open kernel modules, so NVIDIA's own user-space driver runs on it
unchanged. This is an early state. The driver is a module: a file you build once for
your kernel and load with `insmod`.

## What works, and where it was tried

- One card so far: GeForce RTX 4060 Laptop GPU, with driver 620.85.02.
- Only in a virtual machine that was given the card (vfio), not yet on a real
  machine. There the module was loaded with `insmod` on a kernel with the usual
  16 KB stacks, with one and four processors.
- `nvidia-smi` names the card. A Vulkan program draws off screen, and its picture
  is the same as under Linux.

What does not work yet:

- No picture on a screen, no desktop and no windows on the card.
- No CUDA (`nvidia-uvm`), no DRM device, no sharing of buffers with another card.
- `vulkaninfo` crashes where it asks for displays.
- Suspend and long runs have not been tried.

Known fault: after a guest was killed, the card did not start in 2 of 60 following
guests, and one of those guests ended without a message. The card worked again in
the guest after that. A fault that probably caused the failed starts has been
mended, and 62 of 62 starts were good since. The guest that ended is not explained.

## Only for root, for now

`/dev/nvidiactl` and `/dev/nvidia0` can be opened by root only. Do not change that
on a machine with users you do not trust. These points are open:

- It has not been shown that a mapping of the card's memory ends when that memory is
  freed, so one program might reach memory that another one gets later.
- Without an IOMMU, only the card's own page tables keep a program's work away from
  the machine's memory.
- A program that registers its own memory with the card and maps memory through the
  same open file can leave both allocated after it ends, until the next start.
- Memory held for the card is not counted against a memory cgroup or
  `RLIMIT_MEMLOCK`.
- A program waiting inside NVIDIA's core may not end at once when it is killed.

## What you need

Nothing of NVIDIA's comes with Ranix: no source, no firmware, no libraries.

1. **The core of the open kernel modules**, version 620.85.02. The script below
   downloads the source from NVIDIA's GitHub page, checks its SHA-256 and builds it.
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

Options, given to `insmod` as `NAME=VALUE`, or on the kernel command line as
`nvidia.NAME=VALUE`:

- `debug=0`: all messages of the core.
- the options of NVIDIA's own module, by their names there.
