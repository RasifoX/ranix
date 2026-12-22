/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* drivers/pci/setup.c on a model of the buses: configuration cycles find a
 * function only through bridges that forward its bus, BARs keep the bits real
 * ones do. Afterwards every BAR must lie in a window, aligned, alone, and inside
 * what each bridge above it forwards. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <kernel/pci.h>
#include <drivers/pci/setup.h>

static int fails, checks;
#define T(cond, ...) do { checks++; if (!(cond)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define IO    1u
#define M32   0u
#define M64   4u
#define M64P  12u
#define MAXF  64

typedef struct { int up, d, f, bridge, pref64; uint32_t r[64]; uint64_t size[6]; uint32_t type[6]; } fn_t;
static fn_t fns[MAXF];
static int nfn;

static int add(int up, int d, int f, int bridge)
{
	fn_t *p = &fns[nfn];
	memset(p, 0, sizeof *p);
	p->up = up; p->d = d; p->f = f; p->bridge = bridge; p->pref64 = 1;
	p->r[0] = 0x00011234;
	p->r[2] = bridge ? 0x06040000u : 0x01000000u;
	p->r[3] = bridge ? 0x00010000u : 0;
	return nfn++;
}
static void bar(int i, int n, uint64_t size, uint32_t type) { fns[i].size[n] = size; fns[i].type[n] = type; fns[i].r[4 + n] = type; }

static int bus_of(int i) { return fns[i].up < 0 ? 0 : (int)(fns[fns[i].up].r[6] >> 8 & 0xFF); }
/* would a cycle for bus reach function i's own bus? */
static int routed(int i, int bus)
{
	for (int u = fns[i].up; u >= 0; u = fns[u].up)
		if (bus < (int)(fns[u].r[6] >> 8 & 0xFF) || bus > (int)(fns[u].r[6] >> 16 & 0xFF)) return 0;
	return bus_of(i) == bus && (fns[i].up < 0 || bus != 0);
}
static fn_t *find(int b, int d, int f)
{
	for (int i = 0; i < nfn; i++) if (fns[i].d == d && fns[i].f == f && routed(i, b)) return &fns[i];
	return NULL;
}

uint32_t pci_read32(uint8_t b, uint8_t d, uint8_t f, uint8_t reg)
{
	fn_t *p = find(b, d, f);
	if (!p) return 0xFFFFFFFFu;
	uint32_t v = p->r[reg / 4];
	if (p->bridge && reg / 4 == 7) v = (v & 0xFFFFF0F0u) | 0x0101u;                    /* 32-bit ports */
	if (p->bridge && reg / 4 == 9) v = (v & 0xFFF0FFF0u) | (p->pref64 ? 0x00010001u : 0);
	return v;
}
void pci_write32(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, uint32_t v)
{
	fn_t *p = find(b, d, f);
	int n = reg / 4 - 4, nbar = p && p->bridge ? 2 : 6;
	if (!p || reg < 4) return;
	if (n >= 0 && n < nbar) {
		if (n && (p->type[n - 1] & 6) == 4 && !(p->type[n - 1] & 1) && p->size[n - 1]) v &= (uint32_t)(~(p->size[n - 1] - 1) >> 32);
		else v = p->size[n] ? (v & (uint32_t)~(p->size[n] - 1)) | p->type[n] : 0;
	}
	p->r[reg / 4] = v;
}
uint16_t pci_read16(uint8_t b, uint8_t d, uint8_t f, uint8_t reg) { return (uint16_t)(pci_read32(b, d, f, reg & 0xFC) >> (reg & 2) * 8); }
void pci_write16(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, uint16_t v)
{
	uint32_t c = pci_read32(b, d, f, reg & 0xFC);
	int s = (reg & 2) * 8;
	pci_write32(b, d, f, reg & 0xFC, (c & ~(0xFFFFu << s)) | (uint32_t)v << s);
}
uint64_t pci_bar_size(uint8_t b, uint8_t d, uint8_t f, uint8_t reg, int is64) { (void)is64; fn_t *p = find(b, d, f); return p ? p->size[reg / 4 - 4] : 0; }

static uint64_t bar_at(const fn_t *p, int n) { return (p->r[4 + n] & (p->type[n] & 1 ? ~3u : ~15u)) | ((p->type[n] & 7) == 4 ? (uint64_t)p->r[5 + n] << 32 : 0); }

/* [at, at + size) goes through bridge p, as its kind of window */
static int forwards(const fn_t *p, uint64_t at, uint64_t size, uint32_t type)
{
	uint64_t b, l;
	if (type & 1) {
		b = (uint64_t)(p->r[7] & 0xF0) << 8 | (uint64_t)(p->r[12] & 0xFFFF) << 16;
		l = (p->r[7] & 0xF000) | 0xFFF | (uint64_t)(p->r[12] >> 16) << 16;
		return b <= at && at + size - 1 <= l;
	}
	b = (uint64_t)(p->r[8] & 0xFFF0) << 16; l = (p->r[8] & 0xFFF00000u) | 0xFFFFF;
	if (b <= at && at + size - 1 <= l) return 1;
	b = (uint64_t)(p->r[9] & 0xFFF0) << 16 | (uint64_t)p->r[10] << 32; l = (p->r[9] & 0xFFF00000u) | 0xFFFFF | (uint64_t)p->r[11] << 32;
	return (type & 8) && b <= at && at + size - 1 <= l;
}

#define WINDOWS { { 0x1000, 0x10000 }, { 0x10000000, 0x3EFF0000 }, { 0x8000000000ULL, 0x10000000000ULL } }
static const pci_window_t whole[PCI_NWIN] = WINDOWS;

static int in_window(uint64_t at, uint64_t size, uint32_t type)
{
	for (int w = 0; w < PCI_NWIN; w++)
		if ((w == PCI_WIN_IO) == (type & 1) && at >= whole[w].next && at + size <= whole[w].end) return 1;
	return 0;
}

static int below(int i, int bridge)
{
	for (int u = fns[i].up; u >= 0; u = fns[u].up) if (u == bridge) return 1;
	return 0;
}

/* a bridge takes nothing that belongs on its own side */
static void check_strangers(void)
{
	for (int u = 0; u < nfn; u++)
		for (int i = 0; fns[u].bridge && i < nfn; i++)
			for (int n = 0; n < (fns[i].bridge ? 2 : 6) && !below(i, u); n++)
				if (fns[i].size[n] && bar_at(&fns[i], n))
					T(!forwards(&fns[u], bar_at(&fns[i], n), 1, fns[i].type[n]) &&
					  !forwards(&fns[u], bar_at(&fns[i], n) + fns[i].size[n] - 1, 1, fns[i].type[n]),
					  "bridge %d takes function %d's BAR %d", u, i, n);
}

/* every BAR but the ones said to find no room */
static void check(int without)
{
	int missing = 0;
	check_strangers();
	for (int i = 0; i < nfn; i++)
		for (int n = 0; n < (fns[i].bridge ? 2 : 6); n++) {
			uint64_t s = fns[i].size[n], at = bar_at(&fns[i], n);
			uint32_t t = fns[i].type[n];
			if (!s) continue;
			if (!at) { missing++; continue; }
			T((at & (s - 1)) == 0 && in_window(at, s, t), "function %d BAR %d at %llx", i, n, (unsigned long long)at);
			for (int u = fns[i].up; u >= 0; u = fns[u].up)
				T(forwards(&fns[u], at, s, t), "bridge %d keeps function %d's BAR %d at %llx from it", u, i, n, (unsigned long long)at);
			for (int j = 0; j < i; j++)
				for (int m = 0; m < 6; m++)
					if (fns[j].size[m] && bar_at(&fns[j], m) && !((fns[j].type[m] ^ t) & 1))
						T(at + s <= bar_at(&fns[j], m) || bar_at(&fns[j], m) + fns[j].size[m] <= at, "functions %d and %d share %llx", i, j, (unsigned long long)at);
		}
	T(missing == without, "%d BARs without an address, not %d", missing, without);
}

static int run(void)
{
	pci_window_t w[PCI_NWIN] = WINDOWS;
	return pci_setup_buses(0, 255, w);
}

/* what QEMU's virt machine has with a disk, a network card and two root ports */
static void test_flat_and_ports(void)
{
	nfn = 0;
	int host = add(-1, 0, 0, 0);
	fns[host].r[2] = 0x06000000u; bar(host, 0, 0x1000000, M32);
	int blk = add(-1, 1, 0, 0); bar(blk, 0, 0x80, IO); bar(blk, 1, 0x1000, M32); bar(blk, 4, 0x4000, M64P);
	int net = add(-1, 2, 0, 0); bar(net, 0, 0x20, IO); bar(net, 1, 0x1000, M32); bar(net, 4, 0x4000, M64P);
	int p1 = add(-1, 3, 0, 1), p2 = add(-1, 3, 1, 1);
	fns[p1].r[3] |= 0x800000u; bar(p1, 0, 0x1000, M32);
	int nvme = add(p1, 0, 0, 0); bar(nvme, 0, 0x4000, M64);
	int top = run();
	T(top == 2 && bus_of(nvme) == 1 && (fns[p2].r[6] >> 8 & 0xFF) == 2, "buses up to %d", top);
	T(fns[host].r[4] == 0, "the host bridge was given an address");
	fns[host].size[0] = 0;
	check(0);
	T(bar_at(&fns[blk], 4) >= 1ULL << 32 && bar_at(&fns[nvme], 0) < 1ULL << 32, "64-bit BARs: %llx prefetchable, %llx not",
	  (unsigned long long)bar_at(&fns[blk], 4), (unsigned long long)bar_at(&fns[nvme], 0));
	T((fns[p2].r[8] & 0xFFF0) > (fns[p2].r[8] >> 16) && (fns[p2].r[7] & 0xF0) > (fns[p2].r[7] >> 8 & 0xF0), "a port with nothing behind it forwards");
	T((fns[p1].r[1] & 7) == 7, "command of the bridge: %x", fns[p1].r[1]);
}

/* bridges behind bridges, one that takes no 64-bit prefetchable address */
static void test_nested(void)
{
	nfn = 0;
	int a = add(-1, 1, 0, 1), b = add(a, 0, 0, 1), c = add(b, 5, 0, 1), d = add(a, 2, 0, 1);
	fns[c].pref64 = 0;
	int up[4] = { a, b, c, d };
	for (int i = 0; i < 4; i++)
		for (int k = 0; k < 3; k++) {
			int e = add(up[i], 8 + k, 0, 0);
			bar(e, 0, 0x100u << k, IO); bar(e, 1, 0x10000u << (2 * k), M32); bar(e, 2, 0x200000, M64P); bar(e, 4, 0x1000, M64);
		}
	int top = run();
	T(top == 4, "buses up to %d", top);
	T((fns[a].r[6] >> 16 & 0xFF) == 4 && (fns[b].r[6] >> 16 & 0xFF) == 3 && (fns[d].r[6] >> 8 & 0xFF) == 4, "numbers: %x %x %x", fns[a].r[6], fns[b].r[6], fns[d].r[6]);
	check(0);
}

/* one BAR is larger than any window: it stays empty, the others do not suffer */
static void test_no_room(void)
{
	nfn = 0;
	int a = add(-1, 1, 0, 0), b = add(-1, 2, 0, 0);
	bar(a, 0, 0x40000000, M32); bar(a, 1, 0x1000, M32); bar(b, 0, 0x100000, M32);
	run();
	check(1);
	T(bar_at(&fns[a], 0) == 0, "the large BAR has an address");
}

int main(void)
{
	test_flat_and_ports();
	test_nested();
	test_no_room();
	printf(fails ? "pcisetup: %d of %d checks FAILED\n" : "pcisetup: ok (%d failed of %d)\n", fails, checks);
	return fails != 0;
}
