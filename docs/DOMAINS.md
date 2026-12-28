# Domains: code the kernel runs outside itself

A domain is for code the kernel should not have to trust with its memory: a
driver first of all. It runs at user privilege in an address space of its own.
When it breaks, the call into it fails, the kernel goes on and the domain is
started again. `kernel/domain.c` is the whole mechanism; `kernel/domain.h` its
interface; `uapi/domain.h` what the kernel and a domain agree on.

Experimental, and off unless the kernel is built with `CONFIG_DOMAIN=y`. Today:
x86_64, four images in the kernel, the self-test's and those for virtio-net, virtio-blk and NVMe,
and drivers from files (below). A driver the kernel has runs in it unless root moves it out:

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
with `-EFAULT` or `-ETIME`. The thread `domaind` then starts a new instance:
data from the copy in the kernel, zeroed memory and stack, the same grants. It
does so in the address space of the last one, whose code could not be written,
and takes no memory for it: a driver may be what memory is freed through.
`domain_prepare()` makes the address space before the first start outside. The
first restart is immediate; an instance that did not live 100 ms makes the next
one wait 1, 2, 4 ... 1000 ms, unless its owner said that it got something done
(`domain_worked()`). While it is away calls return `-ENODEV`.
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
wait and none was sent for 100 ms; twice as long each time that did not help.

How long a connection stands still after that is mostly the other side's affair:
what was lost on the way comes again when its timer says so. In twenty moves in a
row on 4 CPUs that was 5 to 13 ms with Linux's TCP behind a tap, and 1.1 to 1.4 s
with the TCP built into QEMU, which waits a second at least.

## Disk drivers

    echo "vda out" > /proc/domains       # and "vda in"; nvme0n1 the same

`drivers/block/disk.h` is the contract: registers, a page for the device's rings,
and a page that says what is wanted. One source again for each kind of disk,
`drivers/block/vblk.c` for virtio and `drivers/block/nvmeq.c` for NVMe, built into
the kernel and into `domain/virtio_blk.c` and `domain/nvme.c`; `drivers/block/disk.c`
runs either. Until its first move a disk is run by what it booted with,
`drivers/block/virtio_blk.c` or `nvme.c`: they find the disks, and only what
`disk.c` runs is started again when it breaks.

There is one request at a time for a disk, and it belongs to the task that waits
for it, not to the driver. When the driver ends, that task asks the next one for
the same thing under a new number, and only an answer to the last number counts:

- A read asked for again changes nothing. A write puts the same bytes to the same
  place; nobody was told it was done, and nothing that came later was given out.
- No request passes a flush, because none leaves before the one before it was
  answered. What was written before the end is in the device's cache, which a
  reset does not empty (a loss of power does), and the flush asked again covers it.
- Data goes through a buffer that is the block device's for good. A new instance
  runs only after the device was reset, and what was put into the buffer before
  that is put there again.
- The root file system may be on the disk. A move takes its memory before the old
  driver stops, a restart takes none, and neither reads a file.

A driver that gives no answer for 100 ms (a flush: 2 s), or for 8 times the slowest
answer lately, is started again and asked again. Each try then gets four times as
long as the one before took, 60 s at most until a new driver has asked and 120 s then: a disk that is only slow is
read, not given up. After that, or when no driver starts for 120 s, the caller gets
`EIO`, and so does everyone after it at once, but for a request now and then that
finds out whether the disk answers again. A task too deep in its kernel stack to go into a domain has the
disk's thread do it. The driver has no way to the data itself, but it tells the
device where to put it: what the text below says of a device without an IOMMU
holds here, and a driver that writes to the wrong sectors spoils the disk.

### NVMe

`nvme.c` and `disk.c` run the same queue code; `nvme.c` adds what the disks are. A
controller may take seconds to come out of a reset, more than a start in a domain
may last, so its start is steps that each look goes on with. The blocks of the disk
may be 512 to 4096 bytes: a read of less is widened, a write of less refused. A
controller with more than one namespace cannot move, as its reset would be one
for all of them.

QEMU (11.2) may leave commands waiting for seconds after a reset with a request
under way, until anything wakes its main loop up; the disk goes on then. The
scripts here keep it awake (`scripts/qemu-awake.sh`).

What a computer's own NVMe disk may want more, none of it tried on one:

- interrupts (MSI-X): answers are polled for, up to 200 us without a sleep while no other
  task wants the CPU, and then with sleeps
  that grow to 2 ms, so a slow answer costs up to twice its time;
- more than one request at a time and more than one queue, which is where these disks are fast;
- the number of queues asked for (Set Features 07h) before they are made;
- its shutdown said (CC.SHN) at power off; it is at kexec only. What a program
  fsynced is on the disk, but the disk counts an unsafe shutdown;
- power states (APST), and its start again after suspend, which nobody does yet;
- a namespace changed, a disk pulled out: such a controller reads all ones and is given up;
- registers whose page the interrupt table shares, which are not given to a domain (`EOPNOTSUPP`).

## Drivers from files

    make ARCH=x86_64 domain-drivers            # domain/drivers/NAME.c -> build/domain/NAME.ko
    insmod e1000e.ko                           # root; lsmod shows it

Such a file is a domain image with a note (`DOMAIN_DRIVER` in `domain/rt.h`)
that says its name, its kind, the PCI devices it drives and the memory regions
it needs. Only Ethernet cards so far. Every device it names and nobody drives
gets a domain and a network interface. The file is written to
`drivers/net/nic.h` like the drivers above, but never runs inside the kernel:
`echo "eth0 in"` is refused.

It is not a Linux module, and no Linux `.ko` can be loaded: that is ENOEXEC, as
is any file without the note, one for another architecture, or one made for
another version of `uapi/domain.h`. ENODEV: no device for it. EEXIST: a driver
of that name is loaded. EIO: it did not start. There is no unloading yet: rmmod
says it is in use.

Registers are given in whole pages, and not the region with the MSI-X table,
which would let a driver aim interrupts. A card that has both in one region
cannot be driven this way.

`e1000e.c` drives the Intel 82574L. It has run on QEMU's `e1000e`, on no real card.

## What it does not stop

- **A wrong DMA address, without an IOMMU.** The CPU's page tables bind the
  code, not the device it drives. Ranix has no IOMMU driver yet, so a domain
  contains mistakes; it is no wall against hostile code that owns a device. Load only files you trust.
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

`bash scripts/flowdemo.sh` shows it: a program writes and reads a file in a guest while
the driver of its disk is broken and moved; `flowdemo.sh nvme` with an NVMe disk.

Tests: `userspace/test_domain.c`, `test_nicmove.c` and `test_diskmove.c`, on a kernel
booted with `ranix.test_hooks`; `tests/host_vnet.c` runs the network driver
against a device made of C and ends it anywhere, `tests/host_nvmeq.c` the NVMe queues.
