/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Who made this machine and what it is called: /sys/class/dmi/id.
 *
 * The firmware describes itself, the system, its board and its case in the SMBIOS
 * tables (DMTF DSP0134, structures 0 to 3). Desktops show the names, systemd tells
 * a virtual machine by them, ALSA and udev choose settings for a laptop by them.
 *
 * Under EFI the system table's configuration tables point to them; a BIOS leaves the
 * entry point between F0000h and FFFFFh. They are read once while the boot loader's
 * information is, before their memory can be given to anything else, and the strings
 * are kept. All of it comes from outside: every length is checked against the table's,
 * and characters that do not print become '.'.
 */
#ifdef HOST_TEST
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ksnprintf snprintf
#else
#include <kernel/device.h>
#include <kernel/init.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/vm.h>
#include <asm/mmu.h>
#endif

#define STR_MAX   80
#define TABLE_MAX (256u << 10)
#define LOW_4G    (1ULL << 32)             /* what is mapped this early */

/* name, structure, offset of its string's number, mode: serial numbers are root's */
static const struct { const char *name, *tag; uint8_t type, off; uint16_t mode; } fields[] = {
	{ "bios_vendor",       "bvn", 0, 0x04, 0444 }, { "bios_version",      "bvr", 0, 0x05, 0444 },
	{ "bios_date",         "bd",  0, 0x08, 0444 }, { "sys_vendor",        "svn", 1, 0x04, 0444 },
	{ "product_name",      "pn",  1, 0x05, 0444 }, { "product_version",   "pvr", 1, 0x06, 0444 },
	{ "product_serial",    NULL,  1, 0x07, 0400 }, { "board_vendor",      "rvn", 2, 0x04, 0444 },
	{ "board_name",        "rn",  2, 0x05, 0444 }, { "board_version",     "rvr", 2, 0x06, 0444 },
	{ "board_serial",      NULL,  2, 0x07, 0400 }, { "board_asset_tag",   NULL,  2, 0x08, 0444 },
	{ "chassis_vendor",    "cvn", 3, 0x04, 0444 }, { "chassis_type",      "ct",  3, 0x05, 0444 },
	{ "chassis_version",   "cvr", 3, 0x06, 0444 }, { "chassis_serial",    NULL,  3, 0x07, 0400 },
	{ "chassis_asset_tag", NULL,  3, 0x08, 0444 }, { "product_sku",       "sku", 1, 0x19, 0444 },
	{ "product_family",    NULL,  1, 0x1A, 0444 }, { "product_uuid",      NULL,  1, 0x08, 0400 },
};
#define NFIELDS      (int)(sizeof fields / sizeof fields[0])
#define CHASSIS_TYPE 13                    /* these two are no strings */
#define UUID         (NFIELDS - 1)
static char vals[NFIELDS][STR_MAX];        /* "" none: no file, as on Linux */

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int sum_ok(const uint8_t *p, uint32_t n)
{
	uint8_t s = 0;
	while (n--) s = (uint8_t)(s + *p++);
	return s == 0;
}

/* string number n of the strings between s and end, without the blanks around it */
static void take_string(char *out, const uint8_t *s, const uint8_t *end, uint8_t n)
{
	if (!n) return;
	while (--n) {
		while (s < end && *s) s++;
		if (s >= end || ++s >= end || !*s) return;
	}
	while (s < end && *s == ' ') s++;
	int k = 0;
	for (; s < end && *s && k < STR_MAX - 1; s++) out[k++] = *s >= 32 && *s < 127 ? (char)*s : '.';
	while (k && out[k - 1] == ' ') k--;
	out[k] = 0;
}

/* The first structure of each type counts. ver: major << 8 | minor */
static void take_table(const uint8_t *t, uint32_t len, uint32_t ver)
{
	const uint8_t *end = t + len;
	uint32_t seen = 0;
	while (end - t >= 4 && t[1] >= 4 && end - t >= t[1]) {
		uint8_t type = t[0], sl = t[1];
		const uint8_t *str = t + sl, *next = str;
		while (end - next >= 2 && (next[0] || next[1])) next++;
		if (end - next < 2) return;        /* cut off */
		if (type == 127) return;
		if (type <= 3 && !(seen >> type & 1)) {
			seen |= 1u << type;
			for (int i = 0; i < NFIELDS; i++) {
				if (fields[i].type != type || fields[i].off >= sl) continue;
				uint8_t v = t[fields[i].off];
				if (i == CHASSIS_TYPE) {
					ksnprintf(vals[i], STR_MAX, "%u", v & 0x7Fu);
				} else if (i == UUID) {
					const uint8_t *u = t + 8;
					int zero = 1, ones = 1;
					if (sl < 0x18) continue;
					for (int k = 0; k < 16; k++) { zero &= u[k] == 0; ones &= u[k] == 0xFF; }
					if (zero || ones) continue;    /* not set */
					static const uint8_t le[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
					int n = 0;
					for (int k = 0; k < 16; k++)
						n += ksnprintf(vals[i] + n, (size_t)(STR_MAX - n), k == 4 || k == 6 || k == 8 || k == 10 ? "-%02x" : "%02x",
						               u[ver >= 0x0206 ? le[k] : k]);   /* the first three fields little-endian since 2.6 */
				} else {
					take_string(vals[i], str, next, v);
				}
			}
		}
		t = next + 2;
	}
}

/* an entry point of either kind at p, avail bytes: where the tables are. 0: none */
static uint64_t entry_point(const uint8_t *p, uint32_t avail, uint32_t *len, uint32_t *ver)
{
	if (avail >= 24 && !memcmp(p, "_SM3_", 5) && p[6] >= 24 && p[6] <= avail && sum_ok(p, p[6])) {
		*len = rd32(p + 12);
		*ver = (uint32_t)p[7] << 8 | p[8];
		return rd64(p + 16);
	}
	if (avail >= 31 && !memcmp(p, "_SM_", 4) && p[5] >= 30 && p[5] <= avail && !memcmp(p + 16, "_DMI_", 5) && sum_ok(p + 16, 15)) {
		*len = (uint32_t)p[22] | (uint32_t)p[23] << 8;
		*ver = (uint32_t)p[6] << 8 | p[7];
		return rd32(p + 24);
	}
	return 0;
}

/* Linux's: what udev's rules and the hardware database match a machine by */
static int modalias(char *o, int cap)
{
	static const uint8_t order[] = { 0, 1, 2, 3, 4, 5, 7, 8, 9, 12, 13, 14, 17 };
	int n = ksnprintf(o, (size_t)cap, "dmi:");
	for (unsigned i = 0; i < sizeof order; i++) {
		const char *v = vals[order[i]];
		n += ksnprintf(o + n, (size_t)(cap - n), "%s", fields[order[i]].tag);
		for (; *v && n < cap - 2; v++)
			if (*v > ' ' && *v != ':') o[n++] = *v;
		if (n < cap - 1) o[n++] = ':';
		o[n] = 0;
		if (n > cap - 8) break;
	}
	return n;
}

#ifndef HOST_TEST
static const uint8_t *mapped(uint64_t pa, uint64_t len)
{
	return pa && pa < LOW_4G && len <= LOW_4G - pa ? (const uint8_t *)PHYS_TO_VIRT(pa) : NULL;
}

static int from_entry(const uint8_t *p, uint32_t avail)
{
	uint32_t len = 0, ver = 0;
	uint64_t at = p ? entry_point(p, avail, &len, &ver) : 0;
	if (len > TABLE_MAX) len = TABLE_MAX;       /* 3.x says the most it can be */
	const uint8_t *t = mapped(at, len);
	if (!t || !len) return 0;
	take_table(t, len, ver);
	return 1;
}

/* st: the EFI system table, 0 for a BIOS; bits: the firmware's word, 32 or 64 */
void smbios_read(uint64_t st, int bits)
{
	/* 2.x eb9d2d31-2d88-11d3-9a16-0090273fc14d, 3.x f2fd1544-9794-4a2c-992e-e5bbcf20e394 */
	static const uint8_t guid[2][16] = {
		{ 0x44, 0x15, 0xfd, 0xf2, 0x94, 0x97, 0x2c, 0x4a, 0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94 },
		{ 0x31, 0x2d, 0x9d, 0xeb, 0x88, 0x2d, 0xd3, 0x11, 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d },
	};
	if (!st) {
		const uint8_t *rom = (const uint8_t *)PHYS_TO_VIRT(0xF0000);
		for (uint32_t o = 0; o < 0x10000; o += 16)
			if (from_entry(rom + o, 0x10000 - o)) return;
		return;
	}
	const uint8_t *s = mapped(st, 120);
	if (!s || memcmp(s, "IBI SYST", 8)) return;
	uint64_t n = bits == 64 ? rd64(s + 104) : rd32(s + 64), at = bits == 64 ? rd64(s + 112) : rd32(s + 68);
	uint32_t each = bits == 64 ? 24 : 20;
	const uint8_t *c = n <= 1024 ? mapped(at, n * each) : NULL;
	for (int g = 0; c && g < 2; g++)
		for (uint64_t i = 0; i < n; i++) {
			const uint8_t *e = c + i * each;
			if (memcmp(e, guid[g], 16)) continue;
			if (from_entry(mapped(bits == 64 ? rd64(e + 16) : rd32(e + 16), 32), 32)) return;
		}
}

static int show(device_t *d, const dev_attr_t *a, char *buf, int cap)
{
	(void)d;
	for (int i = 0; i < NFIELDS; i++)
		if (a->name == fields[i].name) return ksnprintf(buf, (size_t)cap, "%s\n", vals[i]);
	int n = modalias(buf, cap - 1);
	buf[n++] = '\n';
	buf[n] = 0;
	return n;
}

static int uevent(device_t *d, char *env, int cap)
{
	(void)d;
	int n = ksnprintf(env, (size_t)cap, "MODALIAS=");
	n += modalias(env + n, cap - n - 1);
	env[n++] = '\n';
	env[n] = 0;
	return n;
}

static void stays(device_t *d) { (void)d; }

void smbios_init(void)
{
	static dev_attr_t attrs[NFIELDS + 2];
	static const dev_attr_t *const groups[] = { attrs, NULL };
	static device_t dev = { .name = "id", .cls = "dmi", .groups = groups, .uevent = uevent, .release = stays };
	int n = 0;
	for (int i = 0; i < NFIELDS; i++)
		if (vals[i][0]) attrs[n++] = (dev_attr_t){ fields[i].name, fields[i].mode, show, NULL };
	if (!n) return;
	attrs[n] = (dev_attr_t){ "modalias", 0444, show, NULL };
	device_init(&dev);
	if (device_add(&dev) == 0) kprintf(KERN_INFO "dmi: %s %s, BIOS %s %s\n", vals[3], vals[4], vals[1], vals[2]);
}
#endif
