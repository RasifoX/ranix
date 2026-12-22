/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PCI bus numbers and addresses where no firmware gave them out: a kernel that
 * QEMU or a small boot loader starts directly finds every BAR and every bridge
 * empty. One walk, depth first: a bridge gets the next bus number, what is behind
 * it takes addresses one after another, and the bridge then forwards the stretch
 * they took (PCI-to-PCI Bridge Architecture Specification 1.2, chapter 3). */
#include <drivers/pci/setup.h>
#include <kernel/kprintf.h>
#include <kernel/pci.h>

/* a bridge's registers (header type 1) */
#define BR_BUSES      0x18     /* primary, secondary, subordinate, latency timer */
#define BR_IO         0x1C     /* I/O base and limit, then the secondary status */
#define BR_MEM        0x20     /* memory base and limit */
#define BR_PREF       0x24     /* prefetchable base and limit */
#define BR_PREF_HI    0x28     /* their upper halves */
#define BR_PREF_LIM   0x2C
#define BR_IO_HI      0x30
#define BR_IO_32      0x01     /* in the I/O base: 32-bit ports; else the top half is 0 */
#define BR_PREF_64    0x01     /* in the prefetchable base: takes a 64-bit address */

#define IO_STEP       0x1000ULL    /* what a bridge forwards ports in */
#define MEM_STEP      0x100000ULL  /* and memory */
#define MAX_DEPTH     8            /* bridges behind bridges */

#define BAR_IO        1u
#define BAR_64        4u
#define BAR_PREF      8u

static uint64_t up_to(uint64_t v, uint64_t step) { return (v + step - 1) & ~(step - 1); }

/* size bytes of a window, aligned to their size as a BAR decodes them; 0: none left */
static uint64_t take(pci_window_t *w, uint64_t size)
{
	uint64_t at = up_to(w->next, size);
	if (at < w->next || at >= w->end || size > w->end - at) return 0;
	w->next = at + size;
	return at;
}

/* pref64: a 64-bit prefetchable BAR may lie above 4 GB, the bridges up to the
 * root forward it there */
static void set_bars(uint8_t b, uint8_t d, uint8_t f, int nbar, pci_window_t *win, int pref64)
{
	for (int i = 0; i < nbar; i++) {
		uint8_t reg = (uint8_t)(PCI_BAR0 + 4 * i);
		uint32_t v = pci_read32(b, d, f, reg);
		int io = (v & BAR_IO) != 0, is64 = !io && (v & 6) == BAR_64 && i + 1 < nbar;
		uint64_t size = pci_bar_size(b, d, f, reg, is64), at = 0;
		if (size && io) at = take(&win[PCI_WIN_IO], size);
		if (size && !io && is64 && (v & BAR_PREF) && pref64) at = take(&win[PCI_WIN_MEM64], size);
		if (size && !io && !at) at = take(&win[PCI_WIN_MEM], size);
		if (size && !at)
			kprintf(KERN_WARN "pci: %02x:%02x.%u BAR %d: no room for %llu bytes of %s\n",
			        b, d, f, i, (unsigned long long)size, io ? "ports" : "memory");
		pci_write32(b, d, f, reg, (uint32_t)at);
		if (is64) pci_write32(b, d, f, (uint8_t)(PCI_BAR0 + 4 * ++i), (uint32_t)(at >> 32));
	}
}

static int setup_bus(uint8_t bus, int top, int last, pci_window_t *win, int pref64, int depth);

/* what was taken of a window since from, as a bridge's base and limit; an empty
 * stretch is a base above the limit: nothing is forwarded */
static void stretch(pci_window_t *w, uint64_t from, uint64_t step, uint64_t *base, uint64_t *limit)
{
	if (w->next == from) { *base = step; *limit = 0; return; }
	w->next = up_to(w->next, step);
	*base = from;
	*limit = w->next - 1;
}

static int setup_bridge(uint8_t b, uint8_t d, uint8_t f, int top, int last, pci_window_t *win, int pref64, int depth)
{
	if (top >= last || depth >= MAX_DEPTH) {
		kprintf(KERN_WARN "pci: no bus number for what is behind %02x:%02x.%u\n", b, d, f);
		return top;
	}
	int sec = top + 1;
	uint64_t from[PCI_NWIN], base, limit;
	pref64 = pref64 && (pci_read32(b, d, f, BR_PREF) & BR_PREF_64);
	for (int i = 0; i < PCI_NWIN; i++) {
		uint64_t next = up_to(win[i].next, i == PCI_WIN_IO ? IO_STEP : MEM_STEP);
		if (next < win[i].end) win[i].next = next;
		from[i] = win[i].next;
	}
	/* every number above ours is behind us until we know better */
	pci_write32(b, d, f, BR_BUSES, (uint32_t)b | (uint32_t)sec << 8 | (uint32_t)last << 16);
	top = setup_bus((uint8_t)sec, sec, last, win, pref64, depth + 1);
	pci_write32(b, d, f, BR_BUSES, (uint32_t)b | (uint32_t)sec << 8 | (uint32_t)top << 16);

	int io32 = (pci_read32(b, d, f, BR_IO) & 0xF) == BR_IO_32;
	stretch(&win[PCI_WIN_IO], from[PCI_WIN_IO], IO_STEP, &base, &limit);
	pci_write16(b, d, f, BR_IO, (uint16_t)((base >> 8 & 0xF0) | (limit & 0xF000)));
	pci_write32(b, d, f, BR_IO_HI, io32 ? (uint32_t)(base >> 16 | (limit & 0xFFFF0000ULL)) : 0);
	stretch(&win[PCI_WIN_MEM], from[PCI_WIN_MEM], MEM_STEP, &base, &limit);
	pci_write32(b, d, f, BR_MEM, (uint32_t)((base >> 16 & 0xFFF0) | (limit & 0xFFF00000ULL)));
	stretch(&win[PCI_WIN_MEM64], from[PCI_WIN_MEM64], MEM_STEP, &base, &limit);
	pci_write32(b, d, f, BR_PREF_HI, (uint32_t)(base >> 32));
	pci_write32(b, d, f, BR_PREF_LIM, (uint32_t)(limit >> 32));
	pci_write32(b, d, f, BR_PREF, (uint32_t)((base >> 16 & 0xFFF0) | (limit & 0xFFF00000ULL)));
	pci_write16(b, d, f, PCI_COMMAND, (uint16_t)(pci_read16(b, d, f, PCI_COMMAND) | PCI_CMD_IO | PCI_CMD_MEM | PCI_CMD_MASTER));
	return top;
}

/* bus and all below it; top: the highest number given so far, returned anew */
static int setup_bus(uint8_t bus, int top, int last, pci_window_t *win, int pref64, int depth)
{
	for (int d = 0; d < 32; d++)
		for (int f = 0; f < 8; f++) {
			uint8_t dv = (uint8_t)d, fn = (uint8_t)f;
			uint32_t id = pci_read32(bus, dv, fn, PCI_VENDOR_ID);
			uint8_t hdr = (uint8_t)(pci_read32(bus, dv, fn, PCI_HEADER) >> 16);
			if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) { if (!f) break; else continue; }
			int bridge = (hdr & 0x7F) == 1, host = pci_read32(bus, dv, fn, PCI_CLASS) >> 16 == PCI_CLASS_HOST;
			if ((hdr & 0x7F) <= 1 && !host) set_bars(bus, dv, fn, bridge ? 2 : 6, win, pref64);
			if (bridge) top = setup_bridge(bus, dv, fn, top, last, win, pref64, depth);
			if (!f && !(hdr & 0x80)) break;        /* one function */
		}
	return top;
}

int pci_setup_buses(uint8_t first, uint8_t last, pci_window_t win[PCI_NWIN])
{
	return setup_bus(first, first, last, win, win[PCI_WIN_MEM64].end != 0, 0);
}
