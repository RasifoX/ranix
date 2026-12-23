/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_ARCH_H
#define ASM_ARCH_H

/* What common code asks of the CPU, MIPS32's answers (see the x86_64 header
 * for the contract). Written for the R4K-style cores: 24Kc in QEMU's Malta,
 * BMIPS4350 in the BCM63168. */

#include <uapi/types.h>
#include <asm/context.h>

#define smp_mb()  __asm__ volatile("sync" ::: "memory")
#define smp_rmb() __asm__ volatile("sync" ::: "memory")
#define smp_wmb() __asm__ volatile("sync" ::: "memory")
#define cpu_relax() __asm__ volatile("" ::: "memory")
#define ARCH_STACK_ALIGN 8       /* a C function's frame; the ABI has it that way */
#define arch_flush_icache() arch_flush_icache_all()
void arch_flush_icache_all(void);

/* written instructions reach the I-cache: write D back, invalidate I */
void arch_sync_icache(uintptr_t va, size_t len);
void arch_clean_dcache(uintptr_t va, size_t len);
/* kexec (arch/mips32/kexec.c): the stub's code, and the caches it must handle */
extern char kexec_stub[], kexec_stub_end[];
void mips_cache_geometry(uint32_t *dsize, uint32_t *dline, uint32_t *isize, uint32_t *iline);
static inline void arch_dcache_wb_line(void *p) { arch_clean_dcache((uintptr_t)p, 1); }
static inline void arch_dcache_wb_range(void *p, size_t len) { arch_clean_dcache((uintptr_t)p, len); }
#define ARCH_ALIAS_MAP_OK  0
#define ARCH_HAS_DOMAINS   0   /* no way into a domain yet (kernel/domain.h) */

static inline void arch_user_access_begin(void) { __asm__ volatile("" ::: "memory"); }
static inline void arch_user_access_end(void)   { __asm__ volatile("" ::: "memory"); }

/* CP0 Count: half the pipeline clock, 32 bits; the arch widens it */
uint64_t arch_counter(void);
static inline int arch_hw_random64(uint64_t *out) { (void)out; return 0; }

unsigned long arch_copy_user(void *dst, const void *src, unsigned long n);
/* Atomically replace a user word that still holds old with new; *seen is what it
 * held. 0, or -1 when the access faulted (through __ex_table, as above). */
int arch_cas_user(uint32_t *uaddr, uint32_t old, uint32_t new, uint32_t *seen);
static inline int arch_memcpy_fast(void *dst, const void *src, size_t n) { (void)dst; (void)src; (void)n; return 0; }
static inline int arch_memset_fast(void *dst, int c, size_t n) { (void)dst; (void)c; (void)n; return 0; }
static inline int arch_crc32c(uint32_t *crc, const void *buf, size_t len) { (void)crc; (void)buf; (void)len; return 0; }

#define ARCH_UTS_MACHINE   "mips"
#define ARCH_ELF_HWCAP     0
#define ARCH_ELF_HWCAP2    0
#define ARCH_ELF_PLATFORM  ""                      /* AT_PLATFORM: left out */
#define ARCH_AUDIT_ARCH    0x00000008u             /* AUDIT_ARCH_MIPS (big-endian, 32) */
#define ARCH_ELF_CLASS     1                       /* ELFCLASS32 */
#define ARCH_ELF_DATA      2                       /* ELFDATA2MSB */
/* where an ET_DYN run without an interpreter (a loader itself) goes */
#define ARCH_ELF_LOADER_BASE 0x20000000ULL
#define ARCH_ELF_MACHINE   8                       /* EM_MIPS */
#define ARCH_MODULES       MOD_MIPS                /* its column in /sys/module (kernel/fs/sysfs.c) */
#ifdef __MIPSEL__
#define ARCH_KEXEC_MACHINE 10                      /* Linux's KEXEC_ARCH_MIPS_LE */
#endif
#define ARCH_KERNEL_VA_MIN 0x80000000UL
#define ARCH_IOREMAP_BASE  0xC0000000UL            /* kseg2: mapped kernel space */

#define ARCH_CORE_NGREG    45
#define ARCH_CORE_EFLAGS   0x1000                  /* EF_MIPS_ABI_O32: gdb picks the ABI by it */
void arch_core_regs(uint64_t *r, const arch_context_t *c);

static inline void arch_trap_undefined(void) { __asm__ volatile(".word 0x0000000d"); }  /* break */

int arch_vdso_counter(uint32_t *mult, uint32_t *shift);
uint64_t arch_counter_ns(uint64_t cnt);

/* only the current frame's return address: MIPS frames say nothing of the
 * caller's caller (diagnostics print 0 for the rest) */
#define ARCH_RETURN_ADDRESS(n) ((n) == 0 ? __builtin_return_address(0) : (void *)0)

/* mmap flags in MIPS's numbering (MAP_ANONYMOUS 0x800...) to the generic one */
int arch_mmap_flags(int f);

/* mmap base randomization: page-number bits (16 MB, a 32-bit space has room for little more) */
#define ARCH_MMAP_RND_BITS 12

/* sockets in MIPS's numbering (SOCK_STREAM 2, SOL_SOCKET 0xffff, SO_ 0x10xx,
 * SOCK_NONBLOCK = O_NONBLOCK) to the generic one, and SO_TYPE back (errno.c) */
#define ARCH_SOL_SOCKET 0xffff   /* SOL_SOCKET as the user writes it (cmsg levels) */
int  arch_sock_type(int t);
void arch_sockopt(int *level, int *opt);
void arch_getsockopt_result(int level, int opt, void *uval);

/* poll(2)'s bits for room to write: POLLWRNORM is POLLOUT here, and POLLWRBAND
 * has the number that POLLWRNORM has elsewhere */
#define ARCH_POLLWRNORM 0x0004
#define ARCH_POLLWRBAND 0x0100

#endif
