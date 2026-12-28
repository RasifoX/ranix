/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_ARCH_H
#define ASM_ARCH_H

/* What common code asks of the CPU, x86_64's answers. Every architecture
 * provides this header with the same names; common code includes it through
 * <kernel/hal.h> and never tests which architecture it is built for. */

#include <kernel/config.h>
#include <uapi/types.h>
#include <asm/context.h>

#define smp_mb()  __asm__ volatile("mfence" ::: "memory")
#define smp_rmb() __asm__ volatile("lfence" ::: "memory")
#define smp_wmb() __asm__ volatile("sfence" ::: "memory")
#define cpu_relax() __asm__ volatile("pause" ::: "memory")
#define ARCH_STACK_ALIGN 16      /* a C function's frame; the ABI has it that way */
/* the instruction cache snoops stores: nothing to do */
#define arch_flush_icache() __asm__ volatile("" ::: "memory")
static inline void arch_sync_icache(uintptr_t va, size_t len) { (void)va; (void)len; }
/* the caches are coherent with every reader: nothing to write back */
static inline void arch_clean_dcache(uintptr_t va, size_t len) { (void)va; (void)len; }

/* This CPU's context and the task it runs, one load each (cpu_context_t's first
 * two words). volatile: a task may be on another CPU after any switch. */
#define ARCH_CPU_CTX()  ({ void *c_; __asm__ volatile("movq %%gs:0, %0" : "=r"(c_)); c_; })
#define ARCH_CURRENT()  ({ void *t_; __asm__ volatile("movq %%gs:8, %0" : "=r"(t_)); t_; })

/* Interrupts off and back. STI or CLI by the saved flag, not POPF, which is
 * microcoded and costs as much as a locked instruction. */
#define ARCH_IRQ_INLINE 1
/* Only a store and a later load can pass each other here, and no locked instruction */
#define ARCH_STRONG_ORDER 1

static inline uint64_t arch_irq_save(void)
{
	uint64_t flags;
	__asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
	return flags;
}
static inline void arch_irq_restore(uint64_t flags)
{
	if (flags & 0x200) __asm__ volatile("sti" ::: "memory");   /* IF */
	else __asm__ volatile("cli" ::: "memory");
}

static inline void arch_user_access_begin(void) { __asm__ volatile("" ::: "memory"); }
static inline void arch_user_access_end(void)   { __asm__ volatile("" ::: "memory"); }

/* Write CPU cache lines back to memory for a device that does not snoop (the
 * GPU's page walk, the display): one line, or a range (CLFLUSHOPT where the CPU
 * has it, fenced) */
static inline void arch_dcache_wb_line(void *p) { __asm__ volatile("clflush (%0)" :: "r"(p) : "memory"); }
void arch_dcache_wb_range(void *p, size_t len);
/* the same memory may be mapped again with other cache attributes (PAT) */
#define ARCH_ALIAS_MAP_OK  1
/* the kernel can run code outside itself (kernel/domain.c) */
#define ARCH_HAS_DOMAINS   1

/* the free-running cycle counter (TSC) */
static inline uint64_t arch_counter(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return (uint64_t)hi << 32 | lo;
}

/* a hardware random word (RDSEED, else RDRAND): 1 with *out filled, 0 without one */
int arch_hw_random64(uint64_t *out);

#define ARCH_AUDIT_ARCH    0xc000003eu             /* AUDIT_ARCH_X86_64: seccomp_data.arch */
#define ARCH_UTS_MACHINE   "x86_64"
#define ARCH_ELF_HWCAP     0               /* AT_HWCAP: x86-64 glibc reads CPUID itself */
#define ARCH_ELF_HWCAP2    0
#define ARCH_ELF_PLATFORM  "x86_64"        /* AT_PLATFORM */
#define ARCH_ELF_CLASS     2                       /* ELFCLASS64 */
#define ARCH_ELF_DATA      1                       /* ELFDATA2LSB */
/* where an ET_DYN run without an interpreter (a loader itself) goes */
#define ARCH_ELF_LOADER_BASE 0x100000000ULL
#define ARCH_ELF_MACHINE   62                      /* EM_X86_64 */
#define ARCH_MODULES       MOD_X86                 /* its column in /sys/module (kernel/fs/sysfs.c) */
#define ARCH_EPOLL_EVENT_BYTES 12                  /* struct epoll_event is packed */
/* the lowest kernel virtual address: a pointer below it is not the kernel's */
#define ARCH_KERNEL_VA_MIN 0xFFFF000000000000UL
#define ARCH_IOREMAP_BASE  0xFFFFFFFFC0000000UL
#ifdef CONFIG_MODULE_LOAD
/* Code of modules (kernel/module.c): the end of ioremap's window, so that a signed
 * 32-bit distance reaches from any of it to any of the kernel's image. */
#define ARCH_MODULE_BASE   0xFFFFFFFFEF000000UL
#define ARCH_MODULE_SIZE   (256UL << 20)
#define ARCH_IOREMAP_END   ARCH_MODULE_BASE
#endif
/* kernel/mm/vmap.c: one entry of the top table, above the direct map */
#define ARCH_VMAP_BASE     0xFFFF900000000000UL
#define ARCH_VMAP_SIZE     (1UL << 39)
#define ARCH_VMAP_TOP_SPAN (1UL << 39)

/* a core file's NT_PRSTATUS registers: how many, and filled from a saved
 * user context in the order the arch's user_regs_struct has them */
#define ARCH_CORE_NGREG    27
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

/* CRC-32C of a buffer (kernel/lib/crc32c.h) by the SSE4.2 instruction, which
 * works on general registers: 1 when done, 0 without it. */
int arch_crc32c(uint32_t *crc, const void *buf, size_t len);

/* ERMS: one rep movsb / rep stosb beats a C loop from ~64 bytes, aligned or
 * not. 1 when done, 0 to leave it to the generic loop. */
static inline int arch_memcpy_fast(void *dst, const void *src, size_t n)
{
	if (n < 64) return 0;
	__asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) :: "memory");
	return 1;
}
static inline int arch_memset_fast(void *dst, int c, size_t n)
{
	if (n < 64) return 0;
	__asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(c) : "memory");
	return 1;
}

/* an undefined instruction: the trap every board takes (panic_test) */
static inline void arch_trap_undefined(void) { __asm__ volatile("ud2"); }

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
