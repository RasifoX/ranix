/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/fs/mbr.h>
#include <kernel/block.h>
#include <kernel/mm/buddy.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <asm/mmu.h>

/*
 * MBR partition table parser.
 * Reads sector 0, validates 0x55AA signature, registers a partition slice for
 * each used entry, then the logical partitions of an extended one. A lone 0xEE
 * protective entry means the disk is GPT: leave it to the GPT prober.
 *
 * Numbers and sizes are what Linux shows for the same disk, since fstabs and
 * people use them: 1 to 4 are the table's own slots, used or not; logical
 * partitions count from 5 in the order of their chain; the extended partition
 * itself is there with 1 KB only, so nobody makes a file system over the
 * partitions inside it.
 */

#define MBR_SIGNATURE  0xAA55
#define MBR_PARTS      4
#define MBR_TYPE_GPT   0xEE
#define MBR_LOGICAL_1  5
#define MBR_CHAIN_MAX  100      /* links followed: a damaged chain may be a circle */
#define MBR_EXT_BLOCKS 2        /* what the extended partition shows of itself: 1 KB */

typedef struct __attribute__((packed)) {
	uint8_t  status;
	uint8_t  chs_first[3];
	uint8_t  type;
	uint8_t  chs_last[3];
	uint32_t lba_start;
	uint32_t lba_size;
} mbr_entry_t;

typedef struct __attribute__((packed)) {
	uint8_t   boot_code[446];
	mbr_entry_t parts[4];
	uint16_t  signature;
} mbr_t;

/* One disk being read: scale turns the table's logical blocks into ours of 512
 * bytes, sig is the disk signature. */
typedef struct {
	block_device_t *dev;
	uint32_t        scale, sig;
	int             found;
	int             next_logical;
} mbr_scan_t;

/* DOS extended, the LBA form of it, and Linux's own */
static int mbr_is_extended(uint8_t type)
{
	return type == 0x05 || type == 0x0F || type == 0x85;
}

/* Linux's PARTUUID of an MBR partition: the disk signature (bytes 440..443) and
 * the partition's number, "SSSSSSSS-PP" in lower case. */
static void mbr_part_uuid(char *u, uint32_t sig, int no)
{
	static const char hx[] = "0123456789abcdef";
	for (int k = 0; k < 8; k++) u[k] = hx[(sig >> (28 - 4 * k)) & 15];
	u[8] = '-';
	u[9] = hx[(no >> 4) & 15];
	u[10] = hx[no & 15];
	u[11] = '\0';
}

/* Partition no of the disk: 0, or -1 when it is not on the disk or cannot be
 * registered. */
static int mbr_add(mbr_scan_t *m, int no, uint8_t type, uint64_t start, uint64_t size)
{
	char uuid[12];
	if (!start || start >= m->dev->size_blocks || size > m->dev->size_blocks - start) {
		kprintf(KERN_WARN "mbr: %s partition %d outside the disk, skipped\n", m->dev->name, no);
		return -1;
	}
	if (mbr_is_extended(type)) {
		uint64_t shown = m->scale > MBR_EXT_BLOCKS ? m->scale : MBR_EXT_BLOCKS;
		if (size > shown) size = shown;
	}
	mbr_part_uuid(uuid, m->sig, no);
	block_part_info_t info = { .part_uuid = m->sig ? uuid : NULL };
	block_device_t *pd = block_partition_add(m->dev, start, size, no, &info);
	if (!pd) return -1;
	kprintf(KERN_INFO "mbr: %s type=0x%02x start=%llu size=%llu\n", pd->name, type,
	        (unsigned long long)start, (unsigned long long)size);
	m->found++;
	return 0;
}

/* The logical partitions: a chain of sectors laid out like the MBR, one before
 * each partition. An entry of a data type is a partition, counted from the
 * sector it is in; one of an extended type points to the next sector, counted
 * from the start of the extended partition. buf is a sector to read into. */
static void mbr_logicals(mbr_scan_t *m, uint64_t ext, uint8_t *buf)
{
	uint64_t at = ext;
	for (int link = 0; link < MBR_CHAIN_MAX; link++) {
		if (at >= m->dev->size_blocks || block_read(m->dev, at, buf, 1) != 0) return;
		const mbr_t *t = (const mbr_t *)buf;
		if (t->signature != MBR_SIGNATURE) return;
		uint64_t next = 0;
		for (int i = 0; i < MBR_PARTS; i++) {
			const mbr_entry_t *e = &t->parts[i];
			if (!e->lba_size || !e->type) continue;
			if (mbr_is_extended(e->type)) {
				if (!next) next = ext + (uint64_t)e->lba_start * m->scale;
				continue;
			}
			if (m->next_logical > 255) return;
			if (mbr_add(m, m->next_logical, e->type, at + (uint64_t)e->lba_start * m->scale,
			            (uint64_t)e->lba_size * m->scale) == 0)
				m->next_logical++;
		}
		if (!next) return;
		at = next;
	}
}

/* A sector ending in the MBR's signature that is no partition table: a volume
 * boot record's code would read as entries (NTFS or BitLocker without a table,
 * a FAT or exFAT stick without one, a "superfloppy"). A real entry's first byte
 * is a boot flag, 0 or 0x80; code almost never gives four of those. */
static int mbr_is_volume(const uint8_t *sector, const mbr_t *mbr)
{
	if (memcmp(sector + 3, "NTFS    ", 8) == 0 || memcmp(sector + 3, "-FVE-FS-", 8) == 0 ||
	    memcmp(sector + 3, "EXFAT   ", 8) == 0)
		return 1;
	for (int i = 0; i < MBR_PARTS; i++)
		if (mbr->parts[i].status & 0x7F) return 1;
	return 0;
}

int mbr_probe(block_device_t *dev)
{
	uint64_t phys = (uint64_t)buddy_alloc(0);
	if (!phys) return -1;
	uint8_t *sector = (uint8_t *)PHYS_TO_VIRT(phys);   /* CPU-side buffer: the MBR, then a chain sector */
	const mbr_t *mbr = (const mbr_t *)sector;
	mbr_scan_t m = { .dev = dev, .next_logical = MBR_LOGICAL_1 };

	if (block_read(dev, 0, sector, 1) != 0 || mbr->signature != MBR_SIGNATURE || mbr_is_volume(sector, mbr)) {
		buddy_free(phys, 0);
		return -1;
	}
	memcpy(&m.sig, sector + 440, sizeof(m.sig));
	m.scale = dev->lba_size > BLOCK_SIZE ? dev->lba_size / BLOCK_SIZE : 1;

	for (int i = 0; i < MBR_PARTS; i++) {
		const mbr_entry_t *e = &mbr->parts[i];
		if (e->lba_size == 0 || e->type == 0) continue;
		if (e->type == MBR_TYPE_GPT) continue;   /* protective MBR: GPT owns it */
		uint64_t start = (uint64_t)e->lba_start * m.scale;
		if (mbr_add(&m, i + 1, e->type, start, (uint64_t)e->lba_size * m.scale) == 0 && mbr_is_extended(e->type))
			mbr_logicals(&m, start, sector + BLOCK_SIZE);
	}

	buddy_free(phys, 0);
	return m.found > 0 ? 0 : -1;
}
