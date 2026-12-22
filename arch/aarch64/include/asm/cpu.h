/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_CPU_H
#define ASM_CPU_H

/* aarch64 arch-internal interfaces: exception vectors, the task switch, secondary-CPU
 * bring-up. */

#include <uapi/types.h>

void exception_vectors(void);                    /* exceptions_asm.S */
void exceptions_init(void);                      /* this CPU takes its exceptions there */
void arch_switch_out(void);                      /* exceptions_asm.S: to another task, and back */
void secondary_trampoline(void);                 /* boot.S */

#endif
