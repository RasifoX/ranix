/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CPUFEATURE_H
#define ASM_CPUFEATURE_H

/* What the CPUs can do, as far as this kernel lets a program use it: the
 * AT_HWCAP words, /proc/cpuinfo's Features line, and the ID registers a program
 * reads with mrs (HWCAP_CPUID). Everything here is what all CPUs have. */

#include <uapi/types.h>
#include <asm/context.h>

void cpu_features_init(int cpu);                        /* on each CPU as it starts, before it runs a program */
int  cpu_emulate_mrs(arch_context_t *tf, uint32_t insn);  /* 1: insn read an ID register, tf has the answer */
int  cpu_has_hwcap(int word, int bit);

#endif
