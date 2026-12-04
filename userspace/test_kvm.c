/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/kvm (arch/x86_64/kvm.c, vmx.c): a real-mode guest through the KVM ioctls.
 *
 * The guest is 16-bit code at guest-physical 0x1000. It writes a string to
 * port 0x3f8 a byte at a time, reads a byte from port 0x40 (this program
 * answers 'K'), stores it plus one at 0x5000 and sends it to port 0x41, then
 * halts. That covers VM and vcpu creation, a memory slot reached through EPT
 * (code page, data page), OUT and IN exits through the mmapped kvm_run, and
 * HLT. Then the refusals: the device's mode and group, a user outside the kvm
 * group, a second VM type, slot and vcpu errors, an unknown ioctl, a vcpu run
 * from another address space, immediate_exit.
 *
 * A second guest covers what a VMM such as QEMU needs: CPUID from the table
 * KVM_SET_CPUID2 gave, RDMSR/WRMSR against KVM_GET/SET_MSRS, a store, a load and
 * an OR to device memory (KVM_EXIT_MMIO; the OR as its load, then its store), a
 * port write an
 * ioeventfd takes without an exit, REP OUTS forwards and backwards and REP INS,
 * and an interrupt injected with
 * KVM_INTERRUPT after HLT, served by the guest's real-mode handler. Also
 * KVM_GET_SUPPORTED_CPUID, the MSR index list, the FPU, XCR0 and vcpu
 * events round trips.
 *
 * A third VM has its local APICs in the kernel (KVM_CAP_SPLIT_IRQCHIP), moved
 * to 0xF0000 so real-mode code reaches them: OR, TEST and ADD-from on an APIC
 * register (read-modify-writes done in the kernel), the APIC timer wakes a HLT, an MSI
 * from KVM_SIGNAL_MSI and one from an irqfd are taken, an INIT level de-assert
 * sent to everyone leaves the sender running, and INIT then SIPI start the
 * second vcpu (waiting in KVM_RUN on its own thread) at the SIPI's page.
 *
 * A fourth VM logs its memory's dirty pages (KVM_MEM_LOG_DIRTY_PAGES, as QEMU
 * does for VGA): the pages the guest wrote, not the one it only read, and after
 * KVM_GET_DIRTY_LOG only the pages written since.
 *
 * A fifth VM stores into device memory with REP STOSW forwards and REP STOSB
 * backwards (a VGA BIOS clears its text screen so), then copies two bytes from
 * RAM into it with REP MOVSB (as it loads a font): one MMIO write per element,
 * SI, DI and CX as the CPU leaves them; and TESTB of a device byte (a driver
 * polling a status bit), whose flags the guest then reads.
 *
 * A sixth VM turns kvm-clock on (MSR_KVM_SYSTEM_TIME_NEW): its pvclock page
 * holds an even version, a TSC-to-ns factor and the stable flag.
 *
 * A seventh VM takes its 8259's interrupts through KVM_INTERRUPT with the
 * APICs in the kernel (QEMU's split irqchip, where the PIC is the VMM's). A
 * KVM_RUN that a signal ends while the guest halts with IF set must report it
 * ready for an interrupt (if_flag, ready_for_interrupt_injection as they are
 * now, as Linux reports them on every return): QEMU then injects with
 * KVM_INTERRUPT. With the values of the exit before it, QEMU asked for an
 * interrupt window instead, which a halted vcpu never opens, and the PIC
 * interrupt (a virtio NIC on a legacy line) waited for ever on an idle guest.
 *
 * An eighth VM reads a byte of its memory and reports it at a port. The VMM
 * forks, then changes that byte (as QEMU's DMA writes guest RAM after
 * libslirp forked a guestfwd command): the guest must see the change. The
 * fork made the page copy-on-write, the VMM's write gave the VMM a new page,
 * and the guest kept reading the old one through EPT. Then once more with
 * the memory MADV_DONTFORK, as QEMU marks it.
 *
 * A ninth vcpu spins in the guest on its own thread; a signal to that thread
 * must end its KVM_RUN (EINTR) at once, as QEMU kicks a vcpu to inject an
 * interrupt: the signal had waited for the host CPU's next tick, 1 ms, and a
 * guest's 1000 Hz timer lost ticks. Median under 200 us.
 *
 * A tenth VM's two vcpus get TSC 0 from userspace 20 ms apart, as QEMU sets
 * them at reset: they must read one TSC (Linux kvm_synchronize_tsc), not two
 * 20 ms apart. Apart, a guest's monotonic clock went backwards between CPUs.
 *
 * Prints OK, or SKIP where the CPU has no VMX (or is not x86), else FAIL lines. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/eventfd.h>
#include <pthread.h>
#include <grp.h>
#include <stdlib.h>
#include <signal.h>
#include <time.h>
#include "../include/uapi/kvm.h"

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

#if defined(__x86_64__)
#include <cpuid.h>

extern const unsigned char guest16_start[], guest16_hlt_end[], guest16_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guest16_start, guest16_hlt_end, guest16_end\n"
	"guest16_start:\n"
	".code16\n"
	"	mov $0x3f8, %dx\n"
	"	mov $(0x1000 + guest16_msg - guest16_start), %si\n"
	"1:	lodsb\n"
	"	test %al, %al\n"
	"	jz 2f\n"
	"	out %al, %dx\n"
	"	jmp 1b\n"
	"2:	in $0x40, %al\n"
	"	inc %al\n"
	"	movb %al, 0x5000\n"
	"	out %al, $0x41\n"
	"	hlt\n"
	"guest16_hlt_end:\n"
	"guest16_msg: .asciz \"Ranix KVM\\n\"\n"
	".code64\n"
	"guest16_end:\n"
	".popsection\n");

/* The second guest, also at 0x1000, in 16-bit code with 32-bit registers. */
extern const unsigned char guest2_start[], guest2_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guest2_start, guest2_end\n"
	"guest2_start:\n"
	".code16\n"
	"	xor %eax, %eax\n"
	"	cpuid\n"                         /* leaf 0 from the vcpu's table */
	"	mov %bl, %al\n"
	"	out %al, $0x10\n"
	"	mov $0xC0000081, %ecx\n"         /* STAR, set by userspace */
	"	rdmsr\n"
	"	mov %dl, %al\n"                  /* STAR bits 39:32 */
	"	out %al, $0x11\n"
	"	mov $0xC0000082, %ecx\n"         /* LSTAR, read back by userspace */
	"	mov $0x66554433, %eax\n"
	"	mov $0xFFFF8877, %edx\n"         /* canonical, or WRMSR would #GP */
	"	wrmsr\n"
	"	mov $0x2000, %ax\n"              /* DS at 0x20000: no memory slot there */
	"	mov %ax, %ds\n"
	"	movb $0x5A, 0x10\n"              /* MMIO store, immediate */
	"	mov 0x20, %bx\n"                 /* MMIO load, 16 bits */
	"	orw $0x101, 0x30\n"              /* MMIO read-modify-write: load, then store */
	"	xor %ax, %ax\n"
	"	mov %ax, %ds\n"
	"	mov %bx, %ax\n"
	"	out %ax, $0x12\n"
	"	cld\n"                           /* string port I/O, one exit each */
	"	mov $0x16, %dx\n"
	"	mov $(0x1000 + g2_msg - guest2_start), %si\n"
	"	mov $5, %cx\n"
	"	rep outsb\n"                     /* \"Ranix\", forwards */
	"	std\n"
	"	mov $(0x1000 + g2_msg + 7 - guest2_start), %si\n"
	"	mov $3, %cx\n"
	"	rep outsb\n"                     /* \"KVM\" from its end: M, V, K */
	"	cld\n"
	"	mov $0x17, %dx\n"
	"	mov $0x3000, %di\n"
	"	mov $4, %cx\n"
	"	rep insb\n"                      /* four bytes from userspace to 0x3000 */
	"	out %al, $0x50\n"                /* the ioeventfd's port */
	"	sti\n"
	"	hlt\n"                           /* userspace injects vector 0x20 here */
	"	cli\n"
	"	hlt\n"
	"g2_msg: .ascii \"RanixKVM\"\n"
	".org guest2_start + 0x800\n"        /* 0x1800: the handler of vector 0x20 */
	"	mov $0x77, %al\n"
	"	out %al, $0x14\n"
	"	iret\n"
	".code64\n"
	"guest2_end:\n"
	".popsection\n");

/* The APIC guest: vcpu 0 at 0x1000 with DS on the APIC page (0xF0000), vcpu 1
 * started by SIPI vector 2 at 0x2000. Handlers at 0x1800 (timer, vector
 * 0x30), 0x1820 (MSI, 0x31), 0x1840 (irqfd, 0x35). */
extern const unsigned char guest3_start[], guest3_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guest3_start, guest3_end\n"
	"guest3_start:\n"
	".code16\n"
	"	mov $0xF000, %ax\n"
	"	mov %ax, %ds\n"
	"	movl $0xFF, 0xF0\n"              /* SVR: spurious vector 0xFF, */
	"	orl $0x100, 0xF0\n"              /* on, as a read-modify-write */
	"	testl $0x100, 0xF0\n"            /* and its flags */
	"	jnz 1f\n"
	"	out %al, $0x3F\n"                /* (TEST said zero) */
	"1:	xor %ebx, %ebx\n"
	"	addl 0xF0, %ebx\n"               /* an APIC register as an ALU source */
	"	cmp $0x1FF, %ebx\n"
	"	je 2f\n"
	"	out %al, $0x3E\n"                /* (ADD did not load SVR) */
	"2:\n"
	"	movl $0xB, 0x3E0\n"              /* divide by 1 */
	"	movl $0x30, 0x320\n"             /* timer: vector 0x30, one-shot */
	"	movl $200000, 0x380\n"           /* 200 us */
	"	sti\n"                           /* STI; HLT: nothing is taken between them */
	"	hlt\n"                           /* the timer ends it */
	"	cli\n"
	"	out %al, $0x31\n"                /* userspace sends an MSI here */
	"	sti\n"
	"	hlt\n"
	"	cli\n"
	"	out %al, $0x34\n"                /* userspace signals the irqfd here */
	"	sti\n"
	"	hlt\n"
	"	movl $0x88500, 0x300\n"          /* INIT level de-assert to all, self too */
	"	out %al, $0x36\n"                /* still here: it did not reset us */
	"	movl $0x01000000, 0x310\n"       /* APIC ID 1 */
	"	movl $0x4500, 0x300\n"           /* INIT */
	"	movl $0x4602, 0x300\n"           /* SIPI, vector 2: 0x2000 */
	"	out %al, $0x37\n"
	".org guest3_start + 0x800\n"
	"	mov $0x30, %al\n"
	"	out %al, $0x30\n"
	"	movl $0, 0xB0\n"                 /* EOI */
	"	iret\n"
	".org guest3_start + 0x820\n"
	"	mov $0x33, %al\n"
	"	out %al, $0x33\n"
	"	movl $0, 0xB0\n"
	"	iret\n"
	".org guest3_start + 0x840\n"
	"	mov $0x35, %al\n"
	"	out %al, $0x35\n"
	"	movl $0, 0xB0\n"
	"	iret\n"
	".org guest3_start + 0x1000\n"       /* 0x2000: vcpu 1 */
	"	mov $0x41, %al\n"
	"	out %al, $0x40\n"
	"	cli\n"
	"	hlt\n"
	".code64\n"
	"guest3_end:\n"
	".popsection\n");

/* The x2APIC guest (real mode; RDMSR and WRMSR work there): into x2APIC mode
 * through IA32_APIC_BASE, its ID from MSR 0x802, the timer through MSRs, a
 * SELF_IPI, INIT and SIPI to vcpu 1 with one ICR write, and a #GP for ICR2,
 * which x2APIC does not have. Handlers: 0x1800 timer (0x30), 0x1820 self IPI
 * (0x31), 0x1860 #GP (13: steps over the 2-byte WRMSR). */
extern const unsigned char guestx2_start[], guestx2_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guestx2_start, guestx2_end\n"
	"guestx2_start:\n"
	".code16\n"
	"	mov $0x1B, %ecx\n"
	"	rdmsr\n"
	"	or $0xC00, %eax\n"               /* enabled, x2APIC */
	"	wrmsr\n"
	"	mov $0x802, %ecx\n"              /* ID */
	"	rdmsr\n"
	"	out %al, $0x50\n"                /* userspace checks it is 0 */
	"	mov $0x80F, %ecx\n"              /* SVR: on, spurious 0xFF */
	"	mov $0x1FF, %eax\n"
	"	xor %edx, %edx\n"
	"	wrmsr\n"
	"	mov $0x83E, %ecx\n"              /* divide by 1 */
	"	mov $0xB, %eax\n"
	"	wrmsr\n"
	"	mov $0x832, %ecx\n"              /* timer: vector 0x30, one-shot */
	"	mov $0x30, %eax\n"
	"	wrmsr\n"
	"	mov $0x838, %ecx\n"              /* 200 us */
	"	mov $200000, %eax\n"
	"	wrmsr\n"
	"	sti\n"
	"	hlt\n"
	"	cli\n"
	"	mov $0x832, %ecx\n"              /* timer: TSC-deadline mode, vector 0x30 */
	"	mov $0x40030, %eax\n"
	"	xor %edx, %edx\n"
	"	wrmsr\n"
	"	rdtsc\n"
	"	add $200000, %eax\n"             /* 200k TSC counts from now */
	"	adc $0, %edx\n"
	"	mov $0x6E0, %ecx\n"
	"	wrmsr\n"
	"	sti\n"
	"	hlt\n"
	"	cli\n"
	"	mov $0x6E0, %ecx\n"              /* reads 0 once it fired */
	"	rdmsr\n"
	"	or %edx, %eax\n"
	"	out %al, $0x51\n"
	"	mov $0x83F, %ecx\n"              /* SELF_IPI, vector 0x31 */
	"	mov $0x31, %eax\n"
	"	wrmsr\n"
	"	sti\n"
	"	nop\n"
	"	cli\n"
	"	mov $0x831, %ecx\n"              /* ICR2: gone in x2APIC, a #GP */
	"	xor %eax, %eax\n"
	"	wrmsr\n"
	"	mov $0x830, %ecx\n"              /* ICR: destination 1 in EDX */
	"	mov $1, %edx\n"
	"	mov $0x4500, %eax\n"             /* INIT */
	"	wrmsr\n"
	"	mov $0x4602, %eax\n"             /* SIPI, vector 2: 0x2000 */
	"	wrmsr\n"
	"	out %al, $0x37\n"
	".org guestx2_start + 0x800\n"
	"	mov $0x30, %al\n"
	"	out %al, $0x30\n"
	"	mov $0x80B, %ecx\n"              /* EOI */
	"	xor %eax, %eax\n"
	"	xor %edx, %edx\n"
	"	wrmsr\n"
	"	iret\n"
	".org guestx2_start + 0x820\n"
	"	mov $0x33, %al\n"
	"	out %al, $0x33\n"
	"	mov $0x80B, %ecx\n"
	"	xor %eax, %eax\n"
	"	xor %edx, %edx\n"
	"	wrmsr\n"
	"	iret\n"
	".org guestx2_start + 0x860\n"
	"	mov $0x3D, %al\n"
	"	out %al, $0x3D\n"
	"	mov %sp, %bp\n"
	"	addw $2, (%bp)\n"                /* past the WRMSR or RDMSR */
	"	iret\n"
	".org guestx2_start + 0x1000\n"       /* 0x2000: vcpu 1 */
	"	mov $0x41, %al\n"
	"	out %al, $0x40\n"
	"	cli\n"
	"	hlt\n"
	".code64\n"
	"guestx2_end:\n"
	".popsection\n");

/* Seventh guest, real mode, APIC at 0xF0000: LVT0 takes the PIC (ExtINT), then
 * STI; HLT. 0x1800: the PIC interrupt's handler (vector 0x20). */
extern const unsigned char guest4_start[], guest4_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guest4_start, guest4_end\n"
	"guest4_start:\n"
	".code16\n"
	"	mov $0xF000, %ax\n"
	"	mov %ax, %ds\n"
	"	movl $0x1FF, 0xF0\n"             /* SVR: on */
	"	movl $0x700, 0x350\n"            /* LVT0: ExtINT, unmasked */
	"	out %al, $0x50\n"
	"	sti\n"
	"	hlt\n"                           /* a signal ends KVM_RUN here; the interrupt the halt */
	"	cli\n"
	"	out %al, $0x53\n"
	"	hlt\n"
	".org guest4_start + 0x800\n"
	"	out %al, $0x52\n"
	"	iret\n"
	".code64\n"
	"guest4_end:\n"
	".popsection\n");

/* Eighth guest, real mode: report the byte at 0x5000 at port 0x60, for ever. */
extern const unsigned char guest5_start[], guest5_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guest5_start, guest5_end\n"
	"guest5_start:\n"
	".code16\n"
	"	xor %ax, %ax\n"
	"	mov %ax, %ds\n"
	"1:	mov 0x5000, %al\n"
	"	out %al, $0x60\n"
	"	jmp 1b\n"
	".code64\n"
	"guest5_end:\n"
	".popsection\n");

#define MEM_SIZE 0x10000

static int has_vmx(void)
{
	unsigned a, b, c, d;
	if (!__get_cpuid(1, &a, &b, &c, &d)) return 0;
	return (c >> 5) & 1;
}

/* the device node: 0660 root:kvm (34), and a user outside the group is refused */
static void check_node(void)
{
	struct stat st;
	if (stat("/dev/kvm", &st) != 0) { FAIL("stat /dev/kvm: %s", strerror(errno)); return; }
	if ((st.st_mode & 07777) != 0660 || st.st_uid != 0 || st.st_gid != 34)
		FAIL("/dev/kvm mode %o uid %d gid %d", st.st_mode & 07777, (int)st.st_uid, (int)st.st_gid);
	pid_t pid = fork();
	if (pid == 0) {
		gid_t none[1] = { 1000 };
		if (setgroups(1, none) || setgid(1000) || setuid(1000)) _exit(2);
		int fd = open("/dev/kvm", O_RDWR);
		_exit(fd < 0 && errno == EACCES ? 0 : 1);
	}
	int st2 = 0;
	waitpid(pid, &st2, 0);
	if (!WIFEXITED(st2) || WEXITSTATUS(st2) != 0) FAIL("uid 1000 opened /dev/kvm (status %d)", st2);
}

static int set_slot(int vm, uint32_t slot, uint64_t gpa, uint64_t size, void *hva)
{
	struct kvm_userspace_memory_region r = {
		.slot = slot, .guest_phys_addr = gpa, .memory_size = size,
		.userspace_addr = (uint64_t)(uintptr_t)hva,
	};
	return ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r);
}

static void expect_errno(const char *what, int r, int err)
{
	if (r != -1 || errno != err) FAIL("%s: got %d errno %d, want errno %d", what, r, errno, err);
}

/* KVM_RUN until HLT, playing the two ports */
static void run_guest(int vcpu, struct kvm_run *run, char *out, size_t cap, int *port41)
{
	size_t n = 0;
	for (int i = 0; i < 1000; i++) {
		if (ioctl(vcpu, KVM_RUN, 0) != 0) { FAIL("KVM_RUN: %s", strerror(errno)); return; }
		uint8_t *data = (uint8_t *)run + run->io.data_offset;
		switch (run->exit_reason) {
		case KVM_EXIT_IO:
			if (run->io.size != 1 || run->io.count != 1) {
				FAIL("io size %d count %u", run->io.size, run->io.count);
				return;
			}
			if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == 0x3f8) {
				if (n + 1 < cap) out[n++] = (char)data[0];
			} else if (run->io.direction == KVM_EXIT_IO_IN && run->io.port == 0x40) {
				data[0] = 'K';
			} else if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == 0x41) {
				*port41 = data[0];
			} else {
				FAIL("io dir %d port 0x%x", run->io.direction, run->io.port);
				return;
			}
			break;
		case KVM_EXIT_HLT:
			out[n] = 0;
			return;
		default:
			FAIL("exit reason %u (hw 0x%llx, internal %u %llx %llx)", run->exit_reason,
			     (unsigned long long)run->fail_entry.hardware_entry_failure_reason,
			     run->internal.suberror, (unsigned long long)run->internal.data[0],
			     (unsigned long long)run->internal.data[1]);
			return;
		}
	}
	FAIL("no HLT after 1000 exits");
}

static void test_guest(int kvm)
{
	expect_errno("KVM_CREATE_VM type 1", ioctl(kvm, KVM_CREATE_VM, 1), EINVAL);
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("KVM_CREATE_VM: %s", strerror(errno)); return; }
	if (!(fcntl(vm, F_GETFD) & FD_CLOEXEC)) FAIL("VM fd without close-on-exec");
	if (ioctl(vm, KVM_CHECK_EXTENSION, KVM_CAP_USER_MEMORY) != 1) FAIL("KVM_CAP_USER_MEMORY");

	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { FAIL("mmap guest memory"); return; }
	memcpy(mem + 0x1000, guest16_start, (size_t)(guest16_end - guest16_start));
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("slot 0: %s", strerror(errno));
	expect_errno("overlapping slot", set_slot(vm, 1, 0x8000, 0x1000, mem), EEXIST);
	expect_errno("unaligned slot", set_slot(vm, 1, 0x20000, 0x800, mem), EINVAL);
	expect_errno("slot number past the end", set_slot(vm, 4096, 0x20000, 0x1000, mem), EINVAL);

	int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	if (vcpu < 0) { FAIL("KVM_CREATE_VCPU: %s", strerror(errno)); return; }
	expect_errno("second vcpu 0", ioctl(vm, KVM_CREATE_VCPU, 0), EEXIST);
	expect_errno("unknown vcpu ioctl", ioctl(vcpu, KVM_IO(0xFF), 0), ENOTTY);
	int msz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	if (msz < (int)sizeof(struct kvm_run)) { FAIL("mmap size %d", msz); return; }
	struct kvm_run *run = mmap(NULL, (size_t)msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED) { FAIL("mmap kvm_run: %s", strerror(errno)); return; }

	struct kvm_sregs sregs;
	if (ioctl(vcpu, KVM_GET_SREGS, &sregs) != 0) { FAIL("KVM_GET_SREGS: %s", strerror(errno)); return; }
	if (sregs.cs.selector != 0xF000 || sregs.cs.base != 0xFFFF0000 || sregs.cr0 != 0x60000010)
		FAIL("reset state cs %x base %llx cr0 %llx", sregs.cs.selector,
		     (unsigned long long)sregs.cs.base, (unsigned long long)sregs.cr0);
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	if (ioctl(vcpu, KVM_SET_SREGS, &sregs) != 0) FAIL("KVM_SET_SREGS: %s", strerror(errno));
	struct kvm_regs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000;
	regs.rflags = 0x2;
	if (ioctl(vcpu, KVM_SET_REGS, &regs) != 0) FAIL("KVM_SET_REGS: %s", strerror(errno));

	run->immediate_exit = 1;
	expect_errno("immediate_exit", ioctl(vcpu, KVM_RUN, 0), EINTR);
	run->immediate_exit = 0;

	/* another address space may not run it */
	pid_t pid = fork();
	if (pid == 0) _exit(ioctl(vcpu, KVM_RUN, 0) == -1 && errno == EIO ? 0 : 1);
	int st = 0;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) FAIL("KVM_RUN from a forked child was not EIO");

	char out[64];
	int port41 = -1;
	run_guest(vcpu, run, out, sizeof(out), &port41);
	if (strcmp(out, "Ranix KVM\n") != 0) FAIL("guest wrote '%s'", out);
	if (port41 != 'L') FAIL("port 0x41 got %d", port41);
	if (mem[0x5000] != 'L') FAIL("guest memory at 0x5000 is %d", mem[0x5000]);
	if (ioctl(vcpu, KVM_GET_REGS, &regs) != 0) FAIL("KVM_GET_REGS: %s", strerror(errno));
	uint64_t want_rip = 0x1000 + (uint64_t)(guest16_hlt_end - guest16_start);
	if (regs.rip != want_rip) FAIL("rip after HLT %llx, want %llx",
	                               (unsigned long long)regs.rip, (unsigned long long)want_rip);
	if ((regs.rax & 0xFF) != 'L') FAIL("al after the guest %llx", (unsigned long long)regs.rax);

	munmap(run, (size_t)msz);
	close(vcpu);
	close(vm);
	munmap(mem, MEM_SIZE);
}

/* The dirty-log guest, at 0x1000: writes pages 5 and 7, reads page 6, stops at
 * port 0x42, writes page 7 again, halts. */
extern const unsigned char guestd_start[], guestd_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guestd_start, guestd_end\n"
	"guestd_start:\n"
	".code16\n"
	"	movb $1, 0x5000\n"
	"	movb $2, 0x7000\n"
	"	mov 0x6000, %al\n"
	"	out %al, $0x42\n"
	"	movb $3, 0x7000\n"
	"	hlt\n"
	".code64\n"
	"guestd_end:\n"
	".popsection\n");

static uint64_t dirty_bits(int vm, uint32_t slot)
{
	uint64_t bits[1] = { ~0ULL };
	struct kvm_dirty_log d = { .slot = slot, .dirty_bitmap = (uint64_t)(uintptr_t)bits };
	if (ioctl(vm, KVM_GET_DIRTY_LOG, &d) != 0) { FAIL("KVM_GET_DIRTY_LOG: %s", strerror(errno)); return ~0ULL; }
	return bits[0];
}

static void test_dirty_log(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("dirty: KVM_CREATE_VM: %s", strerror(errno)); return; }
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { FAIL("dirty: mmap"); close(vm); return; }
	memcpy(mem + 0x1000, guestd_start, (size_t)(guestd_end - guestd_start));
	struct kvm_userspace_memory_region r = {
		.slot = 0, .flags = KVM_MEM_LOG_DIRTY_PAGES, .guest_phys_addr = 0, .memory_size = 0x10000,
		.userspace_addr = (uint64_t)(uintptr_t)mem,
	};
	if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r) != 0) { FAIL("dirty: logged slot: %s", strerror(errno)); goto out; }
	int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	int msz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *run = vcpu < 0 ? MAP_FAILED : mmap(NULL, (size_t)msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED) { FAIL("dirty: vcpu"); goto out; }
	struct kvm_sregs sregs;
	ioctl(vcpu, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0; sregs.cs.base = 0;
	ioctl(vcpu, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs; memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000; regs.rflags = 0x2;
	ioctl(vcpu, KVM_SET_REGS, &regs);

	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_IO || run->io.port != 0x42)
		{ FAIL("dirty: first run exit %u", run->exit_reason); goto out2; }
	uint64_t b = dirty_bits(vm, 0);
	if (b != ((1ULL << 5) | (1ULL << 7))) FAIL("dirty: after the first run %llx, want pages 5 and 7 (a0)", (unsigned long long)b);
	b = dirty_bits(vm, 0);
	if (b != 0) FAIL("dirty: a second read %llx, want none", (unsigned long long)b);
	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_HLT)
		{ FAIL("dirty: second run exit %u", run->exit_reason); goto out2; }
	b = dirty_bits(vm, 0);
	if (b != (1ULL << 7)) FAIL("dirty: after the write again %llx, want page 7 (80)", (unsigned long long)b);
	if (mem[0x5000] != 1 || mem[0x7000] != 3) FAIL("dirty: memory %d %d, want 1 3", mem[0x5000], mem[0x7000]);
	struct kvm_dirty_log nolog = { .slot = 1, .dirty_bitmap = (uint64_t)(uintptr_t)&b };
	expect_errno("dirty log of a slot without logging", ioctl(vm, KVM_GET_DIRTY_LOG, &nolog), ENOENT);
out2:
	munmap(run, (size_t)msz);
	close(vcpu);
out:
	close(vm);
	munmap(mem, MEM_SIZE);
}

/* Read-only memory (KVM_MEM_READONLY, KVM_CAP_READONLY_MEM), what QEMU needs
 * for a UEFI firmware's flash (-drive if=pflash): a slot at 0x20000 the guest
 * reads at full speed but whose writes exit as MMIO writes, the memory left as
 * it was. Before, the flag was refused and QEMU would not start OVMF under KVM.
 * The guest at 0x1000: DS 0x2000; read DS:0 (0xAB) out 0x44; store 0x5A to
 * DS:0; read DS:0 again out 0x45; hlt. */
extern const unsigned char guestro_start[], guestro_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guestro_start, guestro_end\n"
	"guestro_start:\n"
	".code16\n"
	"	mov $0x2000, %ax\n"
	"	mov %ax, %ds\n"
	"	mov 0x0, %al\n"
	"	out %al, $0x44\n"
	"	movb $0x5a, 0x0\n"
	"	mov 0x0, %al\n"
	"	out %al, $0x45\n"
	"	hlt\n"
	".code64\n"
	"guestro_end:\n"
	".popsection\n");

#ifndef KVM_CAP_READONLY_MEM
#define KVM_CAP_READONLY_MEM 81
#endif

static void test_romem(int kvm)
{
	if (ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_READONLY_MEM) != 1) { FAIL("romem: KVM_CAP_READONLY_MEM not offered"); return; }
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("romem: KVM_CREATE_VM: %s", strerror(errno)); return; }
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint8_t *rom = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED || rom == MAP_FAILED) { FAIL("romem: mmap"); close(vm); return; }
	memcpy(mem + 0x1000, guestro_start, (size_t)(guestro_end - guestro_start));
	memset(rom, 0xAB, 0x1000);
	int vcpu = -1, msz = 0;
	struct kvm_run *run = MAP_FAILED;
	struct kvm_userspace_memory_region ro = {
		.slot = 1, .flags = KVM_MEM_READONLY, .guest_phys_addr = 0x20000, .memory_size = 0x1000,
		.userspace_addr = (uint64_t)(uintptr_t)rom,
	};
	if (set_slot(vm, 0, 0, 0x10000, mem) != 0) { FAIL("romem: RAM slot: %s", strerror(errno)); goto out; }
	if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &ro) != 0) { FAIL("romem: read-only slot: %s", strerror(errno)); goto out; }
	vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	msz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	run = vcpu < 0 ? MAP_FAILED : mmap(NULL, (size_t)msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED) { FAIL("romem: vcpu"); goto out; }
	struct kvm_sregs sregs;
	ioctl(vcpu, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0; sregs.cs.base = 0;
	ioctl(vcpu, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs; memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000; regs.rflags = 0x2;
	ioctl(vcpu, KVM_SET_REGS, &regs);
	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_IO || run->io.port != 0x44 ||
	    ((uint8_t *)run)[run->io.data_offset] != 0xAB)
		{ FAIL("romem: the read: exit %u port %x, want out 0x44 of 0xab", run->exit_reason, run->io.port); goto out; }
	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_MMIO || !run->mmio.is_write ||
	    run->mmio.phys_addr != 0x20000 || run->mmio.len != 1 || run->mmio.data[0] != 0x5A)
		{ FAIL("romem: the store: exit %u, want an MMIO write of 0x5a at 0x20000", run->exit_reason); goto out; }
	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_IO || run->io.port != 0x45 ||
	    ((uint8_t *)run)[run->io.data_offset] != 0xAB)
		{ FAIL("romem: the read after the store: exit %u, want out 0x45 of 0xab", run->exit_reason); goto out; }
	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_HLT) FAIL("romem: end exit %u", run->exit_reason);
	if (rom[0] != 0xAB) FAIL("romem: the read-only page changed to %02x", rom[0]);
out:
	if (run != MAP_FAILED) munmap(run, (size_t)msz);
	if (vcpu >= 0) close(vcpu);
	close(vm);
	munmap(mem, MEM_SIZE);
	munmap(rom, 0x1000);
}

/* The STOS guest, at 0x1000: ES at 0x20000 (no slot there), three words
 * forwards from 0, then two bytes backwards from 4, then "AB" from RAM at
 * 0x5000 to ES:0x10. */
extern const unsigned char guests_start[], guests_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guests_start, guests_end\n"
	"guests_start:\n"
	".code16\n"
	"	mov $0x2000, %ax\n"
	"	mov %ax, %es\n"
	"	xor %di, %di\n"
	"	mov $3, %cx\n"
	"	mov $0x1234, %ax\n"
	"	cld\n"
	"	rep stosw\n"
	"	mov $4, %di\n"
	"	mov $2, %cx\n"
	"	mov $0x55, %al\n"
	"	std\n"
	"	rep stosb\n"
	"	cld\n"
	"	mov $0x5000, %si\n"
	"	mov $0x10, %di\n"
	"	mov $2, %cx\n"
	"	rep movsb\n"
	"	testb $1, %es:0x20\n"
	"	setnz %al\n"
	"	out %al, $0x43\n"
	"	hlt\n"
	".code64\n"
	"guests_end:\n"
	".popsection\n");

static void test_stos(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("stos: KVM_CREATE_VM: %s", strerror(errno)); return; }
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { FAIL("stos: mmap"); close(vm); return; }
	memcpy(mem + 0x1000, guests_start, (size_t)(guests_end - guests_start));
	memcpy(mem + 0x5000, "AB", 2);
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) { FAIL("stos: slot: %s", strerror(errno)); goto out; }
	int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	int msz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *run = vcpu < 0 ? MAP_FAILED : mmap(NULL, (size_t)msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED) { FAIL("stos: vcpu"); goto out; }
	struct kvm_sregs sregs;
	ioctl(vcpu, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0; sregs.cs.base = 0;
	ioctl(vcpu, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs; memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000; regs.rflags = 0x2;
	ioctl(vcpu, KVM_SET_REGS, &regs);
	static const struct { uint64_t addr; uint32_t len; uint32_t val; } want[] = {
		{ 0x20000, 2, 0x1234 }, { 0x20002, 2, 0x1234 }, { 0x20004, 2, 0x1234 },
		{ 0x20004, 1, 0x55 }, { 0x20003, 1, 0x55 },
		{ 0x20010, 1, 'A' }, { 0x20011, 1, 'B' },
	};
	unsigned got = 0;
	int tested = -1, port43 = -1;
	for (int i = 0; i < 50; i++) {
		if (ioctl(vcpu, KVM_RUN, 0) != 0) { FAIL("stos: KVM_RUN: %s", strerror(errno)); break; }
		if (run->exit_reason == KVM_EXIT_HLT) break;
		if (run->exit_reason == KVM_EXIT_MMIO && !run->mmio.is_write) {   /* the TESTB's load */
			if (run->mmio.phys_addr != 0x20020 || run->mmio.len != 1) FAIL("testb: load at %llx len %u",
			    (unsigned long long)run->mmio.phys_addr, run->mmio.len);
			run->mmio.data[0] = 0x01;
			tested = 1;
			continue;
		}
		if (run->exit_reason == KVM_EXIT_IO && run->io.port == 0x43) {
			port43 = ((uint8_t *)run)[run->io.data_offset];
			continue;
		}
		if (run->exit_reason != KVM_EXIT_MMIO) {
			FAIL("stos: exit %u (data %llx %llx)", run->exit_reason,
			     (unsigned long long)run->internal.data[0], (unsigned long long)run->internal.data[1]);
			break;
		}
		uint32_t v = 0;
		memcpy(&v, run->mmio.data, run->mmio.len < 4 ? run->mmio.len : 4);
		if (got >= 7 || !run->mmio.is_write || run->mmio.phys_addr != want[got].addr ||
		    run->mmio.len != want[got].len || v != want[got].val)
			FAIL("stos: write %u: addr %llx len %u val %x write %d", got,
			     (unsigned long long)run->mmio.phys_addr, run->mmio.len, v, run->mmio.is_write);
		got++;
	}
	if (got != 7) FAIL("stos: %u writes, want 7", got);
	if (tested != 1 || port43 != 1) FAIL("testb: load %d, flags gave %d (want ZF clear: 1)", tested, port43);
	ioctl(vcpu, KVM_GET_REGS, &regs);
	if ((regs.rdi & 0xFFFF) != 0x12 || (regs.rsi & 0xFFFF) != 0x5002 || (regs.rcx & 0xFFFF) != 0)
		FAIL("stos: di %llx si %llx cx %llx, want 12 5002 0", (unsigned long long)regs.rdi,
		     (unsigned long long)regs.rsi, (unsigned long long)regs.rcx);
	munmap(run, (size_t)msz);
	close(vcpu);
out:
	close(vm);
	munmap(mem, MEM_SIZE);
}

/* MOVS from device memory, as Linux's VGA console scrolls its text buffer
 * (rep movsb within 0xb8000..0xbffff; Debian's 6.1 kernel stopped there with
 * an emulation failure): DS = ES = 0x2000 (no slot), two bytes from 0x20040
 * to 0x20050, each a load then a store; then ES = 0 and one byte from
 * 0x20060 to RAM at 0x5100, a load the kernel stores itself. */
extern const unsigned char guestm_start[], guestm_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guestm_start, guestm_end\n"
	"guestm_start:\n"
	".code16\n"
	"	mov $0x2000, %ax\n"
	"	mov %ax, %ds\n"
	"	mov %ax, %es\n"
	"	mov $0x40, %si\n"
	"	mov $0x50, %di\n"
	"	mov $2, %cx\n"
	"	cld\n"
	"	rep movsb\n"
	"	xor %ax, %ax\n"
	"	mov %ax, %es\n"
	"	mov $0x60, %si\n"
	"	mov $0x5100, %di\n"
	"	mov $1, %cx\n"
	"	rep movsb\n"
	"	hlt\n"
	".code64\n"
	"guestm_end:\n"
	".popsection\n");

static void test_movs_dev(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("movs: KVM_CREATE_VM: %s", strerror(errno)); return; }
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { FAIL("movs: mmap"); close(vm); return; }
	memcpy(mem + 0x1000, guestm_start, (size_t)(guestm_end - guestm_start));
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) { FAIL("movs: slot: %s", strerror(errno)); goto out; }
	int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	int msz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *run = vcpu < 0 ? MAP_FAILED : mmap(NULL, (size_t)msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED) { FAIL("movs: vcpu"); goto out; }
	struct kvm_sregs sregs;
	ioctl(vcpu, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0; sregs.cs.base = 0;
	ioctl(vcpu, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs; memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000; regs.rflags = 0x2;
	ioctl(vcpu, KVM_SET_REGS, &regs);
	/* device memory answers each load with 0x30 plus the low address byte */
	static const struct { uint64_t addr; int write; uint8_t val; } want[] = {
		{ 0x20040, 0, 0 }, { 0x20050, 1, 0x30 + 0x40 },
		{ 0x20041, 0, 0 }, { 0x20051, 1, 0x30 + 0x41 },
		{ 0x20060, 0, 0 },
	};
	unsigned got = 0;
	int halted = 0;
	for (int i = 0; i < 30; i++) {
		if (ioctl(vcpu, KVM_RUN, 0) != 0) { FAIL("movs: KVM_RUN: %s", strerror(errno)); break; }
		if (run->exit_reason == KVM_EXIT_HLT) { halted = 1; break; }
		if (run->exit_reason != KVM_EXIT_MMIO || run->mmio.len != 1) {
			FAIL("movs: exit %u (internal %llx %llx)", run->exit_reason,
			     (unsigned long long)run->internal.data[0], (unsigned long long)run->internal.data[1]);
			break;
		}
		if (got >= 5 || run->mmio.phys_addr != want[got].addr || run->mmio.is_write != want[got].write ||
		    (want[got].write && run->mmio.data[0] != want[got].val))
			FAIL("movs: access %u: addr %llx write %d val %x", got,
			     (unsigned long long)run->mmio.phys_addr, run->mmio.is_write, run->mmio.data[0]);
		if (!run->mmio.is_write) run->mmio.data[0] = (uint8_t)(0x30 + (run->mmio.phys_addr & 0xFF));
		got++;
	}
	if (!halted || got != 5) FAIL("movs: %u device accesses, halted %d (want 5, 1)", got, halted);
	if (mem[0x5100] != 0x30 + 0x60) FAIL("movs: RAM at 0x5100 holds %x, want %x", mem[0x5100], 0x30 + 0x60);
	ioctl(vcpu, KVM_GET_REGS, &regs);
	if ((regs.rsi & 0xFFFF) != 0x61 || (regs.rdi & 0xFFFF) != 0x5101 || (regs.rcx & 0xFFFF) != 0)
		FAIL("movs: si %llx di %llx cx %llx, want 61 5101 0", (unsigned long long)regs.rsi,
		     (unsigned long long)regs.rdi, (unsigned long long)regs.rcx);
	munmap(run, (size_t)msz);
	close(vcpu);
out:
	close(vm);
	munmap(mem, MEM_SIZE);
}

/* The kvm-clock guest, at 0x1000: pvclock page at 0x3000, on; then HLT. */
extern const unsigned char guestc_start[], guestc_end[];
__asm__(
	".pushsection .rodata\n"
	".globl guestc_start, guestc_end\n"
	"guestc_start:\n"
	".code16\n"
	"	mov $0x4b564d01, %ecx\n"
	"	mov $0x3001, %eax\n"
	"	xor %edx, %edx\n"
	"	wrmsr\n"
	"	hlt\n"
	".code64\n"
	"guestc_end:\n"
	".popsection\n");

static void test_kvmclock(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("kvmclock: KVM_CREATE_VM"); return; }
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) { FAIL("kvmclock: mmap"); close(vm); return; }
	memcpy(mem + 0x1000, guestc_start, (size_t)(guestc_end - guestc_start));
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) { FAIL("kvmclock: slot"); goto out; }
	int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	int msz = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *run = vcpu < 0 ? MAP_FAILED : mmap(NULL, (size_t)msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (run == MAP_FAILED) { FAIL("kvmclock: vcpu"); goto out; }
	struct kvm_sregs sregs;
	ioctl(vcpu, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0; sregs.cs.base = 0;
	ioctl(vcpu, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs; memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000; regs.rflags = 0x2;
	ioctl(vcpu, KVM_SET_REGS, &regs);
	/* the page is filled before the next entry after the write: run to HLT, then once more */
	if (ioctl(vcpu, KVM_RUN, 0) != 0 || run->exit_reason != KVM_EXIT_HLT)
		{ FAIL("kvmclock: exit %u (internal %u)", run->exit_reason, run->internal.suberror); goto out2; }
	run->immediate_exit = 0;
	uint32_t ver, mul; uint8_t flags;
	memcpy(&ver, mem + 0x3000, 4);
	memcpy(&mul, mem + 0x3000 + 24, 4);
	flags = mem[0x3000 + 29];
	if (!ver || (ver & 1) || !mul || !(flags & 1))
		FAIL("kvmclock: pvclock page version %u mul %u flags %u (want even, nonzero, stable)", ver, mul, flags);
out2:
	munmap(run, (size_t)msz);
	close(vcpu);
out:
	close(vm);
	munmap(mem, MEM_SIZE);
}

/* KVM_GET_SUPPORTED_CPUID, the MSR index list: what a VMM reads first */
static void test_tables(int kvm)
{
	struct { struct kvm_cpuid2 h; struct kvm_cpuid_entry2 e[100]; } c;
	c.h.nent = 1;
	expect_errno("supported CPUID into one entry", ioctl(kvm, KVM_GET_SUPPORTED_CPUID, &c), E2BIG);
	c.h.nent = 100;
	if (ioctl(kvm, KVM_GET_SUPPORTED_CPUID, &c) != 0) { FAIL("KVM_GET_SUPPORTED_CPUID: %s", strerror(errno)); return; }
	int leaf1 = 0;
	for (unsigned i = 0; i < c.h.nent; i++) {
		if (c.e[i].function != 1) continue;
		leaf1 = 1;
		if (c.e[i].ecx & (1U << 5)) FAIL("supported CPUID offers VMX");
		if (!(c.e[i].ecx & (1U << 31))) FAIL("supported CPUID lacks the hypervisor bit");
	}
	if (!leaf1) FAIL("supported CPUID has no leaf 1");
	int kvmfeat = 0;   /* kvm-clock: what a guest without an invariant TSC times it with */
	for (unsigned i = 0; i < c.h.nent; i++)
		if (c.e[i].function == 0x40000001 && (c.e[i].eax & (1U << 3)) && (c.e[i].eax & (1U << 24))) kvmfeat = 1;
	if (!kvmfeat) FAIL("supported CPUID without kvm-clock (0x40000001 CLOCKSOURCE2, STABLE)");
	struct { struct kvm_msr_list h; uint32_t idx[64]; } l;
	l.h.nmsrs = 64;
	if (ioctl(kvm, KVM_GET_MSR_INDEX_LIST, &l) != 0) { FAIL("KVM_GET_MSR_INDEX_LIST: %s", strerror(errno)); return; }
	int lstar = 0;
	for (unsigned i = 0; i < l.h.nmsrs; i++) lstar |= l.idx[i] == 0xC0000082;
	if (!lstar) FAIL("MSR index list without LSTAR");
}

static int msr_io(int vcpu, unsigned long req, uint32_t idx, uint64_t *val)
{
	struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
	memset(&m, 0, sizeof(m));
	m.h.nmsrs = 1;
	m.e.index = idx;
	m.e.data = *val;
	int r = ioctl(vcpu, req, &m);
	*val = m.e.data;
	return r;
}

/* the second guest: one stop at a time, each checked */
static void run_guest2(int vcpu, struct kvm_run *run, int efd)
{
	struct { unsigned port, size, val; } want[] = {
		{ 0x10, 1, 'R' }, { 0x11, 1, 0x44 }, { 0, 0, 0 } /* MMIO store */, { 1, 0, 0 } /* MMIO load */,
		{ 7, 0, 0 } /* OR: its load */, { 8, 0, 0 } /* OR: its store */,
		{ 0x12, 2, 0x1234 }, { 4, 0, 0 } /* OUTS */, { 5, 0, 0 } /* OUTS, DF set */, { 6, 0, 0 } /* INS */,
		{ 2, 0, 0 } /* HLT, inject */, { 0x14, 1, 0x77 }, { 3, 0, 0 } /* HLT */,
	};
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		if (ioctl(vcpu, KVM_RUN, 0) != 0) { FAIL("guest2 KVM_RUN %u: %s", i, strerror(errno)); return; }
		if (want[i].size) {
			if (run->exit_reason != KVM_EXIT_IO) {
				FAIL("guest2 stop %u: exit %u, want port 0x%x (internal %u %llx %llx)", i, run->exit_reason,
				     want[i].port, run->internal.suberror, (unsigned long long)run->internal.data[0],
				     (unsigned long long)run->internal.data[1]);
				return;
			}
			uint8_t *data = (uint8_t *)run + run->io.data_offset;
			unsigned v = run->io.size == 2 ? (unsigned)(data[0] | data[1] << 8) : data[0];
			if (run->io.port != want[i].port || run->io.size != want[i].size || v != want[i].val) {
				FAIL("guest2 stop %u: exit %u port 0x%x size %u value 0x%x", i, run->exit_reason,
				     run->io.port, run->io.size, v);
				return;
			}
			continue;
		}
		switch (want[i].port) {
		case 0:
			if (run->exit_reason != KVM_EXIT_MMIO || !run->mmio.is_write || run->mmio.phys_addr != 0x20010 ||
			    run->mmio.len != 1 || run->mmio.data[0] != 0x5A) {
				FAIL("guest2 MMIO store: exit %u w%u addr 0x%llx len %u data 0x%x (internal %u %llx %llx)",
				     run->exit_reason, run->mmio.is_write, (unsigned long long)run->mmio.phys_addr,
				     run->mmio.len, run->mmio.data[0], run->internal.suberror,
				     (unsigned long long)run->internal.data[0], (unsigned long long)run->internal.data[1]);
				return;
			}
			break;
		case 1:
			if (run->exit_reason != KVM_EXIT_MMIO || run->mmio.is_write || run->mmio.phys_addr != 0x20020 ||
			    run->mmio.len != 2) {
				FAIL("guest2 MMIO load: exit %u w%u addr 0x%llx len %u", run->exit_reason,
				     run->mmio.is_write, (unsigned long long)run->mmio.phys_addr, run->mmio.len);
				return;
			}
			run->mmio.data[0] = 0x34;
			run->mmio.data[1] = 0x12;
			break;
		case 2: {
			if (run->exit_reason != KVM_EXIT_HLT) { FAIL("guest2: exit %u, want HLT", run->exit_reason); return; }
			uint64_t n = 0;
			if (read(efd, &n, sizeof(n)) != sizeof(n) || n != 1) FAIL("ioeventfd count %llu", (unsigned long long)n);
			if (!run->if_flag || !run->ready_for_interrupt_injection)
				FAIL("after STI; HLT: if_flag %u ready %u", run->if_flag, run->ready_for_interrupt_injection);
			struct kvm_interrupt irq = { 0x20 };
			if (ioctl(vcpu, KVM_INTERRUPT, &irq) != 0) FAIL("KVM_INTERRUPT: %s", strerror(errno));
			expect_errno("a second KVM_INTERRUPT", ioctl(vcpu, KVM_INTERRUPT, &irq), EEXIST);
			break;
		}
		case 3:
			if (run->exit_reason != KVM_EXIT_HLT) FAIL("guest2 end: exit %u", run->exit_reason);
			break;
		case 7:
			if (run->exit_reason != KVM_EXIT_MMIO || run->mmio.is_write || run->mmio.phys_addr != 0x20030 ||
			    run->mmio.len != 2) {
				FAIL("guest2 OR load: exit %u w%u addr 0x%llx len %u", run->exit_reason, run->mmio.is_write,
				     (unsigned long long)run->mmio.phys_addr, run->mmio.len);
				return;
			}
			run->mmio.data[0] = 0x00;
			run->mmio.data[1] = 0x10;
			break;
		case 8:
			if (run->exit_reason != KVM_EXIT_MMIO || !run->mmio.is_write || run->mmio.phys_addr != 0x20030 ||
			    run->mmio.len != 2 || run->mmio.data[0] != 0x01 || run->mmio.data[1] != 0x11) {
				FAIL("guest2 OR store: exit %u w%u addr 0x%llx len %u data %02x%02x", run->exit_reason,
				     run->mmio.is_write, (unsigned long long)run->mmio.phys_addr, run->mmio.len,
				     run->mmio.data[1], run->mmio.data[0]);
				return;
			}
			break;
		case 4: case 5: case 6: {
			static const struct { unsigned port, dir, count; const char *data; } str[] = {
				{ 0x16, KVM_EXIT_IO_OUT, 5, "Ranix" }, { 0x16, KVM_EXIT_IO_OUT, 3, "MVK" },
				{ 0x17, KVM_EXIT_IO_IN, 4, "ABCD" },
			};
			unsigned k = want[i].port - 4;
			uint8_t *data = (uint8_t *)run + run->io.data_offset;
			if (run->exit_reason != KVM_EXIT_IO || run->io.port != str[k].port || run->io.direction != str[k].dir ||
			    run->io.size != 1 || run->io.count != str[k].count) {
				FAIL("guest2 string I/O %u: exit %u port 0x%x dir %u size %u count %u (internal %u %llx)", k,
				     run->exit_reason, run->io.port, run->io.direction, run->io.size, run->io.count,
				     run->internal.suberror, (unsigned long long)run->internal.data[1]);
				return;
			}
			if (str[k].dir == KVM_EXIT_IO_IN) memcpy(data, str[k].data, str[k].count);
			else if (memcmp(data, str[k].data, str[k].count)) FAIL("OUTS %u sent '%.*s'", k, (int)str[k].count, data);
			break;
		}
		}
	}
}

static void test_guest2(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (vm < 0 || mem == MAP_FAILED) { FAIL("guest2 VM"); return; }
	memcpy(mem + 0x1000, guest2_start, (size_t)(guest2_end - guest2_start));
	mem[0x80] = 0x00; mem[0x81] = 0x18; mem[0x82] = 0; mem[0x83] = 0;   /* IVT[0x20] = 0000:1800 */
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("guest2 slot: %s", strerror(errno));
	int efd = eventfd(0, EFD_NONBLOCK);
	struct kvm_ioeventfd io = { .addr = 0x50, .len = 1, .fd = efd, .flags = KVM_IOEVENTFD_FLAG_PIO };
	if (ioctl(vm, KVM_IOEVENTFD, &io) != 0) FAIL("KVM_IOEVENTFD: %s", strerror(errno));
	expect_errno("the same ioeventfd twice", ioctl(vm, KVM_IOEVENTFD, &io), EEXIST);
	struct kvm_ioeventfd bad = io;
	bad.fd = vm;
	bad.addr = 0x51;
	expect_errno("an ioeventfd that is no eventfd", ioctl(vm, KVM_IOEVENTFD, &bad), EINVAL);

	int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
	size_t msz = (size_t)ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);   /* port data is past kvm_run */
	struct kvm_run *run = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0);
	if (vcpu < 0 || run == MAP_FAILED) { FAIL("guest2 vcpu"); return; }
	struct { struct kvm_cpuid2 h; struct kvm_cpuid_entry2 e[1]; } c;
	memset(&c, 0, sizeof(c));
	c.h.nent = 1;
	c.e[0].function = 0;
	c.e[0].eax = 1;
	c.e[0].ebx = 'R';
	if (ioctl(vcpu, KVM_SET_CPUID2, &c) != 0) FAIL("KVM_SET_CPUID2: %s", strerror(errno));
	uint64_t star = 0x1122334455667788ULL, junk = 1;
	if (msr_io(vcpu, KVM_SET_MSRS, 0xC0000081, &star) != 1) FAIL("KVM_SET_MSRS STAR");
	if (msr_io(vcpu, KVM_SET_MSRS, 0x12345, &junk) != 0) FAIL("KVM_SET_MSRS took an MSR that is not there");

	struct kvm_sregs sregs;
	ioctl(vcpu, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	ioctl(vcpu, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000;
	regs.rflags = 0x2;
	regs.rsp = 0x8000;
	ioctl(vcpu, KVM_SET_REGS, &regs);

	run_guest2(vcpu, run, efd);
	if (memcmp(mem + 0x3000, "ABCD", 4)) FAIL("INS stored '%.4s'", mem + 0x3000);
	uint64_t lstar = 0;
	if (msr_io(vcpu, KVM_GET_MSRS, 0xC0000082, &lstar) != 1 || lstar != 0xFFFF887766554433ULL)
		FAIL("LSTAR the guest wrote reads back as %llx", (unsigned long long)lstar);

	struct kvm_fpu fpu;
	if (ioctl(vcpu, KVM_GET_FPU, &fpu) != 0) FAIL("KVM_GET_FPU: %s", strerror(errno));
	if (fpu.fcw != 0x37F) FAIL("FCW %x", fpu.fcw);
	fpu.mxcsr = 0x1F80 | 0x6000;   /* round toward zero */
	ioctl(vcpu, KVM_SET_FPU, &fpu);
	memset(&fpu, 0, sizeof(fpu));
	ioctl(vcpu, KVM_GET_FPU, &fpu);
	if (fpu.mxcsr != (0x1F80 | 0x6000)) FAIL("MXCSR after KVM_SET_FPU %x", fpu.mxcsr);
	fpu.mxcsr = 0x10000;
	expect_errno("a reserved MXCSR bit", ioctl(vcpu, KVM_SET_FPU, &fpu), EINVAL);

	struct kvm_xcrs x;
	memset(&x, 0, sizeof(x));
	x.nr_xcrs = 1;
	x.xcrs[0].value = 2;   /* SSE without x87 */
	expect_errno("XCR0 without x87", ioctl(vcpu, KVM_SET_XCRS, &x), EINVAL);

	struct kvm_vcpu_events ev;
	if (ioctl(vcpu, KVM_GET_VCPU_EVENTS, &ev) != 0) FAIL("KVM_GET_VCPU_EVENTS: %s", strerror(errno));
	ev.nmi.masked = 1;
	ev.flags = 0;
	if (ioctl(vcpu, KVM_SET_VCPU_EVENTS, &ev) != 0) FAIL("KVM_SET_VCPU_EVENTS: %s", strerror(errno));
	memset(&ev, 0, sizeof(ev));
	ioctl(vcpu, KVM_GET_VCPU_EVENTS, &ev);
	if (!ev.nmi.masked) FAIL("NMI mask did not stick");

	munmap(run, msz);
	close(vcpu);
	close(efd);
	close(vm);
	munmap(mem, MEM_SIZE);
}

struct vcpu1 { int fd; struct kvm_run *run; int got; };

/* vcpu 1 waits in KVM_RUN for its SIPI, then stops at its first port write */
static void *vcpu1_thread(void *arg)
{
	struct vcpu1 *c = arg;
	if (ioctl(c->fd, KVM_RUN, 0) == 0 && c->run->exit_reason == KVM_EXIT_IO && c->run->io.port == 0x40)
		c->got = ((uint8_t *)c->run + c->run->io.data_offset)[0];
	return NULL;
}

static int run_until_port(int vcpu, struct kvm_run *run, unsigned port)
{
	if (ioctl(vcpu, KVM_RUN, 0) != 0) { FAIL("apic KVM_RUN: %s", strerror(errno)); return -1; }
	if (run->exit_reason != KVM_EXIT_IO || run->io.port != port) {
		FAIL("apic guest: exit %u port 0x%x, want port 0x%x (internal %u %llx %llx)", run->exit_reason,
		     run->io.port, port, run->internal.suberror, (unsigned long long)run->internal.data[0],
		     (unsigned long long)run->internal.data[1]);
		return -1;
	}
	return 0;
}

static void test_apic(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (vm < 0 || mem == MAP_FAILED) { FAIL("apic VM"); return; }
	struct kvm_irq_level line = { .irq = 5, .level = 1 };
	expect_errno("KVM_IRQ_LINE without an irqchip", ioctl(vm, KVM_IRQ_LINE, &line), ENXIO);
	struct kvm_enable_cap cap = { .cap = KVM_CAP_SPLIT_IRQCHIP, .args = { 24 } };
	if (ioctl(vm, KVM_ENABLE_CAP, &cap) != 0) { FAIL("KVM_CAP_SPLIT_IRQCHIP: %s", strerror(errno)); return; }
	memcpy(mem + 0x1000, guest3_start, (size_t)(guest3_end - guest3_start));
	const struct { int vec; uint16_t off; } ivt[] = { { 0x30, 0x1800 }, { 0x31, 0x1820 }, { 0x35, 0x1840 } };
	for (int i = 0; i < 3; i++) {
		mem[ivt[i].vec * 4] = (uint8_t)ivt[i].off;
		mem[ivt[i].vec * 4 + 1] = (uint8_t)(ivt[i].off >> 8);
	}
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("apic slot");
	int v0 = ioctl(vm, KVM_CREATE_VCPU, 0), v1 = ioctl(vm, KVM_CREATE_VCPU, 1);
	if (v0 < 0 || v1 < 0) { FAIL("apic vcpus: %s", strerror(errno)); return; }
	expect_errno("split irqchip after the vcpus", ioctl(vm, KVM_ENABLE_CAP, &cap), EINVAL);
	size_t msz = (size_t)ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *r0 = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, v0, 0);
	struct kvm_run *r1 = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, v1, 0);
	struct kvm_mp_state mp;
	if (ioctl(v1, KVM_GET_MP_STATE, &mp) != 0 || mp.mp_state != KVM_MP_STATE_UNINITIALIZED)
		FAIL("vcpu 1 is not waiting for its SIPI (%u)", mp.mp_state);
	struct kvm_lapic_state *ls = malloc(sizeof(*ls));
	if (ioctl(v1, KVM_GET_LAPIC, ls) != 0 || *(uint32_t *)&ls->regs[0x20] != 1U << 24)
		FAIL("vcpu 1's APIC ID %x", *(uint32_t *)&ls->regs[0x20]);
	free(ls);

	struct kvm_sregs sregs;
	struct kvm_regs regs;
	for (int i = 0; i < 2; i++) {
		int fd = i ? v1 : v0;
		ioctl(fd, KVM_GET_SREGS, &sregs);
		sregs.apic_base = 0xF0000 | (1 << 11) | (i ? 0 : 1 << 8);   /* reachable from real mode */
		if (!i) { sregs.cs.selector = 0; sregs.cs.base = 0; }
		if (ioctl(fd, KVM_SET_SREGS, &sregs) != 0) FAIL("apic KVM_SET_SREGS: %s", strerror(errno));
	}
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000;
	regs.rflags = 0x2;
	regs.rsp = 0x8000;
	ioctl(v0, KVM_SET_REGS, &regs);
	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2;
	regs.rsp = 0x9000;
	ioctl(v1, KVM_SET_REGS, &regs);

	struct vcpu1 c1 = { v1, r1, 0 };
	pthread_t t;
	pthread_create(&t, NULL, vcpu1_thread, &c1);

	if (run_until_port(v0, r0, 0x30)) goto out;     /* the timer's handler */
	if (run_until_port(v0, r0, 0x31)) goto out;
	struct kvm_msi msi = { .address_lo = 0xFEE00000, .data = 0x31 };
	if (ioctl(vm, KVM_SIGNAL_MSI, &msi) != 1) FAIL("KVM_SIGNAL_MSI: %s", strerror(errno));
	if (run_until_port(v0, r0, 0x33)) goto out;     /* the MSI's handler */
	if (run_until_port(v0, r0, 0x34)) goto out;
	struct { struct kvm_irq_routing h; struct kvm_irq_routing_entry e[1]; } rt;
	memset(&rt, 0, sizeof(rt));
	rt.h.nr = 1;
	rt.e[0].gsi = 5;
	rt.e[0].type = KVM_IRQ_ROUTING_MSI;
	rt.e[0].u.msi.address_lo = 0xFEE00000;
	rt.e[0].u.msi.data = 0x35;
	if (ioctl(vm, KVM_SET_GSI_ROUTING, &rt) != 0) FAIL("KVM_SET_GSI_ROUTING: %s", strerror(errno));
	struct kvm_irq_level none = { .irq = 9, .level = 1 };
	if (ioctl(vm, KVM_IRQ_LINE_STATUS, &none) != 0 || none.status != 0) FAIL("a GSI without a route was delivered");
	int efd = eventfd(0, EFD_NONBLOCK);
	struct kvm_irqfd ifd = { .fd = (uint32_t)efd, .gsi = 5 };
	if (ioctl(vm, KVM_IRQFD, &ifd) != 0) FAIL("KVM_IRQFD: %s", strerror(errno));
	uint64_t one = 1;
	write(efd, &one, sizeof(one));
	if (run_until_port(v0, r0, 0x35)) goto out;     /* the irqfd's handler */
	uint64_t left = 0;
	if (read(efd, &left, sizeof(left)) == sizeof(left)) FAIL("the irqfd left its count (%llu)", (unsigned long long)left);
	if (run_until_port(v0, r0, 0x36)) goto out;     /* INIT de-assert did not reset vcpu 0 */
	if (run_until_port(v0, r0, 0x37)) goto out;     /* INIT, SIPI sent */
	pthread_join(t, NULL);
	if (c1.got != 0x41) FAIL("vcpu 1 did not start at its SIPI vector (%d)", c1.got);
	ifd.flags = KVM_IRQFD_FLAG_DEASSIGN;
	if (ioctl(vm, KVM_IRQFD, &ifd) != 0) FAIL("KVM_IRQFD deassign: %s", strerror(errno));
	close(efd);
	munmap(r0, msz);
	munmap(r1, msz);
	close(v0);
	close(v1);
	close(vm);
	munmap(mem, MEM_SIZE);
	return;
out:
	FAIL("apic guest stopped early");
	_exit(1);   /* vcpu 1's thread may still wait in KVM_RUN */
}

/* The local APIC in x2APIC mode, as Linux and Ranix guests use it when CPUID
 * offers it: CPUID says so, and the guest above runs through. */
static void test_x2apic(int kvm)
{
	struct { struct kvm_cpuid2 h; struct kvm_cpuid_entry2 e[64]; } cs;
	memset(&cs, 0, sizeof(cs));
	cs.h.nent = 64;
	if (ioctl(kvm, KVM_GET_SUPPORTED_CPUID, &cs) != 0) { FAIL("x2apic: KVM_GET_SUPPORTED_CPUID: %s", strerror(errno)); return; }
	int offered = 0;
	for (unsigned i = 0; i < cs.h.nent; i++)
		if (cs.e[i].function == 1) offered = ((cs.e[i].ecx >> 21) & 1) | (((cs.e[i].ecx >> 24) & 1) << 1);
	if (!(offered & 1)) FAIL("x2apic: not in KVM_GET_SUPPORTED_CPUID");
	if (!(offered & 2)) FAIL("x2apic: TSC-deadline not in KVM_GET_SUPPORTED_CPUID");
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (vm < 0 || mem == MAP_FAILED) { FAIL("x2apic VM"); return; }
	struct kvm_enable_cap cap = { .cap = KVM_CAP_SPLIT_IRQCHIP, .args = { 24 } };
	if (ioctl(vm, KVM_ENABLE_CAP, &cap) != 0) { FAIL("x2apic: KVM_CAP_SPLIT_IRQCHIP: %s", strerror(errno)); return; }
	memcpy(mem + 0x1000, guestx2_start, (size_t)(guestx2_end - guestx2_start));
	const struct { int vec; uint16_t off; } ivt[] = { { 0x30, 0x1800 }, { 0x31, 0x1820 }, { 13, 0x1860 } };
	for (int i = 0; i < 3; i++) {
		mem[ivt[i].vec * 4] = (uint8_t)ivt[i].off;
		mem[ivt[i].vec * 4 + 1] = (uint8_t)(ivt[i].off >> 8);
	}
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("x2apic slot");
	int v0 = ioctl(vm, KVM_CREATE_VCPU, 0), v1 = ioctl(vm, KVM_CREATE_VCPU, 1);
	if (v0 < 0 || v1 < 0) { FAIL("x2apic vcpus: %s", strerror(errno)); return; }
	size_t msz = (size_t)ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *r0 = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, v0, 0);
	struct kvm_run *r1 = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, v1, 0);
	struct kvm_sregs sregs;
	struct kvm_regs regs;
	ioctl(v0, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0; sregs.cs.base = 0;
	ioctl(v0, KVM_SET_SREGS, &sregs);
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000; regs.rflags = 0x2; regs.rsp = 0x8000;
	ioctl(v0, KVM_SET_REGS, &regs);
	memset(&regs, 0, sizeof(regs));
	regs.rflags = 0x2; regs.rsp = 0x9000;
	ioctl(v1, KVM_SET_REGS, &regs);
	struct vcpu1 c1 = { v1, r1, 0 };
	pthread_t t;
	pthread_create(&t, NULL, vcpu1_thread, &c1);
	if (run_until_port(v0, r0, 0x50)) goto out;     /* in x2APIC mode, its ID read */
	if (r0->io.size != 1 || ((uint8_t *)r0 + r0->io.data_offset)[0] != 0) FAIL("x2apic: vcpu 0's ID is not 0");
	if (run_until_port(v0, r0, 0x30)) goto out;     /* the timer, set through MSRs */
	if (run_until_port(v0, r0, 0x30)) goto out;     /* the TSC-deadline timer */
	if (run_until_port(v0, r0, 0x51)) goto out;
	if (((uint8_t *)r0 + r0->io.data_offset)[0] != 0) FAIL("x2apic: IA32_TSC_DEADLINE is not 0 after it fired");
	if (run_until_port(v0, r0, 0x33)) goto out;     /* the SELF_IPI */
	if (run_until_port(v0, r0, 0x3D)) goto out;     /* ICR2 is a #GP */
	if (run_until_port(v0, r0, 0x37)) goto out;     /* INIT, SIPI in one write each */
	pthread_join(t, NULL);
	if (c1.got != 0x41) FAIL("x2apic: vcpu 1 did not start at its SIPI vector (%d)", c1.got);
	munmap(r0, msz); munmap(r1, msz);
	close(v0); close(v1); close(vm);
	munmap(mem, MEM_SIZE);
	return;
out:
	FAIL("x2apic guest stopped early");
	_exit(1);
}

static void on_alarm(int sig) { (void)sig; }

/* KVM_RUN until an exit, a signal (alarm) ending it after secs */
static int run_for(int vcpu, unsigned secs)
{
	alarm(secs);
	int r = ioctl(vcpu, KVM_RUN, 0);
	int e = errno;
	alarm(0);
	errno = e;
	return r;
}

static void test_pic_window(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (vm < 0 || mem == MAP_FAILED) { FAIL("pic VM"); return; }
	struct kvm_enable_cap cap = { .cap = KVM_CAP_SPLIT_IRQCHIP, .args = { 24 } };
	if (ioctl(vm, KVM_ENABLE_CAP, &cap) != 0) { FAIL("pic: KVM_CAP_SPLIT_IRQCHIP: %s", strerror(errno)); return; }
	memcpy(mem + 0x1000, guest4_start, (size_t)(guest4_end - guest4_start));
	mem[0x20 * 4] = 0x00;
	mem[0x20 * 4 + 1] = 0x18;   /* vector 0x20 -> 0000:1800 */
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("pic slot");
	int v = ioctl(vm, KVM_CREATE_VCPU, 0);
	if (v < 0) { FAIL("pic vcpu: %s", strerror(errno)); return; }
	size_t msz = (size_t)ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *r = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, v, 0);
	struct kvm_sregs sregs;
	ioctl(v, KVM_GET_SREGS, &sregs);
	sregs.apic_base = 0xF0000 | (1 << 11) | (1 << 8);
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	ioctl(v, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000;
	regs.rflags = 0x2;
	regs.rsp = 0x8000;
	ioctl(v, KVM_SET_REGS, &regs);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_alarm;   /* no SA_RESTART: KVM_RUN ends EINTR */
	sigaction(SIGALRM, &sa, NULL);

	if (run_until_port(v, r, 0x50)) goto out;
	if (r->if_flag) FAIL("pic: if_flag set while the guest runs with IF clear");
	/* halted with IF set, no window asked: only the signal ends KVM_RUN, and
	 * what it reports must be the guest's state now, not at the last exit */
	r->request_interrupt_window = 0;
	if (run_for(v, 1) != -1 || errno != EINTR) { FAIL("pic: a halted vcpu's KVM_RUN not ended by the signal"); goto out; }
	if (!r->if_flag || !r->ready_for_interrupt_injection)
		FAIL("pic: after EINTR if_flag %u ready %u, the guest halts with IF set", r->if_flag, r->ready_for_interrupt_injection);
	struct kvm_interrupt irq = { .irq = 0x20 };
	if (ioctl(v, KVM_INTERRUPT, &irq) != 0) FAIL("pic: KVM_INTERRUPT: %s", strerror(errno));
	if (run_until_port(v, r, 0x52)) goto out;   /* the handler */
	if (run_until_port(v, r, 0x53)) goto out;
	munmap(r, msz);
	close(v);
	close(vm);
	munmap(mem, MEM_SIZE);
	return;
out:
	FAIL("pic guest stopped early");
}

/* the byte the guest reports next */
static int guest_byte(int v, struct kvm_run *r)
{
	if (ioctl(v, KVM_RUN, 0) != 0 || r->exit_reason != KVM_EXIT_IO || r->io.port != 0x60) return -1;
	return ((uint8_t *)r + r->io.data_offset)[0];
}

static void test_fork_ram(int kvm, int dontfork)
{
	const char *how = dontfork ? "fork (DONTFORK)" : "fork";
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (vm < 0 || mem == MAP_FAILED) { FAIL("%s VM", how); return; }
	if (dontfork && madvise(mem, MEM_SIZE, MADV_DONTFORK)) FAIL("%s: madvise: %s", how, strerror(errno));
	memcpy(mem + 0x1000, guest5_start, (size_t)(guest5_end - guest5_start));
	mem[0x5000] = 1;
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("%s slot", how);
	int v = ioctl(vm, KVM_CREATE_VCPU, 0);
	size_t msz = (size_t)ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	struct kvm_run *r = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_SHARED, v, 0);
	struct kvm_sregs sregs;
	ioctl(v, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	ioctl(v, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000;
	regs.rflags = 0x2;
	regs.rsp = 0x8000;
	ioctl(v, KVM_SET_REGS, &regs);
	int b = guest_byte(v, r);
	if (b != 1) FAIL("%s: the guest read %d before the fork, want 1", how, b);
	pid_t c = fork();
	if (c == 0) _exit(0);
	waitpid(c, NULL, 0);
	mem[0x5000] = 2;   /* the VMM's write after the fork */
	b = guest_byte(v, r);
	if (b != 2) FAIL("%s: the guest reads %d after the VMM wrote 2: it kept the page from before the fork", how, b);
	munmap(r, msz);
	close(v);
	close(vm);
	munmap(mem, MEM_SIZE);
}

struct kick { int fd; volatile int stop, exits; volatile uint64_t t_exit; };

static uint64_t ns_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void *kick_vcpu(void *arg)
{
	struct kick *k = arg;
	for (;;) {
		int r = ioctl(k->fd, KVM_RUN, 0);
		if (r < 0 && errno == EINTR) { k->t_exit = ns_now(); k->exits++; if (k->stop) return NULL; continue; }
		return NULL;
	}
}

static void on_kick(int sig) { (void)sig; }

static int u64cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static void test_kick(int kvm)
{
	if (sysconf(_SC_NPROCESSORS_ONLN) < 2) return;
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *mem = mmap(NULL, MEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (vm < 0 || mem == MAP_FAILED) { FAIL("kick VM"); return; }
	mem[0x1000] = 0xEB;   /* jmp . */
	mem[0x1001] = 0xFE;
	if (set_slot(vm, 0, 0, MEM_SIZE, mem) != 0) FAIL("kick slot");
	struct kick k = { .fd = ioctl(vm, KVM_CREATE_VCPU, 0) };
	struct kvm_sregs sregs;
	ioctl(k.fd, KVM_GET_SREGS, &sregs);
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	ioctl(k.fd, KVM_SET_SREGS, &sregs);
	struct kvm_regs regs;
	memset(&regs, 0, sizeof(regs));
	regs.rip = 0x1000;
	regs.rflags = 0x2;
	ioctl(k.fd, KVM_SET_REGS, &regs);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_kick;
	sigaction(SIGUSR2, &sa, NULL);
	pthread_t t;
	pthread_create(&t, NULL, kick_vcpu, &k);
	usleep(50000);
	enum { N = 40 };
	uint64_t d[N];
	for (int i = 0; i < N; i++) {
		int before = k.exits;
		uint64_t t0 = ns_now(), lim = t0 + 1000000000ull;
		pthread_kill(t, SIGUSR2);
		while (k.exits == before && ns_now() < lim) {}
		d[i] = k.exits == before ? 1000000000ull : k.t_exit - t0;
		usleep(1000);
	}
	k.stop = 1;
	pthread_kill(t, SIGUSR2);
	pthread_join(t, NULL);
	qsort(d, N, sizeof(d[0]), u64cmp);
	if (d[N / 2] >= 200000)
		FAIL("kick: a signal ended a spinning vcpu's KVM_RUN after %llu us (median), want under 200",
		     (unsigned long long)(d[N / 2] / 1000));
	close(k.fd);
	close(vm);
	munmap(mem, MEM_SIZE);
}

static void test_tsc_sync(int kvm)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	if (vm < 0) { FAIL("tsc VM"); return; }
	int v0 = ioctl(vm, KVM_CREATE_VCPU, 0), v1 = ioctl(vm, KVM_CREATE_VCPU, 1);
	if (v0 < 0 || v1 < 0) { FAIL("tsc vcpus"); return; }
	uint64_t zero = 0, a = 0, b = 0;
	unsigned long long h0 = __builtin_ia32_rdtsc();
	if (msr_io(v0, KVM_SET_MSRS, 0x10, &zero) != 1) FAIL("tsc: KVM_SET_MSRS TSC");
	usleep(20000);
	if (msr_io(v1, KVM_SET_MSRS, 0x10, &zero) != 1) FAIL("tsc: KVM_SET_MSRS TSC");
	unsigned long long gap = __builtin_ia32_rdtsc() - h0;   /* the 20 ms in host cycles */
	msr_io(v0, KVM_GET_MSRS, 0x10, &a);
	msr_io(v1, KVM_GET_MSRS, 0x10, &b);
	unsigned long long d = a > b ? a - b : b - a;
	if (d > gap / 4)
		FAIL("tsc: two vcpus set to 0 20 ms apart read %llu cycles apart (the 20 ms: %llu)", d, gap);
	close(v0);
	close(v1);
	close(vm);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);   /* a hang still shows how far it got */
	if (!has_vmx()) { printf("SKIP\n"); return 0; }
	check_node();
	int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) { printf("FAIL: open /dev/kvm: %s\n", strerror(errno)); return 1; }
	int api = ioctl(kvm, KVM_GET_API_VERSION, 0);
	if (api != KVM_API_VERSION) FAIL("KVM_GET_API_VERSION %d", api);
	expect_errno("unknown /dev/kvm ioctl", ioctl(kvm, KVM_IO(0xFE), 0), ENOTTY);
	test_guest(kvm);
	test_tables(kvm);
	test_guest2(kvm);
	test_apic(kvm);
	test_x2apic(kvm);
	test_dirty_log(kvm);
	test_romem(kvm);
	test_stos(kvm);
	test_movs_dev(kvm);
	test_kvmclock(kvm);
	test_pic_window(kvm);
	test_fork_ram(kvm, 0);
	test_fork_ram(kvm, 1);
	test_kick(kvm);
	test_tsc_sync(kvm);
	close(kvm);
	printf(fails ? "FAILED %d\n" : "OK\n", fails);
	return fails != 0;
}
#else
int main(void)
{
	printf("SKIP\n");
	return 0;
}
#endif
