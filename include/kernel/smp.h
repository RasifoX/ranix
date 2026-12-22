/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_SMP_H
#define _KERNEL_SMP_H

#include <kernel/hal.h>
#include <kernel/config.h>

/* Bring-up ceiling, separate from NR_CPUS (cpumask.h — the cpumask width). A
 * CPU's stacks and data are allocated for the CPUs found (smp_init and
 * kernel/percpu.h); what is sized by MAX_CPUS is a pointer or a few words per
 * CPU: all_cpus[], percpu_off[], ap_boot_sync[], the x86 APIC ids. Detection
 * (FDT/MADT) is clamped to it, so a larger box runs with fewer CPUs rather
 * than overflowing. cpumasks still span the full NR_CPUS. */
#define MAX_CPUS CONFIG_MAX_CPUS

extern int smp_ncpus;
extern cpu_context_t *all_cpus[MAX_CPUS];

void smp_init(void);

/* Called on each secondary CPU after arch-level MMU setup, with its firmware
 * slot (not yet its cpu id: that comes with the start token, kernel/smp.c) */
void secondary_cpu_main(int slot);

/* Map logical cpu id to the CPU of firmware slot (IPI routing); 0 or -1 if the
 * arch cannot give that slot that id. Weak default: only id == slot. */
int arch_smp_cpu_assign(int id, int slot);
/* What the boot CPU and a CPU that has just started do together before that CPU
 * runs anything (x86: compare their time-stamp counters). */
void arch_smp_pair_reset(void);
void arch_smp_pair_boot(int cpu);
void arch_smp_pair_ap(void);

/* Send reschedule IPI to the given CPU (no-op if cpu_id == current cpu) */
void smp_ipi_resched(int cpu_id);
/* The same for a caller that holds sched_lock: the interrupt goes once the lock is
 * free. In a guest sending one is an exit, and the CPU woken wants the lock first. */
void smp_ipi_resched_locked(int cpu_id);
void smp_ipi_resched_flush(void);   /* sched_lock was let go, interrupts are still off (sync.c) */

/* Run a full memory barrier on every other online CPU and wait for completion
 * (membarrier(2) MEMBARRIER_CMD_GLOBAL / *_EXPEDITED). The local barrier is the
 * caller's responsibility / implied by the IPI round-trip. */
void smp_membarrier(void);

extern uint8_t **ap_kstacks;                     /* boot stacks of the secondary CPUs */
void smp_ipi_handler(void);

/* A wait for cpu has run past its limit: is it to blame? 1: no, this is a guest and
 * the hypervisor is not running that CPU; it goes on where it was when it gets time
 * again, so the wait has to go on too. The clock cannot tell, and the CPU's own tick
 * cannot, which is off under most locks whether it runs or not: so it is asked.
 * 0: it runs, or cannot be asked, or this is bare metal, where a CPU that does not
 * run is as dead as one that loops. A 0 may have taken a second (ten questions, all
 * answered: one that has only just come back has had its chance), so look again at
 * what was waited for. Interrupts may be off, any lock held. */
int cpu_off_host(int cpu);

#endif
