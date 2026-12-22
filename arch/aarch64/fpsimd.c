/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The FP/SIMD registers: v0-v31, FPSR and FPCR. The kernel is built without them, so
 * through an interrupt or a system call they stay what the program made of them, and
 * they change hands only where the CPU changes tasks.
 *
 * A load notes the task in the CPU and the CPU in the task. As long as the two name
 * each other, the registers are that task's: one that slept while only the idle task
 * and kernel threads ran finds them as it left them. A child begins with its parent's
 * state and the parent's note, but the CPU names the parent, so the child's first turn
 * loads. */
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <asm/fpsimd.h>

void arch_fpu_init(process_t *p) { memset(p->fpu, 0, sizeof p->fpu); }

void arch_fpu_save(process_t *p) { fpsimd_save(&task_fpsimd(p)->st); }

void arch_fpu_load(process_t *p)
{
	cpu_context_t *cpu = arch_get_cpu_ctx();
	cpu->fpu_owner = p;
	task_fpsimd(p)->loaded_on = cpu->cpu_id + 1;
	fpsimd_load(&task_fpsimd(p)->st);
}

/* Under sched_lock. A task without an address space has no use for the registers. */
void arch_fpu_switch(process_t *prev, process_t *next)
{
	if (prev && prev->vm) arch_fpu_save(prev);
	if (!next || !next->vm) return;
	cpu_context_t *cpu = arch_get_cpu_ctx();
	if (cpu->fpu_owner != next || task_fpsimd(next)->loaded_on != cpu->cpu_id + 1) arch_fpu_load(next);
}
