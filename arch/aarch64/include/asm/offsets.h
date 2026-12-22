/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_OFFSETS_H
#define ASM_OFFSETS_H

/* Where the assembly code finds the fields it uses of the C structures.
 * arch/aarch64/exceptions.c checks each one against the structure itself. */

/* cpu_context_t, which tpidr_el1 points at */
#define CPU_CURRENT       8
#define CPU_IRQ_STACK     24
#define CPU_NEED_RESCHED  80

/* process_t */
#define TASK_CTX          16

/* arch_context_t */
#define FRAME_X19         152
#define FRAME_LR          240
#define FRAME_SP          248
#define FRAME_PC          256
#define FRAME_PSTATE      264
#define FRAME_LINK        272
#define FRAME_SIZE        288

#endif
