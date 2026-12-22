/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace single-step: each PTRACE_SINGLESTEP runs one instruction and stops with
 * SIGTRAP, also when that instruction faults a page in, or (aarch64) is a system
 * call or a register read the kernel does in its place. Every other round asks for
 * the first step from the stop of a signal. A breakpoint starts each round. */
#include <elf.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 100

/* step_code(page): the breakpoint, then the instructions; step_pcs: where each
 * step starts, and at last the return */
void step_code(void *page);
extern unsigned long step_pcs[];

#if defined(__x86_64__)
#include <sys/user.h>
#define BREAKPOINT_LEFT_BEHIND 1    /* the pc is after it when it stops */
__asm__(
	".text\n.globl step_code\n.type step_code, @function\n"
	"step_code:\n	int3\n"
	"1:	nop\n"
	"2:	movq (%rdi), %rax\n"          /* not there yet: a page fault */
	"3:	movq %rax, (%rdi)\n"          /* the zero page: another */
	"4:	nop\n"
	"5:	ret\n"
	".data\n.balign 8\n.globl step_pcs\nstep_pcs: .quad 1b, 2b, 3b, 4b, 5b, 0\n.text\n");

static unsigned long pc_get(pid_t t)
{
	struct user_regs_struct r;
	return ptrace(PTRACE_GETREGS, t, 0, &r) ? 0 : r.rip;
}
static void pc_set(pid_t t, unsigned long pc)
{
	struct user_regs_struct r;
	if (ptrace(PTRACE_GETREGS, t, 0, &r)) return;
	r.rip = pc;
	ptrace(PTRACE_SETREGS, t, 0, &r);
}
#elif defined(__aarch64__)
#define BREAKPOINT_LEFT_BEHIND 0
__asm__(
	".text\n.globl step_code\n.type step_code, %function\n"
	"step_code:\n	brk #0\n"
	"1:	mov x9, x0\n"
	"2:	ldr x10, [x9]\n"
	"3:	str x10, [x9]\n"
	"4:	mov x8, #172\n"               /* getpid */
	"5:	svc #0\n"
	"6:	nop\n"
	"7:	mrs x11, midr_el1\n"
	"8:	nop\n"
	"9:	svc #0\n"
	"10:	mrs x11, midr_el1\n"
	"11:	ret\n"
	".data\n.balign 8\n.globl step_pcs\n"
	"step_pcs: .quad 1b, 2b, 3b, 4b, 5b, 6b, 7b, 8b, 9b, 10b, 11b, 0\n.text\n");

struct regs { unsigned long x[31], sp, pc, pstate; };
static unsigned long pc_get(pid_t t)
{
	struct regs r;
	struct iovec v = { &r, sizeof r };
	return ptrace(PTRACE_GETREGSET, t, (void *)NT_PRSTATUS, &v) ? 0 : r.pc;
}
static void pc_set(pid_t t, unsigned long pc)
{
	struct regs r;
	struct iovec v = { &r, sizeof r };
	if (ptrace(PTRACE_GETREGSET, t, (void *)NT_PRSTATUS, &v)) return;
	r.pc = pc;
	ptrace(PTRACE_SETREGSET, t, (void *)NT_PRSTATUS, &v);
}
#endif

#if defined(__x86_64__) || defined(__aarch64__)
static pid_t child;

/* the signal the child stops with now, or 0 */
static int stop_sig(void)
{
	int st;
	return waitpid(child, &st, 0) == child && WIFSTOPPED(st) ? WSTOPSIG(st) : 0;
}

static int fail(const char *what, int round, int i)
{
	printf("FAIL %s: round %d, instruction %d, pc %+ld\n", what, round, i,
	       (long)(pc_get(child) - (unsigned long)step_code));
	kill(child, SIGKILL);
	return 0;
}

int main(void)
{
	char *mem = mmap(0, ROUNDS * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { puts("FAIL mmap"); return 0; }
	child = fork();
	if (child < 0) { puts("FAIL fork"); return 0; }
	if (child == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		for (int k = 0; k < ROUNDS; k++) step_code(mem + k * 4096);
		_exit(7);
	}

	for (int k = 0; k < ROUNDS; k++) {
		if (stop_sig() != SIGTRAP) return fail("no breakpoint", k, 0);
		if (!BREAKPOINT_LEFT_BEHIND) pc_set(child, step_pcs[0]);
		if (k & 1) {
			kill(child, SIGUSR1);
			ptrace(PTRACE_CONT, child, 0, 0);
			if (stop_sig() != SIGUSR1) return fail("no signal stop", k, 0);
		}
		if (pc_get(child) != step_pcs[0]) return fail("wrong start", k, 0);
		for (int i = 0; step_pcs[i + 1]; i++) {
			if (ptrace(PTRACE_SINGLESTEP, child, 0, 0)) return fail("refused", k, i);
			if (stop_sig() != SIGTRAP) return fail("no trap", k, i);
			if (pc_get(child) != step_pcs[i + 1]) return fail("not one instruction", k, i);
		}
		ptrace(PTRACE_CONT, child, 0, 0);
	}
	int st;
	if (waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 7)
		return fail("no exit", ROUNDS, 0);
	puts("OK");
	return 0;
}
#else
int main(void) { puts("OK"); return 0; }   /* no single-step on this arch */
#endif
