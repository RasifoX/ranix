/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* root= as Linux reads it (init/do_mounts.c, Documentation/admin-guide/
 * kernel-parameters.txt), the names Linux gives disks, and file system
 * identities as libblkid prints them. Pure: no kernel calls, so
 * tests/host_rootspec.c checks it on a host against mkfs images. */
#ifdef HOST_TEST
#include <string.h>
#else
#include <kernel/lib/string.h>
#endif
#include <kernel/lib/rootspec.h>

static int prefix(const char *s, const char *p)
{
	return strncmp(s, p, strlen(p)) == 0;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* "MAJ:MIN" in decimal, or a bare hex number as Linux's new_decode_dev
 * (root=0801 is 8:1). 0: not a device number. */
static int parse_devno(const char *s, rootspec_t *out)
{
	const char *c = strchr(s, ':');
	if (c) {
		uint32_t a = 0, b = 0;
		const char *p = s;
		if (p == c) return 0;
		for (; p < c; p++) { if (*p < '0' || *p > '9') return 0; a = a * 10 + (uint32_t)(*p - '0'); }
		if (!*++p) return 0;
		for (; *p; p++) { if (*p < '0' || *p > '9') return 0; b = b * 10 + (uint32_t)(*p - '0'); }
		out->major = a; out->minor = b;
		return 1;
	}
	uint32_t v = 0;
	int n = 0;
	for (const char *p = s; *p; p++, n++) {
		int h = hexval(*p);
		if (h < 0 || n >= 8) return 0;
		v = (v << 4) | (uint32_t)h;
	}
	if (!n) return 0;
	out->major = (v & 0xfff00) >> 8;
	out->minor = (v & 0xff) | ((v >> 12) & 0xfff00);
	return 1;
}

int rootspec_parse(const char *s, rootspec_t *out)
{
	static const struct { const char *pre; int kind; } tags[] = {
		{ "UUID=", ROOTSPEC_UUID }, { "PARTUUID=", ROOTSPEC_PARTUUID },
		{ "LABEL=", ROOTSPEC_LABEL }, { "PARTLABEL=", ROOTSPEC_PARTLABEL },
	};
	if (!s || !*s) return -1;
	memset(out, 0, sizeof(*out));
	out->kind = ROOTSPEC_NAME;
	for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++)
		if (prefix(s, tags[i].pre)) { out->kind = tags[i].kind; s += strlen(tags[i].pre); break; }
	if (out->kind == ROOTSPEC_NAME) {
		if (prefix(s, "/dev/")) s += 5;
		else if (parse_devno(s, out)) out->kind = ROOTSPEC_DEVNO;
	}
	/* PARTUUID=...[/PARTNROFF=N] is not kept: the offset form is rare */
	size_t n = 0;
	while (s[n] && !(out->kind == ROOTSPEC_PARTUUID && s[n] == '/')) n++;
	if (!n || n >= sizeof(out->value)) return -1;
	memcpy(out->value, s, n);
	out->value[n] = '\0';
	return 0;
}

int rootspec_disk_class(const char *r)
{
	if (prefix(r, "vblk")) return RS_CLASS_VD;
	if (prefix(r, "sata") || prefix(r, "ata") || prefix(r, "usb")) return RS_CLASS_SD;
	if (r[0] == 's' && r[1] == 'd' && r[2] >= 'a' && r[2] <= 'z') return RS_CLASS_SD;   /* Linux's own */
	if (prefix(r, "nvme")) return RS_CLASS_NVME;
	if (r[0] == 's' && r[1] == 'd' && r[2] >= '0' && r[2] <= '9') return RS_CLASS_MMC;
	return RS_CLASS_OTHER;
}

static void put(char *out, size_t cap, size_t *n, const char *s)
{
	while (*s && *n + 1 < cap) out[(*n)++] = *s++;
	if (cap) out[*n < cap ? *n : cap - 1] = '\0';
}

static void put_uint(char *out, size_t cap, size_t *n, unsigned v)
{
	char t[12];
	int i = 11;
	t[i] = '\0';
	do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
	put(out, cap, n, t + i);
}

/* a, b, ..., z, aa, ab, ... as Linux's sd_format_disk_name */
static void put_letters(char *out, size_t cap, size_t *n, int index)
{
	char t[8];
	int i = 7;
	t[i] = '\0';
	index++;
	do { index--; t[--i] = (char)('a' + index % 26); index /= 26; } while (index && i > 0);
	put(out, cap, n, t + i);
}

void rootspec_sd_letters(int index, char *out, size_t cap)
{
	size_t n = 0;
	if (cap) out[0] = '\0';
	put(out, cap, &n, "sd");
	put_letters(out, cap, &n, index);
}

void rootspec_linux_disk(const char *r, int index, char *out, size_t cap)
{
	size_t n = 0;
	if (cap) out[0] = '\0';
	switch (rootspec_disk_class(r)) {
	case RS_CLASS_VD: put(out, cap, &n, "vd"); put_letters(out, cap, &n, index); break;
	case RS_CLASS_SD:
		if (r[0] == 's' && r[1] == 'd') { put(out, cap, &n, r); break; }   /* named so already */
		put(out, cap, &n, "sd"); put_letters(out, cap, &n, index); break;
	case RS_CLASS_MMC: put(out, cap, &n, "mmcblk"); put(out, cap, &n, r + 2); break;
	default: put(out, cap, &n, r); break;   /* nvme0n1, zram0, loop0 are Linux's names already */
	}
}

void rootspec_linux_part(const char *disk, int part_no, char *out, size_t cap)
{
	size_t n = 0, l = strlen(disk);
	if (cap) out[0] = '\0';
	put(out, cap, &n, disk);
	if (l && disk[l - 1] >= '0' && disk[l - 1] <= '9') put(out, cap, &n, "p");
	put_uint(out, cap, &n, (unsigned)part_no);
}

int rootspec_id_equal(const char *a, const char *b)
{
	for (;; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
		if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
		if (x != y) return 0;
		if (!x) return 1;
	}
}

static const char HEXU[] = "0123456789ABCDEF", HEXL[] = "0123456789abcdef";

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* A fixed-width, space- or NUL-padded label */
static void copy_label(char *out, size_t cap, const uint8_t *p, size_t len)
{
	size_t n = 0;
	for (size_t i = 0; i < len && p[i] && n + 1 < cap; i++) out[n++] = (char)p[i];
	while (n && out[n - 1] == ' ') n--;
	out[n] = '\0';
}

/* bytes p[order[0]], p[order[1]], ... as hex, '-' after the counts in dash */
static void hex_id(char *out, const uint8_t *p, const int *order, int len, const char *hx, const int *dash)
{
	int n = 0, d = 0;
	for (int i = 0; i < len; i++) {
		out[n++] = hx[p[order[i]] >> 4];
		out[n++] = hx[p[order[i]] & 15];
		if (dash && dash[d] == i + 1) { out[n++] = '-'; d++; }
	}
	out[n] = '\0';
}

static const int SEQ16[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

/* ext2/3/4: the superblock at byte 1024. Named as libblkid does: ext4 for any
 * feature past ext3's, ext3 with a journal, else ext2. */
static int id_ext(const uint8_t *sb, rootspec_fsid_t *id)
{
	if (le16(sb + 0x38) != 0xEF53) return -1;
	uint32_t compat = le32(sb + 0x5C), incompat = le32(sb + 0x60), ro = le32(sb + 0x64);
	const char *t = "ext2";
	if (compat & 0x4) t = "ext3";
	if ((incompat & ~0x1Fu) || (ro & ~0x7u)) t = "ext4";
	memcpy(id->type, t, 5);
	static const int dash[] = { 4, 6, 8, 10, 0 };
	hex_id(id->uuid, sb + 0x68, SEQ16, 16, HEXL, dash);
	copy_label(id->label, sizeof id->label, sb + 0x78, 16);
	return 0;
}

static void vol_serial(char *out, const uint8_t *p)   /* "1A2B-3C4D" */
{
	static const int order[] = { 3, 2, 1, 0 }, dash[] = { 2, 0 };
	hex_id(out, p, order, 4, HEXU, dash);
}

static int id_fat(const uint8_t *bs, rootspec_fsid_t *id)
{
	uint16_t bps = le16(bs + 11);
	uint8_t spc = bs[13], fats = bs[16];
	if (bs[510] != 0x55 || bs[511] != 0xAA) return -1;
	if ((bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) || !spc || (spc & (spc - 1)) ||
	    !le16(bs + 14) || (fats != 1 && fats != 2))
		return -1;
	int fat32 = !memcmp(bs + 0x52, "FAT32   ", 8);
	if (!fat32 && memcmp(bs + 0x36, "FAT", 3)) return -1;
	const uint8_t *ext = bs + (fat32 ? 0x42 : 0x26);   /* the extended boot signature */
	memcpy(id->type, "vfat", 5);
	if (ext[0] == 0x29) {
		vol_serial(id->uuid, ext + 1);
		copy_label(id->label, sizeof id->label, ext + 5, 11);
		if (!strcmp(id->label, "NO NAME")) id->label[0] = '\0';
	}
	return 0;
}

static int id_iso(const uint8_t *pvd, rootspec_fsid_t *id)
{
	if (pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5)) return -1;
	memcpy(id->type, "iso9660", 8);
	copy_label(id->label, sizeof id->label, pvd + 40, 32);
	/* the volume's modification time, else its creation time, as libblkid:
	 * "2026-12-12-19-30-00-00" */
	for (int off = 830; off >= 813; off -= 17) {
		const uint8_t *d = pvd + off;
		int set = 0;
		for (int i = 0; i < 16; i++) if (d[i] != '0' && d[i] != 0) set = 1;
		if (!set) continue;
		static const int at[] = { 4, 6, 8, 10, 12, 14, 0 };
		int n = 0, a = 0;
		for (int i = 0; i < 16; i++) {
			id->uuid[n++] = (char)d[i];
			if (i + 1 == at[a]) { id->uuid[n++] = '-'; a++; }
		}
		id->uuid[n] = '\0';
		break;
	}
	return 0;
}

int rootspec_identify(rootspec_read_t rd, void *ctx, uint8_t *buf, rootspec_fsid_t *id)
{
	memset(id, 0, sizeof(*id));
	if (rd(ctx, 2, buf, 2) == 0 && id_ext(buf, id) == 0) return 0;
	if (rd(ctx, 64, buf, 4) == 0 && id_iso(buf, id) == 0) return 0;
	if (rd(ctx, 0, buf, 1) != 0) return -1;
	if (!memcmp(buf + 3, "EXFAT   ", 8)) {
		memcpy(id->type, "exfat", 6);
		vol_serial(id->uuid, buf + 0x64);
		return 0;
	}
	if (!memcmp(buf + 3, "NTFS    ", 8)) {
		static const int order[] = { 7, 6, 5, 4, 3, 2, 1, 0 };
		memcpy(id->type, "ntfs", 5);
		hex_id(id->uuid, buf + 0x48, order, 8, HEXU, NULL);
		return 0;
	}
	return id_fat(buf, id);
}
