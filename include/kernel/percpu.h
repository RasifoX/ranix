/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_PERCPU_H
#define KERNEL_PERCPU_H

/* Per-CPU data that costs what the machine has, not what the kernel allows.
 *
 *	static DEFINE_PER_CPU(struct foo, foo);
 *	this_cpu_ptr(&foo)->n++;      this CPU's; no switch to another CPU in between
 *	per_cpu(foo, cpu).n           CPU cpu's, for a cpu that has data (percpu_present)
 *
 * An array indexed by CPU number takes CONFIG_MAX_CPUS entries on every
 * machine: 3.8 MB of a 9.2 MB kernel in a guest with one CPU, and neighbours
 * in it share cache lines. Here the objects lie together in one section of
 * .bss, zeroed at boot. The boot CPU uses that copy; smp_init gives each
 * further CPU the firmware lists pages of its own, zeroed, before it starts.
 *
 * Usable from arch_cpu_init on (this_cpu_ptr reads the CPU context). An object
 * may ask for an alignment of up to a page and keeps it in every copy. */

#include <uapi/types.h>
#include <kernel/config.h>
#include <kernel/hal.h>

#define DEFINE_PER_CPU(type, name)  __attribute__((section(".bss.percpu"))) __typeof__(type) name

/* from the image's copy to a CPU's; 0 for the boot CPU and for one with none */
extern uintptr_t percpu_off[CONFIG_MAX_CPUS];

/* The offset leads out of the object the compiler knows: it must not reason
 * about the sum as if it stayed inside. */
#define percpu_at(ptr, off) ({ \
	uintptr_t __pcp = (uintptr_t)(ptr); \
	__asm__("" : "+r"(__pcp)); \
	(__typeof__(*(ptr)) *)(__pcp + (off)); })

#define per_cpu_ptr(ptr, cpu)  percpu_at(ptr, percpu_off[cpu])
#define per_cpu(name, cpu)     (*per_cpu_ptr(&(name), cpu))
#define this_cpu_ptr(ptr)      percpu_at(ptr, arch_get_cpu_ctx()->pcpu_off)

/* whether cpu has data of its own: the boot CPU, and one started or starting */
static inline int percpu_present(int cpu)
{
	return cpu == 0 || (cpu > 0 && cpu < CONFIG_MAX_CPUS && percpu_off[cpu]);
}

/* Give cpu its copy, once, before it starts; 0, or -1 without memory. */
int percpu_add(int cpu);

extern char __percpu_start[], __percpu_end[];   /* linker script: the image's copy */

#endif
