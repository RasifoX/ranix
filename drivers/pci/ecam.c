/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A PCI host bridge with memory-mapped configuration space (ECAM, PCI Express
 * Base Specification 7.2.2: 4 KB for each function) as a device tree describes
 * it: "pci-host-ecam-generic", its windows and its interrupt wiring in the
 * properties of the PCI bus binding (IEEE 1275). The kernel gets such a machine
 * before any firmware looked at the buses, so it gives the bus numbers and the
 * addresses out itself (setup.c). */
#include <drivers/irqchip/irqchip.h>
#include <drivers/pci/ecam.h>
#include <drivers/pci/setup.h>
#include <kernel/fdt.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <asm/io.h>

#define BUS_BYTES     0x100000u    /* one bus's configuration space */
#define PORTS         0x10000ULL
#define FIRST_PORT    0x1000       /* below it: the fixed ports of ISA devices */
#define GB4           (1ULL << 32)
#define DEVICE_MAP    (VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE)

static struct {
	int      node;                     /* in the device tree */
	uint64_t cfg;                      /* the first bus's configuration space, physical */
	int      first, last;              /* the buses there are; none: last below first */
	volatile uint8_t *bus[256];        /* each one's space, mapped when it is first read */
} host = { .node = -1, .first = 0, .last = -1 };

/* ── configuration space ────────────────────────────────────────────────── */

static volatile uint8_t *cfg_at(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	if (bus < host.first || bus > host.last) return NULL;
	volatile uint8_t *m = __atomic_load_n(&host.bus[bus], __ATOMIC_ACQUIRE);
	if (!m) {
		m = ioremap(host.cfg + (uint64_t)(bus - host.first) * BUS_BYTES, BUS_BYTES, DEVICE_MAP);
		if (!m) return NULL;
		__atomic_store_n(&host.bus[bus], m, __ATOMIC_RELEASE);
	}
	return m + ((uint32_t)(dev & 31) << 15 | (uint32_t)(fn & 7) << 12 | reg);
}

uint32_t arch_pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
	volatile uint8_t *p = cfg_at(bus, dev, fn, reg & 0xFC);
	return p ? reg_read32((uintptr_t)p) : 0xFFFFFFFFu;
}

void arch_pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v)
{
	volatile uint8_t *p = cfg_at(bus, dev, fn, reg & 0xFC);
	if (p) reg_write32((uintptr_t)p, v);
}

void arch_pci_cfg_write8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v)
{
	volatile uint8_t *p = cfg_at(bus, dev, fn, reg);
	if (p) reg_write8((uintptr_t)p, v);
}

/* ── interrupt pins ─────────────────────────────────────────────────────── */

#define PCI_CELLS 3                        /* a PCI address in the tree: space and function, then 64 bits */
#define PIN_CELLS (PCI_CELLS + 1)          /* with an interrupt pin after it */

/* Where the tree's interrupt-map wires a pin of a function on the host's bus. */
static int intx_wire(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t pin)
{
	uint32_t len, mlen, want[PIN_CELLS] = { bus << 16 | dev << 11 | fn << 8, 0, 0, pin };
	const uint8_t *map = fdt_prop(host.node, "interrupt-map", &len);
	const uint8_t *mask = fdt_prop(host.node, "interrupt-map-mask", &mlen);
	if (!map || !mask || mlen < 4 * PIN_CELLS) return -1;
	/* an entry: the pin, the interrupt controller, an address there, its specifier */
	for (const uint8_t *end = map + len; map + 4 * (PIN_CELLS + 1) <= end; ) {
		int hit = 1, ctl = fdt_by_phandle((uint32_t)fdt_cells(map + 4 * PIN_CELLS, 1));
		uint32_t skip = fdt_u32(ctl, "#address-cells", 0), cells = fdt_u32(ctl, "#interrupt-cells", 1);
		const uint8_t *spec = map + 4 * (PIN_CELLS + 1 + skip);
		if (ctl < 0 || skip > 4 || cells > 4 || spec + 4 * cells > end) return -1;
		for (int i = 0; i < PIN_CELLS; i++)
			if (((uint32_t)fdt_cells(map + 4 * i, 1) ^ want[i]) & (uint32_t)fdt_cells(mask + 4 * i, 1)) hit = 0;
		if (hit) return irqchip_dt_irq(spec, cells);
		map = spec + 4 * cells;
	}
	return -1;
}

int arch_pci_intx(uint8_t bus, uint8_t dev, uint8_t fn)
{
	uint32_t pin = pci_read32(bus, dev, fn, PCI_INT_LINE) >> 8 & 0xFF;     /* 1-4: INTA-INTD */
	if (host.node < 0 || pin < 1 || pin > 4) return -1;
	/* a bridge hands the pins of its devices on, turned by the device's number
	 * (PCI-to-PCI Bridge Architecture Specification 1.2, 9.1) */
	for (int up = pci_func_parent(pci_func_index(bus, dev, fn)); up >= 0; up = pci_func_parent(up)) {
		pin = (pin - 1 + dev) % 4 + 1;
		if (pci_func_at(up, &bus, &dev, &fn, NULL, NULL) != 0) return -1;
	}
	return intx_wire(bus, dev, fn, pin);
}

/* ── start ──────────────────────────────────────────────────────────────── */

/* The windows of the tree's ranges: a PCI address, the CPU's address for it and
 * a size. Drivers take a BAR for the CPU's address, so only memory both sides
 * give the same address is of use. */
static void read_windows(pci_window_t win[PCI_NWIN])
{
	uint32_t len, cpu_cells = fdt_u32(fdt_parent(host.node), "#address-cells", 2);
	const uint8_t *r = fdt_prop(host.node, "ranges", &len);
	uint32_t step = 4 * (PCI_CELLS + cpu_cells + 2);
	for (; r && cpu_cells <= 2 && len >= step; len -= step, r += step) {
		uint32_t space = (uint32_t)fdt_cells(r, 1) >> 24 & 3;            /* 1 ports, 2 and 3 memory */
		uint64_t pci = fdt_cells(r + 4, 2), cpu = fdt_cells(r + 4 * PCI_CELLS, cpu_cells);
		uint64_t size = fdt_cells(r + 4 * (PCI_CELLS + cpu_cells), 2);
		if (space == 1 && pci < PORTS && size && size <= PORTS - pci && !win[PCI_WIN_IO].end) {
			volatile uint8_t *va = ioremap(cpu, size, DEVICE_MAP);
			if (!va) continue;
			arch_pio_window(va - pci, pci, pci + size);
			win[PCI_WIN_IO] = (pci_window_t){ pci > FIRST_PORT ? pci : FIRST_PORT, pci + size };
		} else if (space >= 2 && pci == cpu && size) {
			pci_window_t *w = &win[pci + size <= GB4 ? PCI_WIN_MEM : PCI_WIN_MEM64];
			if (size > w->end - w->next) *w = (pci_window_t){ pci, pci + size };
		} else if (space >= 2) {
			kprintf(KERN_WARN "pci: memory at %llx is %llx to the CPU: not used\n",
			        (unsigned long long)pci, (unsigned long long)cpu);
		}
	}
}

int pci_ecam_init(void)
{
	pci_window_t win[PCI_NWIN] = { { 0, 0 } };
	uint64_t size;
	uint32_t len;
	int node = fdt_find_compatible(-1, "pci-host-ecam-generic");
	if (node < 0 || fdt_reg(node, 0, &host.cfg, &size) != 0 || size < BUS_BYTES) return -1;
	const uint8_t *range = fdt_prop(node, "bus-range", &len);
	host.node  = node;
	host.first = range && len >= 8 ? (int)fdt_cells(range, 1) & 0xFF : 0;
	host.last  = range && len >= 8 ? (int)fdt_cells(range + 4, 1) & 0xFF : 0xFF;
	if ((uint64_t)(host.last - host.first) >= size / BUS_BYTES) host.last = host.first + (int)(size / BUS_BYTES) - 1;
	read_windows(win);
	/* past the last one there is, the scan is answered without a look */
	host.last = pci_setup_buses((uint8_t)host.first, (uint8_t)host.last, win);

	uint8_t b, d, f;
	int n = pci_func_count();
	for (int i = 0; i < n; i++) {
		if (pci_func_at(i, &b, &d, &f, NULL, NULL) != 0) continue;
		int irq = arch_pci_intx(b, d, f);
		if (irq > 0 && irq < 0xFF) pci_write8(b, d, f, PCI_INT_LINE, (uint8_t)irq);   /* what lspci shows */
	}
	kprintf(KERN_INFO "pci: ecam at 0x%llx, bus %d to %d, %d functions\n",
	        (unsigned long long)host.cfg, host.first, host.last, n);
	return 0;
}
