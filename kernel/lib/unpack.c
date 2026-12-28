/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Which decoder a compressed stream goes to, by the bytes it starts with. */
#include <kernel/lib/window.h>

static const struct {
	const char *name;
	uint8_t     n, magic[6];
	unpack_fn  *fn;                     /* NULL: known by name only */
} formats[] = {
	{ "gzip",  2, { 0x1F, 0x8B }, unpack_gzip },
	{ "zstd",  4, { 0x28, 0xB5, 0x2F, 0xFD }, unpack_zstd },
	{ "xz",    6, { 0xFD, '7', 'z', 'X', 'Z', 0 }, unpack_xz },
	{ "lz4",   4, { 0x02, 0x21, 0x4C, 0x18 }, unpack_lz4 },
	{ "lz4 (frame format)", 4, { 0x04, 0x22, 0x4D, 0x18 }, NULL },
	{ "bzip2", 3, { 'B', 'Z', 'h' }, NULL },
	{ "lzma",  3, { 0x5D, 0, 0 }, NULL },
	{ "lzo",   4, { 0x89, 'L', 'Z', 'O' }, NULL },
};
#define FORMATS (sizeof formats / sizeof formats[0])

const char *unpack_format(const uint8_t *data, size_t n)
{
	for (size_t i = 0; i < FORMATS; i++)
		if (n >= formats[i].n && !memcmp(data, formats[i].magic, formats[i].n)) return formats[i].name;
	/* a zstd frame to be skipped may come first (RFC 8878 3.1.2) */
	return n >= 4 && (le32(data) & 0xFFFFFFF0) == 0x184D2A50 ? "zstd" : NULL;
}

int unpack(unpack_in_t *in, unpack_out_t *out, const char **why)
{
	int c = in_byte(in);
	if (c < 0) { *why = "ends too early"; return -EINVAL; }
	in->at--;
	if (c >> 4 == 5 && c != 0x5D) c = 0x28;      /* the frame to be skipped, again */
	for (size_t i = 0; i < FORMATS; i++) {
		if (formats[i].magic[0] != c) continue;
		if (formats[i].fn) return formats[i].fn(in, out, why);
		*why = "this kernel does not unpack that format";
		return -EOPNOTSUPP;
	}
	*why = "no compressed format that is known";
	return -EOPNOTSUPP;
}
