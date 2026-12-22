/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * FP/SIMD-across-signal regression test.
 *
 * The kernel must preserve the full FP/SIMD register state across signal
 * delivery — a handler that touches FP otherwise corrupts the interrupted
 * code's live vector registers. main() pins sentinels in d0–d7 and spins
 * (keeping them live) while a child hammers it with a signal whose handler
 * does FP work; if the kernel does not save/restore FP, the sentinels come
 * back wrong.
 */
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

static volatile unsigned long ticks;

static void handler(int s)
{
	(void)s;
	volatile double x = 3.14159;
	for (int i = 0; i < 32; i++) x = x * 1.0001 + 0.5;
	ticks += (unsigned long)x & 1 ? 1 : 1;
}

int main(void)
{
	struct sigaction sa = {0};
	sa.sa_handler = handler;
	sigaction(SIGUSR1, &sa, NULL);

	pid_t parent = getpid();
	pid_t child = fork();
	if (child == 0) {
		/* Steady signal stream, not a tight storm — a small spin between
		 * sends keeps signals frequent without saturating the IPI path. */
		for (;;) {
			kill(parent, SIGUSR1);
			for (volatile int d = 0; d < 2000; d++) { }
		}
		_exit(0);
	}

	double in[8]  = { 1.1, 2.2, 3.3, 4.4, 5.5, 6.6, 7.7, 8.8 };
	double out[8] = { 0 };
	int bad = 0;

#if defined(__aarch64__)
	for (int round = 0; round < 80 && !bad; round++) {
		unsigned long t0 = ticks;
		unsigned long tmp;
		__asm__ volatile(
			"ldp d0, d1, [%[in], #0]\n"
			"ldp d2, d3, [%[in], #16]\n"
			"ldp d4, d5, [%[in], #32]\n"
			"ldp d6, d7, [%[in], #48]\n"
			"1:\n"
			"ldr %[tmp], [%[tick]]\n"
			"sub %[tmp], %[tmp], %[t0]\n"
			"cmp %[tmp], #40\n"
			"b.lo 1b\n"
			"stp d0, d1, [%[out], #0]\n"
			"stp d2, d3, [%[out], #16]\n"
			"stp d4, d5, [%[out], #32]\n"
			"stp d6, d7, [%[out], #48]\n"
			: [tmp] "=&r"(tmp)
			: [in] "r"(in), [out] "r"(out), [tick] "r"(&ticks), [t0] "r"(t0)
			: "d0","d1","d2","d3","d4","d5","d6","d7","memory");

		for (int i = 0; i < 8; i++)
			if (out[i] != in[i]) {
				printf("FP-CORRUPT round=%d d%d got=%f want=%f ticks=%lu\n",
				       round, i, out[i], in[i], ticks);
				bad = 1;
				break;
			}
	}
#elif defined(__x86_64__)
	for (int round = 0; round < 80 && !bad; round++) {
		unsigned long t0 = ticks;
		unsigned long tmp;
		__asm__ volatile(
			"movsd  0(%[in]), %%xmm0\n"
			"movsd  8(%[in]), %%xmm1\n"
			"movsd 16(%[in]), %%xmm2\n"
			"movsd 24(%[in]), %%xmm3\n"
			"movsd 32(%[in]), %%xmm4\n"
			"movsd 40(%[in]), %%xmm5\n"
			"movsd 48(%[in]), %%xmm6\n"
			"movsd 56(%[in]), %%xmm7\n"
			"1:\n"
			"movq (%[tick]), %[tmp]\n"
			"subq %[t0], %[tmp]\n"
			"cmpq $40, %[tmp]\n"
			"jb 1b\n"
			"movsd %%xmm0,  0(%[out])\n"
			"movsd %%xmm1,  8(%[out])\n"
			"movsd %%xmm2, 16(%[out])\n"
			"movsd %%xmm3, 24(%[out])\n"
			"movsd %%xmm4, 32(%[out])\n"
			"movsd %%xmm5, 40(%[out])\n"
			"movsd %%xmm6, 48(%[out])\n"
			"movsd %%xmm7, 56(%[out])\n"
			: [tmp] "=&r"(tmp)
			: [in] "r"(in), [out] "r"(out), [tick] "r"(&ticks), [t0] "r"(t0)
			: "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7","memory");

		for (int i = 0; i < 8; i++)
			if (out[i] != in[i]) {
				printf("FP-CORRUPT round=%d xmm%d got=%f want=%f ticks=%lu\n",
				       round, i, out[i], in[i], ticks);
				bad = 1;
				break;
			}
	}
#elif defined(__riscv)
	for (int round = 0; round < 80 && !bad; round++) {
		unsigned long t0 = ticks;
		unsigned long tmp;
		__asm__ volatile(
			"fld f0, 0(%[in])\n fld f1, 8(%[in])\n fld f2, 16(%[in])\n fld f3, 24(%[in])\n"
			"fld f4, 32(%[in])\n fld f5, 40(%[in])\n fld f6, 48(%[in])\n fld f7, 56(%[in])\n"
			"1:\n"
			"ld %[tmp], (%[tick])\n"
			"sub %[tmp], %[tmp], %[t0]\n"
			"sltiu %[tmp], %[tmp], 40\n"
			"bnez %[tmp], 1b\n"
			"fsd f0, 0(%[out])\n fsd f1, 8(%[out])\n fsd f2, 16(%[out])\n fsd f3, 24(%[out])\n"
			"fsd f4, 32(%[out])\n fsd f5, 40(%[out])\n fsd f6, 48(%[out])\n fsd f7, 56(%[out])\n"
			: [tmp] "=&r"(tmp)
			: [in] "r"(in), [out] "r"(out), [tick] "r"(&ticks), [t0] "r"(t0)
			: "f0","f1","f2","f3","f4","f5","f6","f7","memory");

		for (int i = 0; i < 8; i++)
			if (out[i] != in[i]) {
				printf("FP-CORRUPT round=%d f%d got=%f want=%f ticks=%lu\n",
				       round, i, out[i], in[i], ticks);
				bad = 1;
				break;
			}
	}
#else
	(void)in; (void)out;
#endif

	kill(child, SIGKILL);
	waitpid(child, NULL, 0);
	if (!bad) printf("OK ticks=%lu\n", ticks);
	return bad;
}
