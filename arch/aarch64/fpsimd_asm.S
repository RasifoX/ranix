/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The FP/SIMD registers to and from memory (fpsimd_state_t, asm/fpsimd.h) */
.arch armv8-a+fp+simd

#define ST_FPSR 512
#define ST_FPCR 516

.text
/* void fpsimd_save(fpsimd_state_t *to) */
.global fpsimd_save
.type fpsimd_save, %function
fpsimd_save:
	stp	q0,  q1,  [x0, #0]
	stp	q2,  q3,  [x0, #32]
	stp	q4,  q5,  [x0, #64]
	stp	q6,  q7,  [x0, #96]
	stp	q8,  q9,  [x0, #128]
	stp	q10, q11, [x0, #160]
	stp	q12, q13, [x0, #192]
	stp	q14, q15, [x0, #224]
	stp	q16, q17, [x0, #256]
	stp	q18, q19, [x0, #288]
	stp	q20, q21, [x0, #320]
	stp	q22, q23, [x0, #352]
	stp	q24, q25, [x0, #384]
	stp	q26, q27, [x0, #416]
	stp	q28, q29, [x0, #448]
	stp	q30, q31, [x0, #480]
	mrs	x1, fpsr
	mrs	x2, fpcr
	str	w1, [x0, #ST_FPSR]
	str	w2, [x0, #ST_FPCR]
	ret
.size fpsimd_save, . - fpsimd_save

/* void fpsimd_load(const fpsimd_state_t *from) */
.global fpsimd_load
.type fpsimd_load, %function
fpsimd_load:
	ldp	q0,  q1,  [x0, #0]
	ldp	q2,  q3,  [x0, #32]
	ldp	q4,  q5,  [x0, #64]
	ldp	q6,  q7,  [x0, #96]
	ldp	q8,  q9,  [x0, #128]
	ldp	q10, q11, [x0, #160]
	ldp	q12, q13, [x0, #192]
	ldp	q14, q15, [x0, #224]
	ldp	q16, q17, [x0, #256]
	ldp	q18, q19, [x0, #288]
	ldp	q20, q21, [x0, #320]
	ldp	q22, q23, [x0, #352]
	ldp	q24, q25, [x0, #384]
	ldp	q26, q27, [x0, #416]
	ldp	q28, q29, [x0, #448]
	ldp	q30, q31, [x0, #480]
	ldr	w1, [x0, #ST_FPSR]
	ldr	w2, [x0, #ST_FPCR]
	msr	fpsr, x1
	mrs	x3, fpcr
	cmp	x2, x3			/* most programs never change it, and a write waits for all */
	b.eq	1f			/* the floating-point work before it on many cores */
	msr	fpcr, x2
1:	ret
.size fpsimd_load, . - fpsimd_load
