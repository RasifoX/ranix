/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/pci.h>
#include <kernel/kprintf.h>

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

int pci_find(uint16_t vendor, uint16_t device, uint8_t *rbus, uint8_t *rdev, uint8_t *rfn)
{
	return pci_find_nth(vendor, device, 0, rbus, rdev, rfn);
}

/* The n-th (from 0) function-0 device with this vendor:device, in bus order:
 * a second NIC of the same model is n = 1. */
int pci_find_nth(uint16_t vendor, uint16_t device, int n,
                 uint8_t *rbus, uint8_t *rdev, uint8_t *rfn)
{
	for (int b = 0; b < 256; b++) {
		for (int d = 0; d < 32; d++) {
			uint32_t id = pci_read32((uint8_t)b, (uint8_t)d, 0, PCI_VENDOR_ID);
			if ((id & 0xFFFF) == vendor && (id >> 16) == device && n-- == 0) {
				*rbus = (uint8_t)b;
				*rdev = (uint8_t)d;
				*rfn  = 0;
				return 0;
			}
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
	for (int b = 0; b < 256; b++) {
		for (int d = 0; d < 32; d++) {
			for (int f = 0; f < 8; f++) {
				uint32_t id = pci_read32((uint8_t)b, (uint8_t)d, (uint8_t)f, PCI_VENDOR_ID);
				if ((id & 0xFFFF) == 0xFFFF) continue;
				uint32_t c = pci_read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x08);
				if ((c >> 24) == cls && ((c >> 16) & 0xFF) == sub &&
				    ((c >> 8) & 0xFF) == prog && n-- == 0) {
					*rbus = (uint8_t)b; *rdev = (uint8_t)d; *rfn = (uint8_t)f;
					return 0;
				}
			}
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

