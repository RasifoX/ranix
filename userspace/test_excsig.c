/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every exception a program raises reaches it as Linux sends it: the signal, its
 * si_code and si_addr, and in the context the trap number and the error code.
 * Debuggers, runtimes that turn faults into language errors and programs that
 * step themselves tell the cases apart by exactly these. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(__x86_64__)
int main(void) { puts("OK (x86_64 only)"); return 0; }
#else
#define K 0x80                       /* SI_KERNEL */
#define ANY (-1L)

static volatile struct { int n, sig, code; long trap, err; uint64_t addr, rip, fl, rips[8]; unsigned mxcsr, fcw; } g;
static volatile uint64_t resume;     /* where the handler sends the program on to; 0 = where it was */
static volatile int steps;           /* a program that steps itself: traps to take before TF goes off */
static int bad, total;

static void h(int s, siginfo_t *si, void *ucv)
{
	greg_t *r = ((ucontext_t *)ucv)->uc_mcontext.gregs;
	unsigned mx; unsigned short cw;
	__asm__ volatile("stmxcsr %0; fnstcw %1" : "=m"(mx), "=m"(cw));
	if (g.n < 8) g.rips[g.n] = (uint64_t)r[REG_RIP];
	g.n++; g.sig = s; g.code = si->si_code; g.addr = (uint64_t)si->si_addr;
	g.trap = r[REG_TRAPNO]; g.err = r[REG_ERR]; g.rip = (uint64_t)r[REG_RIP]; g.fl = (uint64_t)r[REG_EFL];
	g.mxcsr = mx; g.fcw = cw;
	if (steps > 0 && --steps > 0) return;
	r[REG_EFL] &= ~0x100L;           /* TF */
	if (resume) r[REG_RIP] = (greg_t)resume;
}

static void zero(void) { memset((void *)&g, 0, sizeof g); }

/* want: signal, code, trap number, error code (ANY = not looked at), address */
static void want(const char *name, int sig, int code, long trap, long err, uint64_t addr)
{
	int ok = g.n == 1 && g.sig == sig && g.code == code && g.trap == trap && (err == ANY || g.err == err) && g.addr == addr;
	total++; bad += !ok;
	printf("%s %-14s signals %d: %d code %d trap %ld err 0x%lx addr 0x%llx", ok ? "ok  " : "FAIL", name, g.n, g.sig, g.code, g.trap, g.err, (unsigned long long)g.addr);
	if (!ok) printf("; wanted %d code %d trap %ld err 0x%lx addr 0x%llx (rip 0x%llx)", sig, code, trap, err, (unsigned long long)addr, (unsigned long long)g.rip);
	putchar('\n'); fflush(stdout);
}

/* raise(INSN): run INSN between two labels; at = its address, the handler goes on behind it */
static uint64_t at;
#define RAISE(insn, in) do { zero(); \
	__asm__ volatile("lea 1f(%%rip), %%rax; mov %%rax, %[at]; lea 2f(%%rip), %%rax; mov %%rax, %[re]\n" \
	                 "1: " insn "\n2:" : [at] "=m"(at), [re] "=m"(resume) : in : "rax", "rcx", "rdx", "cc", "memory"); resume = 0; } while (0)
#define IN(...) __VA_ARGS__

static void sse(const char *name, unsigned unmask, float a, float b, int mul, int code)
{
	unsigned mx = 0x1f80 & ~(unmask << 7), dfl = 0x1f80;
	__asm__ volatile("ldmxcsr %0" :: "m"(mx));
	if (mul) RAISE("mulss %[b], %[a]", IN([a] "x"(a), [b] "x"(b))); else RAISE("divss %[b], %[a]", IN([a] "x"(a), [b] "x"(b)));
	__asm__ volatile("ldmxcsr %0" :: "m"(dfl));
	want(name, SIGFPE, code, 19, 0, at);
}

static void x87(const char *name, unsigned unmask, double a, double b, int code)
{
	unsigned short cw = 0x37f & ~unmask;
	__asm__ volatile("fninit; fldcw %0; fldl %1; fldl %2" :: "m"(cw), "m"(a), "m"(b));
	__asm__ volatile("fdivrp %%st, %%st(1)" ::: "cc");   /* the exception waits for the next waiting instruction */
	RAISE("fwait", "m"(cw));
	__asm__ volatile("fninit");
	want(name, SIGFPE, code, 16, 0, at);
}

int main(void)
{
	static char alt[65536];
	struct sigaction sa; memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = h; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt }; sigaltstack(&ss, NULL);
	int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };
	for (int i = 0; i < 5; i++) sigaction(sigs[i], &sa, NULL);

	RAISE("xor %%ecx, %%ecx; mov $1, %%eax; cltd; 3: idiv %%ecx", "m"(at)); at = g.rip;
	want("divide", SIGFPE, FPE_INTDIV, 0, 0, at);
	RAISE("int3", "m"(at)); want("int3", SIGTRAP, K, 3, 0, 0);
	RAISE(".byte 0xcd, 3", "m"(at)); want("int 3", SIGTRAP, K, 3, 0, 0);
	RAISE(".byte 0xf1", "m"(at)); want("int1", SIGTRAP, TRAP_BRKPT, 1, 0, at + 1);
	RAISE(".byte 0xcd, 4", "m"(at)); want("int 4", SIGSEGV, K, 4, 0, 0);
	RAISE(".byte 0xcd, 0x21", "m"(at)); want("int 0x21", SIGSEGV, K, 13, 0x21 * 8 + 2, 0);
	RAISE("ud2", "m"(at)); want("ud2", SIGILL, ILL_ILLOPN, 6, 0, at);
	RAISE("hlt", "m"(at)); want("hlt", SIGSEGV, K, 13, 0, 0);
	RAISE("mov (%[p]), %%al", [p] "r"(0x8000000000000000ULL)); want("non-canonical", SIGSEGV, K, 13, 0, 0);
	zero();
	__asm__ volatile("lea 1f(%%rip), %%rax; mov %%rax, %[at]; lea 2f(%%rip), %%rax; mov %%rax, %[re]; mov %%rbp, %%rdx; mov %[p], %%rbp\n"
	                 "1: mov (%%rbp), %%al\n2: mov %%rdx, %%rbp" : [at] "=m"(at), [re] "=m"(resume) : [p] "r"(0x8000000000000000ULL) : "rax", "rdx", "memory");
	resume = 0; want("stack segment", SIGBUS, K, 12, 0, 0);


	/* page faults: the code says whether there is a mapping, not whether there was a page */
	char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), *none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *rw = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), *gone = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	*(volatile char *)ro; rw[0] = (char)0xc3; munmap(gone, 4096);
	RAISE("mov (%[p]), %%al", [p] "r"(gone + 5)); want("no mapping", SIGSEGV, SEGV_MAPERR, 14, 4, (uint64_t)gone + 5);
	RAISE("movb $1, (%[p])", [p] "r"(gone + 5)); want("no mapping, w", SIGSEGV, SEGV_MAPERR, 14, 6, (uint64_t)gone + 5);
	RAISE("movb $1, (%[p])", [p] "r"(ro + 6)); want("read-only", SIGSEGV, SEGV_ACCERR, 14, 7, (uint64_t)ro + 6);
	RAISE("mov (%[p]), %%al", [p] "r"(none + 7)); want("PROT_NONE", SIGSEGV, SEGV_ACCERR, 14, 4, (uint64_t)none + 7);
	RAISE("movb $1, (%[p])", [p] "r"(none + 7)); want("PROT_NONE, w", SIGSEGV, SEGV_ACCERR, 14, 6, (uint64_t)none + 7);
	RAISE("jmp *%[p]", [p] "r"(rw)); want("no-execute", SIGSEGV, SEGV_ACCERR, 14, 0x15, (uint64_t)rw);
	RAISE("jmp *%[p]", [p] "r"(gone)); want("jump nowhere", SIGSEGV, SEGV_MAPERR, 14, 0x14, (uint64_t)gone);
	RAISE("mov (%[p]), %%al", [p] "r"(0xffffffff80100000ULL)); want("kernel address", SIGSEGV, SEGV_MAPERR, 14, 5, 0xffffffff80100000ULL);
	RAISE("mov (%[p]), %%al", [p] "r"(0xffff800000100000ULL)); want("kernel low half", SIGSEGV, SEGV_MAPERR, 14, 5, 0xffff800000100000ULL);

	sse("sse divide", 4, 1, 0, 0, FPE_FLTDIV); sse("sse invalid", 1, 0, 0, 0, FPE_FLTINV); sse("sse overflow", 8, 3e38f, 3e38f, 1, FPE_FLTOVF);
	sse("sse underflow", 16, 1e-38f, 1e-38f, 1, FPE_FLTUND); sse("sse inexact", 32, 1, 3, 0, FPE_FLTRES); sse("sse denormal", 2, 1e-40f, 1, 1, FPE_FLTUND);
	x87("x87 divide", 4, 1, 0, FPE_FLTDIV); x87("x87 invalid", 1, 0, 0, FPE_FLTINV); x87("x87 inexact", 32, 1, 3, FPE_FLTRES);

	/* the program steps itself: a trap after every instruction until the handler clears TF */
	static volatile uint64_t l[4];
	zero(); steps = 3;
	__asm__ volatile("lea 2f(%%rip), %%rax; mov %%rax, %0; lea 3f(%%rip), %%rax; mov %%rax, %1; lea 4f(%%rip), %%rax; mov %%rax, %2\n"
	                 "lea -128(%%rsp), %%rsp; pushfq; orl $0x100, (%%rsp); popfq\n1: nop\n2: nop\n3: nop\n4: nop; nop; lea 128(%%rsp), %%rsp" : "=m"(l[0]), "=m"(l[1]), "=m"(l[2]) :: "rax", "cc", "memory");
	int ok = g.n == 3 && g.sig == SIGTRAP && g.code == TRAP_TRACE && g.trap == 1 && g.err == 0 && g.addr == l[2] && (g.fl & 0x100) && g.rips[0] == l[0] && g.rips[1] == l[1] && g.rips[2] == l[2];
	total++; bad += !ok; printf("%s own steps      %d traps, %d code %d trap %ld, at +%ld +%ld +%ld, TF in the context %d\n", ok ? "ok  " : "FAIL", g.n, g.sig, g.code, g.trap, (long)(g.rips[0] - l[0] + 1), (long)(g.rips[1] - l[0] + 1), (long)(g.rips[2] - l[0] + 1), !!(g.fl & 0x100));
	zero(); steps = 4;
	__asm__ volatile("lea 1f(%%rip), %%rax; mov %%rax, %0\n"
	                 "lea -128(%%rsp), %%rsp; pushfq; orl $0x100, (%%rsp); popfq\n1: mov $39, %%eax\n2: syscall\n3: nop\n4: nop; nop; nop; lea 128(%%rsp), %%rsp" : "=m"(l[0]) :: "rax", "rcx", "r11", "cc", "memory");
	printf("     steps over a system call: %d traps at +%ld +%ld +%ld +%ld, code %d\n", g.n, (long)(g.rips[0] - l[0]), (long)(g.rips[1] - l[0]), (long)(g.rips[2] - l[0]), (long)(g.rips[3] - l[0]), g.code);
	ok = g.n == 4 && g.rips[0] == l[0] + 5 && g.rips[1] == l[0] + 8 && g.rips[2] == l[0] + 9 && g.rips[3] == l[0] + 10;   /* the system call itself is no step: the next trap is behind the instruction after it */ total++; bad += !ok; if (!ok) puts("FAIL steps over a system call");

	/* the handler starts with a clean FPU, the program gets its own back */
	unsigned mx = 0x1f80 | 0x8040, dfl = 0x1f80, back; unsigned short cw = 0x27f, cwb;
	__asm__ volatile("ldmxcsr %0; fldcw %1" :: "m"(mx), "m"(cw));
	RAISE("ud2", "m"(at));
	__asm__ volatile("stmxcsr %0; fnstcw %1; ldmxcsr %2; fninit" : "=m"(back), "=m"(cwb) : "m"(dfl));
	ok = g.mxcsr == 0x1f80 && g.fcw == 0x37f && back == mx && cwb == cw; total++; bad += !ok;
	printf("%s handler's FPU  mxcsr 0x%x fcw 0x%x; back in the program 0x%x 0x%x\n", ok ? "ok  " : "FAIL", g.mxcsr, g.fcw, back, cwb);

	if (bad) printf("FAIL %d of %d\n", bad, total); else printf("OK %d\n", total);
	return bad != 0;
}
#endif
