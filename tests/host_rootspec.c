/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/lib/rootspec.c on a host: root= forms as Linux takes them, the Linux
 * names of Ranix's disks, and file system identities read from images made by
 * mkfs.ext2/3/4 and mkfs.vfat with a set UUID and label (blkid's text). An
 * image whose mkfs is not on the host is skipped, and says so. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/lib/rootspec.h>

static int fails;
#define T(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int rd_file(void *ctx, uint64_t lba, void *buf, uint32_t count)
{
	FILE *f = ctx;
	if (fseek(f, (long)(lba * 512), SEEK_SET)) return -1;
	memset(buf, 0, count * 512);
	if (fread(buf, 512, count, f) == 0 && ferror(f)) return -1;   /* past the end reads as zeros */
	return 0;
}

static void parse_cases(void)
{
	rootspec_t r;
	T(rootspec_parse("/dev/vda1", &r) == 0 && r.kind == ROOTSPEC_NAME && !strcmp(r.value, "vda1"), "/dev/vda1");
	T(rootspec_parse("/dev/nvme0n1p2", &r) == 0 && r.kind == ROOTSPEC_NAME && !strcmp(r.value, "nvme0n1p2"), "nvme");
	T(rootspec_parse("UUID=0f0e-11", &r) == 0 && r.kind == ROOTSPEC_UUID && !strcmp(r.value, "0f0e-11"), "UUID=");
	T(rootspec_parse("PARTUUID=abcd1234-01/PARTNROFF=1", &r) == 0 && r.kind == ROOTSPEC_PARTUUID &&
	  !strcmp(r.value, "abcd1234-01"), "PARTUUID= with PARTNROFF");
	T(rootspec_parse("LABEL=root fs", &r) == 0 && r.kind == ROOTSPEC_LABEL && !strcmp(r.value, "root fs"), "LABEL=");
	T(rootspec_parse("PARTLABEL=system", &r) == 0 && r.kind == ROOTSPEC_PARTLABEL, "PARTLABEL=");
	T(rootspec_parse("8:3", &r) == 0 && r.kind == ROOTSPEC_DEVNO && r.major == 8 && r.minor == 3, "8:3");
	T(rootspec_parse("0801", &r) == 0 && r.kind == ROOTSPEC_DEVNO && r.major == 8 && r.minor == 1, "0801");
	T(rootspec_parse("fe00", &r) == 0 && r.kind == ROOTSPEC_DEVNO && r.major == 254 && r.minor == 0, "fe00");
	T(rootspec_parse("vblk0p0", &r) == 0 && r.kind == ROOTSPEC_NAME, "bare Ranix name");
	T(rootspec_parse("", &r) == -1 && rootspec_parse("UUID=", &r) == -1, "empty");
	T(rootspec_id_equal("ABCD-ef01", "abcd-EF01") && !rootspec_id_equal("abc", "abcd"), "id_equal");
}

static void name_cases(void)
{
	char d[32], p[32];
	rootspec_linux_disk("vblk0", 0, d, sizeof d);  T(!strcmp(d, "vda"), "vblk0 -> %s", d);
	rootspec_linux_part(d, 1, p, sizeof p);        T(!strcmp(p, "vda1"), "vda part 1 -> %s", p);
	rootspec_linux_disk("sata0", 0, d, sizeof d);  T(!strcmp(d, "sda"), "sata0 -> %s", d);
	rootspec_linux_disk("usb0", 1, d, sizeof d);   T(!strcmp(d, "sdb"), "usb0 second -> %s", d);
	rootspec_linux_disk("ata1", 25, d, sizeof d);  T(!strcmp(d, "sdz"), "26th -> %s", d);
	rootspec_linux_disk("ata2", 26, d, sizeof d);  T(!strcmp(d, "sdaa"), "27th -> %s", d);
	rootspec_linux_disk("ata3", 27, d, sizeof d);  T(!strcmp(d, "sdab"), "28th -> %s", d);
	rootspec_linux_disk("nvme0n1", 0, d, sizeof d); rootspec_linux_part(d, 2, p, sizeof p);
	T(!strcmp(p, "nvme0n1p2"), "nvme part -> %s", p);
	rootspec_linux_disk("sd0", 0, d, sizeof d);    rootspec_linux_part(d, 1, p, sizeof p);
	T(!strcmp(p, "mmcblk0p1"), "Pi SD part -> %s", p);
	rootspec_linux_disk("loop3", 0, d, sizeof d);  T(!strcmp(d, "loop3"), "loop3 -> %s", d);
}

/* Make an image with cmd (after the size), read its identity, compare. */
static void image_case(const char *tool, const char *mk, const char *type, const char *uuid, const char *label)
{
	char cmd[1024], img[256];
	snprintf(cmd, sizeof cmd, "command -v %s >/dev/null 2>&1", tool);
	if (system(cmd) != 0) { printf("skip: %s not on this host\n", tool); return; }
	const char *tmp = getenv("TMPDIR");
	snprintf(img, sizeof img, "%s/rootspec-%s.img", tmp ? tmp : "/tmp", type);
	snprintf(cmd, sizeof cmd, "rm -f %s && truncate -s 64M %s && %s %s >/dev/null 2>&1", img, img, mk, img);
	if (system(cmd) != 0) { printf("FAIL: %s did not run\n", mk); fails++; return; }
	FILE *f = fopen(img, "rb");
	if (!f) { fails++; return; }
	uint8_t buf[2048];
	rootspec_fsid_t id;
	int r = rootspec_identify(rd_file, f, buf, &id);
	fclose(f);
	remove(img);
	T(r == 0, "%s: not identified", type);
	if (r) return;
	T(!strcmp(id.type, type), "%s: type %s", type, id.type);
	T(!strcmp(id.uuid, uuid), "%s: uuid %s, want %s", type, id.uuid, uuid);
	T(!strcmp(id.label, label), "%s: label '%s', want '%s'", type, id.label, label);
	printf("%s: TYPE=%s UUID=%s LABEL=%s\n", type, id.type, id.uuid, id.label);
}

int main(void)
{
	parse_cases();
	name_cases();
	const char *u = "3f1a2b4c-5d6e-4f70-8192-a3b4c5d6e7f8";
	image_case("mkfs.ext4", "mkfs.ext4 -q -F -U 3f1a2b4c-5d6e-4f70-8192-a3b4c5d6e7f8 -L rootlbl", "ext4", u, "rootlbl");
	image_case("mkfs.ext2", "mkfs.ext2 -q -F -U 3f1a2b4c-5d6e-4f70-8192-a3b4c5d6e7f8 -L e2", "ext2", u, "e2");
	image_case("mkfs.ext3", "mkfs.ext3 -q -F -U 3f1a2b4c-5d6e-4f70-8192-a3b4c5d6e7f8 -L e3", "ext3", u, "e3");
	image_case("mkfs.vfat", "mkfs.vfat -i 1a2b3c4d -n BOOT", "vfat", "1A2B-3C4D", "BOOT");
	image_case("mkfs.vfat", "mkfs.vfat -F 32 -i 0badcafe -n EFI", "vfat", "0BAD-CAFE", "EFI");
	if (fails) { printf("rootspec: %d FAILED\n", fails); return 1; }
	printf("rootspec: OK\n");
	return 0;
}
