/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A jbd2 log held to the checksums Linux's fs/jbd2 writes, with kernel/lib/crc32c.c:
 * the journal superblock, and every descriptor block (its tail and each tag's
 * checksum over the block it maps), commit block and revoke block found walking
 * the log from its first block. The log comes as a file: debugfs -R "dump <8> F".
 *   host_jbd2csum JOURNAL [expect-bad]
 * Exit 0 when all match (or, with expect-bad, when the superblock is fine and at
 * least one block does not), 1 otherwise, 2 for usage. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/lib/crc32c.h>

#define MAGIC 0xC03B3998u

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t seed, bs;
static int ver;   /* 0, 2, 3 */

/* the block with the 4 bytes at off read as zero, from the seed */
static uint32_t blk_csum(const uint8_t *b, uint32_t off)
{
	static const uint8_t z[4];
	uint32_t c = crc32c_update(seed, b, off);
	c = crc32c_update(c, z, 4);
	return crc32c_update(c, b + off + 4, bs - off - 4);
}

static uint32_t tag_csum(uint32_t seq, const uint8_t *data)
{
	uint8_t sq[4] = { (uint8_t)(seq >> 24), (uint8_t)(seq >> 16), (uint8_t)(seq >> 8), (uint8_t)seq };
	return crc32c_update(crc32c_update(seed, sq, 4), data, bs);
}

int main(int argc, char **argv)
{
	if (argc < 2) { fprintf(stderr, "usage: %s JOURNAL [expect-bad]\n", argv[0]); return 2; }
	int expect_bad = argc > 2;
	FILE *f = fopen(argv[1], "rb");
	if (!f) { perror(argv[1]); return 2; }
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *j = malloc((size_t)size);
	if (!j || fread(j, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "read failed\n"); return 2; }
	fclose(f);
	if (size < 1024 || be32(j) != MAGIC) { printf("jbd2csum: no journal superblock\n"); return 1; }
	bs = be32(j + 0xC);
	uint32_t len = be32(j + 0x10), first = be32(j + 0x14), incompat = be32(j + 0x28);
	if (!bs || (long)len * bs > size) { printf("jbd2csum: bad geometry\n"); return 1; }
	ver = incompat & 0x10 ? 3 : incompat & 8 ? 2 : 0;
	if (!ver) { printf("jbd2csum: journal has no checksum feature\n"); return expect_bad ? 1 : 0; }

	/* the superblock: crc32c over its 1024 bytes with s_checksum zero, seed ~0 */
	uint8_t sb[1024];
	memcpy(sb, j, 1024);
	memset(sb + 0xFC, 0, 4);
	uint32_t want = crc32c_update(~0u, sb, 1024), have = be32(j + 0xFC);
	if (j[0x50] != 4 || want != have) {
		printf("jbd2csum: superblock checksum %08x, computed %08x, type %u\n", have, want, j[0x50]);
		return 1;
	}
	seed = crc32c_update(~0u, j + 0x30, 16);
	uint32_t tagsz = ver == 3 ? 16 : (12 + (ver == 2 ? 2 : 0) - ((incompat & 2) ? 0 : 4));

	int desc = 0, commit = 0, revoke = 0, tags = 0, bad = 0;
	uint32_t pos = first;
	while (pos < len) {
		const uint8_t *b = j + (size_t)pos * bs;
		if (be32(b) != MAGIC) break;
		uint32_t type = be32(b + 4), seq = be32(b + 8), skip = 1;
		if (type == 1) {
			desc++;
			if (be32(b + bs - 4) != blk_csum(b, bs - 4)) { printf("  descriptor at %u: bad tail\n", pos); bad++; }
			uint32_t off = 12;
			while (off + tagsz <= bs - 4) {
				const uint8_t *t = b + off;
				uint32_t fl = (uint32_t)t[6] << 8 | t[7];
				off += tagsz + ((fl & 2) ? 0 : 16);
				tags++;
				if (pos + skip + 1 > len) { bad++; break; }
				uint32_t c = tag_csum(seq, j + (size_t)(pos + skip) * bs);
				uint32_t got = ver == 3 ? be32(t + 12) : (uint32_t)t[4] << 8 | t[5];
				if ((ver == 3 ? c : c & 0xFFFF) != got) {
					printf("  descriptor at %u: tag %d checksum %08x, computed %08x\n", pos, tags, got, c);
					bad++;
				}
				skip++;
				if (fl & 8) break;
			}
		} else if (type == 2) {
			commit++;
			if (be32(b + 16) != blk_csum(b, 16)) { printf("  commit at %u: bad checksum\n", pos); bad++; }
		} else if (type == 5) {
			revoke++;
			if (be32(b + bs - 4) != blk_csum(b, bs - 4)) { printf("  revoke at %u: bad tail\n", pos); bad++; }
		} else {
			break;
		}
		pos += skip;
	}
	printf("jbd2csum: v%d superblock ok; %d descriptors, %d tags, %d commits, %d revokes walked, %d bad\n",
	       ver, desc, tags, commit, revoke, bad);
	return expect_bad ? !bad : bad != 0;
}
