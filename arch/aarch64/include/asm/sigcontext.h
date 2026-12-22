/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_SIGCONTEXT_H
#define ASM_SIGCONTEXT_H

/* The aarch64 signal frame as libcs, unwinders, debuggers and language
 * runtimes read it: siginfo_t, then ucontext_t, whose mcontext ends in a 4 KB
 * area of tagged records. Above it, a frame record links the handler's x29
 * chain to the interrupted function. */

#include <uapi/types.h>

#define SIGCTX_RESERVED   4096          /* the record area's size in the ABI */
#define FPSIMD_MAGIC      0x46508001u   /* fpsr, fpcr, v0-v31: always there */
#define ESR_MAGIC         0x45535201u   /* ESR_EL1 of the fault the signal is for */

typedef struct {                        /* every record's head; magic 0, size 0 ends the list */
	uint32_t magic, size;
} sigctx_head_t;

typedef struct {
	sigctx_head_t head;
	uint32_t fpsr, fpcr;
	uint64_t vregs[64];                 /* v0-v31, low half first */
} __attribute__((aligned(16))) sigctx_fpsimd_t;

typedef struct {
	sigctx_head_t head;
	uint64_t esr;
} sigctx_esr_t;

typedef struct {
	uint64_t uc_flags, uc_link;
	uint64_t ss_sp;                     /* uc_stack */
	int32_t  ss_flags, ss_pad;
	uint64_t ss_size;
	uint64_t sigmask, sigmask_pad[15];  /* 128 bytes reserved for the mask */
	uint64_t align_pad;
	uint64_t fault_address, regs[31], sp, pc, pstate, pad;
} sig_ucontext_t;                       /* up to the record area */

/* What delivery writes: the frame's first part, with the records it uses.
 * The rest of the record area is stack the frame only keeps free. */
typedef struct {
	uint8_t         info[128];
	sig_ucontext_t  uc;
	sigctx_fpsimd_t fpsimd;
	sigctx_esr_t    esr;                /* zero, and so the list's end, for a signal without a fault */
	sigctx_head_t   end;
	uint64_t        end_pad;
} sigframe_t;

#define SIGFRAME_RECORDS  (sizeof(((sigframe_t *)0)->info) + sizeof(sig_ucontext_t))
#define SIGFRAME_SIZE     (SIGFRAME_RECORDS + SIGCTX_RESERVED)

_Static_assert(__builtin_offsetof(sigframe_t, uc.sigmask) == 128 + 40, "uc_sigmask");
_Static_assert(__builtin_offsetof(sigframe_t, uc.fault_address) == 128 + 176, "uc_mcontext");
_Static_assert(__builtin_offsetof(sigframe_t, uc.pstate) == 128 + 176 + 272, "pstate");
_Static_assert(__builtin_offsetof(sigframe_t, fpsimd) == SIGFRAME_RECORDS, "records start");
_Static_assert(sizeof(sigctx_fpsimd_t) == 528, "fpsimd_context");
_Static_assert(SIGFRAME_SIZE == 4688, "rt_sigframe");

#endif
