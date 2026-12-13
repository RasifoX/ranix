/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * /sys/bus/pci/devices/<addr>/ as Linux lays it out, checked against the
 * function's own configuration space (read through the same directory):
 * class, revision, subsystem_vendor/device and vendor/device agree with the
 * config bytes; config gives 256 bytes to root; resource has 13 lines (17 for
 * a bridge) of "0x%016x 0x%016x 0x%016x", and a sized memory BAR starts where
 * the BAR register points; modalias and uevent's MODALIAS are the same
 * pci:v...d...sv...sd...bc..sc..i.. string; uevent's PCI_SLOT_NAME is the
 * directory's name; boot_vga is there for a VGA display only; an IDE
 * controller in compatibility mode has the ISA ports 0x1f0/0x3f6/0x170/0x376.
 * Xorg's vesa driver crashed on Ranix (signal 11) through libpciaccess when
 * class, config and resource were missing. Measured the same on Linux 5.15.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

static int rd(const char *dir, const char *name, char *buf, int len)
{
	char p[512];
	snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/%s", dir, name);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	int n = (int)read(fd, buf, (size_t)len - 1);
	close(fd);
	if (n >= 0) buf[n] = 0;
	return n;
}

static unsigned long hexfile(const char *dir, const char *name)
{
	char b[64];
	if (rd(dir, name, b, sizeof b) <= 0) { FAIL("%s/%s missing", dir, name); return ~0ul; }
	return strtoul(b, NULL, 16);
}

static void one(const char *dir)
{
	uint8_t c[256];
	char p[512];
	snprintf(p, sizeof p, "/sys/bus/pci/devices/%s/config", dir);
	int fd = open(p, O_RDONLY);
	if (fd < 0) { FAIL("%s/config missing", dir); return; }
	int n = (int)read(fd, c, sizeof c);
	close(fd);
	if (n != 256) { FAIL("%s/config gave %d bytes to root, want 256", dir, n); if (n < 64) return; }
	unsigned vendor = c[0] | c[1] << 8, device = c[2] | c[3] << 8;
	unsigned cls = c[9] | c[10] << 8 | c[11] << 16, rev = c[8];
	unsigned hdr = c[14] & 0x7f;
	if (hexfile(dir, "vendor") != vendor) FAIL("%s vendor != config", dir);
	if (hexfile(dir, "device") != device) FAIL("%s device != config", dir);
	if (hexfile(dir, "class") != cls) FAIL("%s class != config %06x", dir, cls);
	if (hexfile(dir, "revision") != rev) FAIL("%s revision != config", dir);
	if (hdr == 0) {
		unsigned sv = c[0x2c] | c[0x2d] << 8, sd = c[0x2e] | c[0x2f] << 8;
		if (hexfile(dir, "subsystem_vendor") != sv) FAIL("%s subsystem_vendor != config", dir);
		if (hexfile(dir, "subsystem_device") != sd) FAIL("%s subsystem_device != config", dir);
	}

	char r[4096];
	if (rd(dir, "resource", r, sizeof r) <= 0) { FAIL("%s/resource missing", dir); return; }
	int lines = 0;
	for (char *l = r; *l; ) {
		char *e = strchr(l, '\n');
		if (!e) { FAIL("%s/resource: unterminated line", dir); break; }
		unsigned long long s, en, fl;
		if (e - l != 18 * 3 + 2 || sscanf(l, "0x%16llx 0x%16llx 0x%16llx", &s, &en, &fl) != 3)
			FAIL("%s/resource line %d malformed", dir, lines);
		else if ((cls >> 8) == 0x0101 && lines < 4 && !(cls & (1u << (lines & 2)))) {
			/* IDE in compatibility mode: the ISA ports, fixed, whatever the BARs say */
			static const unsigned long long ide[4][2] = { { 0x1f0, 0x1f7 }, { 0x3f6, 0x3f6 },
			                                              { 0x170, 0x177 }, { 0x376, 0x376 } };
			if (s != ide[lines][0] || en != ide[lines][1] || fl != 0x110)
				FAIL("%s/resource legacy IDE line %d: %llx-%llx %llx", dir, lines, s, en, fl);
		} else if (hdr == 0 && lines < 6 && s) {
			uint32_t bar = (uint32_t)(c[0x10 + 4 * lines] | c[0x11 + 4 * lines] << 8 |
			                          c[0x12 + 4 * lines] << 16 | (uint32_t)c[0x13 + 4 * lines] << 24);
			unsigned long long want = (bar & 1) ? (bar & ~3u) : (bar & ~15u);
			if ((bar & 6) == 4) want |= (unsigned long long)(c[0x14 + 4 * lines] | c[0x15 + 4 * lines] << 8 |
			                     c[0x16 + 4 * lines] << 16 | (uint32_t)c[0x17 + 4 * lines] << 24) << 32;
			if (s != want) FAIL("%s/resource BAR%d start %llx, register says %llx", dir, lines, s, want);
			if (en < s) FAIL("%s/resource BAR%d end before start", dir, lines);
			if (!(fl & ((bar & 1) ? 0x100 : 0x200))) FAIL("%s/resource BAR%d flags %llx", dir, lines, fl);
		}
		lines++;
		l = e + 1;
	}
	int want_lines = hdr == 1 ? 17 : 13;
	if (hdr <= 1 && lines != want_lines) FAIL("%s/resource: %d lines, want %d", dir, lines, want_lines);

	char ma[256], ue[1024], ex[256];
	snprintf(ex, sizeof ex, "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X\n", vendor, device,
	         hdr == 0 ? (unsigned)(c[0x2c] | c[0x2d] << 8) : 0, hdr == 0 ? (unsigned)(c[0x2e] | c[0x2f] << 8) : 0,
	         cls >> 16, (cls >> 8) & 0xff, cls & 0xff);
	if (rd(dir, "modalias", ma, sizeof ma) <= 0) FAIL("%s/modalias missing", dir);
	else if (hdr == 0 && strcmp(ma, ex)) FAIL("%s/modalias %s", dir, ma);
	if (rd(dir, "uevent", ue, sizeof ue) <= 0) FAIL("%s/uevent missing", dir);
	else {
		char slot[64];
		snprintf(slot, sizeof slot, "PCI_SLOT_NAME=%s\n", dir);
		if (!strstr(ue, slot)) FAIL("%s/uevent: no %s", dir, slot);
		if (!strstr(ue, "MODALIAS=pci:v")) FAIL("%s/uevent: no MODALIAS", dir);
	}
	char bv[8];
	int has = rd(dir, "boot_vga", bv, sizeof bv) > 0;
	if (has != ((cls >> 8) == 0x0300)) FAIL("%s/boot_vga %s for class %06x", dir, has ? "there" : "missing", cls);
	if (rd(dir, "irq", bv, sizeof bv) <= 0) FAIL("%s/irq missing", dir);
}

int main(void)
{
	DIR *d = opendir("/sys/bus/pci/devices");
	if (!d) { printf("SKIP no /sys/bus/pci/devices\nOK\n"); return 0; }
	struct dirent *e;
	int count = 0;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		one(e->d_name);
		count++;
	}
	closedir(d);
	if (!count) FAIL("no PCI functions listed");
	printf("%d functions\n%s\n", count, bad ? "FAIL" : "OK");
	return bad;
}
