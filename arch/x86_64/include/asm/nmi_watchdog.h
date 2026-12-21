/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_NMI_WATCHDOG_H
#define ASM_NMI_WATCHDOG_H
/* Hard lockup detector (arch/x86_64/nmi_watchdog.c) */
#include <asm/context.h>
void nmi_watchdog_probe(void);                      /* once at boot: which counter, if any */
void nmi_watchdog_tick(int cpu);                    /* each timer interrupt on cpu */
void nmi_watchdog_resume(int cpu);                  /* after S3: arm again */
/* a probe NMI from arch_cpu_probe (smp.c): 1 when the NMI was one, its answer written */
int  arch_cpu_probe_nmi(arch_context_t *ctx);
int  nmi_watchdog_nmi(arch_context_t *ctx, int cpu); /* an NMI: 1 when the counter's */
void lapic_lvt_perf_nmi(void);                      /* smp.c */
#endif
