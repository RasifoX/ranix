/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A device's firmware from the file system, for every driver that wants some: the file, or
 * as distributions pack it, the file with .zst or .xz behind its name (Linux's order). */
#include <kernel/errno.h>
#include <kernel/firmware.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/lib/unpack.h>
#include <kernel/mm/heap.h>
#include <kernel/vfs.h>

static uint8_t *whole(const char *path, size_t most, size_t *len)
{
	vfs_stat_t st = { 0 };
	size_t got = 0;
	if (vfs_stat(path, &st) != 0 || st.size <= 0 || (uint64_t)st.size > most) return NULL;
	uint8_t *b = kmalloc((size_t)st.size);
	int fd = b ? vfs_open(path, O_RDONLY, 0) : -1;
	while (fd >= 0 && got < (size_t)st.size) {
		ssize_t n = vfs_kread_fd(fd, b + got, (size_t)st.size - got);
		if (n <= 0) break;
		got += (size_t)n;
	}
	if (fd >= 0) vfs_close(fd);
	if (!b || got != (size_t)st.size) { kfree(b); return NULL; }
	*len = got;
	return b;
}

/* where the unpacked bytes go: b, or with none they are counted */
typedef struct { unpack_out_t out; uint8_t *b; size_t n, room; } sink_t;

static int sink_put(unpack_out_t *o, const uint8_t *d, size_t n)
{
	sink_t *s = (sink_t *)(void *)o;        /* its first member */
	if (n > s->room - s->n) return -EFBIG;
	if (s->b) memcpy(s->b + s->n, d, n);
	s->n += n;
	return 0;
}

static uint8_t *unpacked(const uint8_t *z, size_t zn, size_t most, size_t *len, const char *path)
{
	const char *why = "";
	sink_t s = { .out = { sink_put }, .room = most };
	unpack_in_t in = { z, z + zn, NULL };
	int r = unpack(&in, &s.out, &why);
	if (!r && s.n) {
		s.room = s.n;
		s.n = 0;
		s.b = kmalloc(s.room);
		in = (unpack_in_t){ z, z + zn, NULL };
		r = s.b ? unpack(&in, &s.out, &why) : -ENOMEM;
		if (!r && s.n == s.room) { *len = s.n; return s.b; }
	}
	kfree(s.b);
	kprintf(KERN_WARN "firmware: %s: %s (%d)\n", path, why ? why : "", r);
	return NULL;
}

uint8_t *firmware_read(const char *path, size_t most, size_t *len)
{
	static const char *const ends[] = { ".zst", ".xz" };
	size_t n = strlen(path), zn;
	uint8_t *b = whole(path, most, len);
	char *p = b ? NULL : kmalloc(n + 5);
	if (!p) return b;
	memcpy(p, path, n);
	for (unsigned i = 0; !b && i < sizeof ends / sizeof ends[0]; i++) {
		memcpy(p + n, ends[i], strlen(ends[i]) + 1);
		uint8_t *z = whole(p, most, &zn);
		if (z) b = unpacked(z, zn, most, len, p);
		kfree(z);
	}
	kfree(p);
	return b;
}
