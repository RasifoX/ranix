/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * except.c: a Linux signal becomes a Windows exception: CONTEXT, record and
 * machine frame go on the thread's stack and the thread goes on in
 * KiUserExceptionDispatcher, exactly as the kernel does it.
 */
#include "standin.h"
#include <sys/mman.h>
#include <sys/syscall.h>

void uc_to_context(const ucontext_t *uc, CONTEXT *c);

struct frame {
	CONTEXT ctx;                    /* 0x000 */
	uint8_t pad[0x20];
	EXCEPTION_RECORD rec;           /* 0x4f0 */
	uint8_t pad2[8];
	uint64_t mach[5];               /* 0x590: rip cs eflags rsp ss */
	uint64_t align;
};
_Static_assert(offsetof(struct frame, rec) == 0x4f0, "record");
_Static_assert(offsetof(struct frame, mach) == 0x590, "machine frame");

/* the value of the divisor of the div/idiv at rip: 0 tells x/0 from an overflow */
static bool divisor_is_zero(const greg_t *g)
{
	static const int reg[] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10,
		REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
	const uint8_t *p = (const uint8_t *)g[REG_RIP], *start = p;
	int rex = 0, size = 4;
	for (; *p == 0x66 || *p == 0xf2 || *p == 0xf3 || *p == 0x65 || *p == 0x64; p++) if (*p == 0x66) size = 2;
	if ((*p & 0xf0) == 0x40) rex = *p++;
	if (rex & 8) size = 8;
	if (*p != 0xf6 && *p != 0xf7) return true;
	if (*p++ == 0xf6) size = 1;
	int m = *p++, mod = m >> 6, rm = (m & 7) | (rex & 1) << 3;
	uint64_t v;
	if (mod == 3) v = size == 1 && !rex && rm > 3 && rm < 8 ? (uint64_t)g[reg[rm - 4]] >> 8 : (uint64_t)g[reg[rm]];
	else {
		uint64_t a = 0;
		int32_t d = 0;
		if ((rm & 7) == 4) {
			int s = *p++, idx = (s >> 3 & 7) | (rex & 2) << 2, b = (s & 7) | (rex & 1) << 3;
			if (idx != 4) a = (uint64_t)g[reg[idx]] << (s >> 6);
			if (mod == 0 && (b & 7) == 5) { memcpy(&d, p, 4); p += 4; }
			else a += g[reg[b]];
		} else if (mod == 0 && (rm & 7) == 5) { memcpy(&d, p, 4); p += 4; a = g_wow ? 0 : (uint64_t)p; }       /* 32-bit code has no addresses relative to rip */
		else a = g[reg[rm]];
		if (mod == 1) d = (int8_t)*p;
		if (mod == 2) memcpy(&d, p, 4);
		a += d;
		if (g_wow) a = (uint32_t)a;
		v = 0;
		memcpy(&v, (void *)a, size);
	}
	(void)start;
	return size == 8 ? !v : !(v & ((1ull << size * 8) - 1));
}

static bool privileged(const uint8_t *p)
{
	while (*p == 0x66 || (*p & 0xf0) == 0x40 || *p == 0xf2 || *p == 0xf3) p++;
	if (*p == 0xf4 || *p == 0xfa || *p == 0xfb || (*p >= 0xec && *p <= 0xef) || (*p >= 0xe4 && *p <= 0xe7) || (*p >= 0x6c && *p <= 0x6f)) return true;
	if (*p == 0x0f) return p[1] == 0x01 || p[1] == 0x00 || (p[1] >= 0x20 && p[1] <= 0x23) || p[1] == 0x30 || p[1] == 0x32 || p[1] == 0x06 || p[1] == 0x08 || p[1] == 0x09;
	return false;
}

static NTSTATUS fpe_code(const ucontext_t *uc, bool sse)
{
	const uint8_t *f = (const uint8_t *)uc->uc_mcontext.fpregs;
	uint32_t mx, on;
	uint16_t sw, cw;
	memcpy(&cw, f, 2); memcpy(&sw, f + 2, 2); memcpy(&mx, f + 24, 4);
	on = sse ? mx & ~(mx >> 7) & 0x3f : sw & ~cw & 0x3f;
	if (on & 1) return !sse && (sw & 0x40) ? STATUS_FLOAT_STACK_CHECK : STATUS_FLOAT_INVALID_OPERATION;
	if (on & 4) return STATUS_FLOAT_DIVIDE_BY_ZERO;
	if (on & 2) return STATUS_FLOAT_DENORMAL_OPERAND;
	if (on & 8) return STATUS_FLOAT_OVERFLOW;
	if (on & 16) return STATUS_FLOAT_UNDERFLOW;
	return STATUS_FLOAT_INEXACT_RESULT;
}

static void segv(struct thread *t, siginfo_t *si, ucontext_t *uc, EXCEPTION_RECORD *r)
{
	greg_t *g = uc->uc_mcontext.gregs;
	uint64_t addr = (uint64_t)si->si_addr, err = g[REG_ERR];
	const uint8_t *ip = (const uint8_t *)g[REG_RIP];
	if (g[REG_TRAPNO] == 13) {
		if (ip[0] == 0xcd && ip[1] == 0x29) {           /* __fastfail(code in ecx) */
			fprintf(stderr, "winstart: fast fail, code %lld at %p\n", g[REG_RCX], (void *)ip);
			_exit(0xc0000409 & 0xff);
		}
		if (ip[0] == 0xcd && ip[1] == 0x2d) { r->ExceptionCode = STATUS_BREAKPOINT; return; }
		if (privileged(ip)) { r->ExceptionCode = STATUS_PRIVILEGED_INSTRUCTION; return; }
		addr = ~0ull;                                   /* not a canonical address */
	} else if (vm_guard_hit(addr)) {
		bool stack = addr >= t->stackbase && addr < t->stackbase + t->stacksize;
		r->ExceptionCode = stack ? STATUS_STACK_OVERFLOW : STATUS_GUARD_PAGE_VIOLATION;
	}
	if (!r->ExceptionCode) r->ExceptionCode = STATUS_ACCESS_VIOLATION;
	r->NumberParameters = 2;
	r->ExceptionInformation[0] = err & 16 ? 8 : err & 2 ? 1 : 0;
	r->ExceptionInformation[1] = addr;
}

__attribute__((used)) void fault(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	greg_t *g = uc->uc_mcontext.gregs;
	struct thread *t = self;
	EXCEPTION_RECORD r = { .ExceptionCode = 0 };
	if (!t || !ki_exception) { signal(sig, SIG_DFL); return; }
	if (g_trace) trace("signal %d at rip %llx addr %p", sig, g[REG_RIP], si->si_addr);
	switch (sig) {
	case SIGSEGV: segv(t, si, uc, &r); break;
	case SIGBUS:
		if (si->si_code == BUS_ADRALN) r.ExceptionCode = STATUS_DATATYPE_MISALIGNMENT;
		else { r.ExceptionCode = STATUS_IN_PAGE_ERROR; r.NumberParameters = 3; r.ExceptionInformation[1] = (uint64_t)si->si_addr; r.ExceptionInformation[2] = 0xC0000011; }
		break;
	case SIGILL: r.ExceptionCode = STATUS_ILLEGAL_INSTRUCTION; break;
	case SIGFPE:
		if (g[REG_TRAPNO] == 0) r.ExceptionCode = divisor_is_zero(g) ? STATUS_INTEGER_DIVIDE_BY_ZERO : STATUS_INTEGER_OVERFLOW;
		else r.ExceptionCode = fpe_code(uc, g[REG_TRAPNO] == 19);
		break;
	case SIGTRAP:
		if (g[REG_TRAPNO] == 1) { r.ExceptionCode = STATUS_SINGLE_STEP; g[REG_EFL] &= ~0x100ull; }
		else { r.ExceptionCode = STATUS_BREAKPOINT; r.NumberParameters = 1; if (g[REG_TRAPNO] == 3) g[REG_RIP]--; }
		break;
	}
	r.ExceptionAddress = (void *)g[REG_RIP];
	if (g_wow) {
		if ((g[REG_CSGSFS] & 0xffff) == 0x23) { wow_fault(uc, &r); return; }
		/* our own code, on behalf of a call: there is no way back into the program from here */
		fprintf(stderr, "winstart: exception %08x inside a system call, address %p\n", r.ExceptionCode, si->si_addr);
		_exit(r.ExceptionCode & 0xff);
	}
	struct frame *f = (void *)DOWN(g[REG_RSP] - 128 - sizeof(struct frame), 16);
	uc_to_context(uc, &f->ctx);
	f->rec = r;
	f->mach[0] = f->ctx.Rip; f->mach[1] = 0x33; f->mach[2] = f->ctx.EFlags; f->mach[3] = f->ctx.Rsp; f->mach[4] = 0x2b;
	g[REG_RSP] = (greg_t)f;
	g[REG_RIP] = (greg_t)ki_exception;
	g[REG_EFL] &= ~0x400ull;
}

void altstack_init(struct thread *t)
{
	t->altstack = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	stack_t s = { .ss_sp = t->altstack, .ss_size = 0x10000 };
	sigaltstack(&s, NULL);
}

void exceptions_init(void)
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP };
	struct sigaction sa = { .sa_sigaction = sig_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER };
	/* not stopped before the handler has glibc's thread block */
	sigaddset(&sa.sa_mask, SIGSTOPME);
	for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
}

/* all registers from *c; the iret frame is built in the home space of the context itself */
__attribute__((naked, noreturn)) void restore_context(const CONTEXT *c)
{
	(void)c;
	__asm__(
		"mov 0xf8(%rdi), %rax; mov %rax, (%rdi)\n"
		"movq $0x33, 8(%rdi)\n"
		"mov 0x44(%rdi), %eax; mov %rax, 0x10(%rdi)\n"
		"mov 0x98(%rdi), %rax; mov %rax, 0x18(%rdi)\n"
		"movq $0x2b, 0x20(%rdi)\n"
		"testl $8, 0x30(%rdi); jz 1f\n"
		"fxrstor 0x100(%rdi)\n"
		"1: mov 0x78(%rdi), %rax; mov 0x80(%rdi), %rcx; mov 0x88(%rdi), %rdx; mov 0x90(%rdi), %rbx\n"
		"mov 0xa0(%rdi), %rbp; mov 0xa8(%rdi), %rsi\n"
		"mov 0xb8(%rdi), %r8; mov 0xc0(%rdi), %r9; mov 0xc8(%rdi), %r10; mov 0xd0(%rdi), %r11\n"
		"mov 0xd8(%rdi), %r12; mov 0xe0(%rdi), %r13; mov 0xe8(%rdi), %r14; mov 0xf0(%rdi), %r15\n"
		"mov %rdi, %rsp; mov 0xb0(%rsp), %rdi\n"
		"iretq");
}

static MSABI NTSTATUS NtContinue(CONTEXT *c, BOOLEAN alertable)
{
	if (alertable && self && self->apcs) deliver_apcs();
	restore_context(c);
}

typedef void (MSABI *dispatcher)(void);

static MSABI NTSTATUS NtRaiseException(EXCEPTION_RECORD *r, CONTEXT *c, BOOLEAN first)
{
	if (!first) {
		fprintf(stderr, "winstart: unhandled exception %08x at %p (%llx %llx)\n", r->ExceptionCode, r->ExceptionAddress,
			(unsigned long long)r->ExceptionInformation[0], (unsigned long long)r->ExceptionInformation[1]);
		syscall(SYS_exit_group, r->ExceptionCode & 0xff ? r->ExceptionCode & 0xff : 1);
	}
	/* below our own frames, not below c->Rsp: those frames hold *r and *c */
	struct frame *f = (void *)DOWN((uint64_t)__builtin_frame_address(0) - 1024 - sizeof(struct frame), 16);
	f->ctx = *c;
	f->rec = *r;
	f->mach[0] = c->Rip; f->mach[1] = 0x33; f->mach[2] = c->EFlags; f->mach[3] = c->Rsp; f->mach[4] = 0x2b;
	__asm__("mov %0, %%rsp; jmp *%1" : : "r"(f), "r"(ki_exception));
	__builtin_unreachable();
}

const struct call except_calls[] = {
	{ 0x06a, "NtContinue", NtContinue }, { 0x06b, "NtRaiseException", NtRaiseException },
	{ 0, NULL, NULL }
};
