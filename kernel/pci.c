/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/pci.h>
#include <kernel/board.h>
#include <kernel/kprintf.h>
#include <asm/arch.h>
#include <kernel/irq.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>

/* Configuration space as the platform reaches it (port I/O on a PC, ECAM
 * elsewhere): arch_pci_cfg_* in the arch or board code, the no-PCI answers of
 * kernel/optional.c without one. Everything below is the same on every one. */
uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	return arch_pci_cfg_read32(bus, dev, fn, reg);
}
EXPORT(pci_read32);

uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	return (uint16_t)(arch_pci_cfg_read32(bus, dev, fn, reg) >> ((reg & 2) * 8));
}
EXPORT(pci_read16);

void pci_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v)
{
	arch_pci_cfg_write32(bus, dev, fn, reg, v);
}
EXPORT(pci_write32);

void pci_write16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint16_t v)
{
	uint32_t cur = arch_pci_cfg_read32(bus, dev, fn, reg);
	int shift = (reg & 2) * 8;
	cur = (cur & ~(0xFFFFu << shift)) | ((uint32_t)v << shift);
	arch_pci_cfg_write32(bus, dev, fn, reg, cur);
}
EXPORT(pci_write16);

/* a byte alone: the neighbours may be write-1-to-clear */
void pci_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v)
{
	arch_pci_cfg_write8(bus, dev, fn, reg, v);
}
EXPORT(pci_write8);

/* The functions on the buses, read once, as Linux enumerates the bus once
 * (pci_scan_slot: functions 1-7 only when function 0 says multifunction).
 * Every lookup used to walk all 256 x 32 x 8 slots through configuration
 * space; under KVM each read is an exit, and the twenty drivers that look
 * for their device spent about 7 s of the boot doing it. Only ids and class
 * are kept; a driver reads everything else live. */
typedef struct { uint64_t start, size; uint32_t flags; } pci_res_t;
/* up: the index of the bridge the function sits behind (its bus is that
 * bridge's secondary bus), -1 on a root bus. driver: the Linux name of the
 * driver that took it, NULL while none has. */
typedef struct {
	uint8_t b, d, f; uint32_t id, cls; pci_res_t res[PCI_NUM_RES];
	int up, sec; const char *driver;
} pci_func_t;
static pci_func_t *pci_funcs;    /* pci_cap of them; grows while the buses are read, then stays */
static int pci_nfuncs, pci_cap;
static volatile int pci_state;   /* 0 not read, 1 being read, 2 read */

/* the expansion ROM's register: 0x30 for a device, 0x38 for a bridge */
static uint8_t pci_rom_reg(const pci_func_t *p)
{
	return ((pci_read32(p->b, p->d, p->f, 0x0C) >> 16) & 0x7F) == 1 ? 0x38 : 0x30;
}

/* A BAR's size: all ones written, what reads back says which address bits the
 * device decodes; then the old value back. Linux's __pci_read_base, also once
 * at enumeration: decode is off meanwhile (a write through a half-sized BAR
 * would land elsewhere) and so are interrupts on this CPU, and a host bridge,
 * which decodes for the whole machine, is not touched (mmio_always_on). */
#define BAR_MASK 0xFFFFFFFFu
#define ROM_MASK 0xFFFFF800u   /* the expansion ROM's register: address bits and no flags */

static uint64_t pci_bar_probe(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, uint32_t mask, int is64)
{
	uint32_t lo = pci_read32(b, d, f, reg), hi, slo, shi = 0xFFFFFFFFu;
	pci_write32(b, d, f, reg, mask);
	slo = pci_read32(b, d, f, reg);
	pci_write32(b, d, f, reg, lo);
	if (is64) {
		hi = pci_read32(b, d, f, (uint8_t)(reg + 4));
		pci_write32(b, d, f, (uint8_t)(reg + 4), 0xFFFFFFFFu);
		shi = pci_read32(b, d, f, (uint8_t)(reg + 4));
		pci_write32(b, d, f, (uint8_t)(reg + 4), hi);
	}
	int io = mask == BAR_MASK && (lo & 1);
	uint32_t keep = mask == ROM_MASK ? ROM_MASK : io ? 0xFFFFFFFCu : 0xFFFFFFF0u;
	uint64_t bits = ((uint64_t)shi << 32) | (slo & keep);
	if (io) bits = (bits & 0xFFFFu) | 0xFFFFFFFFFFFF0000ull;   /* 16 address bits */
	/* a 64-bit BAR of 4 GB and more answers in its upper half alone */
	if (!(slo & keep) && (!is64 || !shi)) return 0;
	return ~bits + 1;
}

/* The function's decoding off, and its command register as it was */
static uint16_t pci_decode_off(uint8_t b, uint8_t d, uint8_t f)
{
	uint16_t cmd = pci_read16(b, d, f, PCI_COMMAND);
	if (cmd & (PCI_CMD_IO | PCI_CMD_MEM))
		pci_write16(b, d, f, PCI_COMMAND, (uint16_t)(cmd & ~(PCI_CMD_IO | PCI_CMD_MEM)));
	return cmd;
}

static void pci_decode_back(uint8_t b, uint8_t d, uint8_t f, uint16_t cmd)
{
	if (cmd & (PCI_CMD_IO | PCI_CMD_MEM)) pci_write16(b, d, f, PCI_COMMAND, cmd);
}

uint64_t pci_bar_size(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, int is64)
{
	uint64_t fl = irq_save();
	uint16_t cmd = pci_decode_off(b, d, f);
	uint64_t size = pci_bar_probe(b, d, f, reg, BAR_MASK, is64);
	pci_decode_back(b, d, f, cmd);
	irq_restore(fl);
	return size;
}

static void pci_size_bars(pci_func_t *p)
{
	uint8_t hdr = (uint8_t)(pci_read32(p->b, p->d, p->f, 0x0C) >> 16) & 0x7F;
	if (hdr > 1 || (p->cls >> 16) == 0x0600) return;   /* cardbus, host bridge */
	int nbar = hdr == 0 ? 6 : 2;
	uint64_t fl = irq_save();
	uint16_t cmd = pci_decode_off(p->b, p->d, p->f);
	for (int i = 0; i < nbar; i++) {
		uint8_t reg = (uint8_t)(PCI_BAR0 + 4 * i);
		uint32_t v = pci_read32(p->b, p->d, p->f, reg);
		int is64 = !(v & 1) && ((v >> 1) & 3) == 2 && i + 1 < nbar;
		uint64_t sz = pci_bar_probe(p->b, p->d, p->f, reg, BAR_MASK, is64);
		if (sz) {
			uint64_t base = (v & 1) ? (v & 0xFFFFFFFCu) : (v & 0xFFFFFFF0u);
			if (is64) base |= (uint64_t)pci_read32(p->b, p->d, p->f, (uint8_t)(reg + 4)) << 32;
			p->res[i].start = base; p->res[i].size = sz;
			p->res[i].flags = (v & 1) ? PCI_RES_IO
			                : PCI_RES_MEM | ((v & 8) ? PCI_RES_PREFETCH : 0) | (is64 ? PCI_RES_MEM64 : 0);
		}
		if (is64) i++;
	}
	uint8_t rom = pci_rom_reg(p);
	uint32_t rv = pci_read32(p->b, p->d, p->f, rom);
	uint64_t rsz = pci_bar_probe(p->b, p->d, p->f, rom, ROM_MASK, 0);
	if (rsz && (rv & ROM_MASK)) {
		p->res[PCI_RES_ROM].start = rv & ROM_MASK; p->res[PCI_RES_ROM].size = rsz;
		p->res[PCI_RES_ROM].flags = PCI_RES_MEM | PCI_RES_READONLY;
	}
	pci_decode_back(p->b, p->d, p->f, cmd);
	irq_restore(fl);
	/* An IDE controller in compatibility mode decodes the ISA addresses, not
	 * its BARs: those are its regions, fixed (Linux's pci_setup_device) */
	if ((p->cls >> 16) == 0x0101)
		for (int ch = 0; ch < 2; ch++)
			if (!((p->cls >> 8) & (1u << (2 * ch)))) {
				p->res[2 * ch]     = (pci_res_t){ ch ? 0x170 : 0x1f0, 8, PCI_RES_IO | PCI_RES_FIXED };
				p->res[2 * ch + 1] = (pci_res_t){ ch ? 0x376 : 0x3f6, 1, PCI_RES_IO | PCI_RES_FIXED };
			}
}

/* Which bridge each function is behind, from the bus numbers the firmware gave
 * the bridges: a PCI-to-PCI (header type 1) or CardBus (2) bridge forwards its
 * secondary bus, so a function on that bus is its child, as Linux nests them
 * in /sys/devices. A bus no bridge forwards is a root bus (a host bridge's). */
static void pci_link_bridges(void)
{
	for (int j = 0; j < pci_nfuncs; j++) {
		pci_func_t *p = &pci_funcs[j];
		int hdr = (int)((pci_read32(p->b, p->d, p->f, 0x0C) >> 16) & 0x7F);
		int s = (int)((pci_read32(p->b, p->d, p->f, 0x18) >> 8) & 0xFF);
		p->sec = (hdr == 1 || hdr == 2) && s != p->b ? s : -1;
	}
	for (int i = 0; i < pci_nfuncs; i++) {
		pci_funcs[i].up = -1;
		for (int j = 0; j < pci_nfuncs; j++)
			if (pci_funcs[j].sec == pci_funcs[i].b) { pci_funcs[i].up = j; break; }
	}
}

/* Room for entry n; the entries may move. 0 without memory. */
static int pci_room(int n)
{
	if (n < pci_cap) return 1;
	int cap = pci_cap ? pci_cap * 2 : 16;
	pci_func_t *t = kmalloc((size_t)cap * sizeof(*t));
	if (!t) {
		kprintf(KERN_WARN "pci: no memory for more than %d functions; the rest are not seen\n", n);
		return 0;
	}
	if (n) memcpy(t, pci_funcs, (size_t)n * sizeof(*t));
	kfree(pci_funcs);
	pci_funcs = t;
	pci_cap = cap;
	return 1;
}

/* MSI and MSI-X off. A kernel started by another one (kexec) finds them as the
 * other left them, and a legacy virtio device moves its registers when MSI-X is
 * on: its disk's size was read from the wrong place. */
void pci_msgs_off(uint8_t b, uint8_t d, uint8_t f)
{
	uint8_t cap = pci_find_cap(b, d, f, PCI_CAP_MSI);
	uint16_t v = cap ? pci_read16(b, d, f, (uint8_t)(cap + 2)) : 0;
	if (v & 1) pci_write16(b, d, f, (uint8_t)(cap + 2), v & (uint16_t)~1u);
	cap = pci_find_cap(b, d, f, PCI_CAP_MSIX);
	v = cap ? pci_read16(b, d, f, (uint8_t)(cap + 2)) : 0;
	if (v & 0x8000) pci_write16(b, d, f, (uint8_t)(cap + 2), v & 0x7fff);
}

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
				if (!pci_room(n)) { pci_nfuncs = n; return; }
				pci_funcs[n].b = (uint8_t)b; pci_funcs[n].d = (uint8_t)d; pci_funcs[n].f = (uint8_t)f;
				pci_funcs[n].id = id;
				pci_funcs[n].cls = pci_read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x08);
				pci_msgs_off((uint8_t)b, (uint8_t)d, (uint8_t)f);
				pci_size_bars(&pci_funcs[n]);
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
		pci_link_bridges();
		__atomic_store_n(&pci_state, 2, __ATOMIC_RELEASE);
		return;
	}
	while (__atomic_load_n(&pci_state, __ATOMIC_ACQUIRE) != 2) cpu_relax();
}

int pci_func_count(void) { pci_ensure(); return pci_nfuncs; }
EXPORT(pci_func_count);

int pci_func_index(uint8_t b, uint8_t d, uint8_t f)
{
	pci_ensure();
	for (int i = 0; i < pci_nfuncs; i++)
		if (pci_funcs[i].b == b && pci_funcs[i].d == d && pci_funcs[i].f == f) return i;
	return -1;
}
EXPORT(pci_func_index);

int pci_func_resource(int i, int r, uint64_t *start, uint64_t *size, uint32_t *flags)
{
	pci_ensure();
	if (i < 0 || i >= pci_nfuncs || r < 0 || r >= PCI_NUM_RES) return -1;
	*start = pci_funcs[i].res[r].start; *size = pci_funcs[i].res[r].size; *flags = pci_funcs[i].res[r].flags;
	return 0;
}
EXPORT(pci_func_resource);

#define ABOVE_4G 0x100000000ULL

typedef struct { uint64_t start, end; int hit; } pci_span_t;

static void pci_ram_hit(uint64_t base, uint64_t size, void *ud)
{
	pci_span_t *s = ud;
	if (base < s->end && s->start < base + size) s->hit = 1;
}

/* the end of a bridge's 64-bit prefetchable window, 0 without one */
static uint64_t pci_window_end(const pci_func_t *p)
{
	if (((pci_read32(p->b, p->d, p->f, 0x0C) >> 16) & 0x7F) != 1) return 0;
	uint32_t v = pci_read32(p->b, p->d, p->f, 0x24);
	uint64_t base = (uint64_t)pci_read32(p->b, p->d, p->f, 0x28) << 32 | (v & 0xFFF0u) << 16;
	uint64_t lim = (uint64_t)pci_read32(p->b, p->d, p->f, 0x2C) << 32 | (v & 0xFFF00000u) | 0xFFFFFu;
	return (v & 0xF) == 1 && lim > base ? lim + 1 : 0;
}

int pci_assign_bar64(int i, int r, uint64_t *start)
{
	pci_ensure();
	if (i < 0 || i >= pci_nfuncs || r < 0 || r > 4) return -1;
	pci_func_t *p = &pci_funcs[i];
	pci_res_t *res = &p->res[r];
	uint64_t top = 0, step = res->size < 0x100000 ? 0x100000 : res->size;
	if (p->up >= 0 || res->start || !res->size || !(res->flags & PCI_RES_MEM64)) return -1;
	for (int j = 0; j < pci_nfuncs; j++) {
		if (pci_funcs[j].up >= 0) continue;
		uint64_t end = pci_window_end(&pci_funcs[j]);
		if (end > ABOVE_4G && end > top) top = end;
		for (int k = 0; k < PCI_RES_ROM; k++) {
			const pci_res_t *o = &pci_funcs[j].res[k];
			end = o->start + o->size;
			if ((o->flags & PCI_RES_MEM) && o->start >= ABOVE_4G && end > top) top = end;
		}
	}
	/* a step clear of it: firmware also gives addresses to functions it then hides */
	pci_span_t s = { .start = ((top + step - 1) & ~(step - 1)) + step };
	s.end = s.start + res->size;
	/* in the same 4 GB as its neighbour, and no memory there */
	if (!top || (s.end - 1) >> 32 != (top - 1) >> 32) return -1;
	board_foreach_mem_region(pci_ram_hit, &s);
	if (s.hit) return -1;

	uint8_t reg = (uint8_t)(PCI_BAR0 + 4 * r);
	uint64_t fl = irq_save();
	uint16_t cmd = pci_decode_off(p->b, p->d, p->f);
	pci_write32(p->b, p->d, p->f, reg, (uint32_t)s.start);
	pci_write32(p->b, p->d, p->f, (uint8_t)(reg + 4), (uint32_t)(s.start >> 32));
	int ok = (pci_read32(p->b, p->d, p->f, reg) & 0xFFFFFFF0u) == (uint32_t)s.start &&
	         pci_read32(p->b, p->d, p->f, (uint8_t)(reg + 4)) == (uint32_t)(s.start >> 32);
	if (!ok) {
		pci_write32(p->b, p->d, p->f, reg, 0);
		pci_write32(p->b, p->d, p->f, (uint8_t)(reg + 4), 0);
	}
	pci_decode_back(p->b, p->d, p->f, cmd);
	irq_restore(fl);
	if (!ok) return -1;
	*start = res->start = s.start;
	return 0;
}
EXPORT(pci_assign_bar64);

int pci_func_parent(int i)
{
	pci_ensure();
	return i < 0 || i >= pci_nfuncs ? -1 : pci_funcs[i].up;
}

void pci_set_driver(uint8_t b, uint8_t d, uint8_t f, const char *name)
{
	int i = pci_func_index(b, d, f);
	if (i >= 0) __atomic_store_n(&pci_funcs[i].driver, name, __ATOMIC_RELEASE);
}
EXPORT_STAY(pci_set_driver);

const char *pci_func_driver(int i)
{
	pci_ensure();
	return i < 0 || i >= pci_nfuncs ? NULL : __atomic_load_n(&pci_funcs[i].driver, __ATOMIC_ACQUIRE);
}
EXPORT(pci_func_driver);

int pci_func_at(int i, uint8_t *b, uint8_t *d, uint8_t *f, uint32_t *id, uint32_t *cls)
{
	pci_ensure();
	if (i < 0 || i >= pci_nfuncs) return -1;
	*b = pci_funcs[i].b; *d = pci_funcs[i].d; *f = pci_funcs[i].f;
	if (id) *id = pci_funcs[i].id;
	if (cls) *cls = pci_funcs[i].cls;
	return 0;
}
EXPORT(pci_func_at);

int pci_register_driver(const pci_driver_t *drv)
{
	int took = 0;
	pci_ensure();
	for (int i = 0; i < pci_nfuncs; i++) {
		pci_func_t *p = &pci_funcs[i];
		pci_fn_t f = { p->b, p->d, p->f, (uint16_t)p->id, (uint16_t)(p->id >> 16) };
		const pci_id_t *id = drv->ids;
		while (id && id->vendor && (id->vendor != f.vendor || id->device != f.device)) id++;
		int match = id ? id->vendor != 0 : (p->cls >> 8) == drv->cls;
		if (!match || pci_func_driver(i) || drv->probe(&f) != 0) continue;
		pci_set_driver(p->b, p->d, p->f, drv->name);
		took++;
	}
	return took;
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
EXPORT(pci_find_cap);

/* The MSI capability (PCI Local Bus Specification 3.0, 6.8.1): its address
 * takes one or two words, by a bit of its control, and the data follows. */
#define MSI_CTRL       0x02
#define MSI_ADDR_LO    0x04
#define MSI_ADDR_HI    0x08
#define MSI_DATA_32    0x08
#define MSI_DATA_64    0x0C
#define MSI_CTRL_EN    0x0001
#define MSI_CTRL_MME   0x0070      /* how many vectors: 0 is one */
#define MSI_CTRL_64BIT 0x0080

int pci_msi_write(uint8_t bus, uint8_t dev, uint8_t fn, uint64_t addr, uint16_t data)
{
	uint8_t cap = pci_find_cap(bus, dev, fn, PCI_CAP_MSI);
	if (!cap) return -1;
	uint16_t ctrl = pci_read16(bus, dev, fn, (uint8_t)(cap + MSI_CTRL));
	if (!(ctrl & MSI_CTRL_64BIT) && addr >> 32) return -1;
	pci_write32(bus, dev, fn, (uint8_t)(cap + MSI_ADDR_LO), (uint32_t)addr);
	if (ctrl & MSI_CTRL_64BIT) pci_write32(bus, dev, fn, (uint8_t)(cap + MSI_ADDR_HI), (uint32_t)(addr >> 32));
	pci_write16(bus, dev, fn, (uint8_t)(cap + (ctrl & MSI_CTRL_64BIT ? MSI_DATA_64 : MSI_DATA_32)), data);
	pci_write16(bus, dev, fn, (uint8_t)(cap + MSI_CTRL), (uint16_t)((ctrl & ~MSI_CTRL_MME) | MSI_CTRL_EN));
	return 0;
}
