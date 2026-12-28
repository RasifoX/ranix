/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* cpio "newc" archives, one after another, with any number of zero bytes between
 * them. The format is the one of cpio(5) and of Linux's documentation of the
 * initramfs buffer (early-userspace/buffer-format). */
#include <kernel/lib/cpio.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>

enum { BETWEEN, HEAD, NAME, NAME_PAD, DATA, DATA_PAD };   /* BETWEEN is the state of a zeroed cpio_t */

static int bad(cpio_t *c, const char *why) { c->why = why; return -EINVAL; }

/* The number in field i of the header, eight hex digits after the magic. */
static int field(const cpio_t *c, int i, uint32_t *v)
{
	*v = 0;
	for (const char *p = c->head + 6 + 8 * i, *e = p + 8; p < e; p++) {
		int d = *p >= '0' && *p <= '9' ? *p - '0' : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : -1;
		if (d < 0) return -1;
		*v = *v << 4 | (uint32_t)d;
	}
	return 0;
}

static int head_done(cpio_t *c)
{
	if (memcmp(c->head, "07070", 5) || (c->head[5] != '1' && c->head[5] != '2'))
		return bad(c, !memcmp(c->head, "070707", 6) ? "cpio's old format, not newc" : "no cpio header where one should be");
	uint32_t *to[] = { &c->m.ino, &c->m.mode, &c->m.uid, &c->m.gid, &c->m.nlink, &c->m.mtime, &c->m.size, &c->m.major,
	                   &c->m.minor, &c->m.rmajor, &c->m.rminor, &c->left, &c->sum_told };
	for (int i = 0; i < 13; i++)
		if (field(c, i, to[i])) return bad(c, "a damaged cpio header");
	if (!c->left) return bad(c, "a cpio header without a name");
	c->checked = c->head[5] == '2';
	c->state = NAME;
	c->got = 0;
	return 0;
}

static int name_done(cpio_t *c)
{
	uint32_t len = c->got;
	if (len > CPIO_NAME_MAX) c->name[0] = 0;
	else if (c->name[len - 1]) return bad(c, "a name without an end in a cpio header");
	c->m.name = c->name;
	c->left = (0 - (CPIO_HEAD + len)) & 3;
	c->state = NAME_PAD;
	return 0;
}

static int member_done(cpio_t *c)
{
	c->left = (0 - c->m.size) & 3;
	c->state = DATA_PAD;
	if (!strcmp(c->name, "TRAILER!!!")) {
		c->trailer(c);
		return 0;
	}
	if (c->checked && c->sum != c->sum_told) return bad(c, "a file's sum does not match its data");
	return c->end(c);
}

long cpio_feed(cpio_t *c, const uint8_t *p, size_t n)
{
	const uint8_t *from = p, *end = p + n;
	int r = 0;
	c->took = 0;
	while (!r) {
		size_t have = (size_t)(end - p), k = have < c->left ? have : c->left;
		switch (c->state) {
		case BETWEEN:
			while (p < end && !*p) p++;
			if (p == end || *p != '0') return (long)(c->took = (size_t)(p - from));
			c->state = HEAD;
			c->left = CPIO_HEAD;
			c->got = 0;
			continue;
		case HEAD:
			memcpy(c->head + c->got, p, k);
			c->got += (uint32_t)k;
			if (k == c->left) r = head_done(c);
			else c->left -= (uint32_t)k;
			break;
		case NAME:
			for (size_t i = 0; i < k && c->got + i < CPIO_NAME_MAX; i++) c->name[c->got + i] = (char)p[i];
			c->got += (uint32_t)k;
			if (k == c->left) r = name_done(c);
			else c->left -= (uint32_t)k;
			break;
		case NAME_PAD:
			if (k == c->left) {
				c->left = c->m.size;
				c->sum = 0;
				c->state = DATA;
				if (strcmp(c->name, "TRAILER!!!")) r = c->begin(c, &c->m);
			} else {
				c->left -= (uint32_t)k;
			}
			break;
		case DATA:
			if (k && strcmp(c->name, "TRAILER!!!")) {
				if (c->checked) for (size_t i = 0; i < k; i++) c->sum += p[i];
				r = c->data(c, p, k);
			}
			c->left -= (uint32_t)k;
			if (!r && !c->left) r = member_done(c);
			break;
		case DATA_PAD:
			c->left -= (uint32_t)k;
			if (!c->left) c->state = BETWEEN;
			break;
		}
		p += k;
		c->took = (size_t)(p - from);
		if (!r && p == end && (c->left || c->state == BETWEEN)) return (long)n;
	}
	return r;
}

int cpio_finish(cpio_t *c)
{
	int in_a_member = c->state != BETWEEN && c->state != DATA_PAD;   /* the zeros behind the last may be missing */
	c->state = BETWEEN;
	return in_a_member ? bad(c, "ends in the middle of a file") : 0;
}
