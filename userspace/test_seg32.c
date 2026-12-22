// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* x86_64: the user segments. A 64-bit program runs with cs 0x33 and ss 0x2b
 * and reaches 32-bit code by a far jump to cs 0x23 (Wine's WoW64, and what
 * every i386 program runs on). The selectors are the task's own: ds, es, fs
 * and gs come back after a switch, fork copies them, exec clears them; a
 * signal and a tracer see the cs that was interrupted, and go back to it.
 * Ranix had other selector values, no 32-bit code segment, and kept none of
 * the data selectors. Other architectures: OK. */
#define _GNU_SOURCE
#include <stdio.h>
#if defined(__x86_64__)
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CS64 0x33
#define CS32 0x23
#define DS_  0x2b

/* What 32-bit code touches, all of it below 4 GB: the code, its data, a stack */
struct low {
	uint8_t code[4096];
	volatile uint32_t d[1024];
	uint8_t stack[120 * 1024];
};
static struct low *L;
static uint32_t way_back;       /* the stub's address, in L->code */

/* go32(code, stack top, ebx, way back): the 32-bit code runs with ebx, ds and
 * es set and ends in lret, which takes the stub's address and cs 0x33 */
long go32(uint32_t code, uint32_t sp, uint32_t ebx, uint32_t back);
__asm__(
"	.text\n"
"go32:\n"
"	push %rbx\n	push %rbp\n	push %r12\n	push %r13\n	push %r14\n	push %r15\n"
"	mov %rsp, go32_rsp(%rip)\n"
"	mov %edx, %ebx\n"
"	mov %esi, %esp\n"
"	sub $8, %rsp\n"
"	movl %ecx, (%rsp)\n"
"	movl $0x33, 4(%rsp)\n"
"	mov $0x2b, %eax\n"
"	mov %eax, %ds\n"
"	mov %eax, %es\n"
"	push $0x23\n"
"	push %rdi\n"
"	lretq\n"
"	.globl go32_back\n"
"go32_back:\n"
"	mov go32_rsp(%rip), %rsp\n"
"	xor %ecx, %ecx\n"
"	mov %ecx, %ds\n"
"	mov %ecx, %es\n"
"	mov %eax, %eax\n"
"	pop %r15\n	pop %r14\n	pop %r13\n	pop %r12\n	pop %rbp\n	pop %rbx\n"
"	ret\n"
"	.section .bss\n"
"	.balign 8\n"
"go32_rsp: .quad 0\n"
"	.text\n");
extern const char go32_back[];

/* the 32-bit code, copied to L->code */
#define CODE32(name, body) \
	extern const char name[], name##_end[]; \
	__asm__(".section .rodata\n.code32\n" #name ":\n" body #name "_end:\n.code64\n.text\n")

CODE32(c_id,                                    /* who am I: selectors, and 0x40 is inc eax */
"	mov %cs, %eax\n	mov %eax, 0(%ebx)\n"
"	mov %ss, %eax\n	mov %eax, 4(%ebx)\n"
"	mov %ds, %eax\n	mov %eax, 8(%ebx)\n"
"	mov %es, %eax\n	mov %eax, 12(%ebx)\n"
"	xor %eax, %eax\n"
"	.byte 0x40\n	.byte 0x40\n"
"	mov %eax, 16(%ebx)\n"
"	lret\n");
CODE32(c_spin,                                  /* count in memory through ds, es and ss until told to stop */
"	mov $0x11111111, %esi\n"
"	mov $0x22222222, %edi\n"
"	mov $0x33333333, %ebp\n"
"	xor %ecx, %ecx\n"
"1:	addl $1, %ds:4(%ebx)\n"
"	movl %es:4(%ebx), %eax\n"
"	push %eax\n"
"	pop %edx\n"
"	inc %ecx\n"
"	cmp %edx, %ecx\n"
"	jne 2f\n"
"	cmpl $0, (%ebx)\n"
"	je 1b\n"
"	cmp $0x11111111, %esi\n	jne 2f\n"
"	cmp $0x22222222, %edi\n	jne 2f\n"
"	cmp $0x33333333, %ebp\n	jne 2f\n"
"	mov $1, %eax\n"
"	lret\n"
"2:	mov $0xbad, %eax\n"
"	lret\n");
CODE32(c_int3,
"	mov $7, %eax\n"
"	int3\n"
"	mov %eax, (%ebx)\n"
"	mov %cs, %eax\n"
"	lret\n");
CODE32(c_sent,                                  /* where a tracer sends a task; it has no way back */
"	push %eax\n"
"	mov %cs, %eax\n"
"	mov %eax, (%ebx)\n"
"	pop %eax\n"
"	int3\n");
CODE32(c_syscall,
"	mov $20, %eax\n"
"	push %ebx\n"
"	syscall\n"
"	pop %ebx\n"
"	mov %eax, (%ebx)\n"
"	lret\n");
CODE32(c_sysenter,
"	mov $20, %eax\n"
"	mov %esp, %ebp\n"
"	sysenter\n"
"	lret\n");
#define RUN32(name) (memcpy(L->code + 64, name, (size_t)(name##_end - name)), \
	(uint32_t)go32((uint32_t)(uintptr_t)L->code + 64, (uint32_t)(uintptr_t)(L->stack + sizeof L->stack - 64), \
	               (uint32_t)(uintptr_t)L->d, way_back))

#define SEL(r) ({ uint32_t v_; __asm__ volatile("mov %%" #r ", %0" : "=r"(v_)); v_ & 0xffff; })
#define SETSEL(r, v) __asm__ volatile("mov %0, %%" #r :: "r"((uint32_t)(v)))
#define BAD(...) do { printf(__VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

static void one_cpu(void)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(0, &s);
	sched_setaffinity(0, sizeof s, &s);
}

static int t_selectors(void)
{
	if (SEL(cs) != CS64 || SEL(ss) != DS_) BAD("cs %#x ss %#x, not 0x33 and 0x2b", SEL(cs), SEL(ss));
	if (SEL(ds) || SEL(es) || SEL(fs) || SEL(gs))
		BAD("a new program has ds %#x es %#x fs %#x gs %#x, not 0", SEL(ds), SEL(es), SEL(fs), SEL(gs));
	return 0;
}

static int t_code32(void)
{
	RUN32(c_id);
	if (L->d[0] != CS32 || L->d[1] != DS_ || L->d[2] != DS_ || L->d[3] != DS_)
		BAD("32-bit code sees cs %#x ss %#x ds %#x es %#x", L->d[0], L->d[1], L->d[2], L->d[3]);
	if (L->d[4] != 2) BAD("two inc eax gave %u: not run as 32-bit code", L->d[4]);
	return 0;
}

/* 32-bit code is switched away from 100 times by a task with other selectors */
static int t_switch(void)
{
	one_cpu();
	volatile uint32_t *w = L->d;
	pid_t c = fork();
	if (c == 0) {
		for (int i = 0; i < 100; i++) {
			SETSEL(ds, 0);
			SETSEL(es, 0x33);
			usleep(1000);
			if (SEL(ds) || SEL(es) != 0x33) { w[0] = 2; _exit(1); }
		}
		w[0] = 1;
		_exit(0);
	}
	uint32_t r = RUN32(c_spin);
	int st;
	waitpid(c, &st, 0);
	if (r != 1) BAD("the 32-bit loop ended with %#x after %u rounds", r, w[1]);
	if (st) BAD("the 64-bit task lost its ds or es (status %#x)", st);
	return 0;
}

/* fs in raw code: libc's thread pointer is gone while a selector is in it */
static uint32_t fs_over_yields(uint32_t sel, uint64_t base, uint32_t *after)
{
	uint32_t seen, end;
	register uint64_t b __asm__("r12") = base;
	register uint32_t n __asm__("r13") = 50;
	__asm__ volatile(
	"	mov %[sel], %%fs\n"
	"1:	mov %[yield], %%eax\n"
	"	syscall\n"
	"	mov %%fs, %%r14d\n"
	"	cmp %[sel], %%r14d\n"
	"	jne 2f\n"
	"	dec %%r13d\n"
	"	jnz 1b\n"
	"2:	mov %[prctl], %%eax\n"
	"	mov $0x1002, %%edi\n"               /* ARCH_SET_FS */
	"	mov %%r12, %%rsi\n"
	"	syscall\n"
	"	mov %%fs, %%r15d\n"
	"	mov %%r14d, %[seen]\n"
	"	mov %%r15d, %[end]\n"
	: [seen] "=&b"(seen), [end] "=&d"(end), "+r"(b), "+r"(n)
	: [sel] "r"(sel), [yield] "i"(SYS_sched_yield), [prctl] "i"(SYS_arch_prctl)
	: "rax", "rcx", "rdi", "rsi", "r11", "r14", "r15", "memory");
	*after = end & 0xffff;
	return seen & 0xffff;
}

/* two tasks with different selectors take turns; each keeps its own */
static int t_own(void)
{
	one_cpu();
	uint64_t fsb;
	syscall(SYS_arch_prctl, 0x1003, &fsb);      /* ARCH_GET_FS */
	pid_t c = fork();
	uint32_t ds = c ? DS_ : 0, es = c ? 0x33 : DS_, gs = c ? DS_ : 0, fs = c ? DS_ : 0x33, after;
	SETSEL(ds, ds); SETSEL(es, es); SETSEL(gs, gs);
	int bad = 0;
	for (int i = 0; i < 200 && !bad; i++) {
		sched_yield();
		if (SEL(ds) != ds || SEL(es) != es || SEL(gs) != gs) bad = 1;
	}
	uint32_t got = fs_over_yields(fs, fsb, &after);
	if (c == 0) _exit(bad ? 1 : got != fs ? 2 : after ? 3 : 0);
	int st;
	waitpid(c, &st, 0);
	if (bad) BAD("ds %#x es %#x gs %#x after a switch, set to %#x %#x %#x", SEL(ds), SEL(es), SEL(gs), ds, es, gs);
	if (got != fs) BAD("fs %#x after a switch, set to %#x", got, fs);
	if (after) BAD("ARCH_SET_FS left the selector %#x in fs", after);
	if (st) BAD("the other task: status %#x (1 a data selector, 2 fs, 3 fs after ARCH_SET_FS)", st);
	return 0;
}

/* gs bases: a task that clears its gs leaves the next task's base alone */
static int t_base(void)
{
	static uint64_t word = 0x600d;
	one_cpu();
	syscall(SYS_arch_prctl, 0x1001, &word);     /* ARCH_SET_GS */
	pid_t c = fork();
	if (c == 0) {
		for (int i = 0; i < 300; i++) { SETSEL(gs, 0); sched_yield(); }
		_exit(0);
	}
	uint64_t v = 0;
	for (int i = 0; i < 300; i++) {
		__asm__ volatile("mov %%gs:0, %0" : "=r"(v));
		if (v != word) break;
		sched_yield();
	}
	waitpid(c, NULL, 0);
	if (v != word) BAD("%%gs:0 reads %#llx, the word there is %#llx", (unsigned long long)v, (unsigned long long)word);
	SETSEL(gs, DS_);
	syscall(SYS_arch_prctl, 0x1001, &word);
	if (SEL(gs)) BAD("ARCH_SET_GS left the selector %#x in gs", SEL(gs));
	__asm__ volatile("mov %%gs:0, %0" : "=r"(v));
	if (v != word) BAD("%%gs:0 after ARCH_SET_GS reads %#llx", (unsigned long long)v);
	return 0;
}

static int t_fork(void)
{
	SETSEL(ds, DS_); SETSEL(es, DS_); SETSEL(gs, DS_);
	pid_t c = fork();
	if (c == 0) _exit(SEL(ds) != DS_ || SEL(es) != DS_ || SEL(gs) != DS_);
	int st;
	waitpid(c, &st, 0);
	if (st) BAD("the child did not get its parent's ds, es and gs");
	return 0;
}

static int t_exec(void)
{
	SETSEL(ds, DS_); SETSEL(es, DS_); SETSEL(gs, DS_);
	execl("/proc/self/exe", "test_seg32", "selectors", (char *)0);
	BAD("exec: %s", strerror(errno));
}

static volatile uint64_t h_csgsfs, h_ip, h_n;
static volatile uint32_t h_cs;
static void on_trap(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	h_csgsfs = (uint64_t)g[REG_CSGSFS];
	h_ip = (uint64_t)g[REG_RIP];
	h_cs = SEL(cs);
	if (g[REG_RAX] == 7) g[REG_RAX] = 0x1234;
}
static void on_tick(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	if ((g[REG_CSGSFS] & 0xffff) == CS32) h_n++;
	if (h_n == 50) L->d[0] = 1;
}
static void handle(int sig, void (*fn)(int, siginfo_t *, void *))
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = fn;
	sa.sa_flags = SA_SIGINFO;
	sigaction(sig, &sa, NULL);
}

/* A signal in 64-bit code: the context has the cs and ss the registers hold,
 * however the signal came. Wine compares the two to tell its 32-bit code from
 * its own, and took a difference for 32-bit code. */
static void on_any(int s, siginfo_t *si, void *u)
{
	(void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	h_csgsfs = (uint64_t)g[REG_CSGSFS];
	h_n++;
	if (s == SIGILL) g[REG_RIP] += 2;               /* past ud2 */
}
static int t_record(void)
{
	static const struct { int sig; const char *how; } w[] = {
		{ SIGTRAP, "int3" }, { SIGILL, "ud2" }, { SIGUSR1, "raise" }, { SIGALRM, "a timer" },
	};
	struct itimerval it = { { 0, 0 }, { 0, 2000 } };
	for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
		handle(w[i].sig, on_any);
		h_n = 0;
		if (w[i].sig == SIGTRAP) __asm__ volatile("int3" ::: "memory");
		else if (w[i].sig == SIGILL) __asm__ volatile("ud2" ::: "memory");
		else if (w[i].sig == SIGUSR1) raise(SIGUSR1);
		else for (setitimer(ITIMER_REAL, &it, NULL); !h_n; ) ;
		if (h_n != 1) BAD("%s: %llu signals", w[i].how, (unsigned long long)h_n);
		if ((h_csgsfs & 0xffff) != SEL(cs) || h_csgsfs >> 48 != SEL(ss))
			BAD("%s in 64-bit code: the context has cs %#llx ss %#llx, the registers %#x and %#x", w[i].how,
			    (unsigned long long)(h_csgsfs & 0xffff), (unsigned long long)(h_csgsfs >> 48), SEL(cs), SEL(ss));
	}
	return 0;
}

static int t_signal(void)
{
	handle(SIGTRAP, on_trap);
	uint32_t cs = RUN32(c_int3);
	if ((h_csgsfs & 0xffff) != CS32) BAD("the handler's context has cs %#llx, not 0x23", (unsigned long long)(h_csgsfs & 0xffff));
	if (h_csgsfs >> 48 != DS_) BAD("the handler's context has ss %#llx, not 0x2b", (unsigned long long)(h_csgsfs >> 48));
	if (h_cs != CS64) BAD("the handler ran with cs %#x", h_cs);
	if (h_ip >> 32) BAD("the handler's context has rip %#llx", (unsigned long long)h_ip);
	if (cs != CS32) BAD("the handler returned to cs %#x", cs);
	if (L->d[0] != 0x1234) BAD("the handler's rax was not taken: %#x", L->d[0]);
	/* and at any instruction: 50 timer signals land in a 32-bit loop */
	handle(SIGALRM, on_tick);
	L->d[0] = L->d[1] = 0;
	struct itimerval it = { { 0, 2000 }, { 0, 2000 } };
	setitimer(ITIMER_REAL, &it, NULL);
	uint32_t r = RUN32(c_spin);
	memset(&it, 0, sizeof it);
	setitimer(ITIMER_REAL, &it, NULL);
	if (r != 1) BAD("the 32-bit loop ended with %#x after %llu signals", r, (unsigned long long)h_n);
	return 0;
}

/* A tracer sees the 32-bit cs, may change registers there, and may send a
 * task from 64-bit code into 32-bit code */
static int ptrace_stop(pid_t c, struct user_regs_struct *r)
{
	int st;
	waitpid(c, &st, 0);
	if (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGTRAP) return st ? st : -1;
	ptrace(PTRACE_GETREGS, c, 0, r);
	return 0;
}
static int ptrace_checks(pid_t c)
{
	struct user_regs_struct r;
	int st = ptrace_stop(c, &r);
	if (st) BAD("no stop at int3 in 32-bit code: status %#x", st);
	if (r.cs != CS32 || r.ss != DS_ || r.ds != DS_ || r.es != DS_)
		BAD("GETREGS: cs %#llx ss %#llx ds %#llx es %#llx", (unsigned long long)r.cs,
		    (unsigned long long)r.ss, (unsigned long long)r.ds, (unsigned long long)r.es);
	r.rax = 0x55;
	ptrace(PTRACE_SETREGS, c, 0, &r);
	ptrace(PTRACE_CONT, c, 0, 0);
	if ((st = ptrace_stop(c, &r))) BAD("the 32-bit code did not go on with the tracer's rax: status %#x", st);
	if (r.cs != CS64 || r.ss != DS_)
		BAD("GETREGS in 64-bit code: cs %#llx ss %#llx", (unsigned long long)r.cs, (unsigned long long)r.ss);
	r.cs = 0x10;                    /* not a ring 3 selector */
	errno = 0;
	if (ptrace(PTRACE_SETREGS, c, 0, &r) == 0 || errno != EIO) BAD("SETREGS took cs 0x10 (%s), not EIO", strerror(errno));
	r.cs = CS32; r.ss = r.ds = r.es = DS_;
	r.rip = (uintptr_t)L->code + 64;
	r.rsp = (uintptr_t)(L->stack + sizeof L->stack - 128);
	r.rbx = (uintptr_t)L->d;
	r.rax = 0x77;
	if (ptrace(PTRACE_SETREGS, c, 0, &r)) BAD("SETREGS to 32-bit code: %s", strerror(errno));
	ptrace(PTRACE_CONT, c, 0, 0);
	if ((st = ptrace_stop(c, &r))) BAD("the 32-bit code it was sent to did not run: status %#x", st);
	if (L->d[0] != CS32 || r.cs != CS32 || r.rax != 0x77)
		BAD("the 32-bit code it was sent to saw cs %#x, GETREGS cs %#llx rax %#llx", L->d[0],
		    (unsigned long long)r.cs, (unsigned long long)r.rax);
	return 0;
}
static int t_ptrace(void)
{
	pid_t c = fork();
	if (c == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		uint32_t cs = RUN32(c_int3);
		if (cs != CS32 || L->d[0] != 0x55) _exit(1);
		memcpy(L->code + 64, c_sent, (size_t)(c_sent_end - c_sent));
		__asm__ volatile("int3" ::: "memory");
		_exit(2);               /* the tracer sent it elsewhere */
	}
	int r = ptrace_checks(c);
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	return r;
}

/* A frame whose cs or rip user mode cannot have: SIGSEGV, and nothing else */
static uint64_t f_cs, f_ip;
static void on_usr1(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	g[REG_CSGSFS] = (greg_t)(((uint64_t)g[REG_CSGSFS] & ~0xffffULL) | f_cs);
	if (f_ip) g[REG_RIP] = (greg_t)f_ip;
}
static int t_badframe(void)
{
	static const struct { uint16_t cs; uint64_t ip; } f[] = {
		{ 0, 0 }, { 0x08, 0 }, { 0x0b, 0 }, { 0x13, 0 }, { 0x2b, 0 }, { 0x43, 0 },
		{ 0x7b, 0 }, { 0xfff3, 0 }, { CS32, 0x100000000ULL }, { CS32, 0x7f0000000000ULL },
	};
	for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++) {
		pid_t c = fork();
		if (c == 0) {
			f_cs = f[i].cs;
			f_ip = f[i].ip;
			handle(SIGUSR1, on_usr1);
			raise(SIGUSR1);
			_exit(0);
		}
		int st;
		waitpid(c, &st, 0);
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV)
			BAD("a signal frame with cs %#x rip %#llx: status %#x, not SIGSEGV", f[i].cs, (unsigned long long)f[i].ip, st);
	}
	return 0;
}

/* syscall and sysenter in 32-bit code: a result or a signal, and the task's
 * neighbours go on. What each CPU does differs; the kernel stays up. */
static int t_fast(void)
{
	for (int i = 0; i < 3; i++) {
		pid_t c = fork();
		if (c == 0) {
			alarm(2);
			if (i == 0) RUN32(c_syscall);
			else if (i == 1) RUN32(c_sysenter);
			else __asm__ volatile("sysenter" ::: "rcx", "rdx", "memory");
			_exit(0);
		}
		int st;
		waitpid(c, &st, 0);
		printf("%s: status %#x, eax %d\n", i == 0 ? "syscall in 32-bit code" : i == 1 ? "sysenter in 32-bit code" :
		       "sysenter in 64-bit code", st, (int)L->d[0]);
	}
	return 0;
}

static const struct { const char *name; int (*fn)(void); } T[] = {
	{ "selectors", t_selectors }, { "code32", t_code32 }, { "switch", t_switch }, { "own", t_own },
	{ "base", t_base }, { "fork", t_fork }, { "exec", t_exec }, { "record", t_record }, { "signal", t_signal },
	{ "ptrace", t_ptrace }, { "badframe", t_badframe }, { "fast", t_fast },
};

/* test_seg32 [NAME]: one of T, or (any other argument, or none) all of them */
int main(int argc, char **argv)
{
	const char *only = NULL;
	if (argc > 1 && !strcmp(argv[1], "selectors")) return t_selectors();   /* the program t_exec starts */
	for (unsigned i = 0; argc > 1 && i < sizeof T / sizeof T[0]; i++)
		if (!strcmp(argv[1], T[i].name)) only = argv[1];
	int failed = 0;
	for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
		if (only && strcmp(only, T[i].name)) continue;
		L = mmap(NULL, sizeof *L, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
		if (L == MAP_FAILED) { printf("FAIL no memory below 4 GB: %s\n", strerror(errno)); return 1; }
		uint64_t to = (uint64_t)(uintptr_t)go32_back;
		memcpy(L->code, "\xff\x25\0\0\0\0", 6);         /* jmp *0(%rip): back to go32 */
		memcpy(L->code + 6, &to, 8);
		way_back = (uint32_t)(uintptr_t)L->code;
		fflush(stdout);
		pid_t c = fork();
		if (c == 0) { alarm(20); int r = T[i].fn(); fflush(stdout); _exit(r); }
		int st;
		waitpid(c, &st, 0);
		if (st) { printf("FAIL %s (status %#x)\n", T[i].name, st); failed++; }
		munmap(L, sizeof *L);
	}
	if (failed) printf("FAIL %d of %u\n", failed, (unsigned)(sizeof T / sizeof T[0]));
	else puts("OK");
	return failed != 0;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
