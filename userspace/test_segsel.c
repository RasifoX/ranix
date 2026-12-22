// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* x86_64: the segments a program has are code 0x23 (32-bit) and 0x33, data
 * 0x2b, and the null selector. Every other selector is refused, whoever
 * brings it and whichever table it names:
 *   load     the program, by a move to ds, es, fs or gs: SIGSEGV
 *   jump     the program, by a far jump: SIGSEGV
 *   look     lar, lsl, verr and verw: there is no such segment
 *   int      int n: SIGSEGV for every vector but 3, 4 and 0x80
 *   handler  a signal handler, in the cs or ss of its ucontext: SIGSEGV, which
 *            the program can handle in its turn
 *   tracer   a tracer, through PTRACE_POKEUSER or PTRACE_SETREGS: ds, es, fs
 *            and gs are null when the tracee looks. EIO for one that is not
 *            ring 3's, or a null cs or ss; with any other cs or ss it gets
 *            SIGSEGV when it goes on. A tracee that runs is ESRCH
 *   crowd    the last two in many processes at once, two a CPU, with signals
 *            for the stopped tracees all the while
 * That SIGSEGV is trap 13 with the selector in its error code and no address.
 * As on Linux. Other architectures: OK. */
#define _GNU_SOURCE
#include <stdio.h>
#if defined(__x86_64__)
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define CS64 0x33
#define CS32 0x23
#define DS_  0x2b
#define CPUNODE 15             /* Linux keeps a data segment for getcpu at this index */

#define BAD(...) do { printf(__VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

/* selectors that name nothing: of the kernel, of the table a program could
 * have for itself and does not, past the end of both */
static const unsigned none[] = { 0x7, 0xf, 0x1007, 0xffff, 0xb, 0x13, 0x1b, 0x43, 0x4b, 0x53, 0x63, 0x83, 0x103, 0xfffb };
#define NNONE (sizeof none / sizeof none[0])

/* what the handler saw; it sends the program on to `on` with good segments */
static volatile struct { int sig, code; unsigned long addr, trap, err, segs; } f;
uint64_t on;

static void segs(greg_t *g, unsigned cs, unsigned ss)
{
	g[REG_CSGSFS] = (greg_t)(((uint64_t)g[REG_CSGSFS] & 0x0000ffffffff0000ull) | cs | (uint64_t)ss << 48);
}

static void on_fault(int sig, siginfo_t *si, void *uc)
{
	greg_t *g = ((ucontext_t *)uc)->uc_mcontext.gregs;
	f.sig = sig;
	f.code = si->si_code;
	f.addr = (unsigned long)si->si_addr;
	f.trap = (unsigned long)g[REG_TRAPNO];
	f.err = (unsigned long)g[REG_ERR];
	f.segs = (unsigned long)g[REG_CSGSFS];
	g[REG_RIP] = (greg_t)on;
	segs(g, CS64, DS_);
}

static void catch_faults(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
}

/* the fault of a refused selector */
static int refused(unsigned long err)
{
	return f.sig == SIGSEGV && f.code == SI_KERNEL && f.addr == 0 && f.trap == 13 && f.err == err;
}

static int wrong(const char *what, unsigned sel, unsigned long err)
{
	if (!f.sig) printf("%s %#x: taken, want SIGSEGV\n", what, sel);
	else printf("%s %#x: signal %d code %#x address %#lx trap %lu error %#lx, want SIGSEGV trap 13 error %#lx\n",
	            what, sel, f.sig, f.code, f.addr, f.trap, f.err, err);
	fflush(stdout);
	return 1;
}

/* sel into a register: what it reads after that. fs gets its base back before
 * anything looks at thread-local memory again. */
#define TRY(reg, sel) ({ \
	uint32_t v_; \
	f.sig = 0; \
	__asm__ volatile("lea 1f(%%rip), %%rax\n	mov %%rax, on(%%rip)\n" \
	                 "mov %1, %%" #reg "\n" \
	                 "1:	mov %%" #reg ", %0\n" \
	                 : "=&r"(v_) : "r"((uint32_t)(sel)) : "rax", "memory"); \
	v_ & 0xffff; })
static uint64_t fsbase;
static unsigned try_fs(unsigned sel)
{
	uint32_t v;
	register uint64_t base __asm__("r8") = fsbase;
	f.sig = 0;
	__asm__ volatile("lea 1f(%%rip), %%rax\n	mov %%rax, on(%%rip)\n"
	                 "mov %1, %%fs\n"
	                 "1:	mov %%fs, %0\n"
	                 "mov $158, %%eax\n	mov $0x1002, %%edi\n	mov %2, %%rsi\n	syscall\n"
	                 : "=&r"(v) : "r"(sel), "r"(base) : "rax", "rdi", "rsi", "rcx", "r11", "memory");
	return v & 0xffff;
}

/* null is 0 to 3, and an interrupt's return makes 0 of the other three */
static int null(unsigned long v) { return (v & 0xfffc) == 0; }

static int has(unsigned sel)
{
	unsigned i = sel >> 3;
	return sel < 4 || (!(sel & 4) && (i == CS32 >> 3 || i == DS_ >> 3 || i == CS64 >> 3));
}

static int t_load(void)
{
	static const char *const name[] = { "ds", "es", "gs", "fs" };
	int bad = 0;
	syscall(SYS_arch_prctl, 0x1003, &fsbase);
	catch_faults();
	for (int r = 0; r < 4; r++) {
		int n = 0;
		/* every value for ds, ring 3's for the others */
		for (unsigned s = 0; s < 0x10000; s += r && s >= 3 ? 4 : 1) {
			if (!(s & 4) && s >> 3 == CPUNODE) continue;
			unsigned v = r == 0 ? TRY(ds, s) : r == 1 ? TRY(es, s) : r == 2 ? TRY(gs, s) : try_fs(s);
			if (has(s)) {
				if ((f.sig || (v != s && !(s < 4 && null(v)))) && !n++) printf("%s %#x: signal %d, reads %#x\n", name[r], s, f.sig, v);
			} else if (!refused(s & 0xfffc) && !n++) wrong(name[r], s, s & 0xfffc);
		}
		if (n) { printf("%s: %d selectors wrong\n", name[r], n); bad = 1; }
	}
	__asm__ volatile("mov %0, %%ds\n	mov %0, %%es\n	mov %0, %%gs" :: "r"(0));
	return bad;
}

static int t_jump(void)
{
	struct { uint32_t to; uint16_t sel; } __attribute__((packed)) far;
	int n = 0;
	catch_faults();
	for (unsigned s = 3; s < 0x10000; s += 4) {
		if (s == CS32) continue;               /* there, and 32-bit: test_seg32 */
		far.sel = (uint16_t)s;
		f.sig = 0;
		__asm__ volatile("lea 1f(%%rip), %%rax\n	mov %%rax, on(%%rip)\n	mov %%eax, %0\n"
		                 "ljmp *%0\n"
		                 "1:\n" : "+m"(far) :: "rax", "memory");
		if (s == CS64) { if (f.sig) { wrong("jump to", s, 0); n++; } }
		else if (!refused(s & 0xfffc) && !n++) wrong("jump to", s, s & 0xfffc);
	}
	if (n) BAD("jump: %d selectors wrong", n);
	return 0;
}

#define LOOK(insn, sel) ({ \
	uint8_t z_; \
	f.sig = 0; \
	__asm__ volatile("lea 1f(%%rip), %%rax\n	mov %%rax, on(%%rip)\n	xor %%eax, %%eax\n	inc %%eax\n" \
	                 insn "\n1:	setz %0\n" : "=qm"(z_) : "c"((uint32_t)(sel)) : "rax", "cc", "memory"); \
	f.sig ? -1 : z_; })

static int t_look(void)
{
	static const char *const name[] = { "lar", "lsl", "verr", "verw" };
	int bad = 0;
	catch_faults();
	for (int k = 0; k < 4; k++) {
		int n = 0;
		for (unsigned s = 3; s < 0x10000; s += 4) {
			if (!(s & 4) && s >> 3 == CPUNODE) continue;
			int z = k == 0 ? LOOK("lar %%ecx, %%eax", s) : k == 1 ? LOOK("lsl %%ecx, %%eax", s)
			      : k == 2 ? LOOK("verr %%cx", s) : LOOK("verw %%cx", s);
			int want = k == 3 ? s == DS_ : s > 3 && has(s);
			if (z == want || n++) continue;
			if (z < 0) printf("%s %#x: signal %d at %#lx\n", name[k], s, f.sig, f.addr);
			else printf("%s %#x: %s\n", name[k], s, z ? "there" : "not there");
		}
		if (n) { printf("%s: %d selectors wrong\n", name[k], n); bad = 1; }
	}
	return bad;
}

static int t_int(void)
{
	uint8_t *c = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int n = 0;
	if (c == MAP_FAILED) BAD("mmap: %s", strerror(errno));
	catch_faults();
	for (unsigned v = 0; v < 256; v++) {
		if (v == 0x80) continue;
		c[0] = 0xcd; c[1] = (uint8_t)v; c[2] = 0xc3;
		on = (uint64_t)(uintptr_t)(c + 2);
		f.sig = 0;
		((void (*)(void))(uintptr_t)c)();
		int ok = v == 3 ? f.sig == SIGTRAP : v == 4 ? f.sig == SIGSEGV && f.trap == 4 && f.err == 0
		       : refused(v << 3 | 2);
		if (!ok && !n++) wrong("int", v, v << 3 | 2);
	}
	if (n) BAD("int: %d vectors wrong", n);
	return 0;
}

/* the handler that edits the context it returns to */
static volatile unsigned new_cs, new_ss;
static void on_usr1(int sig, siginfo_t *si, void *uc)
{
	(void)sig; (void)si;
	segs(((ucontext_t *)uc)->uc_mcontext.gregs, new_cs, new_ss);
}

static void return_to(unsigned cs, unsigned ss)
{
	new_cs = cs; new_ss = ss;
	f.sig = 0;
	long r = SYS_kill, me = getpid();
	__asm__ volatile("lea 1f(%%rip), %%rdx\n	mov %%rdx, on(%%rip)\n	syscall\n1:\n"
	                 : "+a"(r) : "D"(me), "S"((long)SIGUSR1) : "rdx", "rcx", "r11", "memory");
}

static int t_handler(void)
{
	struct sigaction sa;
	int bad = 0;
	catch_faults();
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_usr1;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &sa, NULL);
	return_to(CS64, DS_);
	if (f.sig) BAD("handler: signal %d with good segments", f.sig);
	for (size_t i = 0; i < NNONE; i++) {
		return_to(none[i], DS_);
		if (!refused(none[i] & 0xfffc)) bad |= wrong("handler: cs", none[i], none[i] & 0xfffc);
		else if ((f.segs & 0xffff) != none[i]) BAD("handler: cs %#x: reads %#lx at the fault", none[i], f.segs & 0xffff);
		/* Linux with 16-bit segments returns to such an ss by a detour that loses the error code */
		return_to(CS64, none[i]);
		if (!refused(none[i] & 0xfffc) && !((none[i] & 4) && refused(0)))
			bad |= wrong("handler: ss", none[i], none[i] & 0xfffc);
		else if (f.segs >> 48 != none[i]) BAD("handler: ss %#x: reads %#lx at the fault", none[i], f.segs >> 48);
	}
	/* null, and segments of the other kind */
	static const unsigned other[][2] = { { 3, DS_ }, { DS_, DS_ }, { CS64, 3 }, { CS64, CS64 }, { CS64, CS32 } };
	for (size_t i = 0; i < sizeof other / sizeof other[0]; i++) {
		unsigned s = other[i][1] == DS_ ? other[i][0] : other[i][1];
		return_to(other[i][0], other[i][1]);
		if (!refused(s & 0xfffc)) bad |= wrong(other[i][1] == DS_ ? "handler: cs" : "handler: ss", s, s & 0xfffc);
	}
	return_to(CS64, DS_);
	if (f.sig) BAD("handler: signal %d with good segments afterwards", f.sig);
	return bad;
}

/* a tracee that stops, says what its registers hold, and stops again; and
 * where it spins until it is told to stop */
extern const char tracee_loop[], tracee_spin[];
__asm__(".text\ntracee_loop:\n"
"	int3\n"
"	mov %ds, %r8d\n	mov %es, %r9d\n	mov %fs, %r10d\n	mov %gs, %r12d\n"
"	jmp tracee_loop\n"
"tracee_spin:	pause\n"
"	jmp tracee_spin\n");

static volatile pid_t *slot;       /* t_crowd's: where it names its tracee, for SIGUSR2 */
static time_t until;               /* ... and when it has seen enough */
static int late(void)
{
	struct timespec t;
	return until && !clock_gettime(CLOCK_MONOTONIC, &t) && t.tv_sec >= until;
}

/* the next stop that is not for one of those */
static int stop_of(pid_t t)
{
	int st;
	do {
		if (waitpid(t, &st, __WALL) != t || !WIFSTOPPED(st)) return -1;
	} while (WSTOPSIG(st) == SIGUSR2 && ptrace(PTRACE_CONT, t, 0, 0) == 0);
	return WSTOPSIG(st);
}

static const struct { const char *name; size_t off; } reg[] = {
	{ "ds", offsetof(struct user_regs_struct, ds) }, { "es", offsetof(struct user_regs_struct, es) },
	{ "fs", offsetof(struct user_regs_struct, fs) }, { "gs", offsetof(struct user_regs_struct, gs) },
	{ "cs", offsetof(struct user_regs_struct, cs) }, { "ss", offsetof(struct user_regs_struct, ss) },
};

static int trace_one(pid_t t, int r, unsigned sel)
{
	struct user_regs_struct u;
	siginfo_t si;
	int code = r >= 4;
	int eio = (sel && (sel & 3) != 3) || (code && !sel);
	errno = 0;
	long w = ptrace(PTRACE_POKEUSER, t, (void *)reg[r].off, (void *)(long)sel);
	if (eio) {
		if (w != -1 || errno != EIO) BAD("tracer: %s %#x: %ld (%s), want EIO", reg[r].name, sel, w, strerror(errno));
		return 0;
	}
	if (w) BAD("tracer: %s %#x: %s", reg[r].name, sel, strerror(errno));
	if (ptrace(PTRACE_CONT, t, 0, 0)) BAD("tracer: cont: %s", strerror(errno));
	int s = stop_of(t);
	if (code) {
		if (s != SIGSEGV) BAD("tracer: %s %#x: stop %d, want SIGSEGV", reg[r].name, sel, s);
		if (ptrace(PTRACE_GETSIGINFO, t, 0, &si) || si.si_code != SI_KERNEL || si.si_addr)
			BAD("tracer: %s %#x: SIGSEGV with code %#x address %p", reg[r].name, sel, si.si_code, si.si_addr);
		ptrace(PTRACE_GETREGS, t, 0, &u);
		if (((unsigned long *)&u)[reg[r].off / 8] != sel) BAD("tracer: %s %#x: reads %#lx at the fault", reg[r].name, sel, ((unsigned long *)&u)[reg[r].off / 8]);
		if (ptrace(PTRACE_POKEUSER, t, (void *)reg[r].off, (void *)(long)(r == 4 ? CS64 : DS_)))
			BAD("tracer: %s back: %s", reg[r].name, strerror(errno));
		if (ptrace(PTRACE_CONT, t, 0, 0)) BAD("tracer: cont: %s", strerror(errno));
		s = stop_of(t);
	}
	if (s != SIGTRAP) BAD("tracer: %s %#x: stop %d, want SIGTRAP", reg[r].name, sel, s);
	if (code) return 0;
	ptrace(PTRACE_GETREGS, t, 0, &u);
	unsigned long v[] = { u.r8, u.r9, u.r10, u.r12 };
	if ((v[r] & 0xffff) != (sel > 3 && has(sel) ? sel : 0) && !(sel < 4 && null(v[r])))
		BAD("tracer: %s %#x: the tracee reads %#lx", reg[r].name, sel, v[r] & 0xffff);
	return 0;
}

/* its registers are nobody's while it runs */
static int trace_running(pid_t t)
{
	struct user_regs_struct was, u;
	ptrace(PTRACE_GETREGS, t, 0, &was);
	u = was;
	u.rip = (uintptr_t)tracee_spin;
	if (ptrace(PTRACE_SETREGS, t, 0, &u) || ptrace(PTRACE_CONT, t, 0, 0)) BAD("tracer: spin: %s", strerror(errno));
	errno = 0;
	long r = ptrace(PTRACE_GETREGS, t, 0, &u);
	if (r != -1 || errno != ESRCH) BAD("tracer: getregs of a running tracee: %ld (%s), want ESRCH", r, strerror(errno));
	r = ptrace(PTRACE_POKEUSER, t, (void *)reg[0].off, (void *)DS_);
	if (r != -1 || errno != ESRCH) BAD("tracer: a register of a running tracee: %ld (%s), want ESRCH", r, strerror(errno));
	kill(t, SIGSTOP);
	int s = stop_of(t);
	if (s != SIGSTOP) BAD("tracer: stop %d, want SIGSTOP", s);
	if (ptrace(PTRACE_SETREGS, t, 0, &was)) BAD("tracer: setregs: %s", strerror(errno));
	return 0;
}

static int t_tracer(void)
{
	struct user_regs_struct u;
	int bad = 0, s;
	pid_t t = fork();
	if (!t) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		((void (*)(void))(uintptr_t)tracee_loop)();
	}
	if ((s = stop_of(t)) != SIGTRAP) BAD("tracer: first stop %d", s);
	if (slot) *slot = t;
	else bad = trace_running(t);
	for (int r = 0; r < 6 && !bad && !late(); r++) {
		static const unsigned more[] = { 0, 3, DS_, CS32, CS64, 1, 0x28, 0x10, 4 };
		for (size_t i = 0; i < NNONE && !bad && !late(); i++) bad |= trace_one(t, r, none[i]);
		for (size_t i = 0; i < sizeof more / sizeof more[0] && !bad && !late(); i++) {
			if (r >= 4 && (more[i] == CS32 || more[i] == CS64 || more[i] == DS_)) continue;
			bad |= trace_one(t, r, more[i]);
		}
	}
	/* all of them at once, and nothing of it left when they are null again */
	for (size_t i = 0; i < NNONE && !bad && !late(); i++) {
		ptrace(PTRACE_GETREGS, t, 0, &u);
		u.ds = u.es = u.fs = u.gs = none[i];
		if (ptrace(PTRACE_SETREGS, t, 0, &u)) { printf("tracer: setregs %#x: %s\n", none[i], strerror(errno)); bad = 1; break; }
		ptrace(PTRACE_CONT, t, 0, 0);
		if ((s = stop_of(t)) != SIGTRAP) { printf("tracer: setregs %#x: stop %d\n", none[i], s); bad = 1; break; }
		ptrace(PTRACE_GETREGS, t, 0, &u);
		if ((u.r8 | u.r9 | u.r10 | u.r12) & 0xffff) {
			printf("tracer: setregs %#x: the tracee reads %#lx %#lx %#lx %#lx\n", none[i],
			       (unsigned long)u.r8, (unsigned long)u.r9, (unsigned long)u.r10, (unsigned long)u.r12);
			bad = 1;
		}
	}
	if (slot) *slot = 0;
	kill(t, SIGKILL);
	waitpid(t, &s, __WALL);
	fflush(stdout);
	return bad;
}

static int t_crowd(void)
{
	enum { MOST = 16 };
	int n = 2 * (int)sysconf(_SC_NPROCESSORS_ONLN), bad = 0, st;
	if (n > MOST) n = MOST;
	pid_t me[MOST];
	volatile pid_t *all = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (all == MAP_FAILED) BAD("crowd: %s", strerror(errno));
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	until = now.tv_sec + 6;
	for (int i = 0; i < n; i++) if (!(me[i] = fork())) {
		int b = 0;
		slot = all + i;
		for (int k = 0; k < 8 && !b && !late(); k++) b = i & 1 ? t_tracer() : t_handler();
		_exit(b);
	}
	pid_t noise = fork();
	if (!noise) for (;; usleep(2000)) for (int i = 0; i < n; i++) if (all[i]) kill(all[i], SIGUSR2);
	for (int i = 0; i < n; i++) if (waitpid(me[i], &st, 0) != me[i] || st) bad = 1;
	kill(noise, SIGKILL);
	waitpid(noise, &st, 0);
	if (bad) BAD("crowd: failed");
	return 0;
}

static const struct { const char *name; int (*fn)(void); } T[] = {
	{ "load", t_load }, { "jump", t_jump }, { "look", t_look }, { "int", t_int },
	{ "handler", t_handler }, { "tracer", t_tracer }, { "crowd", t_crowd },
};

int main(int argc, char **argv)
{
	int fails = 0, runs = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
		int st = 0;
		if (argc > 1 && strcmp(argv[1], T[i].name)) continue;
		runs++;
		pid_t p = fork();
		if (!p) { alarm(60); _exit(T[i].fn()); }
		waitpid(p, &st, 0);
		if (st) { printf("FAIL %s (status %#x)\n", T[i].name, st); fails++; }
	}
	if (fails || !runs) printf("FAIL %d of %d\n", fails, runs);
	else puts("OK");
	return fails || !runs;
}
#else
int main(void) { puts("OK"); return 0; }
#endif
