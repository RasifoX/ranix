/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_ARCH_H
#define ASM_ARCH_H

/* What common code asks of the CPU, aarch64's answers (see the x86_64 header
 * for the contract). */

#include <uapi/types.h>
#include <asm/context.h>

/* Order, not completion: dmb. Of the outer shareable domain, which holds the
 * devices that read our memory as well as the CPUs: drivers order their rings
 * with the same three. */
#define smp_mb()  __asm__ volatile("dmb osh" ::: "memory")
#define smp_rmb() __asm__ volatile("dmb oshld" ::: "memory")
#define smp_wmb() __asm__ volatile("dmb oshst" ::: "memory")
#define cpu_relax() __asm__ volatile("yield" ::: "memory")
#define ARCH_STACK_ALIGN 16      /* a C function's frame; the ABI has it that way */

/* Device registers: one plain load or store each. A hypervisor that emulates the device
 * cannot decode the forms that also move the pointer, which the compiler likes in loops. */
#define ARCH_REG_ACCESS
#define REG_ACCESS(bits, insn, reg) \
static inline uint##bits##_t reg_read##bits(uint64_t addr) \
{ \
	uint##bits##_t v; \
	__asm__ volatile("ldr" insn " %" reg "0, [%1]" : "=r"(v) : "r"(addr)); \
	return v; \
} \
static inline void reg_write##bits(uint64_t addr, uint##bits##_t val) \
{ \
	__asm__ volatile("str" insn " %" reg "0, [%1]" :: "r"(val), "r"(addr)); \
}
REG_ACCESS(8, "b", "w")
REG_ACCESS(16, "h", "w")
REG_ACCESS(32, "", "w")
REG_ACCESS(64, "", "x")
#undef REG_ACCESS

#define arch_flush_icache() __asm__ volatile("dsb ish; ic iallu; dsb ish; isb" ::: "memory")

/* Freshly written instructions at [va, va+len) (a kernel mapping) made visible
 * to every CPU's instruction cache: clean D to PoC, then invalidate I across the
 * inner-shareable domain (ic ialluis, not the CPU-local iallu) or a core the
 * process migrates to later fetches stale instructions. */
static inline void arch_sync_icache(uintptr_t va, size_t len)
{
	for (uintptr_t l = va & ~(uintptr_t)63; l < va + len; l += 64)
		__asm__ volatile("dc cvac, %0" :: "r"(l) : "memory");
	__asm__ volatile("dsb ish; ic ialluis; dsb ish; isb" ::: "memory");
}

/* write [va, va+len) back to memory for a reader with its caches off */
static inline void arch_clean_dcache(uintptr_t va, size_t len)
{
	for (uintptr_t l = va & ~(uintptr_t)63; l < va + len; l += 64)
		__asm__ volatile("dc cvac, %0" :: "r"(l) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* this CPU's context (volatile: a task may be on another CPU after any switch) */
#define ARCH_CPU_CTX()  ({ void *c_; __asm__ volatile("mrs %0, tpidr_el1" : "=r"(c_)); c_; })

/* PAN enforcement is not on yet: the hooks every user access goes through */
static inline void arch_user_access_begin(void) { __asm__ volatile("" ::: "memory"); }
static inline void arch_user_access_end(void)   { __asm__ volatile("" ::: "memory"); }

/* Write-back for a non-snooping device: the devices that read our memory on
 * these boards (virtio, the firmware framebuffer) see it coherently */
static inline void arch_dcache_wb_line(void *p) { (void)p; }
static inline void arch_dcache_wb_range(void *p, size_t len) { (void)p; (void)len; }
/* a handler set without SA_RESTORER returns through the vDSO (vdso_sigreturn) */
#define ARCH_VDSO_SIGRETURN 1
/* mismatched cache attributes for one physical page are not allowed */
#define ARCH_ALIAS_MAP_OK  0
#define ARCH_HAS_DOMAINS   0   /* no way into a domain yet (kernel/domain.h) */

/* a GICv2's shared interrupts as boards use them, those of an MSI frame included */
#define ARCH_NR_IRQS 256

/* the generic timer's virtual count */
static inline uint64_t arch_counter(void)
{
	uint64_t c;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(c));
	return c;
}

static inline int arch_hw_random64(uint64_t *out) { (void)out; return 0; }

#define ARCH_AUDIT_ARCH    0xc00000b7u             /* AUDIT_ARCH_AARCH64: seccomp_data.arch */
#define ARCH_UTS_MACHINE   "aarch64"
/* AT_HWCAP and AT_HWCAP2: what every CPU has and this kernel supports (cpufeature.c) */
uint64_t arch_elf_hwcap(int word);
#define ARCH_ELF_HWCAP     arch_elf_hwcap(0)
#define ARCH_ELF_HWCAP2    arch_elf_hwcap(1)
#define ARCH_ELF_PLATFORM  "aarch64"               /* AT_PLATFORM */
#define ARCH_ELF_CLASS     2                       /* ELFCLASS64 */
#define ARCH_ELF_DATA      1                       /* ELFDATA2LSB */
/* where an ET_DYN run without an interpreter (a loader itself) goes */
#define ARCH_ELF_LOADER_BASE 0x100000000ULL
#define ARCH_ELF_MACHINE   183                     /* EM_AARCH64 */
#define ARCH_MODULES       MOD_ARM                 /* its column in /sys/module (kernel/fs/sysfs.c) */
/* the lowest kernel virtual address: a pointer below it is not the kernel's */
#define ARCH_KERNEL_VA_MIN 0xFFFF000000000000UL
#define ARCH_IOREMAP_BASE  0xFFFFFFC000000000UL

/* a core file's NT_PRSTATUS registers: how many, and filled from a saved
 * user context in the order the arch's user_regs_struct has them */
#define ARCH_CORE_NGREG    34
void arch_core_regs(uint64_t *r, const arch_context_t *c);

/* The counter user space reads for the vDSO clock: 0 with *mult and *shift set
 * so ns = (count delta * mult) >> shift, -1 when there is none to trust (the
 * vDSO then falls back to the per-tick base). Called once at vDSO setup. */
int arch_vdso_counter(uint32_t *mult, uint32_t *shift);
/* The clock (ns, monotonic base) at a counter value already read; 0 when the
 * arch cannot say. */
uint64_t arch_counter_ns(uint64_t cnt);

/* Copy n bytes between kernel and user memory; a fault on the user side ends
 * it through __ex_table. Returns the bytes NOT copied (0 on success). */
unsigned long arch_copy_user(void *dst, const void *src, unsigned long n);
/* Atomically replace a user word that still holds old with new; *seen is what it
 * held. 0, or -1 when the access faulted (through __ex_table, as above). */
int arch_cas_user(uint32_t *uaddr, uint32_t old, uint32_t new, uint32_t *seen);

/* arch/aarch64/memory.S: 64 bytes at a time, unaligned ends as they are. 1 when
 * done, 0 to leave a few bytes to the generic loop. */
void mem_copy(void *dst, const void *src, size_t n);
void mem_fill(void *dst, uint64_t pattern, size_t n);
static inline int arch_memcpy_fast(void *dst, const void *src, size_t n)
{
	if (n < 16) return 0;
	mem_copy(dst, src, n);
	return 1;
}
static inline int arch_memset_fast(void *dst, int c, size_t n)
{
	if (n < 64) return 0;
	mem_fill(dst, (uint8_t)c * 0x0101010101010101UL, n);
	return 1;
}
static inline int arch_crc32c(uint32_t *crc, const void *buf, size_t len) { (void)crc; (void)buf; (void)len; return 0; }

/* an undefined instruction: the trap every board takes (panic_test) */
static inline void arch_trap_undefined(void) { __asm__ volatile("udf #0"); }

/* the return address n frames up, for diagnostics (frame pointers kept) */
#define ARCH_RETURN_ADDRESS(n) __builtin_return_address(n)

/* mmap flags: this ABI numbers them as the generic one does */
#define arch_mmap_flags(f) (f)

/* mmap base randomization: page-number bits (64 GB) */
#define ARCH_MMAP_RND_BITS 24

/* sockets: this ABI numbers socket types, SOL_SOCKET and the SO_ options as
 * the generic one does */
#define ARCH_SOL_SOCKET                  1   /* SOL_SOCKET as the user writes it */
#define arch_sock_type(t)                ((int)(t))
#define arch_sockopt(lv, op)             ((void)(lv), (void)(op))
#define arch_getsockopt_result(lv, op, u) ((void)(lv), (void)(op), (void)(u))

#endif
