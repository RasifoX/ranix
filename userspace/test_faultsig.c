/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A program's own fault reaches its handler: JITs, the Go runtime and sanitizers
 * turn SIGSEGV, SIGILL and SIGFPE into language-level errors. Without a handler
 * the process dies by that signal, whatever it blocks or ignores. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static sigjmp_buf jb;
static volatile int got_sig, got_code;
static void *volatile got_addr;

static void h(int s, siginfo_t *si, void *uc)
{
	(void)uc;
	got_sig = s; got_code = si->si_code; got_addr = si->si_addr;
	siglongjmp(jb, 1);
}

static void catch(int s)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = h;
	sa.sa_flags = SA_SIGINFO;
	sigaction(s, &sa, NULL);
}

#define WANT(c) do { if (!(c)) { printf("FAIL line %d sig=%d code=%d addr=%p\n", __LINE__, got_sig, got_code, got_addr); return 1; } } while (0)

static volatile int zero, seven = 7;

#if defined(__x86_64__)
#define UD() __asm__ volatile("ud2")
/* a handler resumes the program by moving its saved rip past the instruction */
static void skip(int s, siginfo_t *si, void *ucv)
{
	(void)s; (void)si;
	ucontext_t *uc = ucv;
	uc->uc_mcontext.gregs[REG_RIP] += 2;
	got_sig = -1;
}
#elif defined(__aarch64__)
#define UD() __asm__ volatile(".inst 0x00000000")
static void skip(int s, siginfo_t *si, void *ucv)
{
	(void)s; (void)si;
	((ucontext_t *)ucv)->uc_mcontext.pc += 4;
	got_sig = -1;
}

static int arm64_faults(void)
{
	catch(SIGTRAP); catch(SIGBUS);
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { __asm__ volatile("brk #7"); WANT(0); }
	WANT(got_sig == SIGTRAP && got_code == TRAP_BRKPT && got_addr);

	static uint64_t w[4];
	void *odd = (char *)w + 4;
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { uint64_t v; __asm__ volatile("ldxr %0, [%1]" : "=r"(v) : "r"(odd)); WANT(0); }
	WANT(got_sig == SIGBUS && got_code == BUS_ADRALN && got_addr == odd);

	void *pc = (void *)((uintptr_t)skip + 2);
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { __asm__ volatile("br %0" :: "r"(pc)); WANT(0); }
	WANT(got_sig == SIGBUS && got_code == BUS_ADRALN && got_addr == pc);

	/* cache maintenance reports itself as a write; a read-only page takes it */
	char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) __asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" :: "r"(ro + 128));
	WANT(got_sig == 0);
	return 0;
}
#elif defined(__riscv)
#define UD() __asm__ volatile(".word 0xc0001073")   /* a write to a read-only CSR */
static void skip(int s, siginfo_t *si, void *ucv)
{
	(void)s; (void)si;
	((ucontext_t *)ucv)->uc_mcontext.__gregs[0] += 4;
	got_sig = -1;
}

static int riscv_faults(void)
{
	catch(SIGTRAP); catch(SIGBUS);
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { __asm__ volatile("ebreak"); WANT(0); }
	WANT(got_sig == SIGTRAP && got_code == TRAP_BRKPT && got_addr);

	/* plain loads may be misaligned, a reservation may not; the address is the
	 * instruction's */
	static uint64_t w[4];
	uint32_t v;
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { __asm__ volatile("lw %0, (%1)" : "=r"(v) : "r"((char *)w + 5)); }
	WANT(got_sig == 0);
	if (!sigsetjmp(jb, 1)) { __asm__ volatile("lr.w %0, (%1)" : "=r"(v) : "r"((char *)w + 2)); WANT(0); }
	WANT(got_sig == SIGBUS && got_code == BUS_ADRALN && got_addr);

	/* a supervisor's registers are none of a program's */
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { __asm__ volatile("csrr %0, 0x100" : "=r"(v)); WANT(0); }
	WANT(got_sig == SIGILL && got_code == ILL_ILLOPC);
	return 0;
}
#elif defined(__mips__)
#define UD() __asm__ volatile(".word 0xec000000")   /* opcode 59: reserved in MIPS32 r1/r2 */
#else
#define UD() __asm__ volatile(".inst 0x00000000")
#endif

static int dies(int how)
{
	pid_t p = fork();
	if (p == 0) {
		sigset_t set;
		sigemptyset(&set); sigaddset(&set, SIGSEGV); sigaddset(&set, SIGILL);
		if (how == 1) sigprocmask(SIG_BLOCK, &set, NULL);
		if (how == 2) signal(SIGSEGV, SIG_IGN);
		if (how == 3) { UD(); _exit(0); }
		*(volatile int *)0x10 = 1;
		_exit(0);
	}
	int st = 0;
	waitpid(p, &st, 0);
	return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
}

int main(void)
{
	catch(SIGSEGV); catch(SIGILL); catch(SIGFPE);

	if (!sigsetjmp(jb, 1)) { *(volatile int *)0x10 = 1; WANT(0); }
	WANT(got_sig == SIGSEGV && got_code == SEGV_MAPERR && got_addr == (void *)0x10);

	char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { ro[8] = 1; WANT(0); }
	WANT(got_sig == SIGSEGV && got_code == SEGV_ACCERR && got_addr == ro + 8);

	/* mapped, only not for this: a guard page, and data run as code. The second
	 * came back to the instruction for ever on aarch64. Nothing is said about
	 * the kernel's addresses. */
	char *no = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { (void)*(volatile char *)(no + 4); WANT(0); }
	WANT(got_sig == SIGSEGV && got_code == SEGV_ACCERR && got_addr == no + 4);
#ifndef __mips__                     /* no execute bit there */
	char *data = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	data[0] = 1;
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { ((void (*)(void))data)(); WANT(0); }
	WANT(got_sig == SIGSEGV && got_code == SEGV_ACCERR && got_addr == data);
	char *kern = (char *)0xffff800000001000UL;
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { (void)*(volatile char *)kern; WANT(0); }
	WANT(got_sig == SIGSEGV && got_code == SEGV_MAPERR && got_addr == kern);
#endif

	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { UD(); WANT(0); }
	WANT(got_sig == SIGILL);
	WANT(got_addr != NULL);
#if defined(__aarch64__)
	WANT(arm64_faults() == 0);
#elif defined(__riscv)
	WANT(riscv_faults() == 0);
#endif

#if defined(__x86_64__)              /* integer division does not trap elsewhere */
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { volatile int x = seven / zero; (void)x; WANT(0); }
	WANT(got_sig == SIGFPE && got_code == FPE_INTDIV);
#endif

	/* the signal mask came back with the longjmp, so it can fault again */
	got_sig = 0;
	if (!sigsetjmp(jb, 1)) { *(volatile int *)0x10 = 1; WANT(0); }
	WANT(got_sig == SIGSEGV);

#ifndef __mips__
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = skip;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGILL, &sa, NULL);
	got_sig = 0;
	UD();
	WANT(got_sig == -1);
#endif

	sigaction(SIGSEGV, &(struct sigaction){ .sa_handler = SIG_DFL }, NULL);
	WANT(dies(0) == SIGSEGV);
	WANT(dies(1) == SIGSEGV);
	WANT(dies(2) == SIGSEGV);
	sigaction(SIGILL, &(struct sigaction){ .sa_handler = SIG_DFL }, NULL);
	WANT(dies(3) == SIGILL);
	puts("OK");
	return 0;
}
