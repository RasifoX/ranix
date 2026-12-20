/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of the LZ4 block coder zram offers as "lz4":
 *   cc -I. -Iinclude tests/host_lz4.c kernel/lib/lz4.c && ./a.out [DIR]
 * Round trips of the page shapes swap sees and damaged blocks that must be
 * refused without reading or writing out of bounds. With DIR, each shape's block
 * is also written to DIR/NAME.lz4 and its input to DIR/NAME.raw, and any
 * DIR/NAME.ref (a block from the reference LZ4) is decoded and compared, so a
 * script can check both ways against the reference library. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
/* kernel/lib/lz4.h, without uapi/types.h (whose off_t is not the host's) */
#define LZ4_TABLE_SIZE (1u << 12)
long lz4_compress(const uint8_t *in, size_t n, uint8_t *out, size_t cap, uint16_t *table);
long lz4_decompress(const uint8_t *in, size_t n, uint8_t *out, size_t cap);

static int fails, passes;
#define CHECK(name, cond) do { if (cond) passes++; else { fails++; printf("FAIL: %s\n", name); } } while (0)

static uint16_t table[LZ4_TABLE_SIZE];
static uint8_t  in[8192], comp[16384], back[8192];
static const char *dir;

static void save(const char *name, const char *ext, const void *p, size_t n)
{
	char path[256];
	snprintf(path, sizeof(path), "%s/%s.%s", dir, name, ext);
	FILE *f = fopen(path, "wb");
	if (f) { fwrite(p, 1, n, f); fclose(f); }
}

static void roundtrip(const char *name, size_t n)
{
	long c = lz4_compress(in, n, comp, sizeof(comp), table);
	CHECK(name, c >= 0);
	if (c < 0) return;
	memset(back, 0xAA, sizeof(back));
	long d = lz4_decompress(comp, (size_t)c, back, n);
	char what[96];
	snprintf(what, sizeof(what), "%s: back %ld of %zu, same bytes", name, d, n);
	CHECK(what, d == (long)n && memcmp(in, back, n) == 0);
	if (!dir) return;
	save(name, "raw", in, n);
	save(name, "lz4", comp, (size_t)c);
	char path[256];
	snprintf(path, sizeof(path), "%s/%s.ref", dir, name);
	FILE *f = fopen(path, "rb");
	if (!f) return;
	static uint8_t ref[16384];
	size_t r = fread(ref, 1, sizeof(ref), f);
	fclose(f);
	memset(back, 0xAA, sizeof(back));
	d = lz4_decompress(ref, r, back, n);
	snprintf(what, sizeof(what), "%s: the reference block decodes", name);
	CHECK(what, d == (long)n && memcmp(in, back, n) == 0);
}

int main(int argc, char **argv)
{
	dir = argc > 1 ? argv[1] : NULL;
	uint32_t s = 12345;
	memset(in, 0, 4096);                     roundtrip("zeros", 4096);
	for (int i = 0; i < 4096; i++) in[i] = (uint8_t)(i / 64);
	roundtrip("steps", 4096);
	for (int i = 0; i < 4096; i++) { s = s * 1103515245u + 12345u; in[i] = (uint8_t)(s >> 16); }
	roundtrip("random", 4096);
	for (int i = 0; i < 4096; i += 8) { uint64_t v = 0xffff800000000000ull + (uint64_t)i * 64; memcpy(in + i, &v, 8); }
	roundtrip("pointers", 4096);
	for (int i = 0; i < 4096; i++) in[i] = "the quick brown fox "[i % 20];
	roundtrip("text", 4096);
	memcpy(in, "abc", 3);                    roundtrip("tiny", 3);
	roundtrip("empty", 0);
	memset(in, 'a', 13);                  roundtrip("thirteen", 13);
	/* the limits: a match runs into the last literals, long literal and match counts */
	for (int i = 0; i < 4096; i++) in[i] = i < 300 ? (uint8_t)(i * 7) : 'x';
	roundtrip("long-literals-then-run", 4096);

	/* damaged blocks: refused, never past the buffers */
	for (int i = 0; i < 4096; i++) in[i] = "the quick brown fox "[i % 20];
	long c = lz4_compress(in, 4096, comp, sizeof(comp), table);
	CHECK("short output refused", lz4_decompress(comp, (size_t)c, back, 100) == -1);
	CHECK("cut block refused", lz4_decompress(comp, (size_t)c - 3, back, 4096) == -1);
	uint8_t bad[] = { 0x10, 'a', 0x05, 0x00 };            /* offset 5 past one byte of output */
	CHECK("offset before the start refused", lz4_decompress(bad, sizeof(bad), back, 4096) == -1);
	uint8_t zero[] = { 0x10, 'a', 0x00, 0x00 };           /* offset 0 */
	CHECK("offset 0 refused", lz4_decompress(zero, sizeof(zero), back, 4096) == -1);
	uint8_t lenrun[] = { 0xF0, 255, 255 };                /* literal count runs off the end */
	CHECK("length past the end refused", lz4_decompress(lenrun, sizeof(lenrun), back, 4096) == -1);
	CHECK("no room refused", lz4_compress(in, 4096, comp, 10, table) == -1);

	printf("%d passed, %d failed\n", passes, fails);
	return fails ? 1 : 0;
}
