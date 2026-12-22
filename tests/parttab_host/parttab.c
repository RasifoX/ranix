/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* gpt.c and mbr.c read a disk image and say what they would register: one line
 * per partition, "number start size PARTUUID" in 512-byte blocks. run.sh holds
 * it against what Linux says. usage: parttab DISK.img [LBASIZE] */
#include "shim.h"
#include "kernel/fs/gpt.h"
#include "kernel/fs/mbr.h"

static FILE *img;

int block_read(block_device_t *d, uint64_t lba, void *buf, uint64_t n)
{
	if (lba >= d->size_blocks || n > d->size_blocks - lba) return -5;
	return fseek(img, (long)(lba * 512), SEEK_SET) == 0 && fread(buf, 512, n, img) == n ? 0 : -5;
}

block_device_t *block_partition_add(block_device_t *p, uint64_t start, uint64_t n, int part_no,
                                    const block_part_info_t *info)
{
	static block_device_t made;
	char id[37] = "-";
	(void)p;
	if (info && info->part_guid) block_guid_text(info->part_guid, id);
	else if (info && info->part_uuid) snprintf(id, sizeof id, "%s", info->part_uuid);
	printf("%d %llu %llu %s\n", part_no, (unsigned long long)start, (unsigned long long)n, id);
	return &made;
}

void block_guid_text(const uint8_t *g, char *o)
{
	sprintf(o, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", g[3], g[2], g[1], g[0],
	        g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

void block_set_gpt_disk(block_device_t *d, const char *g) { strcpy(d->gpt_disk, g); }
void *buddy_alloc(int order) { return calloc(1, 4096u << order); }
void buddy_free(uint64_t p, int order) { (void)order; free((void *)(uintptr_t)p); }

uint32_t crc32(const void *data, size_t n)
{
	uint32_t c = 0xFFFFFFFFu;
	const uint8_t *p = data;
	while (n--) {
		c ^= *p++;
		for (int i = 0; i < 8; i++) c = c >> 1 ^ (0xEDB88320u & -(c & 1));
	}
	return ~c;
}

int main(int argc, char **argv)
{
	block_device_t d = { .name = "sda", .lba_size = argc > 2 ? (uint32_t)atoi(argv[2]) : 512 };
	if (argc < 2 || !(img = fopen(argv[1], "rb"))) return 2;
	fseek(img, 0, SEEK_END);
	d.size_blocks = (uint64_t)ftell(img) / 512;
	if (gpt_probe(&d) != 0) mbr_probe(&d);
	return 0;
}
