// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What a KVM guest leaves of the CPU it ran on: the VMM's ds, es, fs and gs
 * selectors and its gs base are as they were, the GDT has its size, and a
 * program with ports open (ioperm) can still use them on that CPU. A VM exit
 * loads some of these with values of its own and Ranix left them so: every
 * port faulted after a guest had run. The guest is one HLT in real mode.
 * Prints OK, or SKIP where the CPU has no VMX (or is not x86), else FAIL lines. */
#define _GNU_SOURCE
#include <stdio.h>
#if defined(__x86_64__)
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/io.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../include/uapi/kvm.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } } while (0)
#define SEL(r) ({ uint32_t v_; __asm__ volatile("mov %%" #r ", %0" : "=r"(v_)); v_ & 0xffff; })
#define SETSEL(r, v) __asm__ volatile("mov %0, %%" #r :: "r"((uint32_t)(v)))

static sigjmp_buf jb;
static volatile int trying;      /* a fault is an answer; at any other time the test ends */
static void on_segv(int s)
{
	(void)s;
	if (trying) { trying = 0; siglongjmp(jb, 1); }
	static const char m[] = "FAIL SIGSEGV where none belongs: a selector the test sets is not there\n";
	(void)!write(1, m, sizeof m - 1);
	_exit(1);
}

static int port_works(void)
{
	if (sigsetjmp(jb, 1)) return 0;
	trying = 1;
	(void)inb(0x80);
	trying = 0;
	return 1;
}

/* the GDT's limit; -1 where the CPU keeps SGDT from programs (UMIP) */
static int gdt_limit(void)
{
	struct { uint16_t limit; uint64_t base; } __attribute__((packed)) g = { 0, 0 };
	if (sigsetjmp(jb, 1)) return -1;
	trying = 1;
	__asm__ volatile("sgdt %0" : "=m"(g));
	trying = 0;
	return g.limit;
}

static int vcpu, vmrun_len;
static struct kvm_run *run;

static int guest_make(void)
{
	int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) return 0;
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { CHECK(0, "KVM_CREATE_VM: %s", strerror(errno)); return 0; }
	uint8_t *mem = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memset(mem, 0xf4, 4096);                                /* hlt */
	struct kvm_userspace_memory_region m = { .slot = 0, .guest_phys_addr = 0x1000, .memory_size = 4096,
	                                         .userspace_addr = (uintptr_t)mem };
	CHECK(ioctl(vm, KVM_SET_USER_MEMORY_REGION, &m) == 0, "memory slot: %s", strerror(errno));
	vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	vmrun_len = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	run = mmap(NULL, (size_t)vmrun_len, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	struct kvm_sregs s;
	ioctl(vcpu, KVM_GET_SREGS, &s);
	s.cs.base = 0; s.cs.selector = 0;
	ioctl(vcpu, KVM_SET_SREGS, &s);
	return 1;
}

/* one HLT, then back here */
static void guest_run(void)
{
	struct kvm_regs r;
	memset(&r, 0, sizeof r);
	r.rip = 0x1000;
	r.rflags = 2;
	CHECK(ioctl(vcpu, KVM_SET_REGS, &r) == 0, "KVM_SET_REGS: %s", strerror(errno));
	CHECK(ioctl(vcpu, KVM_RUN, 0) == 0 && run->exit_reason == KVM_EXIT_HLT, "KVM_RUN: %s, exit %u",
	      strerror(errno), run->exit_reason);
}

int main(void)
{
	static uint64_t word = 0x600d;
	cpu_set_t one;
	CPU_ZERO(&one);
	CPU_SET(0, &one);
	sched_setaffinity(0, sizeof one, &one);                 /* all of it on one CPU */
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_segv;
	sigaction(SIGSEGV, &sa, NULL);
	int before = gdt_limit();
	if (!guest_make()) { puts(fails ? "FAIL" : "SKIP"); return fails != 0; }

	guest_run();
	CHECK(gdt_limit() == before, "after a guest the GDT's limit is %#x, it was %#x", gdt_limit(), before);

	/* its own ports, and those of a program that runs here next */
	CHECK(ioperm(0x80, 1, 1) == 0, "ioperm: %s", strerror(errno));
	CHECK(port_works(), "port 0x80 faults right after ioperm");
	guest_run();
	CHECK(port_works(), "port 0x80 faults in the VMM after its guest ran");
	pid_t c = fork();
	if (c == 0) {
		for (int i = 0; i < 50; i++) { if (!port_works()) _exit(1); usleep(1000); }
		_exit(0);
	}
	ioperm(0x80, 1, 0);
	int st = 0;
	while (waitpid(c, &st, WNOHANG) == 0) guest_run();
	CHECK(st == 0, "port 0x80 faulted in another program after a guest ran on its CPU");

	syscall(SYS_arch_prctl, 0x1001 /* ARCH_SET_GS */, &word);
	SETSEL(ds, 0x2b);
	SETSEL(es, 0x33);
	guest_run();
	uint32_t ds = SEL(ds), es = SEL(es), gs = SEL(gs);
	uint64_t v = 0;
	__asm__ volatile("mov %%gs:0, %0" : "=r"(v));
	CHECK(ds == 0x2b && es == 0x33 && gs == 0, "after a guest ds %#x es %#x gs %#x, not 0x2b 0x33 0", ds, es, gs);
	CHECK(v == word, "after a guest %%gs:0 reads %#llx", (unsigned long long)v);
	SETSEL(gs, 0x2b);
	guest_run();
	CHECK(SEL(gs) == 0x2b, "after a guest gs %#x, not 0x2b", SEL(gs));
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
#else
int main(void) { puts("SKIP"); return 0; }
#endif
