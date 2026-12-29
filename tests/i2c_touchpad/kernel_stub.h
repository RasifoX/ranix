/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What drivers/i2c/lpss_touchpad.c and kernel/pci.c use of the kernel, for tests/host_lpss_touchpad.c */
#ifndef I2C_TOUCHPAD_KERNEL_STUB_H
#define I2C_TOUCHPAD_KERNEL_STUB_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#define KERN_INFO ""
#define KERN_WARN ""
#define kprintf(...) (stub_lines++, printf("    " __VA_ARGS__))
#define EXPORT(x)
#define EXPORT_STAY(x)
#define VM_READ 1
#define VM_WRITE 2
#define VM_NOCACHE 4
#define VM_DEVICE 8
#define INPUT_SRC_HW 0
typedef struct hw_out hw_out_t;
typedef struct pm_ops { const char *name; int (*suspend)(int); void (*resume)(int); int powers_off; struct pm_ops *next; } pm_ops_t;
extern int stub_lines;
static inline void *kmalloc(size_t n) { return calloc(1, n); }
static inline void kfree(void *p) { free(p); }
static inline uint64_t irq_save(void) { return 0; }
static inline void irq_restore(uint64_t f) { (void)f; }
static inline void cpu_relax(void) {}
uint64_t mono_ns(void);
void task_sleep_until_ns(uint64_t end);
void ksleep_ms(unsigned ms);
int  kthread_run(const char *name, void (*fn)(void *), void *arg);
void pm_register(pm_ops_t *ops);
void hwdiag_register(void (*fn)(hw_out_t *));
void hw_begin(hw_out_t *o, const char *cls, const char *name);
void hw_kv(hw_out_t *o, const char *key, uint64_t v);
void hw_end(hw_out_t *o);
const char *cmdline_get(const char *key, char *buf, size_t n);
int  cmdline_has(const char *flag);
void input_activity(int src, int pointer);
void *ioremap(uint64_t phys, size_t size, uint32_t flags);
uint32_t mmio_read32(volatile uint32_t *p);
void mmio_write32(volatile uint32_t *p, uint32_t v);
void board_foreach_mem_region(void (*cb)(uint64_t, uint64_t, void *), void *ud);
void i2c_touchpad_init(void);

static inline void input_thread_first(int on) { (void)on; }
#endif
