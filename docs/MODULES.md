# Kernel modules

A driver can be added to a running kernel from a file, with `insmod`, when the
kernel was built with `CONFIG_MODULE_LOAD=y` (x86_64 only, experimental). For drivers that run outside the kernel see [DOMAINS.md](DOMAINS.md).

A module is part of the kernel once it is loaded. It can do everything the kernel
can, and a fault in it stops the machine. Load only what you trust.

## Building one

    make module-kit

leaves a directory `build/module-kit` with everything a module needs: the headers,
the compiler options, the kernel's identity and the list of names it exports.
`make module_kit_install` copies it to `/usr/src/ranix-VERSION`. No kernel source
tree is needed after that:

    /usr/src/ranix-VERSION/ranix-module.sh hello.ko hello.c
    insmod hello.ko
    lsmod
    rmmod hello

It takes `.c`, `.S` and `.o` files, and compiler options after `--`. It needs
`clang`, `ld.lld` and `llvm-nm`; `CC` and `LD` name others. `example/rxtest.c` in
that directory is a small module with a device.

```c
#include <kernel/module.h>

static int start(const char *args) { return 0; }   /* args: what insmod was given */
static void stop(void) { }

MODULE("hello", "MIT", start, stop);
```

- `start` returns 0, or a negative error number. Then the file is given up, and
  nothing `start` began may still be running.
- When `stop` returns, no timer, thread, interrupt or work of the module may be
  left. A module that cannot promise that passes `NULL`: it stays until the next
  start of the machine, and `rmmod` says it is in use.
- What `kthread_run`, `workq_start`, `pci_msi_attach`, `pci_set_driver` and
  `devfs_register_device` begin cannot be taken back. A module that uses one of
  them stays, whatever it passes to `MODULE`. Its `start` calls them only when
  nothing after them can fail.
- `module_dev_add`, only in `start`, makes a device node. While a program has it open the module
  stays, and what is left of its devices goes with it.
- A module cannot have per-CPU data (`DEFINE_PER_CPU`), instructions with a fixup
  for faults (`_ASM_EXTABLE`) or constructors. The loader refuses such a file.

## One kernel, one module

A module works only with the kernel it was built for. The identity is the SHA-256
of the kernel image, so a changed option, compiler or line of code makes it another
kernel. **After every kernel update, build your modules again**, with the kit of the
new kernel. `insmod` says "Invalid module format" for a file of another kernel, and
the kernel log says it in words:

    module: hello was built for another kernel: build it again with this one's kit (docs/MODULES.md)

There is no way to force a file in. A Linux `.ko` is refused, too: its code
is written for Linux's functions.

## What a module may use

Only names marked with `EXPORT(name)` in the source, right after the function. The
kit's `exports` file lists them, and `ranix-module.sh` says which are missing. The
list is short, and grows with the modules that need it.

## Who may load one

A process with `CAP_SYS_MODULE` in the first user namespace. After

    echo 1 > /proc/sys/kernel/modules_disabled

nobody can load or remove one until the next start.

## How it is loaded

The file is copied into the kernel once, and every offset, size and index in it is
checked against that copy. The module gets its own pages: code can be read and run,
constants can only be read, data cannot be run. They are never writable and
executable at once at the module's address. As for the kernel's own code, the
direct map of memory still reaches these pages for writing.

Modules lie in the last 256 MB before the top of the address space. With the option
on, drivers have that much less room for mapping device registers (768 MB instead
of 1 GB).

A file may have up to 128 MB, and a module up to 64 MB of memory. At most 32
modules and 32 of their devices are there at a time. A panic names the module and
the distance from the start of its code: `nm` on the file shows which function that
is.
