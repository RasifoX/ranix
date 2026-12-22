// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A child that shares its creator's memory and is given no thread pointer of its
 * own (vfork, posix_spawn, clone without CLONE_SETTLS) runs with the creator's,
 * as it is at the call: also when the program set it itself, which aarch64 and
 * x86_64 with FSGSBASE allow, and the kernel has not looked at it since. With an
 * older one the child's errno was somewhere else, and after an execve that failed
 * it died of the write. OK, or what the child had. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 100
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static char areas[ROUNDS][64] __attribute__((aligned(64)));

/* clone(CLONE_VM | CLONE_VFORK) with tp in the thread pointer. The child exits with 1
 * when it finds another one there. No C runs before the parent has its own back. */
#if defined(__aarch64__)
static int settable(void) { return 1; }
static long clone_with(void *tp)
{
	register long nr __asm__("x8") = SYS_clone, r __asm__("x0") = CLONE_VM | CLONE_VFORK | SIGCHLD;
	register long sp __asm__("x1") = 0, ptid __asm__("x2") = 0, tls __asm__("x3") = 0, ctid __asm__("x4") = 0;
	long own;
	__asm__ volatile(
		"mrs %[own], tpidr_el0\n	msr tpidr_el0, %[tp]\n	svc #0\n	cbnz x0, 1f\n"
		"mrs x0, tpidr_el0\n	cmp x0, %[tp]\n	cset x0, ne\n	mov x8, %[exit]\n	svc #0\n"
		"1:	msr tpidr_el0, %[own]\n"
		: [own] "=&r"(own), "+r"(r), "+r"(nr)
		: [tp] "r"(tp), [exit] "i"(SYS_exit), "r"(sp), "r"(ptid), "r"(tls), "r"(ctid) : "cc", "memory");
	return r;
}
#elif defined(__x86_64__)
static int settable(void) { return (getauxval(AT_HWCAP2) & 2) != 0; }      /* FSGSBASE is on */
static long clone_with(void *tp)
{
	register long ctid __asm__("r10") = 0, tls __asm__("r8") = 0;
	long own, r = SYS_clone;
	__asm__ volatile(
		"rdfsbase %[own]\n	wrfsbase %[tp]\n	syscall\n	test %%rax, %%rax\n	jnz 1f\n"
		"rdfsbase %%rdi\n	cmp %[tp], %%rdi\n	setne %%dil\n	movzbl %%dil, %%edi\n	mov %[exit], %%eax\n	syscall\n"
		"1:	wrfsbase %[own]\n"
		: [own] "=&b"(own), "+a"(r)
		: [tp] "r"(tp), [exit] "i"(SYS_exit), "D"((long)(CLONE_VM | CLONE_VFORK | SIGCHLD)), "S"(0L), "d"(0L), "r"(ctid), "r"(tls)
		: "rcx", "r11", "cc", "memory");
	return r;
}
#else
static int settable(void) { return 0; }                                    /* a system call sets it, or a jump register */
static long clone_with(void *tp) { (void)tp; return -1; }
#endif

int main(void)
{
	int st = 0;
	char *none[] = { NULL };
	pid_t p = vfork();
	if (!p) { execve("/no/such/program", none, none); _exit(errno == ENOENT ? 0 : 1); }
	if (p < 0 || waitpid(p, &st, 0) != p || st) FAIL("an execve that fails in a vfork child: status %#x", (unsigned)st);
	for (int i = 0; settable() && i < ROUNDS; i++) {
		long c = clone_with(areas[i]);
		if (c < 0) FAIL("clone: %ld", c);
		if (waitpid((pid_t)c, &st, 0) != c || st) FAIL("round %d: the child has another thread pointer (status %#x)", i, (unsigned)st);
	}
	puts("OK");
	return 0;
}
