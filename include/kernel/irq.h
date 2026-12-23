/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef IRQ_H
#define IRQ_H
#include <uapi/types.h>

typedef void (*irq_handler_t)(void);

void irq_init(void);
/* name: the driver's, as /proc/interrupts shows it ("ahci", "i8042") */
void irq_register(uint32_t irq, irq_handler_t handler, const char *name);
void irq_register_chip(uint32_t irq, irq_handler_t handler, const char *name, const char *chip);
/* A handler for one device on a line others may use too: each one on the line is
 * called with its arg and looks whether its device asked. The action belongs to
 * the driver, inside its per-device state, and stays registered for good. */
typedef struct irq_action {
    void (*fn)(void *arg);
    void *arg;
    const char *name;           /* as /proc/interrupts shows it */
    struct irq_action *next;
} irq_action_t;
void irq_register_shared(uint32_t irq, irq_action_t *a);
/* The n-th (from 0) registered on irq: its name, NULL past the last. */
const char *irq_name(uint32_t irq, int n, const char **chip);
uint32_t irq_slots(void);   /* numbers irq_stat answers for: 0 .. irq_slots()-1 */
void irq_handle(uint32_t irq);
uint64_t irq_stat(uint32_t irq, int cpu, uint64_t *handler);
void irq_dispatch(uint32_t irq);
/* Route a PCI device's MSI to a free vector and register h for it: the vector,
 * or <0 (no MSI on this architecture or device, or no vector left; poll instead). */
int  pci_msi_attach(uint8_t bus, uint8_t dev, uint8_t fn, irq_handler_t h, const char *name);
/* The same for one entry of its MSI-X table; the shared interrupt line goes off. */
int  pci_msix_attach(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t entry, irq_handler_t h, const char *name);
void pci_msix_detach(uint8_t bus, uint8_t dev, uint8_t fn, int vec);   /* vec is what attach gave; after the last one the function is back on its line */
/* Where that table is; 0 when there is one. Whoever can write it can have any
 * interrupt sent: a driver outside the kernel is not given its page. */
int  pci_msix_table(uint8_t bus, uint8_t dev, uint8_t fn, uint64_t *phys, uint32_t *bytes);
void irq_enable(void);
void irq_disable(void);
uint64_t irq_save(void);
void irq_restore(uint64_t flags);
int  irq_enabled(void);   /* 1 when this CPU takes interrupts now (arch) */
#ifdef __KERNEL__
#include <asm/arch.h>
#ifdef ARCH_IRQ_INLINE
extern inline __attribute__((gnu_inline)) uint64_t irq_save(void) { return arch_irq_save(); }
extern inline __attribute__((gnu_inline)) void irq_restore(uint64_t flags) { arch_irq_restore(flags); }
#endif
#endif

#endif