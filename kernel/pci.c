/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/pci.h>
#include <kernel/kprintf.h>
#include <asm/arch.h>

/* Configuration space as the platform reaches it (port I/O on a PC, ECAM
 * elsewhere): arch_pci_cfg_* in the arch or board code, the no-PCI answers of
 * kernel/optional.c without one. Everything below is the same on every one. */
uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	return arch_pci_cfg_read32(bus, dev, fn, reg);
}

uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	return (uint16_t)(arch_pci_cfg_read32(bus, dev, fn, reg) >> ((reg & 2) * 8));
}

void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v)
{
	arch_pci_cfg_write32(bus, dev, fn, reg, v);
}

void pci_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint16_t v)
{
	uint32_t cur = arch_pci_cfg_read32(bus, dev, fn, reg);
	int shift = (reg & 2) * 8;
	cur = (cur & ~(0xFFFFu << shift)) | ((uint32_t)v << shift);
	arch_pci_cfg_write32(bus, dev, fn, reg, cur);
}

/* a byte alone: the neighbours may be write-1-to-clear */
void pci_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v)
{
	arch_pci_cfg_write8(bus, dev, fn, reg, v);
}

/* The functions on the buses, read once, as Linux enumerates the bus once
 * (pci_scan_slot: functions 1-7 only when function 0 says multifunction).
 * Every lookup used to walk all 256 x 32 x 8 slots through configuration
 * space; under KVM each read is an exit, and the twenty drivers that look
 * for their device spent about 7 s of the boot doing it. Only ids and class
 * are kept; a driver reads everything else live. */
#define PCI_MAX_FUNCS 512
typedef struct { uint8_t b, d, f; uint32_t id, cls; } pci_func_t;
static pci_func_t pci_funcs[PCI_MAX_FUNCS];
static int pci_nfuncs;
static volatile int pci_state;   /* 0 not read, 1 being read, 2 read */

static void pci_scan(void)
{
	int n = 0;
	for (int b = 0; b < 256; b++)
		for (int d = 0; d < 32; d++) {
			uint32_t id0 = pci_read32((uint8_t)b, (uint8_t)d, 0, PCI_VENDOR_ID);
			if ((id0 & 0xFFFF) == 0xFFFF || (id0 & 0xFFFF) == 0) continue;
			uint8_t hdr = (uint8_t)(pci_read32((uint8_t)b, (uint8_t)d, 0, 0x0C) >> 16);
			int nf = (hdr & 0x80) ? 8 : 1;
			for (int f = 0; f < nf; f++) {
				uint32_t id = f ? pci_read32((uint8_t)b, (uint8_t)d, (uint8_t)f, PCI_VENDOR_ID) : id0;
				if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) continue;
				if (n == PCI_MAX_FUNCS) {
					kprintf(KERN_WARN "pci: more than %d functions; the rest are not seen\n", PCI_MAX_FUNCS);
					pci_nfuncs = n;
					return;
				}
				pci_funcs[n].b = (uint8_t)b; pci_funcs[n].d = (uint8_t)d; pci_funcs[n].f = (uint8_t)f;
				pci_funcs[n].id = id;
				pci_funcs[n].cls = pci_read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x08);
				n++;
			}
		}
	pci_nfuncs = n;
}

static void pci_ensure(void)
{
	if (__atomic_load_n(&pci_state, __ATOMIC_ACQUIRE) == 2) return;
	int zero = 0;
	if (__atomic_compare_exchange_n(&pci_state, &zero, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		pci_scan();
		__atomic_store_n(&pci_state, 2, __ATOMIC_RELEASE);
		return;
	}
	while (__atomic_load_n(&pci_state, __ATOMIC_ACQUIRE) != 2) cpu_relax();
}

int pci_func_count(void) { pci_ensure(); return pci_nfuncs; }

int pci_func_at(int i, uint8_t *b, uint8_t *d, uint8_t *f, uint32_t *id, uint32_t *cls)
{
	pci_ensure();
	if (i < 0 || i >= pci_nfuncs) return -1;
	*b = pci_funcs[i].b; *d = pci_funcs[i].d; *f = pci_funcs[i].f;
	if (id) *id = pci_funcs[i].id;
	if (cls) *cls = pci_funcs[i].cls;
	return 0;
}

int pci_find(uint16_t vendor, uint16_t device, uint8_t *rbus, uint8_t *rdev, uint8_t *rfn)
{
	return pci_find_nth(vendor, device, 0, rbus, rdev, rfn);
}

/* The n-th (from 0) function-0 device with this vendor:device, in bus order:
 * a second NIC of the same model is n = 1. */
int pci_find_nth(uint16_t vendor, uint16_t device, int n,
                 uint8_t *rbus, uint8_t *rdev, uint8_t *rfn)
{
	pci_ensure();
	for (int i = 0; i < pci_nfuncs; i++) {
		pci_func_t *p = &pci_funcs[i];
		if (p->f == 0 && (p->id & 0xFFFF) == vendor && (p->id >> 16) == device && n-- == 0) {
			*rbus = p->b; *rdev = p->d; *rfn = 0;
			return 0;
		}
	}
	return -1;
}

/* Find a device by class/subclass/prog-IF (scans all functions). Lets us match
 * any vendor's AHCI controller (class 01:06:01) rather than a fixed device ID. */
int pci_find_class(uint8_t cls, uint8_t sub, uint8_t prog,
                   uint8_t *rbus, uint8_t *rdev, uint8_t *rfn)
{
	return pci_find_class_nth(cls, sub, prog, 0, rbus, rdev, rfn);
}

/* The n-th such function (0 the first), for a driver that takes every one: a
 * laptop carries several xHCI controllers, each with ports of its own. */
int pci_find_class_nth(uint8_t cls, uint8_t sub, uint8_t prog, int n,
                       uint8_t *rbus, uint8_t *rdev, uint8_t *rfn)
{
	pci_ensure();
	for (int i = 0; i < pci_nfuncs; i++) {
		uint32_t c = pci_funcs[i].cls;
		if ((c >> 24) == cls && ((c >> 16) & 0xFF) == sub && ((c >> 8) & 0xFF) == prog && n-- == 0) {
			*rbus = pci_funcs[i].b; *rdev = pci_funcs[i].d; *rfn = pci_funcs[i].f;
			return 0;
		}
	}
	return -1;
}

static uint8_t pci_read8(uint8_t b, uint8_t d, uint8_t f, uint8_t r)
{
	return (uint8_t)(pci_read32(b, d, f, r) >> ((r & 3) * 8));
}

/* Walk the PCI capability list (status bit 4 → cap ptr at 0x34 → next-linked
 * chain). Fills up to max capability IDs, returns the count. */
int pci_cap_ids(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t *ids, int max)
{
	uint16_t status = pci_read16(bus, dev, fn, 0x06);
	if (!(status & 0x10)) return 0;            /* no capability list */
	int n = 0, guard = 0;
	uint8_t off = pci_read8(bus, dev, fn, 0x34) & 0xFC;
	while (off >= 0x40 && guard++ < 48) {
		uint8_t id   = pci_read8(bus, dev, fn, off);
		uint8_t next = pci_read8(bus, dev, fn, off + 1);
		if (id == 0xFF) break;
		if (n < max) ids[n] = id;
		n++;
		off = next & 0xFC;
	}
	return n;
}

/* Offset of the capability with the given ID, or 0 if absent. */
uint8_t pci_find_cap(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t cap_id)
{
	uint16_t status = pci_read16(bus, dev, fn, 0x06);
	if (!(status & 0x10)) return 0;
	int guard = 0;
	uint8_t off = pci_read8(bus, dev, fn, 0x34) & 0xFC;
	while (off >= 0x40 && guard++ < 48) {
		uint8_t id = pci_read8(bus, dev, fn, off);
		if (id == 0xFF) break;
		if (id == cap_id) return off;
		off = pci_read8(bus, dev, fn, off + 1) & 0xFC;
	}
	return 0;
}

