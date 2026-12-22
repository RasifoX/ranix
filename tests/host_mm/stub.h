/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the files of kernel/mm that are tested on the host need of the kernel
 * (host_buddy.c, host_zstore.c). RAM is one array, at physical address 0x100000
 * up; locks say when they are taken twice. */
#ifndef HOST_MM_STUB_H
#define HOST_MM_STUB_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#define PAGE_SHIFT 12
#define PAGE_SIZE  4096ul
#define PAGE_MASK  (~(PAGE_SIZE - 1))
extern uint8_t *ram;
#define RAM_BASE   0x100000ull
#define PHYS_TO_VIRT(p) ((uint64_t)(uintptr_t)(ram + ((uint64_t)(p) - RAM_BASE)))
#define VIRT_TO_PHYS(v) ((uint64_t)((uint8_t *)(uintptr_t)(v) - ram) + RAM_BASE)
typedef struct { int held; } spinlock_t;
typedef struct { int held; } mutex_t;
typedef struct { int none; } wait_queue_t;
#define SPINLOCK_INIT   { 0 }
#define MUTEX_INIT      { 0 }
#define WAIT_QUEUE_INIT { 0 }
uint64_t spin_lock_irq(spinlock_t *l);
void     spin_unlock_irq(spinlock_t *l, uint64_t f);
void     mutex_lock(mutex_t *m);
void     mutex_unlock(mutex_t *m);
void     sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t f);
void     wake_up(wait_queue_t *q);
int      arch_smp_cpu_count(void);
/* the CPU the test plays */
typedef struct { uint64_t cpu_id; uint32_t magic; int no_reclaim; } cpu_context_t;
cpu_context_t *arch_get_cpu_ctx(void);
static inline uint64_t irq_save(void) { return 0; }
static inline void irq_restore(uint64_t f) { (void)f; }
static inline int in_irq_ctx(void) { return 0; }
#define smp_wmb() __atomic_thread_fence(__ATOMIC_RELEASE)
static inline uint64_t atomic_fetch_add64(volatile uint64_t *p, uint64_t v) { return __atomic_fetch_add(p, v, __ATOMIC_RELAXED); }
void *kmalloc(size_t n);
#define KERN_ERR  ""
#define KERN_WARN ""
void kprintf(const char *fmt, ...);
#endif
