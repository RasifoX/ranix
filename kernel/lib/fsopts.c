/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/fsopts.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>

int fsopt_next(const char **s, fsopt_t *o)
{
	const char *p = *s;
	while (p && *p == ',') p++;
	if (!p || !*p) return 0;
	o->key = p;
	while (*p && *p != ',' && *p != '=') p++;
	o->klen = (size_t)(p - o->key);
	o->val  = NULL;
	o->vlen = 0;
	if (*p == '=') {
		o->val = ++p;
		while (*p && *p != ',') p++;
		o->vlen = (size_t)(p - o->val);
	}
	*s = p;
	return 1;
}

static int text_is(const char *p, size_t n, const char *want)
{
	return strlen(want) == n && memcmp(p, want, n) == 0;
}

int fsopt_is(const fsopt_t *o, const char *key)
{
	return text_is(o->key, o->klen, key);
}

int fsopt_flag(const fsopt_t *o, const char *key)
{
	return !o->val && fsopt_is(o, key);
}

int fsopt_val_is(const fsopt_t *o, const char *val)
{
	return o->val && text_is(o->val, o->vlen, val);
}

static int digit_of(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return 16;
}

int fsopt_num64(const fsopt_t *o, int base, uint64_t max, uint64_t *out)
{
	const char *p = o->val;
	size_t n = o->vlen;
	if (!p) return -EINVAL;
	if (base == 0) {
		base = 10;
		if (n > 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16; p += 2; n -= 2; }
		else if (n > 1 && p[0] == '0') base = 8;
	}
	uint64_t v = 0;
	if (!n) return -EINVAL;
	for (size_t i = 0; i < n; i++) {
		int d = digit_of(p[i]);
		if (d >= base || (uint64_t)d > max || v > (max - (uint64_t)d) / (uint64_t)base) return -EINVAL;
		v = v * (uint64_t)base + (uint64_t)d;
	}
	*out = v;
	return 0;
}

int fsopt_num(const fsopt_t *o, int base, uint32_t max, uint32_t *out)
{
	uint64_t v;
	int r = fsopt_num64(o, base, max, &v);
	if (!r) *out = (uint32_t)v;
	return r;
}
