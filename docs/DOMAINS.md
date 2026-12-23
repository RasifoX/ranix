# Domains: code the kernel runs outside itself

A domain is for code the kernel should not have to trust with its memory: a
driver first of all. It runs at user privilege in an address space of its own.
When it breaks, the call into it fails, the kernel goes on and the domain is
started again. `kernel/domain.c` is the whole mechanism; `kernel/domain.h` its
interface; `uapi/domain.h` what the kernel and a domain agree on.

Experimental, and off unless the kernel is built with `CONFIG_DOMAIN=y`. Today:
x86_64, and one image, the self-test's. Code that is also built into the
kernel can be placed on either side (`domain_place()`), and what drives it is
the same in both places; `echo "NAME out" > /proc/domains` and `"NAME in"` move
it, once its owner has said how (`domains_set_mover()`).

## The model

- **A call, not a process.** A kernel task that needs a domain goes in itself:
  `domain_call(d, op, arg, &result)` switches the address space, drops to user
  privilege and runs the image on the domain's stack, on the same task and CPU.
  No other thread is woken and the scheduler is not involved.
- **A port** is a way in: an entry point and a stack. One task at a time is
  behind it, so the code there needs no locks of its own. Another caller gets
  `-EBUSY`.
- **Grants** are all a domain reaches besides its image and stack: memory shared
  with the kernel, contiguous memory for a device (its bus address comes along)
  and pages of the device's registers, never the one with its interrupt table.
  They belong to the domain and survive a restart.
- **Everything is mapped before the first run.** There is no demand paging
  inside, so any page fault there is an error.
- **Inside, a task keeps the CPU**, as in the rest of the kernel; interrupts
  stay on. An operation may use 20 ms of CPU time, a start 1 s.

## Where it may be called from

Where a task may sleep: interrupts on, no spinlock held, not from an interrupt
(`domain_enterable()`). Elsewhere `-EDEADLK`.

## When it breaks

A fault, a privileged instruction, an I/O port, a vector register, a system
call other than the ones in `uapi/domain.h`, or too much time ends the call
with `-EFAULT` or `-ETIME`. The thread `domaind` then builds a new instance:
image from the copy in the kernel, zeroed data, new stack, the same grants. The
first restart is immediate; an instance that did not live 100 ms makes the next
one wait 1, 2, 4 ... 1000 ms. While it is away calls return `-ENODEV`.
`/proc/domains` (root) shows each domain's state, where it last stopped and how
long the parts of its last start took.

A device is silenced before its domain's address space goes: bus mastering off,
and on again only when the new instance has reset the device (`DOM_SYS_DMA_ON`).
Its memory stays the domain's, so a late write by the device lands there.

## What it does not stop

- **A wrong DMA address, without an IOMMU.** The CPU's page tables bind the
  code, not the device it drives. Ranix has no IOMMU driver yet, so a domain
  contains mistakes; it is no wall against hostile code that owns a device.
- What a processor's side channels show.
- A driver that misbehaves without breaking a rule. Its owner checks what it
  says and whether it does anything, and can have it started again
  (`domain_reject()`).

## Writing an image

`domain/NAME.c` provides `long dom_main(uint32_t op, uint64_t arg)`; add NAME to
`DOMAIN_IMAGES` in the Makefile. It is linked with `domain/rt.c` and carried in
the kernel. The first call is `DOM_OP_INIT` with the address of the
`dom_boot_t` that lists its grants; 0 says it is ready. Vector registers are
the caller's: images are compiled without them.

`build/domain/NAME.elf.map` turns the `pc` of a stop into a function.

## An architecture's part

`ARCH_HAS_DOMAINS` in `asm/arch.h`; `arch_domain_enter()` and
`arch_domain_leave()`; its trap code calls `domain_fault()` for a trap taken
while `task_in_domain()`; `asm/domain.h` holds the instructions an image needs.
Registers that hold the calling program's values and that code at user privilege
can write are either locked while a domain runs (x86: the vector registers) or
loaded again afterwards (x86: the data segment registers and their bases).

Test: `userspace/test_domain.c`, on a kernel booted with `ranix.test_hooks`.
