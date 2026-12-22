// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* ioperm(2) on a CPU that has just run a KVM guest. VT-x loads the host's task
 * register with the limit 0x67 when a guest exits, and the I/O permission bitmap
 * lies past it: a port opened with ioperm faulted (SIGSEGV) on that CPU from
 * then on, whichever task asked. On one CPU: a port works, a guest runs one HLT,
 * the port still works, for this task and for one that opens it only then.
 * Prints OK, SKIP without /dev/kvm (or not on x86-64), else FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../include/uapi/kvm.h"

#if defined(__x86_64__)
#include <sys/io.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static sigjmp_buf jb;
static void on_segv(int s) { (void)s; siglongjmp(jb, 1); }

/* 1 if inb(port) ran, 0 if it faulted */
static int can_read(unsigned short port)
{
	if (sigsetjmp(jb, 1)) return 0;
	volatile unsigned char v = inb(port);
	(void)v;
	return 1;
}

/* A vcpu in real mode at 0x1000 that halts at once. 0 when it did. */
static int run_guest(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) return -1;
	uint8_t *mem = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) return -2;
	mem[0] = 0xf4;   /* hlt */
	struct kvm_userspace_memory_region r = { .slot = 0, .guest_phys_addr = 0x1000, .memory_size = 0x1000,
	                                         .userspace_addr = (uintptr_t)mem };
	if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r)) return -3;
	int cpu = ioctl(vm, KVM_CREATE_VCPU, 0), len = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	if (cpu < 0 || len <= 0) return -4;
	struct kvm_run *run = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, cpu, 0);
	if (run == MAP_FAILED) return -5;
	struct kvm_sregs s;
	if (ioctl(cpu, KVM_GET_SREGS, &s)) return -6;
	s.cs.base = 0; s.cs.selector = 0;
	struct kvm_regs g = { .rip = 0x1000, .rflags = 2 };
	if (ioctl(cpu, KVM_SET_SREGS, &s) || ioctl(cpu, KVM_SET_REGS, &g)) return -7;
	if (ioctl(cpu, KVM_RUN, 0)) return -8;
	int ok = run->exit_reason == KVM_EXIT_HLT;
	munmap(run, len); munmap(mem, 0x2000);
	close(cpu); close(vm);
	return ok ? 0 : -9;
}

int main(void)
{
	int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) { puts("SKIP"); return 0; }
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_segv;
	sigaction(SIGSEGV, &sa, NULL);
	cpu_set_t one;
	CPU_ZERO(&one);
	CPU_SET(0, &one);
	CHECK(sched_setaffinity(0, sizeof one, &one) == 0, "affinity: %s", strerror(errno));

	CHECK(ioperm(0x80, 1, 1) == 0, "ioperm: %s", strerror(errno));
	CHECK(can_read(0x80), "port 0x80 faulted before any guest ran");
	int r = run_guest(kvm);
	CHECK(r == 0, "the guest did not run to its HLT (step %d, %s)", -r, strerror(errno));
	usleep(1000);   /* switched out and in again: the bitmap is loaded anew */
	CHECK(can_read(0x80), "port 0x80 faulted after a guest ran on this CPU");
	CHECK(!can_read(0x81), "port 0x81 was readable though only 0x80 was opened");
	pid_t c = fork();
	if (c == 0) _exit(ioperm(0x81, 1, 1) == 0 && can_read(0x81) && can_read(0x80) ? 0 : 1);
	int ws = 0;
	waitpid(c, &ws, 0);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "a port opened after the guest ran faulted");
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
#else
int main(void) { puts("SKIP"); return 0; }
#endif
