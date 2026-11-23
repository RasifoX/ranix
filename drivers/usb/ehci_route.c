/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * EHCI controllers, until there is an EHCI driver: taken from the BIOS and
 * told to leave every port to its companion controllers (UHCI or OHCI), so a
 * keyboard, a mouse or a stick works at full or low speed instead of sitting
 * on a high-speed controller nothing drives. This is what an EHCI-less Linux
 * gets too: after an HC reset CONFIGFLAG is 0 and the companions own the ports
 * (EHCI 1.0, 4.2). Run before the UHCI driver, which then sees the devices.
 *
 * The BIOS handoff is EHCI 1.0, 5.1 (USBLEGSUP in PCI config space at EECP):
 * ask for the OS-owned semaphore, wait for the BIOS one to drop, then turn the
 * BIOS's SMIs off (USBLEGCTLSTS). A BIOS that never lets go keeps its SMIs
 * only until the reset below; the ports route to the companions anyway.
 */
#include <uapi/types.h>
#include <kernel/pci.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <asm/arch.h>
#include <drivers/usb/ehci_route.h>

#define EHCI_CAPLENGTH   0x00
#define EHCI_HCCPARAMS   0x08
#define EHCI_USBCMD      0x00     /* operational registers, after CAPLENGTH */
#define EHCI_USBSTS      0x04
#define EHCI_CONFIGFLAG  0x40
#define CMD_RS           (1u << 0)
#define CMD_HCRESET      (1u << 1)
#define STS_HCHALTED     (1u << 12)
#define LEGSUP_BIOS      (1u << 16)
#define LEGSUP_OS        (1u << 24)

static inline uint64_t ehci_tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}
#define TSC_PER_MS 3000000ULL      /* at least a ms on anything with EHCI */

/* wait until (reg & mask) == want, up to ms; 0 when it got there */
static int ehci_wait(volatile uint32_t *reg, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t t = ehci_tsc();
	while ((*reg & mask) != want)
		if (ehci_tsc() - t > ms * TSC_PER_MS) return -1;
		else cpu_relax();
	return 0;
}

static void ehci_bios_handoff(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t hcc)
{
	uint8_t eecp = (uint8_t)(hcc >> 8);
	for (int guard = 0; eecp >= 0x40 && guard < 16; guard++) {
		uint32_t cap = pci_read32(bus, dev, fn, eecp);
		if ((cap & 0xFF) == 1) {                     /* USBLEGSUP */
			if (cap & LEGSUP_BIOS) {
				pci_write32(bus, dev, fn, eecp, cap | LEGSUP_OS);
				uint64_t t = ehci_tsc();
				while ((pci_read32(bus, dev, fn, eecp) & LEGSUP_BIOS) &&
				       ehci_tsc() - t < 1000 * TSC_PER_MS)
					cpu_relax();
				if (pci_read32(bus, dev, fn, eecp) & LEGSUP_BIOS)
					kprintf(KERN_WARN "ehci: %02x:%02x.%u: the BIOS kept it, taking it anyway\n",
					        bus, dev, fn);
			}
			pci_write32(bus, dev, fn, eecp + 4, 0);   /* no more SMIs for the BIOS */
			return;
		}
		eecp = (uint8_t)(cap >> 8);
	}
}

static void ehci_route_one(uint8_t bus, uint8_t dev, uint8_t fn)
{
	uint16_t cmd = pci_read16(bus, dev, fn, PCI_COMMAND);
	pci_write16(bus, dev, fn, PCI_COMMAND, cmd | 0x6);   /* memory space, bus master */
	uint32_t bar = pci_read32(bus, dev, fn, PCI_BAR0) & ~0xFu;
	if (!bar) return;
	volatile uint8_t *cap = ioremap(bar, 0x1000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (!cap) return;
	uint32_t caplen = *(volatile uint32_t *)(cap + EHCI_CAPLENGTH) & 0xFF;
	uint32_t hcc = *(volatile uint32_t *)(cap + EHCI_HCCPARAMS);
	volatile uint32_t *op_cmd = (volatile uint32_t *)(cap + caplen + EHCI_USBCMD);
	volatile uint32_t *op_sts = (volatile uint32_t *)(cap + caplen + EHCI_USBSTS);
	volatile uint32_t *op_cf  = (volatile uint32_t *)(cap + caplen + EHCI_CONFIGFLAG);

	ehci_bios_handoff(bus, dev, fn, hcc);
	*op_cmd &= ~CMD_RS;                                   /* stop, then reset */
	ehci_wait(op_sts, STS_HCHALTED, STS_HCHALTED, 20);
	*op_cmd = CMD_HCRESET;
	int ok = ehci_wait(op_cmd, CMD_HCRESET, 0, 250) == 0;
	*op_cf = 0;                                           /* every port to the companions */
	kprintf(KERN_INFO "ehci: %02x:%02x.%u %s, its ports go to the companion controllers\n",
	        bus, dev, fn, ok ? "reset" : "did not finish its reset");
}

void ehci_route_init(void)
{
	uint8_t bus, dev, fn;
	for (int k = 0; k < 8 && pci_find_class_nth(0x0C, 0x03, 0x20, k, &bus, &dev, &fn) == 0; k++)
		ehci_route_one(bus, dev, fn);
}
