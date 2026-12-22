/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <asm/cpuid.h>
#include <kernel/hal.h>
#include <kernel/extable.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <asm/gdt.h>
#include <kernel/proc.h>
#include <asm/cpu.h>
#include <kernel/time.h>
#include <kernel/errno.h>

uint8_t avx_on;                     /* read by the entry stubs */
uint8_t smep_on;                    /* the boot CPU turned SMEP on: so does every AP */

#define MSR_FS_BASE 0xC0000100U

/* The user's FS base and (in the kernel, put aside by swapgs) GS base live in
 * MSRs. A task's own values are p->tls_base and p->user_gs_base: they change
 * only through arch_prctl, exec and clone, never behind the kernel's back
 * (FSGSBASE is off). So a switch reads nothing, and writes an MSR only when
 * the next task's value differs from what this CPU holds. Under a hypervisor
 * that traps these MSRs (Ranix's own KVM does) every access is a VM exit: a
 * thread switch cost one rdmsr and two wrmsr, three exits, 4.6 us in a guest
 * against 0.8 us on the bare machine. */
#define MSR_KERNEL_GS_BASE 0xC0000102U

static void tls_msr_write(uint32_t msr, uint64_t v)
{
	__asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

void arch_tls_set(uint64_t fs, uint64_t kgs)
{
	cpu_context_t *c = arch_get_cpu_ctx();
	if (!c->tls_cached || c->fs_cached != fs) tls_msr_write(MSR_FS_BASE, fs);
	if (!c->tls_cached || c->kgs_cached != kgs) tls_msr_write(MSR_KERNEL_GS_BASE, kgs);
	c->fs_cached = fs;
	c->kgs_cached = kgs;
	c->tls_cached = 1;
}

/* the MSRs were written behind the cache (CPU bring-up): forget it */
void arch_tls_forget(void)
{
	arch_get_cpu_ctx()->tls_cached = 0;
}

void arch_save_tls(process_t *p)
{
	(void)p;   /* p->tls_base is always the task's: nothing to read back */
}

void arch_restore_tls(process_t *p)
{
	arch_tls_set(p->tls_base, p->user_gs_base);
	io_bitmap_switch(p);   /* arch/x86_64/ioperm.c: its ports, or none */
}


static cpu_context_t early_cpu_ctx;
static uint8_t early_irq_stack[4096] __attribute__((aligned(16)));

void arch_set_user_kstack(uint64_t kstack_top)
{
	tss_set_rsp0(kstack_top);
	/* Update the fast-access pointer in per-CPU area */
	arch_get_cpu_ctx()->kstack_top = (uint8_t *)kstack_top;
}

void arch_halt(void)  { __asm__ volatile("hlt"); }

/* MWAIT reaches the states that shut a core's clocks and caches; HLT stops at C1. The
 * hint is taken only if the local timer survives there (ARAT) and CPUID lists the state. */
static uint32_t mwait_hint;
static int mwait_ok;
static int mwait_usable;   /* MONITOR/MWAIT, ARAT and a C-state listed: deep idle may be chosen */

void arch_idle_init(void)
{
	uint32_t a, b, c, d;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0));
	if (a < 6) return;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
	if (!(c & (1u << 3))) return;              /* MONITOR/MWAIT */
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(6), "c"(0));
	if (!(a & (1u << 2))) return;              /* ARAT */
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(5), "c"(0));
	if (!(c & 1)) return;
	for (int n = 3; n >= 1; n--)               /* C6, C3, C1: hint (n-1) << 4 */
		if ((d >> (n * 4)) & 0xF) {
			mwait_hint = (uint32_t)(n - 1) << 4;
			mwait_ok = 1;
			mwait_usable = 1;
			kprintf(KERN_INFO "cpu: idle by mwait, hint 0x%x\n", mwait_hint);
			return;
		}
}

/* /sys/kernel/cstate: how deep idle goes, 0 for HLT only, n for C-state n of MWAIT */
int arch_idle_get(void) { return mwait_ok ? (int)(mwait_hint >> 4) + 1 : 0; }

int arch_idle_set(int n)
{
	if (n < 0 || n > 8) return -22;
	/* deep idle only where arch_idle_init found MWAIT usable: on a CPU without
	 * it (a VM, a Core 2 without ARAT) the instruction would fault in idle */
	if (n > 0 && !mwait_usable) return -22;
	mwait_ok = n > 0;
	mwait_hint = n > 0 ? (uint32_t)(n - 1) << 4 : 0;
	return 0;
}

void arch_idle_deep(volatile int *flag, int deep)
{
	if (!deep || !mwait_ok) {
		arch_idle_halt(flag);
		return;
	}
	__asm__ volatile("cli");
	__asm__ volatile("monitor" :: "a"(flag), "c"(0), "d"(0));
	if (*flag) { __asm__ volatile("sti"); return; }
	/* as with sti;hlt, nothing can land between the two */
	__asm__ volatile("sti; mwait" :: "a"(mwait_hint), "c"(0));
}

void arch_idle_halt(volatile int *flag)
{
	__asm__ volatile("cli");
	if (*flag) { __asm__ volatile("sti"); return; }
	/* sti enables IRQs only after the *next* instruction, so sti;hlt is an
	 * atomic pair: a resched IPI cannot slip in between, and the hlt wakes on it. */
	__asm__ volatile("sti; hlt");
}

/* A voluntary switch: schedule() lets even a busier task have the CPU (an
 * interrupt's reschedule may leave a lighter task running, see schedule()) */
void arch_yield(void)
{
	process_t *c = task_current();
	if (c) c->yielding = 1;
	__asm__ volatile("int $0x40");
}

cpu_context_t *arch_get_cpu_ctx(void)
{
	cpu_context_t *ctx;
	__asm__ volatile("movq %%gs:0, %0" : "=r"(ctx));
	return ctx;
}

void arch_syscall_init(void)
{
	/* EFER.SCE — enable syscall/sysret. EFER.NXE is set earlier in the boot/
	 * trampoline asm, before any NX-tagged PTE is walked. */
	__asm__ volatile(
		"movl $0xC0000080, %%ecx\n"
		"rdmsr\n"
		"orl  $1, %%eax\n"
		"wrmsr\n"
		::: "eax", "ecx", "edx"
	);

	/* STAR */
	uint64_t star = (0x18ULL << 48) | (0x08ULL << 32);
	__asm__ volatile(
		"movl $0xC0000081, %%ecx\n"
		"movq %0, %%rax\n"
		"movq %%rax, %%rdx\n"
		"shrq $32, %%rdx\n"
		"wrmsr\n"
		:: "r"(star) : "rax", "ecx", "rdx"
	);

	/* LSTAR */
	uint64_t lstar = (uint64_t)syscall_entry;
	__asm__ volatile(
		"movl $0xC0000082, %%ecx\n"
		"movq %0, %%rax\n"
		"movq %%rax, %%rdx\n"
		"shrq $32, %%rdx\n"
		"wrmsr\n"
		:: "r"(lstar) : "rax", "ecx", "rdx"
	);

	/* SFMASK: IF, and every flag user code can hand the kernel at syscall entry.
	 * TF would trap on the first kernel instruction, still on the user stack with
	 * the user's GS; DF reverses the kernel's string copies; NT makes iretq fault. */
	__asm__ volatile(
		"movl $0xC0000084, %%ecx\n"
		"movl $0x47700, %%eax\n"
		"xorl %%edx, %%edx\n"
		"wrmsr\n"
		::: "eax", "ecx", "edx"
	);
}

/* PAT entry 1 (PWT alone, unused otherwise) becomes write-combining. Every CPU
 * must agree. A framebuffer written through it is many times faster than uncached. */
void arch_pat_init(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x277U));
	lo = (lo & 0xFFFF00FFU) | (0x01U << 8);
	__asm__ volatile("wrmsr" :: "c"(0x277U), "a"(lo), "d"(hi));
}

/* Let the CPU choose its own frequency (HWP): left alone it sits at the base
 * clock with no turbo. Measured on a Kaby Lake laptop: one thread 30% slower than Linux, four
 * threads 64%. Asks for the full range, leaning to performance as Linux does. */
void arch_hwp_init(void)
{
	uint32_t r6[4];
	x86_cpuid(6, 0, r6);
	uint32_t a = r6[0];
	if (!(a & (1U << 7)))
		return;
	__asm__ volatile("wrmsr" :: "c"(0x770U), "a"(1U), "d"(0U));
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x771U));
	uint32_t highest = lo & 0xFF, lowest = lo >> 24;
	uint32_t req = lowest | highest << 8 | 0x80U << 24;
	__asm__ volatile("wrmsr" :: "c"(0x774U), "a"(req), "d"(0U));
}

void arch_cpu_init(void)
{
	/* Enable per-CPU area EARLY */
	early_cpu_ctx.self       = &early_cpu_ctx;
	early_cpu_ctx.current    = NULL;
	early_cpu_ctx.kstack_top = early_irq_stack + 4096;
	early_cpu_ctx.irq_stack  = early_irq_stack + 4096;
	early_cpu_ctx.cpu_id     = 0;
	early_cpu_ctx.magic      = 0xCAFEBABE;

	uint64_t gs_base = (uint64_t)&early_cpu_ctx;
	/* Set BOTH GS_BASE and KERNEL_GS_BASE to kernel context.
	 * When user syscalls, swapgs will flip them. */
	__asm__ volatile(
		"movl $0xC0000101, %%ecx\n" /* MSR_GS_BASE */
		"movq %0, %%rax\n"
		"movq %%rax, %%rdx\n"
		"shrq $32, %%rdx\n"
		"wrmsr\n"
		"movl $0xC0000102, %%ecx\n" /* MSR_KERNEL_GS_BASE */
		"wrmsr\n"
		:: "r"(gs_base) : "rax", "ecx", "rdx"
	);
	arch_tls_forget();   /* KERNEL_GS_BASE holds the kernel's now, not a task's */

	/* enable SSE and FXSAVE; CR0.WP so ring-0 stores honour the read-only PTE bit.
	 * Without WP, a kernel write to a COW-write-protected user page (e.g. pipe_read
	 * filling a user buffer that straddles a fresh COW page) writes through to the
	 * still-shared physical page instead of faulting, corrupting both mappings. */
	uint64_t cr0, cr4_val;
	__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
	cr0 &= ~(1ULL << 2);
	cr0 |= (1ULL << 1) | (1ULL << 16);
	__asm__ volatile("mov %0, %%cr0" :: "r"(cr0));

	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4_val));
	cr4_val |= (1ULL << 9);
	cr4_val |= (1ULL << 10);

	/* SMEP (CR4.20), gated on CPUID.(EAX=7,ECX=0):EBX bit7. The kernel can no
	 * longer fetch instructions from a user page — a CPU backstop on top of the
	 * W^X/NX page attributes. SMAP (CR4.21) is intentionally left off: it would
	 * fault every kernel read/write of a user buffer, and the fops read/write
	 * paths still touch user buffers directly (some via copy_*_user, some via raw
	 * memcpy), so enabling it needs every fop funnelled through the uaccess
	 * helpers first. */
	uint32_t r7[4];
	x86_cpuid(7, 0, r7);
	uint32_t ebx7 = r7[1];
	if (ebx7 & (1U << 7)) { cr4_val |= (1ULL << 20); smep_on = 1; }   /* SMEP */
	/* AVX. Software that reads CPUID without asking the OS (libopus does) runs
	 * ymm code regardless, and video and crypto want it anyway. The upper halves
	 * are kept beside the FXSAVE image; AVX-512 stays off, its state is not saved. */
	uint32_t ecx1;
	__asm__ volatile("movl $1, %%eax\n\tcpuid\n" : "=c"(ecx1) :: "eax", "ebx", "edx");
	int avx = (ecx1 & (1U << 26)) && (ecx1 & (1U << 28));
	if (avx) cr4_val |= (1ULL << 18);                /* OSXSAVE */
	__asm__ volatile("mov %0, %%cr4" :: "r"(cr4_val));
	if (avx) {
		__asm__ volatile("xsetbv" :: "a"(7), "d"(0), "c"(0));   /* x87, SSE, AVX */
		avx_on = 1;
	}

	arch_pat_init();
	arch_hwp_init();
	arch_syscall_init();
}

/* Every stub in exceptions_asm.S calls C right below such a frame, and the frame
 * lies under a 16-byte aligned top: its size keeps those calls aligned too. */
_Static_assert(sizeof(arch_context_t) % 16 == 0, "C is called below a trap frame");

void arch_context_init(arch_context_t *ctx, void (*entry)(void), uint64_t stack_top)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->rip    = (uint64_t)entry;
	ctx->cs     = GDT_KCODE;
	ctx->rflags = ARCH_SPSR_KERNEL_TASK;
	/* Where a call would have left it, 8 below a 16-byte boundary. The compiler
	 * counts on that: it writes byte 12 of an aligned stack array at base | 12.
	 * With entry on the boundary itself that was byte 4, and the net thread put
	 * an ACK's SACK option into its timestamp. A Linux peer took the clock it
	 * read there, dropped every later ACK as old, and the connection stood. */
	ctx->rsp    = (stack_top & ~15UL) - 8;
	ctx->ss     = GDT_KDATA;
}

void arch_context_init_user(arch_context_t *ctx, uint64_t entry, uint64_t ustack_top)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->rip    = entry;
	ctx->cs     = GDT_USER_CODE;
	ctx->rflags = ARCH_SPSR_USER_TASK;
	ctx->rsp    = ustack_top;
	ctx->ss     = GDT_USER_DATA;
	/* the FPU's reset state is the task's (arch_fpu_init), not the frame's */
}

/* RDSEED where the CPU has it, else RDRAND; each may come back empty for a
 * moment under load, so a few tries before giving up. 0 with neither. */
static int has_rdseed = -1, has_rdrand = -1;

int arch_hw_random64(uint64_t *out)
{
	if (has_rdseed < 0) {
		uint32_t r[4];
		x86_cpuid(1, 0, r);
		has_rdrand = (r[2] >> 30) & 1;
		x86_cpuid(7, 0, r);
		has_rdseed = (r[1] >> 18) & 1;
	}
	for (int i = 0; has_rdseed && i < 64; i++) {
		uint64_t v; uint8_t ok;
		__asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok));
		if (ok) { *out = v; return 1; }
	}
	for (int i = 0; has_rdrand && i < 64; i++) {
		uint64_t v; uint8_t ok;
		__asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
		if (ok) { *out = v; return 1; }
	}
	return 0;
}

void arch_core_regs(uint64_t *r, const arch_context_t *c)
{
	/* user_regs_struct order */
	r[0]=c->r15; r[1]=c->r14; r[2]=c->r13; r[3]=c->r12; r[4]=c->rbp; r[5]=c->rbx;
	r[6]=c->r11; r[7]=c->r10; r[8]=c->r9;  r[9]=c->r8;  r[10]=c->rax; r[11]=c->rcx;
	r[12]=c->rdx; r[13]=c->rsi; r[14]=c->rdi; r[15]=c->rax; /* orig_rax */
	r[16]=c->rip; r[17]=c->cs; r[18]=c->rflags; r[19]=c->rsp; r[20]=c->ss;
	/* r[21..26] fs_base/gs_base/ds/es/fs/gs left zero */
}

/* the TSC when it can be trusted. The wall clock was set against the clock
 * monotonic time had then, which may have been the tick before the TSC was
 * calibrated: set it again against this one. */
int arch_vdso_counter(uint32_t *mult, uint32_t *shift)
{
	tsc_calibrate();
	rtc_init();
	*shift = 28;
	*mult = (uint32_t)tsc_mult;
	return tsc_mult ? 0 : -1;
}

uint64_t arch_counter_ns(uint64_t cnt) { return tsc_ns_at(cnt); }

/* rep movsb (ERMS); on a fault rcx is still the bytes left */
unsigned long arch_copy_user(void *dst, const void *src, unsigned long n)
{
	__asm__ volatile(
	".Lcu_rep%=:\n"
	"	rep movsb\n"
	".Lcu_out%=:\n"
	_ASM_EXTABLE(".Lcu_rep%=", ".Lcu_out%=")
	: "+c"(n), "+S"(src), "+D"(dst)
	:: "memory");
	return n;
}

int arch_cas_user(uint32_t *uaddr, uint32_t old, uint32_t new, uint32_t *seen)
{
	int rc = -1;
	__asm__ volatile(
	"1:	lock cmpxchgl %[new], %[mem]\n"
	"	xorl %[rc], %[rc]\n"
	"2:\n"
	_ASM_EXTABLE("1b", "2b")
	: [rc] "+r"(rc), [mem] "+m"(*uaddr), "+a"(old)
	: [new] "r"(new) : "memory", "cc");
	*seen = old;
	return rc;
}

/* CPUID feature bits under Linux's /proc/cpuinfo names (arch/x86 cpufeatures);
 * NULL: not printed. One table per (leaf, subleaf, register). */
static const char *const cpuflag_1_edx[32] = {
	"fpu", "vme", "de", "pse", "tsc", "msr", "pae", "mce", "cx8", "apic", 0, "sep",
	"mtrr", "pge", "mca", "cmov", "pat", "pse36", "pn", "clflush", 0, "dts", "acpi",
	"mmx", "fxsr", "sse", "sse2", "ss", "ht", "tm", "ia64", "pbe" };
static const char *const cpuflag_1_ecx[32] = {
	"pni", "pclmulqdq", "dtes64", "monitor", "ds_cpl", "vmx", "smx", "est", "tm2",
	"ssse3", "cid", "sdbg", "fma", "cx16", "xtpr", "pdcm", 0, "pcid", "dca", "sse4_1",
	"sse4_2", "x2apic", "movbe", "popcnt", "tsc_deadline_timer", "aes", "xsave", 0,
	"avx", "f16c", "rdrand", "hypervisor" };
static const char *const cpuflag_x1_edx[32] = {
	[11] = "syscall", [20] = "nx", [22] = "mmxext", [25] = "fxsr_opt", [26] = "pdpe1gb",
	[27] = "rdtscp", [29] = "lm", [30] = "3dnowext", [31] = "3dnow" };
static const char *const cpuflag_x1_ecx[32] = {
	"lahf_lm", "cmp_legacy", "svm", "extapic", "cr8_legacy", "abm", "sse4a",
	"misalignsse", "3dnowprefetch", "osvw", "ibs", "xop", "skinit", "wdt", 0, "lwp",
	"fma4", "tce", 0, "nodeid_msr", 0, "tbm", "topoext", "perfctr_core", "perfctr_nb",
	0, "bpext", "ptsc", "perfctr_llc", "mwaitx" };
static const char *const cpuflag_6_eax[32] = {
	"dtherm", "ida", "arat", 0, "pln", 0, "pts", "hwp", "hwp_notify", "hwp_act_window",
	"hwp_epp", "hwp_pkg_req" };
static const char *const cpuflag_7_ebx[32] = {
	"fsgsbase", "tsc_adjust", "sgx", "bmi1", "hle", "avx2", 0, "smep", "bmi2", "erms",
	"invpcid", "rtm", "cqm", 0, "mpx", "rdt_a", "avx512f", "avx512dq", "rdseed", "adx",
	"smap", "avx512ifma", 0, "clflushopt", "clwb", "intel_pt", "avx512pf", "avx512er",
	"avx512cd", "sha_ni", "avx512bw", "avx512vl" };
static const char *const cpuflag_7_ecx[32] = {
	[1] = "avx512vbmi", [2] = "umip", [3] = "pku", [4] = "ospke", [5] = "waitpkg",
	[6] = "avx512_vbmi2", [8] = "gfni", [9] = "vaes", [10] = "vpclmulqdq",
	[11] = "avx512_vnni", [12] = "avx512_bitalg", [14] = "avx512_vpopcntdq",
	[16] = "la57", [22] = "rdpid", [25] = "cldemote", [27] = "movdiri", [28] = "movdir64b" };
static const char *const cpuflag_7_edx[32] = {
	[4] = "fsrm", [10] = "md_clear", [14] = "serialize", [28] = "flush_l1d",
	[29] = "arch_capabilities" };
static const char *const cpuflag_d1_eax[32] = { "xsaveopt", "xsavec", "xgetbv1", "xsaves" };

/* A flag whose state the OS must enable is shown only when it is: the AVX
 * family needs YMM in XCR0, AVX-512 its three ZMM components (Ranix enables
 * x87|SSE|AVX only, so AVX-512 stays hidden, as on Linux with it off). */
static int cpuflag_usable(const char *n, uint64_t xcr0)
{
	if (!strncmp(n, "avx512", 6)) return (xcr0 & 0xE6) == 0xE6;
	if (!strcmp(n, "avx") || !strcmp(n, "avx2") || !strcmp(n, "fma") || !strcmp(n, "f16c") ||
	    !strcmp(n, "vaes") || !strcmp(n, "vpclmulqdq")) return (xcr0 & 6) == 6;
	return 1;
}

static void cpuflag_put(arch_text_t *t, const char *const *names, uint32_t bits, uint64_t xcr0)
{
	for (int i = 0; i < 32; i++)
		if ((bits >> i & 1) && names[i] && cpuflag_usable(names[i], xcr0)) {
			t->str(t->c, " ");
			t->str(t->c, names[i]);
		}
}

static void cpuid_sub(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
	__asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

/* "cpuid level" .. "flags" and the address lines after bogomips, as Linux */
static void cpuinfo_features(arch_text_t *t, int tail)
{
	uint32_t r[4], max, maxx, one[4];
	cpuid_sub(0, 0, r); max = r[0];
	cpuid_sub(0x80000000, 0, r); maxx = r[0];
	cpuid_sub(1, 0, one);
	if (tail) {
		t->str(t->c, "clflush size\t: "); t->u64(t->c, ((one[1] >> 8) & 0xff) * 8);
		t->str(t->c, "\ncache_alignment\t: "); t->u64(t->c, ((one[1] >> 8) & 0xff) * 8);
		t->str(t->c, "\n");
		if (maxx >= 0x80000008) {
			cpuid_sub(0x80000008, 0, r);
			t->str(t->c, "address sizes\t: "); t->u64(t->c, r[0] & 0xff);
			t->str(t->c, " bits physical, "); t->u64(t->c, (r[0] >> 8) & 0xff);
			t->str(t->c, " bits virtual\n");
		}
		t->str(t->c, "power management:\n\n");
		return;
	}
	uint64_t xcr0 = 0;
	if (one[2] & (1u << 27)) {
		uint32_t lo, hi;
		__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
		xcr0 = ((uint64_t)hi << 32) | lo;
	}
	t->str(t->c, "fpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: ");
	t->u64(t->c, max);
	t->str(t->c, "\nwp\t\t: yes\nflags\t\t:");
	cpuflag_put(t, cpuflag_1_edx, one[3], xcr0);
	cpuflag_put(t, cpuflag_1_ecx, one[2], xcr0);
	if (maxx >= 0x80000001) {
		cpuid_sub(0x80000001, 0, r);
		cpuflag_put(t, cpuflag_x1_edx, r[3], xcr0);
		cpuflag_put(t, cpuflag_x1_ecx, r[2], xcr0);
	}
	if (max >= 6) { cpuid_sub(6, 0, r); cpuflag_put(t, cpuflag_6_eax, r[0], xcr0); }
	if (max >= 7) {
		cpuid_sub(7, 0, r);
		cpuflag_put(t, cpuflag_7_ebx, r[1], xcr0);
		cpuflag_put(t, cpuflag_7_ecx, r[2], xcr0);
		cpuflag_put(t, cpuflag_7_edx, r[3], xcr0);
	}
	if (max >= 0xd) { cpuid_sub(0xd, 1, r); cpuflag_put(t, cpuflag_d1_eax, r[0], xcr0); }
	t->str(t->c, "\n");
}

/* /proc/cpuinfo after "processor": what CPUID says, Linux's x86 field names */
void arch_cpuinfo(arch_text_t *t, int cpu)
{
	(void)cpu;
	{
		uint32_t r[12], a, bx, c, d;
#define CPUID(l) __asm__ volatile("cpuid" : "=a"(a), "=b"(bx), "=c"(c), "=d"(d) : "a"(l), "c"(0))
		char v[13], br[49];
		CPUID(0);
		((uint32_t *)v)[0] = bx; ((uint32_t *)v)[1] = d; ((uint32_t *)v)[2] = c;
		v[12] = 0;
		t->str(t->c, "vendor_id\t: "); t->str(t->c, v); t->str(t->c, "\n");
		CPUID(1);
		uint32_t fam = (a >> 8) & 15, mod = (a >> 4) & 15;
		if (fam == 15) fam += (a >> 20) & 0xFF;
		if (fam == 6 || fam >= 15) mod |= (a >> 12) & 0xF0;
		uint32_t step = a & 15;
		t->str(t->c, "cpu family\t: "); t->u64(t->c, fam); t->str(t->c, "\n");
		t->str(t->c, "model\t\t: "); t->u64(t->c, mod); t->str(t->c, "\n");
		for (uint32_t l = 0; l < 3; l++) {
			CPUID(0x80000002 + l);
			r[l * 4] = a; r[l * 4 + 1] = bx; r[l * 4 + 2] = c; r[l * 4 + 3] = d;
		}
		memcpy(br, r, 48);
		br[48] = 0;
		char *bp = br;
		while (*bp == ' ') bp++;
		t->str(t->c, "model name\t: "); t->str(t->c, bp); t->str(t->c, "\n");
		t->str(t->c, "stepping\t: "); t->u64(t->c, step); t->str(t->c, "\n");
#undef CPUID
	}
	t->str(t->c, "cpu MHz\t\t: 1000.000\n");
	t->str(t->c, "cache size\t: 4096 KB\n");
	cpuinfo_features(t, 0);
	t->str(t->c, "bogomips\t: 2000.00\n");
	cpuinfo_features(t, 1);
}

/* arch_prctl(2): the FS and GS bases a thread's TLS sits on */
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002

long sys_arch_prctl(int code, uint64_t addr)
{
	/* wrmsr #GPs in ring 0 on a non-canonical base */
	if ((code == ARCH_SET_FS || code == ARCH_SET_GS) && !access_ok((void *)addr, 0)) return -1;
	process_t *me = task_current();
	if (code == ARCH_SET_FS) {
		me->tls_base = addr;
		arch_tls_set(me->tls_base, me->user_gs_base);
		return 0;
	}
	if (code == ARCH_SET_GS) {
		/* When kernel is running, USER GS is stored in KERNEL_GS_BASE MSR. */
		me->user_gs_base = addr;
		arch_tls_set(me->tls_base, me->user_gs_base);
		return 0;
	}
	/* the bases back, as Linux; CPUID is always allowed here (GET 1), and
	 * turning it off needs CPUID faulting, which Ranix does not use: ENODEV,
	 * as Linux without X86_FEATURE_CPUID_FAULT (LTP arch_prctl01) */
	if (code == 0x1003 /* ARCH_GET_FS */ || code == 0x1004 /* ARCH_GET_GS */) {
		uint64_t v = code == 0x1003 ? me->tls_base : me->user_gs_base;
		return copy_to_user((void *)addr, &v, sizeof v) ? -EFAULT : 0;
	}
	if (code == 0x1011 /* ARCH_GET_CPUID */) return 1;
	if (code == 0x1012 /* ARCH_SET_CPUID */) return -ENODEV;
	return -EINVAL;
}

/* exec: the new image starts with no TLS bases */
void arch_reset_tls(process_t *p)
{
	p->user_gs_base = 0;
	p->tls_base = 0;
	arch_tls_set(0, 0);
}

/* monotonic ns from the TSC, else the HPET; 0 with neither */
uint64_t arch_mono_ns(void)
{
	uint64_t hns = tsc_now_ns();
	return hns ? hns : hpet_now_ns();
}

/* CLFLUSHOPT (Skylake+) pipelines where CLFLUSH serialises */
void arch_dcache_wb_range(void *p, size_t len)
{
	static int has_clflushopt = -1;
	if (has_clflushopt < 0) {
		uint32_t r[4];
		x86_cpuid(7, 0, r);
		has_clflushopt = (r[1] >> 23) & 1;
	}
	uint8_t *q = (uint8_t *)((uintptr_t)p & ~63UL), *end = (uint8_t *)p + len;
	__asm__ volatile("mfence" ::: "memory");
	if (has_clflushopt)
		for (; q < end; q += 64) __asm__ volatile("clflushopt (%0)" :: "r"(q) : "memory");
	else
		for (; q < end; q += 64) __asm__ volatile("clflush (%0)" :: "r"(q) : "memory");
	__asm__ volatile("mfence" ::: "memory");
}

/* ── a task's FPU/vector state, kept at task switches only ───────────────
 * The kernel is built with -mno-sse -mno-avx and never uses these registers,
 * so the user's values stay in them across interrupts and system calls; they
 * are put away when the task leaves the CPU and taken back when one comes in.
 * Saving them on every kernel entry, as the frames did, cost each interrupt
 * and each call two 512-byte copies and 32 ymm half moves. Layout: the fxsave
 * area, then the upper halves of ymm0-15 when AVX is on. */
void arch_fpu_save(process_t *p)
{
	__asm__ volatile("fxsave64 (%0)" :: "r"(p->fpu) : "memory");
	if (avx_on)
		__asm__ volatile(
		"vextractf128 $1, %%ymm0, 512(%0)\n\t"
		"vextractf128 $1, %%ymm1, 528(%0)\n\t"
		"vextractf128 $1, %%ymm2, 544(%0)\n\t"
		"vextractf128 $1, %%ymm3, 560(%0)\n\t"
		"vextractf128 $1, %%ymm4, 576(%0)\n\t"
		"vextractf128 $1, %%ymm5, 592(%0)\n\t"
		"vextractf128 $1, %%ymm6, 608(%0)\n\t"
		"vextractf128 $1, %%ymm7, 624(%0)\n\t"
		"vextractf128 $1, %%ymm8, 640(%0)\n\t"
		"vextractf128 $1, %%ymm9, 656(%0)\n\t"
		"vextractf128 $1, %%ymm10, 672(%0)\n\t"
		"vextractf128 $1, %%ymm11, 688(%0)\n\t"
		"vextractf128 $1, %%ymm12, 704(%0)\n\t"
		"vextractf128 $1, %%ymm13, 720(%0)\n\t"
		"vextractf128 $1, %%ymm14, 736(%0)\n\t"
		"vextractf128 $1, %%ymm15, 752(%0)\n\t"
		:: "r"(p->fpu) : "memory");
}

void arch_fpu_load(process_t *p)
{
	__asm__ volatile("fxrstor64 (%0)" :: "r"(p->fpu) : "memory");
	if (avx_on)
		__asm__ volatile(
		"vinsertf128 $1, 512(%0), %%ymm0, %%ymm0\n\t"
		"vinsertf128 $1, 528(%0), %%ymm1, %%ymm1\n\t"
		"vinsertf128 $1, 544(%0), %%ymm2, %%ymm2\n\t"
		"vinsertf128 $1, 560(%0), %%ymm3, %%ymm3\n\t"
		"vinsertf128 $1, 576(%0), %%ymm4, %%ymm4\n\t"
		"vinsertf128 $1, 592(%0), %%ymm5, %%ymm5\n\t"
		"vinsertf128 $1, 608(%0), %%ymm6, %%ymm6\n\t"
		"vinsertf128 $1, 624(%0), %%ymm7, %%ymm7\n\t"
		"vinsertf128 $1, 640(%0), %%ymm8, %%ymm8\n\t"
		"vinsertf128 $1, 656(%0), %%ymm9, %%ymm9\n\t"
		"vinsertf128 $1, 672(%0), %%ymm10, %%ymm10\n\t"
		"vinsertf128 $1, 688(%0), %%ymm11, %%ymm11\n\t"
		"vinsertf128 $1, 704(%0), %%ymm12, %%ymm12\n\t"
		"vinsertf128 $1, 720(%0), %%ymm13, %%ymm13\n\t"
		"vinsertf128 $1, 736(%0), %%ymm14, %%ymm14\n\t"
		"vinsertf128 $1, 752(%0), %%ymm15, %%ymm15\n\t"
		:: "r"(p->fpu) : "memory");
}

/* the architectural reset state: FCW 0x037f, MXCSR 0x1f80, the rest 0 */
void arch_fpu_init(process_t *p)
{
	memset(p->fpu, 0, sizeof p->fpu);
	*(uint16_t *)&p->fpu[0]  = 0x037f;
	*(uint32_t *)&p->fpu[24] = 0x1f80;
}

/* A switch from prev to next on this CPU: a task with an address space of its
 * own puts its state away (always: it may run next on another CPU) and the
 * next such task takes its own. Kernel threads have no user state to keep. */
void arch_fpu_switch(process_t *prev, process_t *next)
{
	if (prev == next) return;
	if (prev && prev->vm) arch_fpu_save(prev);
	if (next && next->vm) arch_fpu_load(next);
}
