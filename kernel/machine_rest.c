/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The machine at rest before the firmware takes it back: a restart or a power-off that
 * finds processors at work and controllers in the middle of a transfer can hang there, with
 * nobody left to end it. As Linux does it (native_machine_shutdown, device_shutdown): the
 * caller goes to the first processor, the others halt with interrupts off, where they still
 * answer the firmware's SMI, and the drivers that asked for it stop their devices.
 *
 * Task context, the disks written out. Interrupts are off when it returns, and nothing but
 * the reset or the power-off may follow. Every wait in it ends.
 */
#include <uapi/types.h>
#include <kernel/cpumask.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/init.h>
#include <kernel/irq.h>
#include <kernel/kexec.h>
#include <kernel/kprintf.h>
#include <kernel/proc.h>
#include <kernel/sleep.h>
#include <kernel/smp.h>
#include <kernel/watchdog.h>

__attribute__((weak)) int arch_sleep_park_cpus(int kind) { (void)kind; return 0; }

void machine_rest(void)
{
	task_cpus_t m;
	task_cpus_only(&m, 0);
	task_affinity_swap(task_current(), &m, NULL);
	for (int i = 0; i < 1000 && arch_get_cpu_ctx()->cpu_id != 0; i++) yield();
	int first = arch_get_cpu_ctx()->cpu_id == 0;
	xhci_stop();
	irq_disable();
	cpu_unwatch();                  /* the disks may take longer than its patience */
	if (!first) kprintf(KERN_WARN "reboot: not on the first processor, the others run on\n");
	else if (arch_sleep_park_cpus(SLEEP_KEXEC) == -EBUSY) kprintf(KERN_WARN "reboot: a processor did not stop\n");
	kexec_quiesce_run();
}
