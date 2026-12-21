/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/fs/ext4_csum.c against filesystems mkfs.ext4 and debugfs wrote: every
 * metadata checksum recomputed and compared with the disk. The superblock, each
 * group descriptor, every initialised bitmap, every inode in use, every block of
 * every directory (leaf tails and htree nodes), every extent tree block, every
 * xattr block; the free count of each BLOCK_UNINIT group's bitmap as the driver
 * builds it; and each setter, which must give back the bytes on disk.
 *
 *   host_ext4csum IMAGE...   check these images
 *   host_ext4csum            make images in $TMPDIR (or /tmp) with mkfs.ext4 and
 *                            debugfs and check them; SKIP without e2fsprogs */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kernel/fs/ext4_csum.h>

static uint8_t *img;
static size_t img_len;
static uint32_t bs, seed, gdt_block;
static ext4_geom_t g;
static long checks, fails, skipped;

#define FAIL(...) do { printf("  FAIL: " __VA_ARGS__); putchar('\n'); fails++; } while (0)
#define CHECK(cond, ...) do { checks++; if (!(cond)) FAIL(__VA_ARGS__); } while (0)

static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }

static uint8_t *blk(uint64_t n)
{
	if ((n + 1) * bs > img_len) return NULL;
	return img + n * bs;
}

static uint8_t *gd(uint32_t group) { return img + (uint64_t)gdt_block * bs + (uint64_t)group * g.desc_size; }

static uint64_t gd_loc(const uint8_t *d, int off_lo, int off_hi)
{
	uint64_t v = get32(d + off_lo);
	if (g.desc_size >= 64) v |= (uint64_t)get32(d + off_hi) << 32;
	return v;
}

static int loc_fn(void *ctx, uint32_t group, uint64_t loc[3])
{
	(void)ctx;
	const uint8_t *d = gd(group);
	loc[0] = gd_loc(d, 0x00, 0x20);
	loc[1] = gd_loc(d, 0x04, 0x24);
	loc[2] = gd_loc(d, 0x08, 0x28);
	return 0;
}

static uint8_t *inode_at(uint32_t ino)
{
	uint32_t grp = (ino - 1) / g.inodes_per_group, idx = (ino - 1) % g.inodes_per_group;
	uint8_t *t = blk(gd_loc(gd(grp), 0x08, 0x28));
	return t ? t + (uint64_t)idx * g.inode_size : NULL;
}

/* A setter must reproduce what is on disk: clear the bytes it owns, set, compare. */
static int same_after(uint8_t *copy, const uint8_t *orig, size_t n)
{
	return memcmp(copy, orig, n) == 0;
}

/* ── block mapping, for walking directories ───────────────────── */

static uint64_t ind(uint64_t b, uint32_t i) { uint8_t *p = b ? blk(b) : NULL; return p ? get32(p + 4 * i) : 0; }

static uint64_t ext_map(const uint8_t *node, uint32_t lbn, int depth_left)
{
	if (get16(node) != 0xF30A || depth_left < 0) return 0;
	uint32_t n = get16(node + 2), depth = get16(node + 6);
	const uint8_t *e = node + 12;
	if (depth == 0) {
		for (uint32_t i = 0; i < n; i++, e += 12) {
			uint32_t first = get32(e), len = get16(e + 4);
			if (len > 32768) len -= 32768;
			if (lbn >= first && lbn < first + len)
				return ((uint64_t)get16(e + 6) << 32 | get32(e + 8)) + (lbn - first);
		}
		return 0;
	}
	int best = -1;
	for (uint32_t i = 0; i < n; i++) if (get32(e + 12 * i) <= lbn) best = (int)i;
	if (best < 0) return 0;
	const uint8_t *x = e + 12 * best;
	uint8_t *child = blk((uint64_t)get16(x + 8) << 32 | get32(x + 4));
	return child ? ext_map(child, lbn, depth_left - 1) : 0;
}

static uint64_t map(const uint8_t *in, uint32_t lbn)
{
	if (get32(in + 0x20) & EXT4_EXTENTS_FL) return ext_map(in + 0x28, lbn, 5);
	uint32_t ppb = bs / 4;
	const uint8_t *ib = in + 0x28;
	if (lbn < 12) return get32(ib + 4 * lbn);
	lbn -= 12;
	if (lbn < ppb) return ind(get32(ib + 48), lbn);
	lbn -= ppb;
	if (lbn < ppb * ppb) return ind(ind(get32(ib + 52), lbn / ppb), lbn % ppb);
	lbn -= ppb * ppb;
	return ind(ind(ind(get32(ib + 56), lbn / (ppb * ppb)), lbn / ppb % ppb), lbn % ppb);
}

/* every non-root node of an extent tree */
static void ext_blocks(uint32_t ino, uint32_t iseed, const uint8_t *node, int depth_left)
{
	if (get16(node) != 0xF30A || !get16(node + 6) || depth_left < 0) return;
	for (uint32_t i = 0; i < get16(node + 2); i++) {
		const uint8_t *x = node + 12 + 12 * i;
		uint64_t b = (uint64_t)get16(x + 8) << 32 | get32(x + 4);
		uint8_t *c = blk(b);
		if (!c) { FAIL("inode %u: extent block %llu outside the image", ino, (unsigned long long)b); continue; }
		CHECK(ext4_extent_block_csum_ok(iseed, c, bs), "inode %u: extent block %llu", ino, (unsigned long long)b);
		uint8_t copy[65536];
		memcpy(copy, c, bs);
		memset(copy + 12 + 12 * get16(c + 4), 0, 4);
		ext4_extent_block_csum_set(iseed, copy, bs);
		CHECK(same_after(copy, c, bs), "inode %u: extent block %llu setter", ino, (unsigned long long)b);
		ext_blocks(ino, iseed, c, depth_left - 1);
	}
}

static long n_inodes, n_dirblocks, n_dxblocks, n_extblocks, n_xattr;

static void check_dir(uint32_t ino, const uint8_t *in, uint32_t iseed)
{
	uint64_t size = get32(in + 4) | (uint64_t)get32(in + 0x6C) << 32;
	int indexed = (get32(in + 0x20) & EXT4_INDEX_FL) != 0;
	for (uint32_t lbn = 0; (uint64_t)lbn * bs < size; lbn++) {
		uint64_t p = map(in, lbn);
		uint8_t *b = p ? blk(p) : NULL;
		if (!b) { FAIL("dir %u: block %u unmapped", ino, lbn); continue; }
		uint8_t copy[65536];
		memcpy(copy, b, bs);
		/* in an htree the root and the interior nodes are one empty record over the block */
		if (indexed && (lbn == 0 || (get32(b) == 0 && get16(b + 4) == bs))) {
			n_dxblocks++;
			CHECK(ext4_dx_csum_ok(iseed, b, bs), "dir %u: htree block %u", ino, lbn);
			CHECK(ext4_dx_csum_set(iseed, copy, bs) == 0 && same_after(copy, b, bs),
			      "dir %u: htree block %u setter", ino, lbn);
			continue;
		}
		n_dirblocks++;
		CHECK(ext4_dirent_tail_ok(b, bs), "dir %u: block %u has no checksum tail", ino, lbn);
		CHECK(ext4_dirblock_csum_ok(iseed, b, bs), "dir %u: block %u checksum", ino, lbn);
		memset(copy + bs - 4, 0, 4);
		CHECK(ext4_dirblock_csum_set(iseed, copy, bs) == 0 && same_after(copy, b, bs),
		      "dir %u: block %u setter", ino, lbn);
		/* a fresh tail is the one on disk, less the sum */
		memcpy(copy, b, bs);
		ext4_dirent_tail_init(copy, bs);
		CHECK(memcmp(copy + bs - 12, b + bs - 12, 8) == 0, "dir %u: block %u tail layout", ino, lbn);
	}
}

/* the geometry the mount relies on, as Linux's ext4_fill_super takes it:
 * mke2fs's own is taken; a 64bit descriptor size that is not a power of two
 * in 64..1024, or an inode count that is not groups times inodes per group,
 * is refused */
static void geom_cases(const uint8_t *sb)
{
	uint8_t c[1024];
	ext4_geom_t cg;
	CHECK(!ext4_geom_refusal(&g, sb), "mke2fs geometry refused: %s", ext4_geom_refusal(&g, sb));
	if (g.incompat & 0x80) {
		static const uint32_t ds[] = { 0, 32, 33, 40, 48, 64, 96, 128, 1024, 2048 };
		for (unsigned i = 0; i < sizeof ds / sizeof ds[0]; i++) {
			memcpy(c, sb, sizeof c);
			c[0xFE] = (uint8_t)ds[i]; c[0xFF] = (uint8_t)(ds[i] >> 8);
			ext4_geom_from_sb(&cg, c);
			int want_ok = ds[i] == 64 || ds[i] == 128 || ds[i] == 1024;
			CHECK(!ext4_geom_refusal(&cg, c) == want_ok, "descriptor size %u: %s", ds[i],
			      want_ok ? "refused" : "taken");
		}
	}
	for (int d = -1; d <= 1; d += 2) {
		memcpy(c, sb, sizeof c);
		uint32_t n = get32(c) + (uint32_t)d;
		c[0] = (uint8_t)n; c[1] = (uint8_t)(n >> 8); c[2] = (uint8_t)(n >> 16); c[3] = (uint8_t)(n >> 24);
		ext4_geom_from_sb(&cg, c);
		CHECK(ext4_geom_refusal(&cg, c) != NULL, "inode count %u taken", n);
	}
}

static void check_image(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) { FAIL("%s: cannot open", path); return; }
	fseek(f, 0, SEEK_END);
	img_len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	img = malloc(img_len);
	if (!img || fread(img, 1, img_len, f) != img_len) { FAIL("%s: cannot read", path); fclose(f); free(img); return; }
	fclose(f);
	long f0 = fails, c0 = checks;
	n_inodes = n_dirblocks = n_dxblocks = n_extblocks = n_xattr = 0;

	uint8_t *sb = img + 1024;
	ext4_geom_from_sb(&g, sb);
	bs = g.block_size;
	gdt_block = g.first_data_block + 1;
	if (get16(sb + 0x38) != 0xEF53 || !(g.ro_compat & EXT4_RO_COMPAT_METADATA_CSUM)) {
		FAIL("%s: not an ext4 filesystem with metadata_csum", path);
		free(img);
		return;
	}
	seed = ext4_csum_seed(sb);
	printf("%s: %u-byte blocks, %u groups, %u-byte inodes, %u-byte descriptors, seed %08x%s\n",
	       path, bs, g.num_groups, g.inode_size, g.desc_size, seed,
	       g.incompat & EXT4_INCOMPAT_CSUM_SEED ? " (s_checksum_seed)" : " (from the uuid)");

	CHECK(ext4_sb_csum_ok(sb), "superblock checksum %08x, computed %08x", get32(sb + 0x3FC), ext4_sb_csum(sb));
	geom_cases(sb);
	uint8_t copy[65536];
	memcpy(copy, sb, 1024);
	memset(copy + 0x3FC, 0, 4);
	ext4_sb_csum_set(copy);
	CHECK(same_after(copy, sb, 1024), "superblock setter");

	for (uint32_t grp = 0; grp < g.num_groups; grp++) {
		uint8_t *d = gd(grp);
		uint32_t flags = get16(d + 0x12);
		CHECK(get16(d + 0x1E) == ext4_gd_csum(seed, grp, d, g.desc_size),
		      "group %u: descriptor checksum %04x, computed %04x", grp, get16(d + 0x1E), ext4_gd_csum(seed, grp, d, g.desc_size));
		memcpy(copy, d, g.desc_size);
		memset(copy + 0x1E, 0, 2);
		ext4_gd_csum_set(seed, grp, copy, g.desc_size);
		CHECK(same_after(copy, d, g.desc_size), "group %u: descriptor setter", grp);

		uint64_t bb = gd_loc(d, 0x00, 0x20), ib = gd_loc(d, 0x04, 0x24);
		uint32_t free_b = get16(d + 0x0C) | (g.desc_size >= 64 ? get16(d + 0x2C) << 16 : 0);
		if (flags & EXT4_BG_BLOCK_UNINIT) {
			int64_t n = ext4_block_bitmap_init(&g, grp, copy, loc_fn, NULL);
			CHECK(n == (int64_t)free_b, "group %u: uninitialised bitmap has %lld free, descriptor %u",
			      grp, (long long)n, free_b);
		} else if (blk(bb)) {
			uint32_t c = ext4_bitmap_csum(seed, blk(bb), g.blocks_per_group / 8);
			CHECK(ext4_gd_block_bitmap_csum_ok(d, g.desc_size, c), "group %u: block bitmap checksum", grp);
			memcpy(copy, d, g.desc_size);
			memset(copy + 0x18, 0, 2);
			if (g.desc_size >= 0x3A) memset(copy + 0x38, 0, 2);
			ext4_gd_block_bitmap_csum_set(copy, g.desc_size, c);
			CHECK(same_after(copy, d, g.desc_size), "group %u: block bitmap setter", grp);
			/* bits past the group's end are set, as the built bitmap has them */
			uint32_t nb = ext4_group_nblocks(&g, grp);
			int pad = 1;
			for (uint32_t i = nb; i < bs * 8; i++) if (!((blk(bb)[i >> 3] >> (i & 7)) & 1)) pad = 0;
			CHECK(pad, "group %u: block bitmap padding", grp);
		}
		if (flags & EXT4_BG_INODE_UNINIT) {
			skipped++;
			continue;
		}
		if (!blk(ib)) { FAIL("group %u: inode bitmap outside", grp); continue; }
		uint32_t c = ext4_bitmap_csum(seed, blk(ib), g.inodes_per_group / 8);
		CHECK(ext4_gd_inode_bitmap_csum_ok(d, g.desc_size, c), "group %u: inode bitmap checksum", grp);
		memcpy(copy, d, g.desc_size);
		memset(copy + 0x1A, 0, 2);
		if (g.desc_size >= 0x3C) memset(copy + 0x3A, 0, 2);
		ext4_gd_inode_bitmap_csum_set(copy, g.desc_size, c);
		CHECK(same_after(copy, d, g.desc_size), "group %u: inode bitmap setter", grp);

		/* the inodes in use, in the initialised part of the table */
		uint32_t unused = get16(d + 0x1C) | (g.desc_size >= 64 ? get16(d + 0x32) << 16 : 0);
		for (uint32_t idx = 0; idx + unused < g.inodes_per_group; idx++) {
			if (!((blk(ib)[idx >> 3] >> (idx & 7)) & 1)) continue;
			uint32_t ino = grp * g.inodes_per_group + idx + 1;
			uint8_t *in = inode_at(ino);
			if (!in) { FAIL("inode %u outside", ino); continue; }
			int zero = 1;
			for (uint32_t i = 0; i < g.inode_size; i++) if (in[i]) { zero = 0; break; }
			if (zero) { skipped++; continue; }   /* libext2fs accepts an all-zero inode */
			n_inodes++;
			CHECK(ext4_inode_csum_ok(seed, ino, in, g.inode_size), "inode %u checksum", ino);
			memcpy(copy, in, g.inode_size);
			memset(copy + 0x7C, 0, 2);
			if (g.inode_size > 128 && 128 + get16(in + 0x80) >= 0x84) memset(copy + 0x82, 0, 2);
			ext4_inode_csum_set(seed, ino, copy, g.inode_size);
			CHECK(same_after(copy, in, g.inode_size), "inode %u setter", ino);

			uint32_t iseed = ext4_inode_seed(seed, ino, get32(in + 0x64));
			uint32_t mode = get16(in);
			if (!get16(in + 0x1A)) continue;   /* links: a deleted inode keeps stale blocks */
			if (get32(in + 0x20) & EXT4_EXTENTS_FL) {
				long before = checks;
				ext_blocks(ino, iseed, in + 0x28, 5);
				n_extblocks += (checks - before) / 2;
			}
			if ((mode & 0xF000) == 0x4000) check_dir(ino, in, iseed);
			uint64_t acl = get32(in + 0x68) | (uint64_t)get16(in + 0x76) << 32;
			if (acl && blk(acl)) {
				n_xattr++;
				CHECK(get32(blk(acl)) == 0xEA020000u, "inode %u: xattr block %llu magic", ino, (unsigned long long)acl);
				CHECK(ext4_xattr_block_csum_ok(seed, acl, blk(acl), bs), "inode %u: xattr block %llu checksum",
				      ino, (unsigned long long)acl);
				memcpy(copy, blk(acl), bs);
				memset(copy + 0x10, 0, 4);
				ext4_xattr_block_csum_set(seed, acl, copy, bs);
				CHECK(same_after(copy, blk(acl), bs), "inode %u: xattr setter", ino);
			}
		}
	}
	printf("  %ld checks, %ld failed: %ld inodes, %ld directory blocks, %ld htree blocks, "
	       "%ld extent blocks, %ld xattr blocks\n", checks - c0, fails - f0, n_inodes, n_dirblocks,
	       n_dxblocks, n_extblocks, n_xattr);
	free(img);
	img = NULL;
}

/* ── images of our own ───────────────────────────────────────── */

static char tmpdir[512];

static int run(const char *cmd)
{
	int r = system(cmd);
	if (r) printf("  (%s: exit %d)\n", cmd, r);
	return r;
}

/* Many names (several blocks, so e2fsck -D gives the big ones an htree), a deep
 * tree, slow and fast symlinks, a file over many blocks, an xattr block. */
static int populate(const char *image)
{
	char data[600], val[600], script[600], cmd[2000];
	snprintf(data, sizeof data, "%s/ext4csum.data", tmpdir);
	snprintf(val, sizeof val, "%s/ext4csum.val", tmpdir);
	snprintf(script, sizeof script, "%s/ext4csum.cmds", tmpdir);
	FILE *f = fopen(data, "wb");
	if (!f) return -1;
	for (int i = 0; i < 300000; i++) fputc("ext4 metadata checksums\n"[i % 24], f);
	fclose(f);
	if (!(f = fopen(val, "wb"))) return -1;
	for (int i = 0; i < 300; i++) fputc('a' + i % 26, f);   /* too big for the inode's own space */
	fclose(f);
	f = fopen(script, "w");
	if (!f) return -1;
	/* debugfs's write and mknod take a name in the current directory, not a path */
	fprintf(f, "mkdir d1\nmkdir d1/sub\nmkdir d1/sub/deeper\nmkdir big\nmkdir mid\n");
	fprintf(f, "cd d1\nwrite %s file\n", data);
	fprintf(f, "symlink fast short-target\n");
	fprintf(f, "symlink slow /a/target/long/enough/to/need/a/block/of/its/own/and/then/some/more/x\n");
	fprintf(f, "ea_set -f %s file user.big\n", val);
	/* more extents than the inode holds: a tree with a leaf block */
	fprintf(f, "write /dev/null sparse\n");
	for (int i = 0; i < 12; i++) fprintf(f, "fallocate sparse %d %d\n", i * 3, i * 3);
	fprintf(f, "cd /big\n");
	for (int i = 0; i < 400; i++) fprintf(f, "mknod entry-with-a-longish-name-%04d p\n", i);
	fprintf(f, "cd /mid\n");
	for (int i = 0; i < 60; i++) fprintf(f, "mkdir m%02d\n", i);
	fprintf(f, "cd /\n");
	fclose(f);
	snprintf(cmd, sizeof cmd, "debugfs -w -f %s %s >/dev/null 2>&1", script, image);
	int r = run(cmd);
	remove(data);
	remove(val);
	remove(script);
	return r;
}

static int variant(const char *name, const char *mkfs_opts, int blocks)
{
	char image[600], cmd[1400];
	snprintf(image, sizeof image, "%s/ext4csum-%s.img", tmpdir, name);
	remove(image);
	snprintf(cmd, sizeof cmd, "mkfs.ext4 -q -F %s %s %d >/dev/null 2>&1", mkfs_opts, image, blocks);
	if (system(cmd)) {
		printf("%s: mkfs.ext4 %s not supported here, skipped\n", name, mkfs_opts);
		return 0;
	}
	printf("[%s] fresh\n", name);
	check_image(image);
	if (populate(image)) { FAIL("%s: debugfs failed", name); return -1; }
	printf("[%s] after debugfs\n", name);
	check_image(image);
	/* e2fsck must agree, and its -D rebuild gives the large directories htrees */
	snprintf(cmd, sizeof cmd, "e2fsck -fn %s >/dev/null 2>&1", image);
	CHECK(run(cmd) == 0, "%s: e2fsck -fn after debugfs", name);
	snprintf(cmd, sizeof cmd, "e2fsck -fyD %s >/dev/null 2>&1", image);
	int r = system(cmd);   /* 1: it optimised directories, which is the point */
	CHECK(r == 0 || r == 0x100, "%s: e2fsck -fyD exit %d", name, r);
	printf("[%s] after e2fsck -fD (htree)\n", name);
	check_image(image);
	remove(image);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1) {
		for (int i = 1; i < argc; i++) check_image(argv[i]);
	} else {
		if (system("command -v mkfs.ext4 >/dev/null 2>&1 && command -v debugfs >/dev/null 2>&1 && "
		           "command -v e2fsck >/dev/null 2>&1")) {
			printf("ext4csum: SKIP (no e2fsprogs)\n");
			return 0;
		}
		const char *t = getenv("TMPDIR");
		snprintf(tmpdir, sizeof tmpdir, "%s", t && *t ? t : "/tmp");
		variant("1k", "-b 1024", 65536);
		variant("4k", "-b 4096", 16384);
		variant("1k-ino128", "-b 1024 -I 128", 65536);
		variant("1k-32bit", "-b 1024 -O ^64bit", 65536);
		variant("1k-seed", "-b 1024 -O metadata_csum_seed", 65536);
		variant("1k-orphanfile", "-b 1024 -O orphan_file,metadata_csum_seed", 65536);
	}
	if (fails || !checks) { printf("ext4csum: %ld of %ld checks failed\n", fails, checks); return 1; }
	printf("ext4csum: OK, %ld checks (%ld uninitialised or all-zero skipped)\n", checks, skipped);
	return 0;
}
