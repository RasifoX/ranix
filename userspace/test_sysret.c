/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* x86_64: the way back to a program from a system call. The CPU has a fast
 * instruction for it, SYSRET, which takes the address from rcx and the flags
 * from r11, and a full one, IRETQ. No program may be able to tell which it was:
 *  - every register comes back, rcx and r11 too once a signal handler or a
 *    tracer gave them values of their own;
 *  - an address the CPU cannot go to (a call that ends at the top of the user
 *    half, or one that a handler or a tracer chose) is a SIGSEGV whose context
 *    has that address, and the handler can send the program on from there;
 *  - a stack pointer is only a number to a system call;
 *  - the flags, the code segment and one step of a tracer are as asked for.
 * Each on its own and with a signal on the way, then many tasks at once under a
 * timer. Other architectures: OK. */
#define _GNU_SOURCE
#include <stdio.h>
#if defined(__x86_64__)
#include <errno.h>
#include <pthread.h>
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
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <asm/ldt.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef unsigned long long ull;
#define BAD(...) do { printf(__VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

/* ---- one instruction with every register given and every register read ---- */
enum { RAX, RBX, RCX, RDX, RSI, RDI, RBP, RSP, R8, R9, R10, R11, R12, R13, R14, R15, FL, NREG };
static const char *const rname[NREG] = { "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp",
	"r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "flags" };

/* NAME(in, out): in's registers and flags (not its rsp) are loaded, INSN runs
 * at NAME_at, and what the registers hold at NAME_after goes to out. */
#define REGS_RUN(name, insn) \
	void name(const uint64_t *in, uint64_t *out); \
	extern const char name##_at[], name##_after[]; \
	__asm__(".text\n" #name ":\n" \
	"	push %rbx\n	push %rbp\n	push %r12\n	push %r13\n	push %r14\n	push %r15\n	push %rsi\n" \
	"	mov %rdi, %rax\n" \
	"	push 128(%rax)\n" \
	"	mov 8(%rax), %rbx\n	mov 16(%rax), %rcx\n	mov 24(%rax), %rdx\n	mov 32(%rax), %rsi\n" \
	"	mov 40(%rax), %rdi\n	mov 48(%rax), %rbp\n	mov 64(%rax), %r8\n	mov 72(%rax), %r9\n" \
	"	mov 80(%rax), %r10\n	mov 88(%rax), %r11\n	mov 96(%rax), %r12\n	mov 104(%rax), %r13\n" \
	"	mov 112(%rax), %r14\n	mov 120(%rax), %r15\n	mov (%rax), %rax\n" \
	"	popfq\n" \
	#name "_at:\n" insn "\n" \
	#name "_after:\n" \
	"	push %rax\n	mov 8(%rsp), %rax\n" \
	"	mov %rbx, 8(%rax)\n	mov %rcx, 16(%rax)\n	mov %rdx, 24(%rax)\n	mov %rsi, 32(%rax)\n" \
	"	mov %rdi, 40(%rax)\n	mov %rbp, 48(%rax)\n	mov %r8, 64(%rax)\n	mov %r9, 72(%rax)\n" \
	"	mov %r10, 80(%rax)\n	mov %r11, 88(%rax)\n	mov %r12, 96(%rax)\n	mov %r13, 104(%rax)\n" \
	"	mov %r14, 112(%rax)\n	mov %r15, 120(%rax)\n" \
	"	pop (%rax)\n" \
	"	mov %rsp, 56(%rax)\n" \
	"	pushfq\n	pop 128(%rax)\n" \
	"	push $0x202\n	popfq\n" \
	"	pop %rsi\n	pop %r15\n	pop %r14\n	pop %r13\n	pop %r12\n	pop %rbp\n	pop %rbx\n	ret\n")
REGS_RUN(run_call, "	syscall");
REGS_RUN(run_int3, "	int3\n	nop");
REGS_RUN(run_step, "	int3\n	nop\n	.globl step_call\nstep_call:	syscall\n	.globl step_next\nstep_next:	lea 1(%rbx), %rbx");
extern const char step_call[], step_next[];

/* a landing for stack pointers that point nowhere: rsp is noted, the good one
 * taken again, and it goes on as if back from run_call's instruction */
uint64_t odd_sp, good_sp;
extern const char land_sp[];
__asm__(".text\nland_sp:\n	mov %rsp, odd_sp(%rip)\n	mov good_sp(%rip), %rsp\n	jmp run_call_after\n"
	);
#define ADDR(l) ((uint64_t)(uintptr_t)(l))

#define F_CF   0x1ULL
#define F_ARIT 0x8d5ULL          /* CF PF AF ZF SF OF */
#define F_TF   0x100ULL
#define F_DF   0x400ULL
#define F_NT   0x4000ULL
#define F_AC   0x40000ULL
#define F_ID   0x200000ULL
#define F_BASE 0x202ULL          /* IF and the bit that is always set */
#define PAT(n) (0x1122334455667700ULL * ((n) + 1) + 0x0123456789abcdefULL)

static void fill(uint64_t *in, unsigned seed, long nr)
{
	for (int i = 0; i < NREG; i++) in[i] = PAT(seed * 31 + (unsigned)i);
	in[RAX] = (uint64_t)nr;
	in[FL] = F_BASE | F_CF;
}

/* what in must look like after a system call that leaves its arguments alone */
static void want_call(uint64_t *want, const uint64_t *in, uint64_t rax)
{
	memcpy(want, in, NREG * 8);
	want[RAX] = rax;
	want[RCX] = ADDR(run_call_after);
	want[R11] = in[FL];
}

static int differ(const char *what, const uint64_t *out, const uint64_t *want)
{
	for (int i = 0; i < NREG; i++)
		if (i != RSP && out[i] != want[i])
			BAD("%s: %s is %#llx, not %#llx", what, rname[i], (ull)out[i], (ull)want[i]);
	return 0;
}

static void handle(int sig, void (*fn)(int, siginfo_t *, void *), int flags, int block)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = fn;
	sa.sa_flags = SA_SIGINFO | flags;
	if (block) sigaddset(&sa.sa_mask, block);
	sigaction(sig, &sa, NULL);
}

/* ---- plain calls: short, switching, sleeping, forking; every flag ---- */
static volatile int got;
static void count(int s, siginfo_t *si, void *u) { (void)s; (void)si; (void)u; got++; }

static int t_registers(void)
{
	static const uint64_t fl[] = { 0, F_ARIT, F_DF, F_NT, F_AC, F_ID, F_ARIT | F_DF | F_NT | F_AC | F_ID };
	uint64_t in[NREG], out[NREG], want[NREG];
	struct timespec ts = { 0, 20000 };
	char what[64];
	handle(SIGUSR1, count, 0, 0);
	for (unsigned f = 0; f < sizeof fl / sizeof fl[0]; f++)
		for (int k = 0; k < 5; k++) {
			static const char *const name[] = { "getuid", "sched_yield", "nanosleep", "fork", "kill" };
			static const long nr[] = { SYS_getuid, SYS_sched_yield, SYS_nanosleep, SYS_fork, SYS_kill };
			if (k == 4 && (fl[f] & F_AC)) continue;     /* the handler would run with it */
			fill(in, f * 8 + (unsigned)k, nr[k]);
			if (k == 2) { in[RDI] = ADDR(&ts); in[RSI] = 0; }
			if (k == 4) { in[RDI] = (uint64_t)getpid(); in[RSI] = SIGUSR1; got = 0; }
			in[FL] = F_BASE | fl[f];
			run_call(in, out);
			want_call(want, in, k == 0 ? getuid() : 0);
			snprintf(what, sizeof what, "%s with flags %#llx", name[k], (ull)in[FL]);
			if (k == 3) {
				if (out[RAX] == 0) _exit(differ("the child of fork", out, want));
				int st;
				waitpid((pid_t)out[RAX], &st, 0);
				if (st) BAD("%s: the child's status is %#x", what, st);
				want[RAX] = out[RAX];
			}
			if (differ(what, out, want)) return 1;
			if (k == 4 && got != 1) BAD("%s: %d signals", what, got);
		}
	return 0;
}

/* ---- what a handler or a tracer changes ---- */
#define KEEP 0x5a5a5a5a5a5a5a5aULL
#define IP   0x5b5b5b5b5b5b5b5bULL     /* rcx = the address gone to */
#define EFL  0x5c5c5c5c5c5c5c5cULL     /* r11 = the flags gone with */
static const struct edit { const char *what; uint64_t rcx, r11, fl; } E[] = {
	{ "nothing changed",           KEEP,   KEEP,   KEEP },
	{ "rcx changed",               PAT(1), KEEP,   KEEP },
	{ "r11 changed",               KEEP,   PAT(2), KEEP },
	{ "rcx and r11 changed",       PAT(3), PAT(4), KEEP },
	{ "rcx and r11 fit",           IP,     EFL,    KEEP },
	{ "the flags changed",         IP,     KEEP,   F_ARIT | F_DF },
	{ "the flags and r11 changed", IP,     EFL,    F_ARIT | F_DF },
	{ "AC set",                    IP,     EFL,    F_AC },
	{ "AC set, not in r11",        IP,     KEEP,   F_AC | F_ARIT },
	{ "all flags off",             IP,     EFL,    0 },
};
#define NE (sizeof E / sizeof E[0])

static void edit(const struct edit *e, uint64_t ip, uint64_t *rip, uint64_t *rcx, uint64_t *r11, uint64_t *fl)
{
	*rip = ip;
	if (e->fl != KEEP) *fl = e->fl | F_BASE;
	if (e->rcx != KEEP) *rcx = e->rcx == IP ? ip : e->rcx;
	if (e->r11 != KEEP) *r11 = e->r11 == EFL ? *fl : e->r11;
}

static const struct edit *cur_e;
static uint64_t cur_ip;
static void on_edit(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	got++;
	edit(cur_e, cur_ip, (uint64_t *)&g[REG_RIP], (uint64_t *)&g[REG_RCX], (uint64_t *)&g[REG_R11], (uint64_t *)&g[REG_EFL]);
}

/* not a handler's to give */
static void on_priv(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	g[REG_EFL] = g[REG_R11] = 0x3002;
}

static void kill_self(uint64_t *in, uint64_t *out, unsigned seed, int sig)
{
	fill(in, seed, SYS_kill);
	in[RDI] = (uint64_t)getpid();
	in[RSI] = (uint64_t)sig;
	got = 0;
	run_call(in, out);
}

static int t_sigreturn(void)
{
	uint64_t in[NREG], out[NREG], want[NREG], ip;
	handle(SIGUSR1, on_edit, 0, 0);
	for (unsigned i = 0; i < NE; i++) {
		cur_e = &E[i];
		cur_ip = ADDR(run_call_after);
		kill_self(in, out, i, SIGUSR1);
		want_call(want, in, 0);
		edit(cur_e, cur_ip, &ip, &want[RCX], &want[R11], &want[FL]);
		if (differ(E[i].what, out, want)) return 1;
		if (got != 1) BAD("%s: %d signals", E[i].what, got);
	}
	handle(SIGUSR1, on_priv, 0, 0);
	kill_self(in, out, 99, SIGUSR1);
	if (out[FL] != F_BASE || out[R11] != 0x3002)
		BAD("interrupts off and IOPL 3 asked for: flags %#llx r11 %#llx", (ull)out[FL], (ull)out[R11]);
	return 0;
}

/* ---- addresses user mode cannot run at ---- */
static const uint64_t bad_ip[] = {
	0x800000000000ULL, 0x7fffffffffffULL, 0xffff7fffffffffffULL, 0xffff800000000000ULL,
	0xffffffff81000000ULL, ~0ULL, 0x8000000000000000ULL, 0x0123456789abcdefULL,
};
#define NBAD (sizeof bad_ip / sizeof bad_ip[0])
static int canonical(uint64_t a) { return (uint64_t)((int64_t)(a << 16) >> 16) == a; }

static volatile struct { int n, code; uint64_t ip, rcx, rax, trap, addr; } segv;
static void on_segv(int s, siginfo_t *si, void *u)
{
	(void)s;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	segv.n++;
	segv.code = si->si_code;
	segv.addr = ADDR(si->si_addr);
	segv.ip = (uint64_t)g[REG_RIP]; segv.rcx = (uint64_t)g[REG_RCX]; segv.rax = (uint64_t)g[REG_RAX];
	segv.trap = (uint64_t)g[REG_TRAPNO];
	g[REG_RIP] = (greg_t)ADDR(run_call_after);
	if (segv.n > 3) _exit(9);
}
static int segv_was(const char *what, uint64_t ip)
{
	if (segv.n != 1) BAD("%s %#llx: %d SIGSEGVs", what, (ull)ip, segv.n);
	if (segv.ip != ip) BAD("%s %#llx: the SIGSEGV's context has rip %#llx", what, (ull)ip, (ull)segv.ip);
	if (!canonical(ip) && (segv.code != SI_KERNEL || segv.trap != 13 || segv.addr))
		BAD("%s %#llx: si_code %#x trap %llu address %#llx, not the general protection fault it is", what, (ull)ip,
		    segv.code, (ull)segv.trap, (ull)segv.addr);
	return 0;
}

/* the last two bytes of the highest page there is hold a call */
static int t_top(void)
{
	uint8_t *p = MAP_FAILED;
	uint64_t at = 0;
	for (uint64_t a = 0x7ffffffff000ULL; a >= 0x7fffffff0000ULL && p == MAP_FAILED; a -= 4096) {
		p = mmap((void *)a, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		if (p != MAP_FAILED && ADDR(p) != a) { munmap(p, 4096); p = MAP_FAILED; }
		at = a;
	}
	if (p == MAP_FAILED) BAD("none of the last 16 pages of the user half can be mapped");
	p[4094] = 0x0f; p[4095] = 0x05;
	handle(SIGSEGV, on_segv, 0, 0);
	handle(SIGUSR1, on_edit, 0, 0);
	static const struct edit go = { "", KEEP, KEEP, KEEP };
	uint64_t in[NREG], out[NREG], want[NREG];
	cur_e = &go;
	cur_ip = at + 4094;
	segv.n = 0;
	kill_self(in, out, 7, SIGUSR1);         /* rax is kill's 0 there: read, of a file that is not open */
	want_call(want, in, (uint64_t)-EBADF);
	want[RCX] = at + 4096;
	if (segv_was("a call that ends at", at + 4096)) return 1;
	if (segv.rcx != at + 4096) BAD("a call that ends at %#llx: the context has rcx %#llx", (ull)(at + 4096), (ull)segv.rcx);
	return differ("a call at the top, sent on by the handler", out, want);
}

/* SIGUSR1's handler sends the program there; with twice, SIGUSR2 waits for the
 * mask to go back and is delivered on that same way out */
static int twice;
static volatile uint64_t usr2_ip;
static void on_bad(int s, siginfo_t *si, void *u)
{
	on_edit(s, si, u);
	if (twice) kill(getpid(), SIGUSR2);
}
static void on_usr2(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	usr2_ip = (uint64_t)((ucontext_t *)u)->uc_mcontext.gregs[REG_RIP];
}

static int t_badaddress(void)
{
	uint64_t in[NREG], out[NREG];
	handle(SIGSEGV, on_segv, 0, 0);
	handle(SIGUSR1, on_bad, 0, SIGUSR2);
	handle(SIGUSR2, on_usr2, 0, 0);
	for (unsigned i = 0; i < NBAD; i++)
		for (int k = 0; k < 4; k++) {
			twice = k & 1;
			cur_e = k & 2 ? &E[3] : &E[4];          /* rcx is the address, or is not */
			cur_ip = bad_ip[i];
			segv.n = 0;
			usr2_ip = 0;
			kill_self(in, out, i, SIGUSR1);
			if (segv_was("a handler returns to", bad_ip[i])) return 1;
			if (twice && usr2_ip != bad_ip[i])
				BAD("a signal on the way to %#llx has rip %#llx", (ull)bad_ip[i], (ull)usr2_ip);
		}
	/* no handler: the end of the program, and only of it */
	for (unsigned i = 0; i < NBAD; i++) {
		pid_t c = fork();
		if (c == 0) {
			signal(SIGSEGV, SIG_DFL);
			twice = 0;
			cur_ip = bad_ip[i];
			kill_self(in, out, i, SIGUSR1);
			_exit(0);
		}
		int st;
		waitpid(c, &st, 0);
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) BAD("without a handler, %#llx: status %#x", (ull)bad_ip[i], st);
	}
	return 0;
}

/* ---- stack pointers that point nowhere ---- */
static uint64_t cur_sp;
static int fit;                 /* rcx is the address gone to */
static void on_sp(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	good_sp = (uint64_t)g[REG_RSP];
	g[REG_RSP] = (greg_t)cur_sp;
	g[REG_RIP] = (greg_t)ADDR(land_sp);
	if (fit) g[REG_RCX] = g[REG_RIP];
}

static int t_stack(void)
{
	static const uint64_t sp[] = { 0, 8, 0x7ffffffffff8ULL, 0x800000000000ULL, 0x8000000000000000ULL,
	                               0xffff800000000000ULL, 0xffffffff81000000ULL, ~7ULL, ~0ULL };
	uint64_t in[NREG], out[NREG], r, s;
	handle(SIGUSR1, on_sp, 0, 0);
	for (unsigned i = 0; i < sizeof sp / sizeof sp[0]; i++) {
		__asm__ volatile("mov %%rsp, %%rbx\n	mov %3, %%rsp\n	syscall\n	mov %%rsp, %1\n	mov %%rbx, %%rsp"
		                 : "=a"(r), "=&r"(s) : "0"((long)SYS_getppid), "r"(sp[i]) : "rbx", "rcx", "r11", "memory");
		if (r != (uint64_t)getppid() || s != sp[i])
			BAD("a call with rsp %#llx: %lld, and rsp is %#llx", (ull)sp[i], (ull)r, (ull)s);
		for (fit = 0; fit < 2; fit++) {
			cur_sp = sp[i];
			odd_sp = 1;
			kill_self(in, out, i, SIGUSR1);
			if (odd_sp != sp[i]) BAD("a handler returns with rsp %#llx: it is %#llx", (ull)sp[i], (ull)odd_sp);
		}
	}
	return 0;
}

/* ---- 32-bit code ---- */
struct low {                     /* below 4 GB: code, a stack, and what it has to say */
	uint8_t code[256];
	volatile uint32_t d[64];
	uint64_t sp64;
	uint8_t stack[4096 - 256 - 256 - 8];
};
/* ebx = the struct. Counts to edi in memory by way of the stack; 0x40 is
 * inc eax here and a prefix in 64-bit code. Goes back to 64-bit code at the
 * stub below by a far jump. Memory by ss: ds is null in a 64-bit program. */
extern const char code32[], code32_jump[], code32_end[], code32_back[];
__asm__(".section .rodata\n.code32\ncode32:\n"
	"	xor %eax, %eax\n"
	"1:	.byte 0x40\n"
	"	push %eax\n"
	"	addl $1, %ss:256(%ebx)\n"
	"	pop %edx\n"
	"	cmp %edx, %ss:256(%ebx)\n"
	"	jne 2f\n"
	"	cmp %edi, %eax\n"
	"	jne 1b\n"
	"2:	mov %eax, %ss:260(%ebx)\n"
	"	mov %cs, %ecx\n	mov %ecx, %ss:264(%ebx)\n"
	"code32_jump:\n	ljmp $0x33, $0\n"
	"code32_end:\n.code64\n.text\n"
	/* go32(low, rounds) */
	"go32:\n	push %rbx\n	push %rbp\n	push %r12\n	push %r13\n	push %r14\n	push %r15\n"
	"	mov %rdi, %rbx\n"
	"	mov %esi, %edi\n"
	"	mov %rsp, 512(%rbx)\n"
	"	lea 4080(%rbx), %rsp\n"
	"	lea 16(%rbx), %rax\n"
	"	push $0x23\n	push %rax\n	lretq\n"
	"code32_back:\n	mov 512(%rbx), %rsp\n"
	"	pop %r15\n	pop %r14\n	pop %r13\n	pop %r12\n	pop %rbp\n	pop %rbx\n	ret\n");
void go32(struct low *l, uint32_t rounds);

static struct low *low_new(void)
{
	struct low *l = mmap(NULL, sizeof *l, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	if (l == MAP_FAILED) return NULL;
	uint64_t to = ADDR(code32_back);
	uint32_t stub = (uint32_t)ADDR(l->code);
	memcpy(l->code, "\xff\x25\0\0\0\0", 6);         /* jmp *0(%rip), its address behind it */
	memcpy(l->code + 6, &to, 8);
	memcpy(l->code + 16, code32, (size_t)(code32_end - code32));
	memcpy(l->code + 16 + (code32_jump - code32) + 1, &stub, 4);
	return l;
}

static struct low *L;
static uint64_t cur_ss;
static void on_seg(int s, siginfo_t *si, void *u)
{
	(void)s; (void)si;
	greg_t *g = ((ucontext_t *)u)->uc_mcontext.gregs;
	uint64_t cs = (uint64_t)g[REG_CSGSFS] & 0xffff;
	if (cur_ss) {                                   /* 64-bit code with a stack segment of its own */
		g[REG_CSGSFS] = (greg_t)(cs | cur_ss << 48);
	} else {                                        /* go32, from here */
		L->sp64 = (uint64_t)g[REG_RSP] - 8 - 6 * 8;
		memcpy((void *)(uintptr_t)(L->sp64 + 6 * 8), &(uint64_t){ ADDR(run_call_after) }, 8);
		g[REG_CSGSFS] = (greg_t)(((uint64_t)g[REG_CSGSFS] & ~0xffffULL) | 0x23);
		g[REG_RIP] = (greg_t)ADDR(L->code + 16);
		g[REG_RSP] = (greg_t)ADDR(L) + 4080;
		g[REG_RBX] = (greg_t)ADDR(L);
		g[REG_RDI] = 100;
	}
	g[REG_RCX] = g[REG_RIP];
	g[REG_R11] = g[REG_EFL];
}

static int t_segments(void)
{
	uint64_t in[NREG], out[NREG];
	uint32_t ss;
	if (!(L = low_new())) BAD("no memory below 4 GB");
	handle(SIGUSR1, on_seg, 0, 0);
	/* the handler's red zone and the way back are above rsp - 128 */
	kill_self(in, out, 1, SIGUSR1);
	if (L->d[0] != 100 || L->d[1] != 100 || L->d[2] != 0x23)
		BAD("a handler returns to 32-bit code: it counted %u of 100 (%u), cs %#x", L->d[0], L->d[1], L->d[2]);
	struct user_desc d;
	memset(&d, 0, sizeof d);
	d.entry_number = 3; d.limit = 0xfffff; d.seg_32bit = 1; d.limit_in_pages = 1; d.useable = 1;
	/* its result is an int, the upper half of rax clear */
	int e = (int)syscall(SYS_modify_ldt, 1, &d, sizeof d);
	if (e == -EINVAL || e == -ENOSYS) { puts("no segments of a program's own here: not tried"); return 0; }
	if (e) BAD("modify_ldt: %d", e);
	cur_ss = 3 << 3 | 7;
	kill_self(in, out, 2, SIGUSR1);
	__asm__ volatile("mov %%ss, %0\n	mov %1, %%ss" : "=&r"(ss) : "r"(0x2b));
	if (ss != cur_ss) BAD("a handler returns with ss %#llx: it is %#x", (ull)cur_ss, ss);
	return 0;
}

/* ---- a tracer, at every kind of stop ---- */
enum { ENTRY, EXIT, SIGNAL, BREAK, STEP, NSTOP };
static const char *const stop_name[NSTOP] = { "the entry of a call", "the exit of a call", "a signal", "int3", "a step" };

static int stop(pid_t c, int sig, struct user_regs_struct *r)
{
	int st = 0;
	if (waitpid(c, &st, 0) != c || !WIFSTOPPED(st) || WSTOPSIG(st) != sig) return st ? st : -1;
	return ptrace(PTRACE_GETREGS, c, 0, r) ? -1 : 0;
}

/* a child that reaches the stop; its registers are checked against want when it goes on */
static uint64_t *want_shared;     /* what the child compares with, and where it says how it went */
static pid_t at_stop(int kind, uint64_t *in, struct user_regs_struct *r)
{
	fill(in, (unsigned)kind + 40, kind == SIGNAL ? SYS_kill : SYS_getuid);
	pid_t c = fork();
	if (c == 0) {
		uint64_t out[NREG];
		alarm(20);
		if (kind == SIGNAL) { in[RDI] = (uint64_t)getpid(); in[RSI] = SIGUSR1; }
		handle(SIGUSR2, on_usr2, 0, 0);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		if (kind >= BREAK) run_int3(in, out);
		else run_call(in, out);
		if (kind == SIGNAL) want_shared[RDI] = in[RDI];
		_exit(differ(stop_name[kind], out, want_shared) ? 1 : 0);
	}
	if (stop(c, SIGSTOP, r)) return -1;
	int k = 0;
	if (kind <= EXIT) {
		for (int entry = 0; k < 40; k++) {
			ptrace(PTRACE_SYSCALL, c, 0, 0);
			if (stop(c, SIGTRAP, r)) return -1;
			if (r->rip != ADDR(run_call_after)) continue;
			if (entry++ == kind) return c;
		}
		return -1;
	}
	ptrace(PTRACE_CONT, c, 0, 0);
	if (stop(c, kind == SIGNAL ? SIGUSR1 : SIGTRAP, r)) return -1;
	if (kind == STEP) {
		ptrace(PTRACE_SINGLESTEP, c, 0, 0);
		if (stop(c, SIGTRAP, r)) return -1;
	}
	return c;
}

static int went_on(pid_t c, const char *what, int kind)
{
	int st;
	ptrace(PTRACE_CONT, c, 0, 0);
	waitpid(c, &st, 0);
	if (!st) return 0;
	if (!WIFEXITED(st) && !WIFSIGNALED(st)) { kill(c, SIGKILL); waitpid(c, NULL, 0); }
	BAD("a tracer at %s, %s: status %#x", stop_name[kind], what, st);
}

static int t_tracer(void)
{
	static const struct edit more[] = {
		{ "NT set", IP, EFL, F_NT | F_ARIT }, { "NT set, not in r11", IP, KEEP, F_NT },
	};
	uint64_t in[NREG], ip;
	struct user_regs_struct r;
	want_shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int kind = 0; kind < NSTOP; kind++)
		for (unsigned i = 0; i < NE + 2; i++) {
			const struct edit *e = i < NE ? &E[i] : &more[i - NE];
			pid_t c = at_stop(kind, in, &r);
			if (c < 0) BAD("%s was not reached", stop_name[kind]);
			memcpy(want_shared, in, NREG * 8);
			if (kind <= SIGNAL) want_call(want_shared, in, kind == SIGNAL ? 0 : getuid());
			if (kind == SIGNAL) want_shared[RSI] = SIGUSR1;
			uint64_t to = ADDR(kind >= BREAK ? run_int3_after : run_call_after);
			edit(e, to, &ip, &want_shared[RCX], &want_shared[R11], &want_shared[FL]);
			edit(e, to, (uint64_t *)&r.rip, (uint64_t *)&r.rcx, (uint64_t *)&r.r11, (uint64_t *)&r.eflags);
			if (ptrace(PTRACE_SETREGS, c, 0, &r)) BAD("SETREGS at %s, %s: %s", stop_name[kind], e->what, strerror(errno));
			if (went_on(c, e->what, kind)) return 1;
		}
	return 0;
}

static int t_tracerbad(void)
{
	uint64_t in[NREG];
	struct user_regs_struct r, was;
	want_shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int kind = 0; kind < NSTOP; kind++)
		for (unsigned i = 0; i < NBAD * 2; i++) {
			uint64_t ip = bad_ip[i / 2];
			int sig = i & 1, st;
			/* a signal that comes during another one's stop is told after the SIGSEGV here */
			if (sig && kind == SIGNAL) continue;
			pid_t c = at_stop(kind, in, &r);
			if (c < 0) BAD("%s was not reached", stop_name[kind]);
			was = r;
			r.rip = r.rcx = ip;
			r.r11 = r.eflags;
			if (ptrace(PTRACE_SETREGS, c, 0, &r)) BAD("SETREGS with rip %#llx: %s", (ull)ip, strerror(errno));
			if (sig) kill(c, SIGUSR2);
			ptrace(PTRACE_CONT, c, 0, 0);
			if (sig) {
				if ((st = stop(c, SIGUSR2, &r))) BAD("SIGUSR2 at %s with rip %#llx: status %#x", stop_name[kind], (ull)ip, st);
				if (r.rip != ip) BAD("SIGUSR2 at %s with rip %#llx: rip is %#llx", stop_name[kind], (ull)ip, (ull)r.rip);
				ptrace(PTRACE_CONT, c, 0, SIGUSR2);
			}
			if ((st = stop(c, SIGSEGV, &r))) BAD("at %s, rip %#llx: status %#x, no SIGSEGV", stop_name[kind], (ull)ip, st);
			if (r.rip != ip || r.rcx != ip) BAD("at %s, rip %#llx: the SIGSEGV has rip %#llx rcx %#llx", stop_name[kind], (ull)ip, (ull)r.rip, (ull)r.rcx);
			/* and back to where it was */
			memcpy(want_shared, in, NREG * 8);
			if (kind <= SIGNAL) want_call(want_shared, in, kind == SIGNAL ? 0 : getuid());
			if (kind == SIGNAL) want_shared[RSI] = SIGUSR1;
			was.rax = kind == ENTRY ? getuid() : was.rax;
			if (ptrace(PTRACE_SETREGS, c, 0, &was)) BAD("SETREGS back: %s", strerror(errno));
			if (went_on(c, "sent back from a SIGSEGV", kind)) return 1;
		}
	return 0;
}

/* One step over a call ends right behind it; one from its exit runs one
 * instruction, whatever r11 holds. */
static int t_step(void)
{
	uint64_t in[NREG], out[NREG];
	struct user_regs_struct r;
	fill(in, 3, SYS_getuid);
	pid_t c = fork();
	if (c == 0) {
		alarm(20);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		run_step(in, out);
		_exit(out[RBX] == in[RBX] + 1 ? 0 : 1);
	}
	if (stop(c, SIGTRAP, &r)) BAD("no stop at int3");
	uint64_t at[] = { ADDR(step_call), ADDR(step_next), ADDR(run_step_after) };
	for (int i = 0; i < 3; i++) {
		ptrace(PTRACE_SINGLESTEP, c, 0, 0);
		int st = stop(c, SIGTRAP, &r);
		if (st) BAD("step %d: status %#x", i, st);
		if (r.rip != at[i]) BAD("step %d (1 is over the call) ends at %+lld from where it should", i, (long long)(r.rip - at[i]));
		if (i == 1 && r.rax != getuid()) BAD("after the step over the call rax is %#llx", (ull)r.rax);
	}
	if (went_on(c, "after three steps", BREAK)) return 1;

	c = at_stop(EXIT, in, &r);
	if (c < 0) BAD("%s was not reached", stop_name[EXIT]);
	r.r11 = r.eflags | F_TF;
	ptrace(PTRACE_SETREGS, c, 0, &r);
	ptrace(PTRACE_SINGLESTEP, c, 0, 0);
	uint64_t from = r.rip;
	int st = stop(c, SIGTRAP, &r);
	if (st) BAD("a step from a call's exit: status %#x", st);
	if (r.rip != from + 1) BAD("a step from a call's exit went %lld bytes; the first instruction has 1", (long long)(r.rip - from));
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	return 0;
}

/* ---- many tasks, each with registers of its own, on every CPU ---- */
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static __thread unsigned mine;
static double until;
static int busy(unsigned id)
{
	static const long nr[] = { SYS_getuid, SYS_sched_yield, SYS_gettid, SYS_getuid, SYS_nanosleep, SYS_getppid };
	uint64_t in[NREG], out[NREG], want[NREG];
	struct timespec ts = { 0, 1000 };
	struct low *l = low_new();
	char what[64];
	mine = id;
	if (!l) BAD("no memory below 4 GB");
	for (unsigned n = 0; now() < until; n++) {
		fill(in, id * 64 + n % 64, nr[n % 6]);
		if (n % 6 == 4) { in[RDI] = ADDR(&ts); in[RSI] = 0; }
		in[FL] = F_BASE | (n & 1 ? F_ARIT : 0) | (n & 8 ? F_ID : 0);
		run_call(in, out);
		want_call(want, in, out[RAX]);
		snprintf(what, sizeof what, "task %u, call %u", id, n);
		if (differ(what, out, want)) return 1;
		if (n % 6 == 4 && out[RAX] && out[RAX] != (uint64_t)-EINTR) BAD("%s: nanosleep %lld", what, (long long)out[RAX]);
		if (mine != id) BAD("task %u: its thread variable is %u", id, mine);
		if (n % 16 == id % 16) {
			l->d[0] = 0;
			go32(l, 2000);
			if (l->d[0] != 2000 || l->d[1] != 2000) BAD("task %u: its 32-bit code counted %u of 2000", id, l->d[0]);
		}
	}
	return 0;
}
static void *busy_thread(void *a) { return (void *)(long)busy((unsigned)(uintptr_t)a); }

static int t_load(void)
{
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	int n = (int)(cpus > 8 ? 8 : cpus) * 2 + 1, failed = 0;
	until = now() + 1.5;
	handle(SIGALRM, count, SA_RESTART, 0);
	for (int i = 0; i < n; i++) {
		if (fork() == 0) {
			struct itimerval it = { { 0, 700 + i * 37 }, { 0, 700 } };
			pthread_t t;
			void *res = NULL;
			setitimer(ITIMER_REAL, &it, NULL);
			if (pthread_create(&t, NULL, busy_thread, (void *)(uintptr_t)(i * 2 + 1))) _exit(3);
			int r = busy((unsigned)i * 2);
			pthread_join(t, &res);
			_exit(r || res);
		}
	}
	for (int i = 0; i < n; i++) {
		int st = 0;
		wait(&st);
		if (st) { printf("a task ended with status %#x\n", st); failed++; }
	}
	return failed != 0;
}

static const struct { const char *name; int (*fn)(void); } T[] = {
	{ "registers", t_registers }, { "sigreturn", t_sigreturn }, { "top", t_top }, { "badaddress", t_badaddress },
	{ "stack", t_stack }, { "segments", t_segments }, { "tracer", t_tracer }, { "tracerbad", t_tracerbad },
	{ "step", t_step }, { "load", t_load },
};

/* test_sysret [NAME]: one of T, or all of them */
int main(int argc, char **argv)
{
	const char *only = NULL;
	int failed = 0;
	for (unsigned i = 0; argc > 1 && i < sizeof T / sizeof T[0]; i++)
		if (!strcmp(argv[1], T[i].name)) only = argv[1];
	for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
		if (only && strcmp(only, T[i].name)) continue;
		fflush(stdout);
		pid_t c = fork();
		if (c == 0) { alarm(30); int r = T[i].fn(); fflush(stdout); _exit(r); }
		int st;
		waitpid(c, &st, 0);
		if (st) { printf("FAIL %s (status %#x)\n", T[i].name, st); failed++; }
	}
	if (failed) printf("FAIL %d of %u\n", failed, (unsigned)(sizeof T / sizeof T[0]));
	else puts("OK");
	return failed != 0;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
