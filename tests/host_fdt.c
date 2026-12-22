/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/fdt.c on trees built here: walking, lookups by name, phandle and
 * compatible string, addresses through the buses' ranges, memory in several
 * nodes, more CPUs than release addresses; then the same tree cut short at
 * every length and with bytes changed, where every walk must end. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/fdt.h>

uint64_t boot_initrd_start, boot_initrd_size;
static uint8_t mixed[64];
static size_t nmixed;
void csprng_add_entropy(const void *data, size_t len) { if (len <= sizeof mixed) memcpy(mixed, data, len); nmixed += len; }

static int fails, checks;
#define T(cond, ...) do { checks++; if (!(cond)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

/* ── a tree writer ── */
static uint8_t blob[8192], strs[1024];
static uint32_t at, nstrs;
#define STRUCTS 40
static void put(uint32_t v) { for (int i = 3; i >= 0; i--) blob[at++] = (uint8_t)(v >> (8 * i)); }
static void pad(void) { while (at & 3) blob[at++] = 0; }
static void begin(const char *name) { put(FDT_BEGIN_NODE); memcpy(blob + at, name, strlen(name) + 1); at += (uint32_t)strlen(name) + 1; pad(); }
static void end(void) { put(FDT_END_NODE); }

static void prop(const char *name, const void *v, uint32_t len)
{
	uint32_t s = 0;
	while (s < nstrs && strcmp((char *)strs + s, name)) s += (uint32_t)strlen((char *)strs + s) + 1;
	if (s == nstrs) { memcpy(strs + s, name, strlen(name) + 1); nstrs += (uint32_t)strlen(name) + 1; }
	put(FDT_PROP); put(len); put(s);
	memcpy(blob + at, v, len); at += len; pad();
}
static void str(const char *name, const char *v) { prop(name, v, (uint32_t)strlen(v) + 1); }

static void cells(const char *name, int n, ...)
{
	uint8_t v[256];
	va_list ap;
	va_start(ap, n);
	for (int i = 0; i < n; i++) { uint32_t c = va_arg(ap, uint32_t); for (int b = 0; b < 4; b++) v[4 * i + b] = (uint8_t)(c >> (24 - 8 * b)); }
	va_end(ap);
	prop(name, v, (uint32_t)n * 4);
}

static uint32_t build(void)
{
	memset(blob, 0, sizeof blob);
	at = STRUCTS; nstrs = 0;
	begin("");
	cells("#address-cells", 1, 2); cells("#size-cells", 1, 2);
	str("model", "test,board");
	begin("chosen");
	cells("linux,initrd-start", 1, 0x48000000); cells("linux,initrd-end", 2, 0, 0x48001000);
	str("bootargs", "quiet"); cells("rng-seed", 4, 1, 2, 3, 0xF0000004); str("stdout-path", "/soc");
	end();
	begin("memory@40000000"); cells("reg", 8, 0, 0x40000000, 0, 0x1000000, 1, 0, 0, 0x2000000); end();
	begin("memory@200000000"); cells("reg", 4, 2, 0, 1, 0); end();
	begin("cpus");
	cells("#address-cells", 1, 1); cells("#size-cells", 1, 0);
	begin("cpu-map"); begin("cluster0"); end(); end();
	for (uint32_t i = 0; i < 10; i++) { char n[8]; snprintf(n, sizeof n, "cpu@%x", i); begin(n); cells("reg", 1, i); cells("cpu-release-addr", 2, 0, 0xE0 + 8 * i); end(); }
	end();
	begin("psci"); str("method", "smc"); end();
	put(FDT_NOP);
	begin("soc");
	cells("#address-cells", 1, 1); cells("#size-cells", 1, 1);
	cells("ranges", 8, 0x7e000000, 0, 0xfe000000, 0x1000000, 0x40000000, 0x40, 0x10000000, 0x1000);
	begin("intc@7e001000"); cells("phandle", 1, 7); prop("compatible", "v,x\0v,intc", 11); cells("reg", 2, 0x7e001000, 0x100); end();
	begin("old@7e002000"); str("compatible", "v,dev"); str("status", "disabled"); cells("reg", 2, 0x7e002000, 0x10); end();
	begin("dev@7e003000"); str("compatible", "v,dev"); str("status", "okay"); cells("reg", 4, 0x7e003000, 0x10, 0x40000800, 0x20); end();
	begin("off@10"); cells("reg", 2, 0x10, 4); end();
	begin("bus"); cells("#address-cells", 1, 1); cells("#size-cells", 1, 1); prop("ranges", "", 0);
	begin("deep@7e004000"); str("compatible", "v,deep"); cells("reg", 2, 0x7e004000, 8); end();
	end();
	end();
	begin("i2c"); cells("#address-cells", 1, 1); cells("#size-cells", 1, 0); begin("eeprom@50"); str("compatible", "v,eeprom"); cells("reg", 1, 0x50); end(); end();
	end();
	put(FDT_END);
	uint32_t ssz = at - STRUCTS, soff = at;
	memcpy(blob + at, strs, nstrs); at += nstrs;
	uint32_t total = at, h[10] = { FDT_MAGIC, total, STRUCTS, soff, 0, 17, 16, 0, nstrs, ssz };
	at = 0;
	for (int i = 0; i < 10; i++) put(h[i]);
	return total;
}

static void count_node(uint64_t b, uint64_t s, void *ud) { ((uint64_t *)ud)[0]++; ((uint64_t *)ud)[1] += s; (void)b; }

static void test_nodes(void)
{
	int root = fdt_next(-1), soc = -1, n, count = 0;
	uint32_t len;
	T(root == 0 && fdt_parent(root) == -1, "root %d, its parent %d", root, fdt_parent(root));
	for (n = root; n >= 0; n = fdt_next(n)) count++;
	T(count == 27, "%d nodes", count);
	for (n = fdt_child(root, -1), count = 0; n >= 0; n = fdt_child(root, n)) { count++; if (!strcmp(fdt_name(n), "soc")) soc = n; T(fdt_parent(n) == root, "parent of %s", fdt_name(n)); }
	T(count == 7, "%d children of the root", count);
	n = fdt_by_phandle(7);
	T(n >= 0 && !strcmp(fdt_name(n), "intc@7e001000") && fdt_parent(n) == soc, "phandle 7: %d", n);
	T(fdt_by_phandle(8) == -1, "phandle 8 exists");
	T(fdt_child(n, -1) == -1, "a leaf has a child");
	T(fdt_find_compatible(-1, "v,intc") == n && fdt_find_compatible(-1, "v,x") == n, "the second of two compatible strings");
	T(fdt_find_compatible(-1, "v,int") == -1, "a prefix is no match");
	n = fdt_find_compatible(-1, "v,dev");
	T(n >= 0 && !strcmp(fdt_name(n), "dev@7e003000"), "the disabled node is passed over");
	T(fdt_find_compatible(n, "v,dev") == -1, "there is one enabled v,dev");
	T(fdt_u32(soc, "#address-cells", 9) == 1 && fdt_u32(soc, "nothing", 9) == 9, "u32");
	T(fdt_prop(n, "status", &len) && len == 5, "status");
	T(!fdt_prop(soc, "compatible", NULL), "a child's property is not its parent's");
	T(!strcmp(fdt_get_prop("/", "model", &len), "test,board") && len == 11, "model");
	T(!strcmp(fdt_get_prop("psci", "method", NULL), "smc") && !fdt_get_prop("pci", "method", NULL), "by name");
}

static void test_reg(void)
{
	uint64_t a = 0, s = 0;
	int n = fdt_find_compatible(-1, "v,dev");
	T(fdt_reg(n, 0, &a, &s) == 0 && a == 0xfe003000 && s == 0x10, "reg 0: %llx %llx", (unsigned long long)a, (unsigned long long)s);
	T(fdt_reg(n, 1, &a, &s) == 0 && a == 0x4010000800ULL && s == 0x20, "reg 1: %llx", (unsigned long long)a);
	T(fdt_reg(n, 2, &a, &s) == -1, "reg 2 exists");
	T(fdt_reg(fdt_find_compatible(-1, "v,deep"), 0, &a, NULL) == 0 && a == 0xfe004000, "through two buses: %llx", (unsigned long long)a);
	T(fdt_reg(fdt_find_compatible(-1, "v,eeprom"), 0, &a, &s) == -1, "a bus without ranges has no CPU address");
	int off = fdt_next(n);
	T(!strcmp(fdt_name(off), "off@10") && fdt_reg(off, 0, &a, &s) == -1, "outside every range");
}

static void test_info(void)
{
	uint64_t c[2] = { 0, 0 };
	fdt_info_t *i = fdt_get_info();
	fdt_foreach_mem_region(count_node, c);
	T(c[0] == 3 && c[1] == 0x103000000ULL, "%llu regions, %llx bytes", (unsigned long long)c[0], (unsigned long long)c[1]);
	T(i->mem_base == 0x40000000 && i->mem_size == 0x1000000 && i->mem_total == 0x103000000ULL, "mem_total %llx", (unsigned long long)i->mem_total);
	T(i->num_cpus == 10 && i->cpu_release[7] == 0xE0 + 56, "%u cpus", i->num_cpus);
	T(i->psci_present && i->psci_use_smc, "psci");
	T(boot_initrd_start == 0x48000000 && boot_initrd_size == 0x1000, "initrd %llx", (unsigned long long)boot_initrd_start);
	c[0] = c[1] = 0;
	fdt_foreach_node("memory", count_node, c);
	T(c[0] == 2, "%llu nodes named memory", (unsigned long long)c[0]);
}

static void test_seed(void)
{
	static const uint8_t want[16] = { 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0xF0, 0, 0, 4 }, none[16];
	uint32_t len = 0;
	nmixed = 0;
	fdt_take_rng_seed();
	T(nmixed == 16 && !memcmp(mixed, want, 16), "%zu bytes of seed", nmixed);
	const void *left = fdt_get_prop("chosen", "rng-seed", &len);
	T(left && len == 16 && !memcmp(left, none, 16), "the seed is still in the tree");
	T(!strcmp(fdt_get_prop("chosen", "bootargs", NULL), "quiet") && !strcmp(fdt_get_prop("chosen", "stdout-path", NULL), "/soc"),
	  "its neighbours changed");
}

/* everything a walk can do; the count keeps the calls from being dropped */
static int walk_all(void)
{
	int n, k = 0;
	uint64_t a, c[2] = { 0, 0 };
	for (n = fdt_next(-1); n >= 0 && k < 100000; n = fdt_next(n)) {
		k += fdt_parent(n) >= -1;
		k += fdt_reg(n, 0, &a, NULL) == 0;
		k += fdt_child(n, -1) >= 0;
	}
	fdt_foreach_mem_region(count_node, c);
	fdt_take_rng_seed();
	k += fdt_find_compatible(-1, "v,deep") >= 0;
	return k;
}

static void test_damaged(uint32_t total)
{
	uint32_t ssz = (uint32_t)blob[36] << 24 | (uint32_t)blob[37] << 16 | (uint32_t)blob[38] << 8 | blob[39];
	uint8_t *good = malloc(total), *b = malloc(total);
	memcpy(good, blob, total);
	int last = 0;
	for (uint32_t cut = 0; cut <= ssz; cut++) {
		memcpy(b, good, total);
		for (int i = 0; i < 4; i++) b[36 + i] = (uint8_t)(cut >> (24 - 8 * i));
		if (fdt_init(b) == 0) last = walk_all();
	}
	T(last > 30, "the whole tree again: %d", last);
	srand(1);
	for (int r = 0; r < 20000; r++) {
		memcpy(b, good, total);
		for (int k = 0; k < 3; k++) b[STRUCTS + (uint32_t)rand() % ssz] = (uint8_t)rand();
		if (fdt_init(b) == 0) T(walk_all() < 100000, "a walk without an end, round %d", r);
	}
	free(good); free(b);
}

int main(void)
{
	uint32_t total = build();
	T(fdt_next(-1) == -1 && fdt_get_size() == 0, "no tree yet");
	T(fdt_init(blob) == 0 && fdt_get_size() == total, "init");
	test_nodes();
	test_reg();
	test_info();
	test_seed();
	test_damaged(total);
	printf(fails ? "fdt: %d of %d checks FAILED\n" : "fdt: ok (%d failed of %d)\n", fails, checks);
	return fails != 0;
}
