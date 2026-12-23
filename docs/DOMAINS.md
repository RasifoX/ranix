# Domains: code the kernel runs outside itself

A domain is for code the kernel should not have to trust with its memory: a
driver first of all. It runs at user privilege in an address space of its own.
When it breaks, the call into it fails, the kernel goes on and the domain is
started again. `kernel/domain.c` is the whole mechanism; `kernel/domain.h` its
interface; `uapi/domain.h` what the kernel and a domain agree on.

Experimental, and off unless the kernel is built with `CONFIG_DOMAIN=y`. Today:
x86_64, and two images: the self-test's and virtio-net's. A driver runs in the
kernel unless root moves it out:

    echo "eth0 out" > /proc/domains        # and "eth0 in" to bring it back
    cat /proc/domains

The network device stays what it was: addresses, routes and open connections
do not notice, neither a move nor the driver's end and restart. Both are the
same to it: one driver ends, another begins where that one was.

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

## Network drivers

`drivers/net/nic.h` is the contract: registers, memory, and a ring of packets.
A driver written to it calls nothing of the kernel's, so one source
(`drivers/net/vnet.c`) is built into the kernel and into an image
(`domain/virtio_net.c`), and `drivers/net/nic.c` runs either. Packets are copied
into the pool the device works on and out of it again: the kernel never looks at
bytes the driver can still change, and checks every number the driver writes.

Sending queues; the driver is entered once for all a send left, after the sender
let go of its locks (`net_tx_flush`). Packets the ring has no room for, as while
no driver is there, wait in a list behind it.

A driver may end between any two of its instructions. The next one, on whichever
side, resets the device and then reads what the device wrote into its rings
until then (`take_over()` in `vnet.c`): what it had received goes to the kernel,
what it had sent is counted, and only the rest is given to it again. So an end
loses no packet the device had, and repeats one only when the device had sent it
and did not get to say so. QEMU loses one itself: while its card has no driver it
reads a packet from the tap and drops it. When a driver said what cannot be,
nothing is gone on from, and all it had not reported is sent again.

The kernel ends a driver itself when its numbers cannot be, and when packets
wait and none was sent for a second.

## What it does not stop

- **A wrong DMA address, without an IOMMU.** The CPU's page tables bind the
  code, not the device it drives. Ranix has no IOMMU driver yet, so a domain
  contains mistakes; it is no wall against hostile code that owns a device.
- What a processor's side channels show.
- A driver that misbehaves without breaking a rule: one that sends nothing is
  noticed, one that sends the wrong bytes is not.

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

Tests: `userspace/test_domain.c` and `userspace/test_nicmove.c`, on a kernel
booted with `ranix.test_hooks`; `tests/host_vnet.c` runs the network driver
against a device made of C and ends it anywhere.
