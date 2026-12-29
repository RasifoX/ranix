/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Platform services a board may not have: a hardware watchdog with reset on
 * panic, a persistent RAM log, a deeper idle state, the tick profiler. Common
 * code calls them unconditionally; here they do nothing, and a platform that
 * has one links its own definition, which takes the place of the weak one
 * below. No architecture test anywhere in common code. */
#include <uapi/types.h>
#include <kernel/watchdog.h>
#include <kernel/kprintf.h>
#include <kernel/pstore.h>
#include <kernel/hal.h>
#include <kernel/pci.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/buddy.h>
#include <kernel/sysvipc.h>
#include <kernel/sigframe.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/termios_abi.h>
#include <asm/mmu.h>
#include <drivers/serial/uart.h>

#define WEAK __attribute__((weak))

WEAK void uart_tty_write(const char *s, size_t n, int may_sleep)
{
	(void)may_sleep;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '\n') uart_putc('\r');
		uart_putc(s[i]);
	}
}

WEAK void watchdog_init(void) {}
WEAK void watchdog_start(void) {}
WEAK void watchdog_touch(void) {}
WEAK void watchdog_boot_done(void) {}
WEAK void watchdog_sleep(void) {}
WEAK void watchdog_off(void) {}
WEAK void watchdog_over_reset(void) {}
WEAK void watchdog_wake(void) {}

WEAK void panic_reset_begin(const char *msg) { (void)msg; }
WEAK void panic_reset_nested(void) {}
WEAK void panic_reset_finish(void) {}
WEAK int  panic_will_reset(void) { return 0; }

WEAK int  pstore_region(uint64_t lowest_free, uint64_t *base, uint64_t *size)
{
	(void)lowest_free; (void)base; (void)size;
	return -1;                                /* nothing to keep out of the allocator */
}
WEAK void pstore_cancel(void) {}
WEAK void pstore_attach(void) {}
WEAK void pstore_putc(char c) { (void)c; }
WEAK void pstore_commit(void) {}
WEAK void pstore_beat(uint64_t ticks) { (void)ticks; }
WEAK void pstore_end(uint32_t state, const char *reason) { (void)state; (void)reason; }
WEAK uint64_t pstore_prev_size(void) { return 0; }
WEAK size_t   pstore_prev_read(uint64_t off, char *buf, size_t len) { (void)off; (void)buf; (void)len; return 0; }
WEAK int      pstore_prev_summary(char *buf, int cap) { (void)buf; (void)cap; return 0; }

WEAK void arch_idle_init(void) {}
WEAK void prof_init(void) {}

/* no PCI bus: every slot reads empty */
/* /dev/mem (drivers/char/mem.c): may root map the physical page at pa? Only a
 * board that knows its register windows says yes, and never for RAM, as Linux's
 * STRICT_DEVMEM: with no board answer nothing is mapped. */
WEAK void arch_sync_icache_page(uint64_t pa, uint64_t uva)
{
	(void)uva;
	arch_sync_icache((uintptr_t)PHYS_TO_VIRT(pa), PAGE_SIZE);
}

WEAK int arch_kaddr_unreadable(uint64_t addr) { (void)addr; return 0; }

WEAK int arch_frame_step(uintptr_t *fp, uintptr_t *ret)
{
    uintptr_t f = *fp;
    if (!f || (f & (sizeof(void *) - 1)) || (uint64_t)f < ARCH_KERNEL_VA_MIN) return 0;
    const uintptr_t *w = (const uintptr_t *)f;
    if (arch_kaddr_unreadable((uintptr_t)&w[ARCH_FRAME_UP]) || arch_kaddr_unreadable((uintptr_t)&w[ARCH_FRAME_RET])) return 0;
    uintptr_t up = w[ARCH_FRAME_UP];
    uintptr_t ra = w[ARCH_FRAME_RET];
    if (!up || (up & (sizeof(void *) - 1)) || up <= f || up - f > 65536) return 0;
    *fp = up;
    *ret = ra;
    return 1;
}

/* SysV IPC structs in the 64-bit layout, as the kernel keeps them */
static unsigned long ipc_ds_size(int kind)
{
	return kind == SYSVIPC_SHM ? sizeof(shmid_ds_t) : kind == SYSVIPC_SEM ? sizeof(semid_ds_t) :
	       kind == SYSVIPC_SHMINFO ? sizeof(shminfo_t) : kind == SYSVIPC_SHM_INFO ? sizeof(shm_info_t) :
	       sizeof(msqid_ds_t);
}
WEAK long arch_ipc_ds_out(int kind, void *ubuf, const void *kds)
{
	return copy_to_user(ubuf, kds, ipc_ds_size(kind)) ? -EFAULT : 0;
}
WEAK long arch_ipc_ds_in(int kind, void *kds, const void *ubuf)
{
	return copy_from_user(kds, ubuf, ipc_ds_size(kind)) ? -EFAULT : 0;
}

/* a frame that fits the ABI's MINSIGSTKSZ (include/kernel/sigframe.h) */
WEAK unsigned long arch_sigframe_max(void) { return ARCH_MINSIGSTKSZ; }

/* no hardware watchdog timer (include/kernel/watchdog.h) */
WEAK const wdog_hw_t *board_watchdog(int asked) { (void)asked; return NULL; }
WEAK uint64_t arch_wdog_ns(void) { return arch_mono_ns(); }
WEAK void arch_wdog_delay_us(void) { for (volatile int i = 0; i < 200; i++) cpu_relax(); }

/* data caches that do not alias: one colour (include/kernel/mm/pmm.h) */
WEAK uint32_t arch_cache_colours(void) { return 1; }

WEAK void arch_ioports_each(void (*cb)(uint32_t, uint32_t, const char *, int, void *), void *ud)
{
	(void)cb; (void)ud;   /* no port I/O space */
}

WEAK int arch_devmem_allowed(uint64_t pa)
{
	(void)pa;
	return 0;
}

WEAK uint32_t arch_pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	(void)bus; (void)dev; (void)fn; (void)reg;
	return 0xFFFFFFFFu;
}
WEAK void arch_pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v)
{
	(void)bus; (void)dev; (void)fn; (void)reg; (void)v;
}
WEAK void arch_pci_cfg_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v)
{
	(void)bus; (void)dev; (void)fn; (void)reg; (void)v;
}
WEAK int arch_pci_intx(uint8_t bus, uint8_t dev, uint8_t fn) { (void)bus; (void)dev; (void)fn; return -1; }

/* termios and ioctl numbers in the generic layout: nothing to convert */
WEAK int termios_to_user(void *u, const uint8_t *k, int two)
{
	return copy_to_user(u, k, two ? TERMIOS2_K_SIZE : TERMIOS_K_SIZE) ? -EFAULT : 0;
}
WEAK int termios_from_user(uint8_t *k, const void *u, int two)
{
	return copy_from_user(k, u, two ? TERMIOS2_K_SIZE : TERMIOS_K_SIZE) ? -EFAULT : 0;
}
WEAK uint32_t arch_ioctl_cmd(uint32_t cmd) { return cmd; }

/* struct termio in the generic layout: 17 bytes written (the 18th is padding) */
WEAK int termio_to_user(void *u, const uint8_t *k)
{
	uint8_t t[17];
	for (int i = 0; i < 4; i++) { uint32_t v; memcpy(&v, k + 4 * i, 4); uint16_t s = (uint16_t)v; memcpy(t + 2 * i, &s, 2); }
	t[8] = k[16];
	memcpy(t + 9, k + 17, 8);
	return copy_to_user(u, t, sizeof t) ? -EFAULT : 0;
}
WEAK int termio_from_user(uint8_t *k, const void *u)
{
	uint8_t t[17];
	if (copy_from_user(t, u, sizeof t)) return -EFAULT;
	for (int i = 0; i < 4; i++) {
		uint32_t v; uint16_t s;
		memcpy(&v, k + 4 * i, 4); memcpy(&s, t + 2 * i, 2);
		v = (v & 0xffff0000u) | s;
		memcpy(k + 4 * i, &v, 4);
	}
	k[16] = t[8];
	memcpy(k + 17, t + 9, 8);
	return 0;
}

/* errno values are the generic ones (asm: mips renumbers them) */
WEAK int arch_errno_value(int e) { return e; }
WEAK int arch_errno_generic(int e) { return e; }

/* ranix.wdtest=stack where the arch has no way to break its stack on purpose */
WEAK void arch_wdtest_bad_stack(void) { kpanic("wdtest: no bad-stack injection on this arch"); }

/* an arch whose frames still carry the FPU state has nothing to keep apart */
WEAK void arch_fpu_save(process_t *p) { (void)p; }
WEAK void arch_fpu_load(process_t *p) { (void)p; }
WEAK void arch_fpu_init(process_t *p) { (void)p; }
WEAK void arch_fpu_switch(process_t *prev, process_t *next) { (void)prev; (void)next; }

/* /proc/kvm_exits where the arch runs no guests: empty */
WEAK int arch_kvm_exits_fill(char *buf, size_t sz) { (void)buf; (void)sz; return 0; }

/* Kernel stacks from the direct map where the arch has no guarded window */
WEAK uint8_t *arch_kstack_alloc(int order)
{
	void *p = buddy_alloc(order);
	return p ? (uint8_t *)PHYS_TO_VIRT((uint64_t)(uintptr_t)p) : NULL;
}
WEAK void arch_kstack_free(uint8_t *ks, int order) { buddy_free(VIRT_TO_PHYS(ks), order); }

/* no hard lockup detector on this arch */
WEAK void nmi_watchdog_touch(void) {}
WEAK int nmi_watchdog_counts(uint32_t *out, int max) { (void)out; (void)max; return -1; }
WEAK void cpu_unwatch(void) { }
WEAK void cpu_watch(void) { }
