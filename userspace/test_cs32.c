/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A 64-bit program runs 32-bit code of its own and comes back, without a 32-bit
 * system call: how Wine runs 32-bit Windows programs in a 64-bit process. The code
 * segment is Linux's 0x23. Checked: the code runs as 32-bit, a signal in the middle
 * shows cs 0x23 and goes back to it, a segment
 * of the thread's own (set_thread_area by int 0x80) reads through its base, and a page fault there is reported. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#ifndef __x86_64__
int main(void) { puts("OK (x86_64 only)"); return 0; }
#else
#include <asm/ldt.h>
#include <sys/syscall.h>

/* mov gs, cx; mov eax, gs:[8]; gs back to null; lret. (fs is the C library's own) */
static const uint8_t viags[] = { 0x8e, 0xe9, 0x65, 0xa1, 8, 0, 0, 0, 0x31, 0xc9, 0x8e, 0xe9, 0xcb };
static uint32_t sel;
static uint8_t *low;             /* below 4 GB, for what a 32-bit call points to */

/* the 32-bit set_thread_area: a segment at base, in the entry it had or a free one */
static int area(void *base)
{
	struct user_desc *d = (void *)(low + 4096), *g = d + 1;
	long r;
	*d = (struct user_desc){ .entry_number = sel ? sel >> 3 : -1, .base_addr = (uint32_t)(uintptr_t)base, .limit = 0xfff, .seg_32bit = 1, .useable = 1 };
	__asm__ volatile("int $0x80" : "=a"(r) : "a"(243L), "b"(d) : "memory", "r8", "r9", "r10", "r11");
	if ((int)r) { printf("FAIL set_thread_area by int 0x80: %d\n", (int)r); return 1; }
	sel = d->entry_number * 8 + 3;
	*g = (struct user_desc){ .entry_number = d->entry_number };
	__asm__ volatile("int $0x80" : "=a"(r) : "a"(244L), "b"(g) : "memory", "r8", "r9", "r10", "r11");
	if ((int)r || memcmp(d, g, 13)) { printf("FAIL get_thread_area: %d, base 0x%x\n", (int)r, g->base_addr); return 1; }
	return 0;
}

static volatile int in32, faults;
static volatile unsigned long faddr;
static void on_alarm(int s, siginfo_t *si, void *u) { (void)s; (void)si; if ((((ucontext_t *)u)->uc_mcontext.gregs[REG_CSGSFS] & 0xffff) == 0x23) in32++; }
static void on_segv(int s, siginfo_t *si, void *u)
{
	greg_t *r = ((ucontext_t *)u)->uc_mcontext.gregs;
	(void)s;
	if (faults++) _exit(9);
	faddr = (unsigned long)si->si_addr;
	r[REG_RIP] += 6;   /* over the mov */
}

/* the 32-bit piece: far call by push and lret; it returns by lret to cs 0x33 */
static uint32_t run32(void *code, void *stack, uint32_t arg)
{
	uint32_t ret;
	uint64_t tgt[2] = { (uintptr_t)code, 0x23 };
	__asm__ volatile(
		"mov %%rsp, %%r12\n mov %[st], %%rsp\n"
		"lea 1f(%%rip), %%rax\n mov %%eax, (%%rsp)\n movl $0x33, 4(%%rsp)\n"   /* the way back: eip, cs */
		"mov $0x2b, %%eax\n mov %%eax, %%ds\n mov %%eax, %%es\n"   /* 32-bit code goes through them */
		"pushq 8(%[t])\n pushq (%[t])\n mov %[arg], %%ecx\n lretq\n"
		"1: mov %%r12, %%rsp\n mov %%eax, %[ret]\n"
		: [ret] "=r"(ret) : [t] "r"(tgt), [st] "r"((char *)stack - 64), [arg] "r"(arg)
		: "rax", "rcx", "rdx", "rbx", "r12", "cc", "memory");
	return ret;
}

int main(void)
{
	int bad = 0;
	uint8_t *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	static char alt[65536];
	stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt };
	struct sigaction sa = { .sa_sigaction = on_alarm, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART };
	if (m == MAP_FAILED) { puts("FAIL MAP_32BIT"); return 1; }
	low = m;
	sigaltstack(&ss, NULL);
	sigaction(SIGALRM, &sa, NULL);
	sa.sa_sigaction = on_segv; sigaction(SIGSEGV, &sa, NULL);

	/* 0x40 is "inc eax" in 32-bit code and a prefix in 64-bit: eax = 5 + 1; lret */
	static const uint8_t inc[] = { 0xb8, 5, 0, 0, 0, 0x40, 0xcb };
	memcpy(m, inc, sizeof inc);
	uint32_t r = run32(m, m + 65536, 0);
	if (r != 6) { printf("FAIL 32-bit code gives %u, not 6\n", r); bad++; }

	/* count ecx down to 0 while a timer interrupts; eax counts up */
	static const uint8_t loop[] = { 0x31, 0xc0, 0x40, 0x49, 0x75, 0xfc, 0xcb };
	memcpy(m + 256, loop, sizeof loop);
	struct itimerval it = { { 0, 2000 }, { 0, 2000 } }, off = { { 0, 0 }, { 0, 0 } };
	setitimer(ITIMER_REAL, &it, NULL);
	r = run32(m + 256, m + 65536, 400000000u);
	setitimer(ITIMER_REAL, &off, NULL);
	if (r != 400000000u) { printf("FAIL the loop gives %u\n", r); bad++; }
	if (!in32) { puts("FAIL no signal came with cs 0x23"); bad++; }

	/* a thread-local segment of the 32-bit ABI, asked for as Wine asks */
	if (area(m + 32768)) bad++;
	*(uint32_t *)(m + 32768 + 8) = 0x1234567;
	memcpy(m + 512, viags, sizeof viags);
	r = run32(m + 512, m + 65536, sel);
	if (r != 0x1234567) { printf("FAIL through the thread segment 0x%x\n", r); bad++; }
	/* a child starts with it, and sets its own; the two run in turns */
	pid_t c = fork();
	if (c == 0) {
		if (run32(m + 512, m + 65536, sel) != 0x1234567) _exit(1);
		if (area(m + 40960)) _exit(2);
		*(uint32_t *)(m + 40960 + 8) = 0x7654321;
	}
	uint32_t mine = c ? 0x1234567 : 0x7654321;
	int wrong = 0;
	for (int k = 0; k < 20000; k++) { wrong += run32(m + 512, m + 65536, sel) != mine; if (k % 100 == 0) usleep(1); }
	if (c == 0) _exit(wrong ? 3 : 0);
	int st = 0;
	waitpid(c, &st, 0);
	if (wrong || st) { printf("FAIL two programs with a segment each: %d wrong, child status 0x%x\n", wrong, st); bad++; }
	/* no such call for the syscall instruction */
	if (syscall(SYS_set_thread_area, m) != -1) { puts("FAIL set_thread_area by syscall"); bad++; }
	/* mov ecx, [0x00001238] with nothing there; then eax = 7 */
	static const uint8_t flt[] = { 0x8b, 0x0d, 0x38, 0x12, 0, 0, 0xb8, 7, 0, 0, 0, 0xcb };
	memcpy(m + 1024, flt, sizeof flt);
	r = run32(m + 1024, m + 65536, 0);
	if (r != 7 || faults != 1 || faddr != 0x1238) { printf("FAIL a fault in 32-bit code: %u, %d signals, address 0x%lx\n", r, faults, faddr); bad++; }
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
#endif
