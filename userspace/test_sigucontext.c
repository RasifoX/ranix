/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SA_SIGINFO handlers get a real ucontext_t (x86_64 here, aarch64 below).
 *
 * The kernel passed NULL as the third handler argument. JavaScriptCore (Bun,
 * so Claude Code) suspends threads for GC with a signal whose handler reads
 * uc->uc_mcontext.gregs[REG_RSP]; with NULL it faulted at cr2=0xa0
 * (rip=0x383ae2c in claude 2.1.318). The gregs must be the interrupted
 * registers, in glibc/musl REG_* order. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__x86_64__)

static int fails;
static volatile int got, spin = 1;
static volatile uintptr_t seen_rsp, seen_rip, lo, hi;
static volatile int fpregs_ok, mask_ok;

static void on_usr1(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	(void)si;
	if (!uc) { got = -1; return; }
	seen_rsp = uc->uc_mcontext.gregs[REG_RSP];
	seen_rip = uc->uc_mcontext.gregs[REG_RIP];
	fpregs_ok = uc->uc_mcontext.fpregs != NULL;
	mask_ok = !sigismember(&uc->uc_sigmask, SIGUSR1);
	got = sig;
}

static void *spinner(void *a)
{
	char here;
	(void)a;
	hi = (uintptr_t)&here + 4096; lo = (uintptr_t)&here - 256 * 1024;
	while (spin) __asm__ volatile("" ::: "memory");
	return NULL;
}

static volatile unsigned long g_rax = 1, g_r12, g_rdi, g_rdx;

static void on_usr2(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	(void)sig; (void)si;
	if (!uc) return;
	g_rax = uc->uc_mcontext.gregs[REG_RAX];        /* tgkill's own return value */
	g_r12 = uc->uc_mcontext.gregs[REG_R12];
	g_rdi = uc->uc_mcontext.gregs[REG_RDI];
	g_rdx = uc->uc_mcontext.gregs[REG_RDX];
}

/* what Wine does on an exception: the selectors as the registers have them go
 * into the context, and rip past the instruction. Dropped, it faults forever */
static volatile int traps;

static void on_ill(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	unsigned short sel[4] = { 0, 0, 0, 0 };   /* cs gs fs ss */
	(void)sig; (void)si;
	if (++traps > 3) { static const char m[] = "FAIL the context a handler changed was not restored\n"; write(1, m, sizeof m - 1); _exit(1); }
	__asm__ volatile("mov %%cs, %0; mov %%ss, %1" : "=r"(sel[0]), "=r"(sel[3]));
	memcpy(&uc->uc_mcontext.gregs[REG_CSGSFS], sel, sizeof sel);
	uc->uc_mcontext.gregs[REG_RIP] += 2;
	uc->uc_mcontext.gregs[REG_RBX] = 0x5a5a;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_usr1; sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &sa, NULL);

	/* 1: raise in this thread */
	char here;
	raise(SIGUSR1);
	if (got != SIGUSR1) { printf("FAIL raise: ucontext %s\n", got < 0 ? "NULL" : "missing"); fails++; }
	else if (seen_rsp < (uintptr_t)&here - 65536 || seen_rsp > (uintptr_t)&here + 65536 || !seen_rip || !fpregs_ok || !mask_ok) {
		printf("FAIL raise: rsp=%#lx rip=%#lx fp=%d mask=%d\n", (unsigned long)seen_rsp, (unsigned long)seen_rip, fpregs_ok, mask_ok); fails++;
	}

	/* 2: pthread_kill a busy thread, as JSC's GC suspend does */
	pthread_t t; got = 0;
	pthread_create(&t, NULL, spinner, NULL);
	while (!hi) usleep(1000);
	usleep(20000);
	pthread_kill(t, SIGUSR1);
	for (int i = 0; i < 2000 && !got; i++) usleep(1000);
	spin = 0; pthread_join(t, NULL);
	if (got != SIGUSR1) { printf("FAIL thread: ucontext %s\n", got < 0 ? "NULL" : "missing"); fails++; }
	else if (seen_rsp < lo || seen_rsp > hi) { printf("FAIL thread: rsp=%#lx not in [%#lx,%#lx]\n", (unsigned long)seen_rsp, (unsigned long)lo, (unsigned long)hi); fails++; }

	/* 3: the gregs hold the interrupted registers. The signal lands on the
	 * way out of tgkill: rax is its 0, rdi/rdx its arguments, r12 a marker. */
	sa.sa_sigaction = on_usr2;
	sigaction(SIGUSR2, &sa, NULL);
	unsigned long r;
	__asm__ volatile("movabsq $0x1234567890, %%r12\n\tsyscall"
	                 : "=a"(r)
	                 : "a"(234L), "D"((long)getpid()), "S"((long)gettid()), "d"((long)SIGUSR2)
	                 : "rcx", "r11", "r12", "memory");
	if (r != 0 || g_rax != 0 || g_r12 != 0x1234567890UL || g_rdi != (unsigned long)getpid() || g_rdx != SIGUSR2) {
		printf("FAIL gregs: rax=%#lx r12=%#lx rdi=%lu rdx=%lu\n", g_rax, g_r12, g_rdi, g_rdx); fails++;
	}

	/* 4: a handler's changes hold whatever selectors it wrote */
	sa.sa_sigaction = on_ill;
	sigaction(SIGILL, &sa, NULL);
	unsigned long b = 1;
	__asm__ volatile("ud2" : "+b"(b) : : "memory", "cc");
	if (traps != 1 || b != 0x5a5a) { printf("FAIL sigill: %d traps, rbx=%#lx\n", traps, b); fails++; }

	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
#elif defined(__aarch64__)
/* The generic frame: siginfo_t, ucontext_t with the FP/SIMD state (and, for a
 * fault, ESR_EL1) as tagged records in the mcontext's __reserved, a frame
 * record above it for x29, and x30 on a mov x8, #139; svc #0 that unwinders
 * know. glibc sets no sa_restorer here, so without the last one no handler
 * returns. What a handler changes in the context holds afterwards, and a
 * context the CPU must not get is a SIGSEGV. */
#include <asm/sigcontext.h>
#include <setjmp.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unwind.h>

#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void *record(ucontext_t *uc, unsigned magic)
{
	unsigned char *p = (unsigned char *)uc->uc_mcontext.__reserved, *e = p + sizeof uc->uc_mcontext.__reserved;
	while (p + 8 <= e) {
		struct _aarch64_ctx *h = (void *)p;
		if (!h->magic || !h->size) break;
		if (h->magic == magic) return h;
		p += h->size;
	}
	return NULL;
}

/* 1: the registers a brk leaves, changed by the handler */
static unsigned long in[4] = { 0x1111222233334444, 0x5555666677778888, 0x99990000aaaabbbb, 0xccccddddeeeeffff }, out[4];
static volatile int n_trap, n_segv;
static uintptr_t seen_ret, seen_fp[2], seen_x29, seen_x30;
static int in_unwind;
static void interrupted(void);

static _Unwind_Reason_Code step(struct _Unwind_Context *c, void *a)
{
	(void)a;
	if (_Unwind_GetRegionStart(c) == (uintptr_t)interrupted) in_unwind = 1;
	return _URC_NO_REASON;
}

static void on_trap(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	mcontext_t *m = &uc->uc_mcontext;
	struct fpsimd_context *fp = record(uc, FPSIMD_MAGIC);
	uint64_t *me = __builtin_frame_address(0);
	n_trap++;
	seen_ret = (uintptr_t)__builtin_return_address(0);
	memcpy(seen_fp, (void *)me[0], 16);
	seen_x29 = m->regs[29]; seen_x30 = m->regs[30];
	CHECK(si->si_code == TRAP_BRKPT && (uintptr_t)si->si_addr == m->pc, "brk: code %d addr %p pc %#llx", si->si_code, si->si_addr, m->pc);
	CHECK(m->regs[20] == in[0] && m->regs[9] == in[1], "x20 %#llx x9 %#llx", m->regs[20], m->regs[9]);
	CHECK((m->pstate & 0xf) == 0, "pstate %#llx", m->pstate);
	CHECK(!record(uc, ESR_MAGIC) || sig == SIGTRAP, "ESR record");
	CHECK(fp != NULL, "no FP/SIMD record");
	if (fp) {
		CHECK(fp->head.size == sizeof *fp, "FP/SIMD record of %u bytes", fp->head.size);
		CHECK((unsigned long)fp->vregs[9] == in[2] && (unsigned long)(fp->vregs[31] >> 64) == in[3],
		      "v9 %#lx v31h %#lx", (unsigned long)fp->vregs[9], (unsigned long)(fp->vregs[31] >> 64));
		fp->vregs[9] = (__uint128_t)0xabcdef << 64 | 0x123456;
	}
	_Unwind_Backtrace(step, NULL);
	m->regs[20] = 77;
	m->pc += 4;
	__asm__ volatile("mov x20, #0; mov x9, #0; movi v9.2d, #0; movi v31.2d, #0" ::: "x20", "x9", "v9", "v31");
}

static void __attribute__((noinline)) interrupted(void)
{
	__asm__ volatile(
	"	ldr	x20, [%0]\n	ldr	x9, [%0, #8]\n	ldr	d9, [%0, #16]\n"
	"	movi	v31.2d, #0\n	ld1	{v31.d}[1], [%2]\n"
	"	brk	#0\n"
	"	str	x20, [%1]\n	str	x9, [%1, #8]\n	str	q9, [%1, #16]\n"
	:: "r"(in), "r"(out), "r"(in + 3) : "x20", "x9", "v9", "v31", "memory");
}

/* 2: a write to a read-only page: the address and the syndrome (WnR, ISS bit 6) */
static void on_segv(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	struct esr_context *e = record(uc, ESR_MAGIC);
	(void)sig;
	n_segv++;
	CHECK(uc->uc_mcontext.fault_address == (uintptr_t)si->si_addr, "fault_address %#llx, si_addr %p", uc->uc_mcontext.fault_address, si->si_addr);
	CHECK(si->si_code == SEGV_ACCERR, "si_code %d", si->si_code);
	CHECK(e != NULL, "no ESR record for a fault");
	if (e) CHECK((e->esr >> 26 & 0x3f) == 0x24 && (e->esr & 1 << 6), "esr %#llx", e->esr);
	uc->uc_mcontext.pc += 4;
}

/* 3: contexts the CPU must not get */
static sigjmp_buf jb;
static volatile int how, bad_code;
static uintptr_t bad_addr, want_addr;

static void on_bad(int sig, siginfo_t *si, void *v)
{
	(void)sig; (void)v;
	bad_code = si->si_code; bad_addr = (uintptr_t)si->si_addr;
	siglongjmp(jb, 1);
}

static void on_break(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	struct fpsimd_context *fp = record(uc, FPSIMD_MAGIC);
	(void)sig; (void)si;
	want_addr = uc->uc_mcontext.sp;
	switch (how) {
	case 0: uc->uc_mcontext.pstate |= 5; break;                       /* EL1h */
	case 1: uc->uc_mcontext.pstate |= 0x80; break;                    /* interrupts off */
	case 2: uc->uc_mcontext.pstate |= 0x10; break;                    /* AArch32 */
	case 3: if (fp) fp->head.magic = 0, fp->head.size = 0; break;     /* no FP state */
	case 4: if (fp) fp->head.magic = 0x12345678; break;               /* a record nobody knows */
	case 5: if (fp) fp->head.size = 8192; break;                      /* past the end */
	}
}

/* 4: the alternate stack, in the frame and changed through it */
static char alt[2][32768] __attribute__((aligned(16)));
static volatile uintptr_t used;

static void on_alt(int sig, siginfo_t *si, void *v)
{
	ucontext_t *uc = v;
	(void)sig;
	used = (uintptr_t)alt[0] + sizeof alt[0] - (uintptr_t)si;
	CHECK((char *)si >= alt[0] && (char *)si < alt[0] + sizeof alt[0], "frame at %p, not on the alternate stack", (void *)si);
	CHECK(uc->uc_stack.ss_sp == alt[0] && uc->uc_stack.ss_size == sizeof alt[0] && uc->uc_stack.ss_flags == 0,
	      "uc_stack %p %zu %d", uc->uc_stack.ss_sp, uc->uc_stack.ss_size, uc->uc_stack.ss_flags);
	uc->uc_stack.ss_sp = alt[1];
}

static void hook(int sig, void (*h)(int, siginfo_t *, void *), int fl)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = h; sa.sa_flags = SA_SIGINFO | fl;
	sigaction(sig, &sa, NULL);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	hook(SIGTRAP, on_trap, 0);
	interrupted();
	CHECK(n_trap == 1, "%d traps", n_trap);
	CHECK(out[0] == 77 && out[1] == in[1], "after: x20 %#lx x9 %#lx", out[0], out[1]);
	CHECK(out[2] == 0x123456 && out[3] == 0xabcdef, "after: v9 %#lx %#lx", out[2], out[3]);
	CHECK(in_unwind, "the unwinder did not get from the handler to the function");
	CHECK(seen_fp[0] == seen_x29 && seen_fp[1] == seen_x30, "frame record %#lx %#lx, x29 %#lx x30 %#lx", seen_fp[0], seen_fp[1], seen_x29, seen_x30);
	unsigned *r = (unsigned *)seen_ret;
	CHECK(r[0] == 0xd2801168 && r[1] == 0xd4000001, "handler returns to %08x %08x", r[0], r[1]);

	hook(SIGSEGV, on_segv, 0);
	char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	__asm__ volatile("str wzr, [%0]" :: "r"(ro + 24) : "memory");
	CHECK(n_segv == 1, "%d SIGSEGVs for one store", n_segv);

	hook(SIGSEGV, on_bad, 0);
	hook(SIGUSR1, on_break, 0);
	for (how = 0; how < 6; how++) {
		bad_code = 0;
		if (!sigsetjmp(jb, 1)) { raise(SIGUSR1); CHECK(0, "broken context %d was taken", how); }
		else CHECK(bad_code == SEGV_ACCERR && bad_addr == want_addr, "broken context %d: code %d addr %#lx, sp %#lx", how, bad_code, bad_addr, want_addr);
	}

	stack_t ss = { .ss_sp = alt[0], .ss_size = sizeof alt[0] }, o;
	sigaltstack(&ss, NULL);
	hook(SIGUSR2, on_alt, SA_ONSTACK);
	raise(SIGUSR2);
	sigaltstack(NULL, &o);
	CHECK(o.ss_sp == alt[1], "alternate stack %p after the handler set %p", o.ss_sp, alt[1]);
	unsigned long min = getauxval(AT_MINSIGSTKSZ);
	CHECK(min >= used && min <= 16384, "AT_MINSIGSTKSZ %lu, the frame took %lu", min, (unsigned long)used);
	ss.ss_size = 5119;
	CHECK(sigaltstack(&ss, NULL) == -1, "a stack smaller than the frame was taken");
	if (!fails) puts("OK");
	return fails != 0;
}
#else
int main(void) { puts("OK"); return 0; }   /* no context check for this ABI yet */
#endif
