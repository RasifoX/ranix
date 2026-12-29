/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef PCI_H
#define PCI_H

#include <uapi/types.h>

/* PCI config space access (x86_64 port I/O) */
/* configuration space as the platform reaches it (arch or board code; no PCI:
 * reads all ones, writes go nowhere) */
uint32_t arch_pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg);
void     arch_pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v);
void     arch_pci_cfg_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v);

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg);
uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg);
void     pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v);
void     pci_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint16_t v);
/* A true byte cycle: for registers whose neighbours must not be rewritten, such
 * as a device hidden from the reads a read-modify-write would rely on. */
void     pci_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v);

// Returns 0 on success, fills *bus/*dev/*fn
/* the functions found when the bus was read (once, on first use), by index */
int pci_func_count(void);
int pci_func_at(int i, uint8_t *bus, uint8_t *devn, uint8_t *fn, uint32_t *id, uint32_t *cls);
/* A function's index in that list, or -1; and its regions as sized then (BARs
 * 0-5, the expansion ROM as PCI_RES_ROM): Linux's resource flag bits, size 0
 * for none. For /sys/bus/pci/devices/<addr>/resource and the like. */
#define PCI_NUM_RES      7
#define PCI_RES_ROM      6
#define PCI_RES_FIXED    0x00000010u   /* not movable: legacy IDE ports */
#define PCI_RES_IO       0x00000100u
#define PCI_RES_MEM      0x00000200u
#define PCI_RES_PREFETCH 0x00002000u
#define PCI_RES_READONLY 0x00004000u
#define PCI_RES_MEM64    0x00100000u
int pci_func_index(uint8_t bus, uint8_t devn, uint8_t fn);
int pci_func_resource(int i, int r, uint64_t *start, uint64_t *size, uint32_t *flags);
/* An address for a 64-bit BAR (r: its first) that firmware left at zero, of a
 * function on a root bus: after the last one firmware gave out above 4 GB, since
 * the window it lies in is told only in AML. Drivers call it from their probe. 0,
 * or -1: none there, or the BAR did not take it. */
int pci_assign_bar64(int i, int r, uint64_t *start);
/* The bridge function i sits behind (its index), or -1 on a root bus. */
int pci_func_parent(int i);
/* A driver that took a function names itself with Linux's name for that
 * driver ("ahci", "i915"): /sys/bus/pci/drivers/NAME, the function's driver
 * link and DRIVER= in its uevent. name must stay (a string constant). */
void pci_set_driver(uint8_t bus, uint8_t devn, uint8_t fn, const char *name);
const char *pci_func_driver(int i);
/* A driver by the ids it takes, or by the class of device it drives whoever made
 * it (AHCI, NVMe). pci_register_driver calls probe once for every
 * function that matches and has no driver yet, in bus order; probe allocates
 * the state of that one device and returns 0 when it took it. A driver written
 * to this has no "the device": the second card is one more call. Returns how
 * many it took. */
typedef struct { uint16_t vendor, device; } pci_id_t;
typedef struct { uint8_t bus, dev, fn; uint16_t vendor, device; } pci_fn_t;
typedef struct {
	const char     *name;     /* Linux's name for the driver, as for pci_set_driver */
	const pci_id_t *ids;      /* ends with vendor 0 */
	int           (*probe)(const pci_fn_t *f);
	uint32_t        cls;      /* class, subclass, interface (0x010601), with ids NULL */
} pci_driver_t;
int pci_register_driver(const pci_driver_t *drv);
int pci_find(uint16_t vendor, uint16_t device, uint8_t *bus, uint8_t *devn, uint8_t *fn);
int pci_find_nth(uint16_t vendor, uint16_t device, int n, uint8_t *bus, uint8_t *devn, uint8_t *fn);
int pci_find_class(uint8_t cls, uint8_t sub, uint8_t prog, uint8_t *bus, uint8_t *devn, uint8_t *fn);
int pci_find_class_nth(uint8_t cls, uint8_t sub, uint8_t prog, int n, uint8_t *bus, uint8_t *devn, uint8_t *fn);

/* capability list walk (feature discovery) */
int     pci_cap_ids(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t *ids, int max);
void    pci_msgs_off(uint8_t b, uint8_t d, uint8_t f);   /* MSI and MSI-X */
uint8_t pci_find_cap(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t cap_id);
int pci_msi_enable(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t vector);   /* x86_64 */
/* One MSI message, addr and data as the platform's interrupt controller takes
 * them, enabled; -1 when the function has no MSI or cannot reach addr */
int pci_msi_write(uint8_t bus, uint8_t dev, uint8_t fn, uint64_t addr, uint16_t data);
/* The bytes a BAR decodes (is64: with the one after it), 0 for none: found by
 * writing it, so its device's decoding is off meanwhile and it is put back. */
uint64_t pci_bar_size(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, int is64);
/* kernel/irq.c's number for the line the function's interrupt pin is wired to, as
 * the platform has it; -1: no pin, or a line that goes nowhere */
int  arch_pci_intx(uint8_t bus, uint8_t dev, uint8_t fn);
#define PCI_CAP_PM    0x01   /* power management */
#define PCI_CAP_MSI   0x05
#define PCI_CAP_VNDR  0x09   /* vendor-specific (virtio modern) */
#define PCI_CAP_PCIE  0x10   /* PCI Express */
#define PCI_CAP_MSIX  0x11

/* One function through a sleep (kernel/pci_sleep.c): pm_ops_t's pci names it, and
 * kernel/suspend.c does the rest. A driver fills in the first line. */
typedef struct pci_sleep_dev {
	uint8_t  bus, dev, fn;
	uint8_t  down, cold;                /* cold: its power was off, it knows nothing any more */
	uint8_t  no_ext;
	uint8_t  lost;                      /* it did not come back: its driver's resume finds this and leaves the card alone */
	uint16_t devctl, linkctl, devctl2, msix;
	uint32_t head[16], msi[4];
	volatile uint32_t *table;            /* MSI-X: its table, and what it held */
	uint32_t *entries, words;
	volatile uint32_t *ext;              /* its extended configuration space, if there is a way to it */
	uint32_t bar_size[6], latency, l1ss[2];
} pci_sleep_t;
void pci_sleep(pci_sleep_t *s);
void pci_wake(pci_sleep_t *s);
/* When all have gone to sleep: the slots whose power the firmware can switch off, if
 * nothing in them is awake; and on again before the first of them wakes. */
void pci_cut_power(pci_sleep_t *const *all, int n);
void pci_give_power(void);
void pci_survives_cut(uint8_t bus, uint8_t dev, uint8_t fn);     /* its driver sees by itself that it starts from nothing */
int  acpi_pci_can_cut(uint8_t dev, uint8_t fn);                  /* the bridge on bus 0: drivers/acpi/pci_power.c */
int  acpi_pci_power(uint8_t dev, uint8_t fn, int on);
uint64_t acpi_pci_ext(uint8_t bus, uint8_t dev, uint8_t fn);    /* where its 4 KB of configuration are (MCFG); 0: not known */
void acpi_low_power(int in);                                    /* s2idle begins, ends: drivers/acpi/low_power.c */

#define PCI_VENDOR_ID   0x00
#define PCI_DEVICE_ID   0x02
#define PCI_COMMAND     0x04
#define PCI_CLASS       0x08   /* revision, then the class code's three bytes */
#define PCI_HEADER      0x0C   /* header type in bits 16-22, bit 23: several functions */
#define PCI_BAR0        0x10
#define PCI_BAR1        0x14
#define PCI_BAR5        0x24
#define PCI_INT_LINE    0x3C   /* IRQ line (low byte), int pin (next byte) */

#define PCI_CLASS_HOST  0x0600 /* a host bridge: class and subclass */

#define PCI_CMD_IO      0x01
#define PCI_CMD_MEM     0x02
#define PCI_CMD_MASTER  0x04
#define PCI_CMD_INTX_OFF 0x400   /* the shared interrupt line stays quiet */

#endif
