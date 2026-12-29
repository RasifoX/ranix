/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/firmware.c on the host's files: plain, .zst and .xz, too large, damaged.
 *   host_firmware DIR      (tests/host_firmware.sh makes DIR and builds this) */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define TYPES_H
#define KPRINTF_H
#define VFS_H
#include "tests/host_firmware.h"
#include "kernel/firmware.c"

static int fails;
static void look(const char *dir, const char *name, size_t most, const char *same)
{
	char p[300];
	size_t n = 0, m = 0;
	snprintf(p, sizeof p, "%s/%s", dir, name);
	uint8_t *b = firmware_read(p, most, &n), *w = NULL;
	if (same) { snprintf(p, sizeof p, "%s/%s", dir, same); w = whole(p, 1 << 24, &m); }
	int ok = same ? b && w && n == m && !memcmp(b, w, n) : !b;
	printf("%s %s, at most %zu\n", ok ? "ok  " : "FAIL", name, most);
	fails += !ok;
	free(b);
	free(w);
}

int main(int c, char **v)
{
	if (c < 2) return 2;
	look(v[1], "plain", 1 << 24, "raw");
	look(v[1], "z", 1 << 24, "raw");
	look(v[1], "x", 1 << 24, "raw");
	look(v[1], "both", 1 << 24, "raw");            /* the plain one first: the other is damaged */
	look(v[1], "z", 100000, NULL);
	look(v[1], "cut", 1 << 24, NULL);
	look(v[1], "none", 1 << 24, NULL);
	puts(fails ? "FAIL" : "host_firmware: OK");
	return fails != 0;
}
