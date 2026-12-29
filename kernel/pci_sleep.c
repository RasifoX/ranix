/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A PCI function's part of a sleep, the same for every driver: once its driver has put it
 * at rest it goes to D3hot, and it is back in D0, with the configuration it had, before
 * the driver hears of the wake. (PCI Bus Power Management Interface 1.2, 5.4.1 and 5.6.1).
 */
#include <uapi/types.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/pci.h>
#include <kernel/work.h>

#define PM_CSR        0x04
#define PM_STATE      0x0003
#define PM_KEEPS      0x0008          /* No_Soft_Reset: nothing is lost on the way back to D0 */
#define PM_PME_EN     0x0100
#define PM_PME_STS    0x8000          /* written 1, it clears */
#define D3HOT         3
#define EXP_DEVCTL    0x08
#define EXP_LINKCTL   0x10
#define EXP_DEVCTL2   0x28
#define MSG_CTRL      0x02            /* MSI and MSI-X */

__attribute__((weak)) int pci_msix_table(uint8_t bus, uint8_t dev, uint8_t fn, uint64_t *phys, uint32_t *bytes)
{ (void)bus; (void)dev; (void)fn; (void)phys; (void)bytes; return -1; }
__attribute__((weak)) uint64_t acpi_pci_ext(uint8_t bus, uint8_t dev, uint8_t fn) { (void)bus; (void)dev; (void)fn; return 0; }

/* What only the extended space holds, and a card without power forgets: the sizes chosen for
 * its memory windows, the delays it may ask for, the substates of L1 (PCI Express 4.0, 7.8.6,
 * 7.8.2, 7.8.3). */
#define EXT_L1SS   0x1E
#define EXT_LTR    0x18
#define EXT_REBAR  0x15
static uint32_t ext_find(const pci_sleep_t *s, uint32_t id)
{
	for (uint32_t at = 0x100, n = 0; s->ext && at >= 0x100 && n < 64; n++) {
		uint32_t h = s->ext[at / 4];
		if (!h || h == 0xFFFFFFFFu) break;
		if ((h & 0xFFFF) == id) return at / 4;
		at = h >> 20 & 0xFFC;
	}
	return 0;
}
static int ext_bars(const pci_sleep_t *s, uint32_t at) { uint32_t n = at ? s->ext[at + 2] >> 5 & 7 : 0; return n > 6 ? 6 : (int)n; }
static void ext_keep(pci_sleep_t *s)
{
	uint64_t at = s->ext || s->no_ext ? 0 : acpi_pci_ext(s->bus, s->dev, s->fn);
	uint32_t c;
	if (at) s->ext = ioremap(at, PAGE_SIZE, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
	if (s->ext && s->ext[0] != s->head[0]) { s->ext = NULL; s->no_ext = 1; }      /* the table names another place */
	c = ext_find(s, EXT_REBAR);
	for (int i = 0; i < ext_bars(s, c); i++) s->bar_size[i] = s->ext[c + 2 + 2 * i];
	if ((c = ext_find(s, EXT_LTR))) s->latency = s->ext[c + 1];
	if ((c = ext_find(s, EXT_L1SS))) { s->l1ss[0] = s->ext[c + 2]; s->l1ss[1] = s->ext[c + 3]; }
}
/* its memory is not decoded and L1 is off */
static void ext_give(const pci_sleep_t *s)
{
	uint32_t c = ext_find(s, EXT_REBAR);
	for (int i = 0; i < ext_bars(s, c); i++) if (s->ext[c + 2 + 2 * i] != s->bar_size[i]) s->ext[c + 2 + 2 * i] = s->bar_size[i];
	if ((c = ext_find(s, EXT_LTR)) && s->ext[c + 1] != s->latency) s->ext[c + 1] = s->latency;
	if ((c = ext_find(s, EXT_L1SS)) && (s->ext[c + 2] != s->l1ss[0] || s->ext[c + 3] != s->l1ss[1])) {
		s->ext[c + 2] = s->l1ss[0] & ~0xFu;             /* the times first, then what they are for */
		s->ext[c + 3] = s->l1ss[1];
		s->ext[c + 2] = s->l1ss[0];
	}
}

static uint16_t rd(const pci_sleep_t *s, unsigned r) { return pci_read16(s->bus, s->dev, s->fn, (uint8_t)r); }
static void wr(const pci_sleep_t *s, unsigned r, uint16_t v) { pci_write16(s->bus, s->dev, s->fn, (uint8_t)r, v); }

void pci_sleep(pci_sleep_t *s)
{
	uint8_t pm = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_PM);
	if (!pm || rd(s, 0) == 0xFFFF) return;
	for (int i = 0; i < 16; i++) s->head[i] = pci_read32(s->bus, s->dev, s->fn, (uint8_t)(i * 4));
	uint8_t e = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_PCIE), m = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_MSI);
	uint8_t x = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_MSIX);
	if (e) ext_keep(s);
	if (e) { s->devctl = rd(s, e + EXP_DEVCTL); s->linkctl = rd(s, e + EXP_LINKCTL); s->devctl2 = rd(s, e + EXP_DEVCTL2); }
	if (m) for (int i = 0; i < 4; i++) s->msi[i] = pci_read32(s->bus, s->dev, s->fn, (uint8_t)(m + i * 4));
	if (x) {
		uint64_t at;
		uint32_t n;
		s->msix = rd(s, x + MSG_CTRL);
		if (!s->table && (s->msix & 0x8000) && !pci_msix_table(s->bus, s->dev, s->fn, &at, &n)) {
			s->table = ioremap(at & PAGE_MASK, ((at & ~PAGE_MASK) + n + PAGE_SIZE - 1) & PAGE_MASK, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
			if (s->table) s->table = (volatile uint32_t *)((volatile uint8_t *)s->table + (at & ~PAGE_MASK));
			s->entries = kmalloc(n);
			s->words = s->table && s->entries ? n / 4 : 0;
		}
		for (uint32_t i = 0; i < s->words; i++) s->entries[i] = s->table[i];
	}
	wr(s, PCI_COMMAND, (uint16_t)((s->head[1] & 0xFFFF & ~(uint32_t)PCI_CMD_MASTER) | PCI_CMD_INTX_OFF));
	wr(s, pm + PM_CSR, (uint16_t)((rd(s, pm + PM_CSR) & ~(PM_STATE | PM_PME_EN)) | PM_PME_STS | D3HOT));
	ksleep_ms(10);
	s->down = 1;
}

void pci_wake(pci_sleep_t *s)
{
	if (!s->down) return;
	s->down = 0;
	uint8_t pm = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_PM);
	if (s->cold) {
		/* the link trains, then the card starts itself: a second at most (PCI Express 4.0, 6.6.1) */
		for (int i = 0; i < 100 && pci_read32(s->bus, s->dev, s->fn, 0) != s->head[0]; i++) ksleep_ms(10);
		pm = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_PM);
		s->cold = 0;
	}
	uint16_t csr = pm ? rd(s, pm + PM_CSR) : 0xFFFF;
	if (csr != 0xFFFF) wr(s, pm + PM_CSR, (uint16_t)(csr & ~(PM_STATE | PM_PME_EN)));
	ksleep_ms(csr & PM_KEEPS ? 10 : 20);
	if (pci_read32(s->bus, s->dev, s->fn, 0) != s->head[0] || rd(s, pm + PM_CSR) & PM_STATE) {
		kprintf(KERN_ERR "pci: %02x:%02x.%x does not come back from D3\n", s->bus, s->dev, s->fn);
		s->lost = 1;
		return;
	}
	/* the addresses with the decoding off, then what the capabilities held, the command last */
	wr(s, PCI_COMMAND, 0);
	ext_give(s);
	for (int i = 15; i >= 3; i--)
		if (pci_read32(s->bus, s->dev, s->fn, (uint8_t)(i * 4)) != s->head[i])
			pci_write32(s->bus, s->dev, s->fn, (uint8_t)(i * 4), s->head[i]);
	uint8_t e = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_PCIE), m = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_MSI);
	uint8_t x = pci_find_cap(s->bus, s->dev, s->fn, PCI_CAP_MSIX);
	if (e) { wr(s, e + EXP_DEVCTL, s->devctl); wr(s, e + EXP_LINKCTL, s->linkctl); wr(s, e + EXP_DEVCTL2, s->devctl2); }
	if (m && s->msi[0] >> 16 & 1) {
		for (int i = 1; i < 4; i++) pci_write32(s->bus, s->dev, s->fn, (uint8_t)(m + i * 4), s->msi[i]);
		wr(s, m + MSG_CTRL, (uint16_t)(s->msi[0] >> 16));
	}
	wr(s, PCI_COMMAND, (uint16_t)((s->head[1] & 0xFFFF & ~(uint32_t)PCI_CMD_MASTER) | PCI_CMD_MEM));
	if (x && s->msix & 0x8000) {
		for (uint32_t i = 0; i < s->words; i++)
			if (s->table[i] != s->entries[i]) s->table[i] = s->entries[i];
		wr(s, x + MSG_CTRL, s->msix);
	}
	wr(s, PCI_COMMAND, (uint16_t)s->head[1]);
}

/* ---- the power of a slot ---- */

#define CUTS 4
#define REST 8
typedef struct { pci_sleep_t port, rest[REST]; int nrest; } cut_t;
static cut_t cuts[CUTS];
static int ncuts;
static uint8_t broken[CUTS], nbroken;   /* bridges whose switch did not do as told: left alone from then on */
static uint8_t survives[256];    /* by index of the function, for the first 256 */

__attribute__((weak)) int acpi_pci_can_cut(uint8_t dev, uint8_t fn) { (void)dev; (void)fn; return 0; }
__attribute__((weak)) int acpi_pci_power(uint8_t dev, uint8_t fn, int on) { (void)dev; (void)fn; (void)on; return -EIO; }

void pci_survives_cut(uint8_t bus, uint8_t dev, uint8_t fn)
{
	int i = pci_func_index(bus, dev, fn);
	if (i >= 0 && i < (int)sizeof survives) survives[i] = 1;
}

static pci_sleep_t *asleep_at(pci_sleep_t *const *all, int n, uint8_t b, uint8_t d, uint8_t f)
{
	for (int i = 0; i < n; i++) if (all[i]->down && all[i]->bus == b && all[i]->dev == d && all[i]->fn == f) return all[i];
	return NULL;
}

/* s for function b:d.f, with what was mapped and allocated for it in an earlier sleep */
static void again(pci_sleep_t *s, uint8_t b, uint8_t d, uint8_t f)
{
	pci_sleep_t n = { .bus = b, .dev = d, .fn = f };
	if (s->bus == b && s->dev == d && s->fn == f) { n.ext = s->ext; n.no_ext = s->no_ext; n.table = s->table; n.entries = s->entries; n.words = s->words; }
	*s = n;
}

/* everything below bridge i: may it lose its power? What no driver put to sleep goes to c->rest. */
static int may_go(cut_t *c, int bridge, pci_sleep_t *const *all, int n)
{
	c->nrest = 0;
	for (int i = 0; i < pci_func_count(); i++) {
		uint8_t b, d, f;
		uint32_t id, cls;
		if (pci_func_parent(i) != bridge || pci_func_at(i, &b, &d, &f, &id, &cls)) continue;
		const pci_sleep_t *s = asleep_at(all, n, b, d, f);
		if (s && !s->ext) return 0;                                   /* some of it could not be given back */
		if (s) continue;
		if (cls >> 16 == 0x0604 || c->nrest == REST) return 0;       /* another bridge: not this simple */
		if (!pci_find_cap(b, d, f, PCI_CAP_PM)) return 0;             /* pci_sleep would not keep its registers */
		if (pci_func_driver(i) && !(i < (int)sizeof survives && survives[i])) return 0;
		again(&c->rest[c->nrest++], b, d, f);
	}
	return 1;
}

void pci_cut_power(pci_sleep_t *const *all, int n)
{
	ncuts = 0;
	for (int i = 0; i < n && ncuts < CUTS; i++) {
		if (!all[i]->down || all[i]->cold) continue;
		int at = pci_func_index(all[i]->bus, all[i]->dev, all[i]->fn), bridge = at < 0 ? -1 : pci_func_parent(at);
		uint8_t b, d, f;
		uint32_t id, cls;
		cut_t *c = &cuts[ncuts];
		int bad = 0;
		if (bridge < 0 || pci_func_at(bridge, &b, &d, &f, &id, &cls) || b) continue;
		for (int k = 0; k < nbroken; k++) bad |= broken[k] == (uint8_t)(d << 3 | f);
		if (bad || nbroken == CUTS || !acpi_pci_can_cut(d, f) || !may_go(c, bridge, all, n)) continue;
		for (int k = 0; k < c->nrest; k++) pci_sleep(&c->rest[k]);
		again(&c->port, b, d, f);
		pci_sleep(&c->port);
		ncuts++;
		if (acpi_pci_power(d, f, 0)) {   /* half way, perhaps: on again now, and all of it counts as cold */
			acpi_pci_power(d, f, 1);
			broken[nbroken++] = (uint8_t)(d << 3 | f);
		}
		for (int k = 0; k < c->nrest; k++) c->rest[k].cold = 1;
		for (int k = i; k < n; k++) {
			int a = all[k]->down ? pci_func_index(all[k]->bus, all[k]->dev, all[k]->fn) : -1;
			if (a >= 0 && pci_func_parent(a) == bridge) all[k]->cold = 1;
		}
	}
}

void pci_give_power(void)
{
	while (ncuts) {
		cut_t *c = &cuts[--ncuts];
		acpi_pci_power(c->port.dev, c->port.fn, 1);
		pci_wake(&c->port);
		ksleep_ms(100);
		for (int k = 0; k < c->nrest; k++) pci_wake(&c->rest[k]);
	}
}
