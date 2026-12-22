/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_FPSIMD_H
#define ASM_FPSIMD_H

#include <uapi/types.h>
#include <kernel/proc.h>

/* user_fpsimd_state of the ABI: what a tracer reads and writes */
typedef struct {
	uint64_t vregs[64];                 /* v0-v31, low half first */
	uint32_t fpsr, fpcr;
	uint32_t reserved[2];
} fpsimd_state_t;

/* process_t.fpu. loaded_on is the number + 1 of the CPU that loaded the state last
 * (arch/aarch64/fpsimd.c); 0: it is in no CPU, only here. */
typedef struct {
	fpsimd_state_t st;
	uint64_t       loaded_on, pad;
} task_fpsimd_t;

_Static_assert(sizeof(fpsimd_state_t) == 528 && __builtin_offsetof(fpsimd_state_t, fpsr) == 512 &&
               __builtin_offsetof(fpsimd_state_t, fpcr) == 516, "user_fpsimd_state, as fpsimd_asm.S has it");
_Static_assert(sizeof(task_fpsimd_t) == ARCH_FPU_BYTES, "process_t.fpu");

static inline task_fpsimd_t *task_fpsimd(process_t *p) { return (task_fpsimd_t *)p->fpu; }

/* The state in memory was written: whatever CPU had it in its registers has it no longer. */
static inline void task_fpsimd_changed(process_t *p) { task_fpsimd(p)->loaded_on = 0; }

/* arch/aarch64/fpsimd_asm.S: all of the registers, to and from memory */
void fpsimd_save(fpsimd_state_t *to);
void fpsimd_load(const fpsimd_state_t *from);

#endif
