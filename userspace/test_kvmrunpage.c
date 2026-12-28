/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kvm_run page is shared: a VMM thread may write in it while a vcpu runs.
 * A real-mode guest stores to device memory with REP STOSB for ever, another
 * thread keeps writing the length field of the last exit. Every KVM_RUN still
 * ends with KVM_EXIT_MMIO at the guest's next address (Documentation/virt/kvm/
 * api.rst). Prints OK, or SKIP without KVM, else FAIL lines. */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "../include/uapi/kvm.h"

static struct kvm_run *run;
static volatile int stop;

static void *scribble(void *a)
{
	(void)a;
	while (!stop) *(volatile uint32_t *)&run->mmio.len = 2048;
	return NULL;
}

int main(void)
{
	/* mov $0x2000,%ax; mov %ax,%es; 1: xor %di,%di; mov $256,%cx; mov $0x5a,%al; cld; rep stosb; jmp 1b */
	static const uint8_t code[] = { 0xb8, 0x00, 0x20, 0x8e, 0xc0, 0x31, 0xff, 0xb9, 0x00, 0x01, 0xb0, 0x5a, 0xfc, 0xf3, 0xaa, 0xeb, 0xf4 };
	int k = open("/dev/kvm", O_RDWR);
	int vm = k < 0 ? -1 : ioctl(k, KVM_CREATE_VM, 0);
	if (vm < 0) { puts("SKIP no KVM"); return 0; }
	uint8_t *ram = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	memcpy(ram + 0x1000, code, sizeof(code));
	struct kvm_userspace_memory_region m = { .guest_phys_addr = 0, .memory_size = 0x4000, .userspace_addr = (uint64_t)(uintptr_t)ram };
	int vc = -1;
	if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &m) || (vc = ioctl(vm, KVM_CREATE_VCPU, 0)) < 0) { puts("FAIL vm"); return 1; }
	run = mmap(NULL, (size_t)ioctl(k, KVM_GET_VCPU_MMAP_SIZE, 0), PROT_READ | PROT_WRITE, MAP_SHARED, vc, 0);
	struct kvm_sregs s;
	struct kvm_regs r = { .rip = 0x1000, .rflags = 2, .rsp = 0x3000 };
	ioctl(vc, KVM_GET_SREGS, &s);
	s.cs.base = 0; s.cs.selector = 0;
	if (ioctl(vc, KVM_SET_SREGS, &s) || ioctl(vc, KVM_SET_REGS, &r)) { puts("FAIL regs"); return 1; }
	pthread_t t;
	pthread_create(&t, NULL, scribble, NULL);
	int fails = 0;
	for (uint32_t i = 0; i < 200000 && !fails; i++) {
		int e = ioctl(vc, KVM_RUN, 0);
		if (e || run->exit_reason != KVM_EXIT_MMIO || run->mmio.phys_addr != 0x20000 + (i & 255) || run->mmio.data[0] != 0x5a) {
			printf("FAIL run %u: %d, exit %u at %llx\n", i, e, run->exit_reason, (unsigned long long)run->mmio.phys_addr);
			fails++;
		}
	}
	stop = 1;
	pthread_join(t, NULL);
	if (!fails) puts("OK");
	return fails;
}
