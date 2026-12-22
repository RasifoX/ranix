/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One CPU on MIPS for now; the BMIPS4350's second thread comes later. */
#include <kernel/hal.h>
#include <kernel/smp.h>

int  arch_smp_cpu_count(void) { return 1; }
void arch_smp_ap_roots(uint64_t *root0, uint64_t *root1) { *root0 = *root1 = 0; }
void arch_smp_boot_cpu(int cpu_id) { (void)cpu_id; }
void arch_secondary_init(int cpu_id) { (void)cpu_id; }
void arch_smp_ipi_send(int cpu_id) { (void)cpu_id; }
void arch_smp_ipi_ack(void) { }
int  arch_smp_stop_others(void) { return 0; }   /* one CPU: nothing to stop */
