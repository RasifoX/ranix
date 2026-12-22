/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <kernel/percpu.h>
#include <kernel/sync.h>

/* the interrupt controller's numbers: asm/arch.h, where the arch's reach further */
#ifndef ARCH_NR_IRQS
#define ARCH_NR_IRQS 128
#endif
#define MAX_IRQS ARCH_NR_IRQS

static irq_handler_t handlers[MAX_IRQS];
static irq_action_t *actions[MAX_IRQS];  /* shared lines: one per device, never removed */
static spinlock_t    actions_lock = SPINLOCK_INIT;
static const char   *names[MAX_IRQS];    /* the registering driver's, for /proc/interrupts */
static const char   *chips[MAX_IRQS];    /* how it arrives: "PCI-MSI", else the line's */
static DEFINE_PER_CPU(uint64_t [MAX_IRQS], counts);   /* so the hot path needs no atomics */

void irq_init(void) {
    for (int i = 0; i < MAX_IRQS; i++)
        handlers[i] = 0;
}

void irq_register_chip(uint32_t irq, irq_handler_t handler, const char *name, const char *chip) {
    if (irq >= MAX_IRQS) return;
    names[irq] = handler ? name : NULL;
    chips[irq] = handler ? chip : NULL;
    handlers[irq] = handler;
}

void irq_register(uint32_t irq, irq_handler_t handler, const char *name) {
    irq_register_chip(irq, handler, name, "IRQ");
}

/* At the end, so /proc/interrupts lists the devices in probe order. The line may
 * be live already: irq_handle walks the list without the lock and meets either
 * the old end or the complete action. */
void irq_register_shared(uint32_t irq, irq_action_t *a)
{
    if (irq >= MAX_IRQS) return;
    a->next = NULL;
    uint64_t f = spin_lock_irq(&actions_lock);
    irq_action_t **p = &actions[irq];
    while (*p) p = &(*p)->next;
    __atomic_store_n(p, a, __ATOMIC_RELEASE);
    spin_unlock_irq(&actions_lock, f);
}

const char *irq_name(uint32_t irq, int n, const char **chip)
{
    if (irq >= MAX_IRQS) return NULL;
    if (chip) *chip = handlers[irq] ? chips[irq] : "IRQ";
    if (handlers[irq] && n-- == 0) return names[irq];
    irq_action_t *a = __atomic_load_n(&actions[irq], __ATOMIC_ACQUIRE);
    while (a && n-- > 0) a = __atomic_load_n(&a->next, __ATOMIC_ACQUIRE);
    return a ? a->name : NULL;
}

uint32_t irq_slots(void) { return MAX_IRQS; }

/* A level-triggered line with no handler refires forever and starves the machine,
 * ticks included. Interrupt controllers that can mask a line override this. */
__attribute__((weak)) void irqchip_mask_unhandled(uint32_t irq) { (void)irq; }

/* architectures without MSI routing */
__attribute__((weak)) int pci_msi_attach(uint8_t bus, uint8_t dev, uint8_t fn, irq_handler_t h, const char *name)
{
    (void)bus; (void)dev; (void)fn; (void)h; (void)name;
    return -1;
}

__attribute__((weak)) int pci_msix_attach(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t entry, irq_handler_t h, const char *name)
{
    (void)bus; (void)dev; (void)fn; (void)entry; (void)h; (void)name;
    return -1;
}

__attribute__((weak)) void pci_msix_detach(uint8_t bus, uint8_t dev, uint8_t fn, int vec)
{
    (void)bus; (void)dev; (void)fn; (void)vec;
}

void irq_handle(uint32_t irq) {
    if (irq < MAX_IRQS) (*this_cpu_ptr(&counts))[irq]++;
    irq_action_t *a = irq < MAX_IRQS ? __atomic_load_n(&actions[irq], __ATOMIC_ACQUIRE) : NULL;
    if (irq < MAX_IRQS && (handlers[irq] || a)) {
        arch_get_cpu_ctx()->wd_where = "irq_handle";
        irq_ctx_enter();
        if (handlers[irq]) handlers[irq]();
        for (; a; a = __atomic_load_n(&a->next, __ATOMIC_ACQUIRE)) a->fn(a->arg);
        irq_ctx_exit();
    } else {
        static unsigned reported;
        if (reported < 8) { reported++; kprintf(KERN_WARN "irq: unhandled #%d, masking\n", irq); }
        irqchip_mask_unhandled(irq);
    }
}

/* /proc/interrupts: 0 past the last line; *handler is 0 for an unclaimed one */
uint64_t irq_stat(uint32_t irq, int cpu, uint64_t *handler)
{
    if (irq >= MAX_IRQS || !percpu_present(cpu)) return 0;
    *handler = (uint64_t)handlers[irq];
    if (!*handler && actions[irq]) *handler = (uint64_t)actions[irq]->fn;
    return per_cpu(counts, cpu)[irq];
}
