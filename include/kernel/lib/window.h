/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the decoders behind kernel/lib/unpack.h have in common: the output still
 * in reach of a match, and bytes of an input that comes in pieces. */
#ifndef WINDOW_H
#define WINDOW_H

#include <uapi/types.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/lib/unpack.h>

/* The output lies in a ring of segments, one more than the reach fills: what the
 * current segment still holds of the last round is out of reach, so a copy may
 * run past its end inside the segment. A segment goes out when it is full, and
 * is made when the output first gets to it. */
#define WIN_SHIFT 16
#define WIN_SEG   ((size_t)1 << WIN_SHIFT)
#define WIN_OVER  16                       /* the most a copy runs past its end */

typedef struct window {
	uint8_t      *p;                       /* the segment being filled */
	size_t        at, sent;                /* bytes in it, and how many of them went out */
	int64_t       back;                    /* at + back bytes may be reached, as long as reach allows */
	uint64_t      reach;
	uint8_t     **seg;
	uint32_t      nseg, cur;
	uint64_t      total;                   /* bytes that went out */
	unpack_out_t *out;
	void        (*sum)(void *ctx, const uint8_t *data, size_t n);   /* sees all output in order; may be NULL */
	void         *sum_ctx;
} window_t;

int  win_init(window_t *w, uint64_t reach, unpack_out_t *out);   /* 0 or -ENOMEM; win_free after either */
void win_free(window_t *w);
int  win_flush(window_t *w);
int  win_next(window_t *w);                                      /* at == WIN_SEG: on to the next segment */
int  win_put(window_t *w, const uint8_t *src, size_t n);
int  win_fill(window_t *w, uint8_t byte, size_t n);
int  win_match_far(window_t *w, uint64_t dist, size_t len);
static inline void win_forget(window_t *w) { w->back = -(int64_t)w->at; }   /* nothing written so far can be reached */
static inline uint64_t win_held(const window_t *w) { return (uint64_t)((int64_t)w->at + w->back); }

static inline uint64_t load64(const uint8_t *p) { uint64_t v; __builtin_memcpy(&v, p, 8); return v; }
static inline void     copy8(uint8_t *d, const uint8_t *s) { uint64_t v = load64(s); __builtin_memcpy(d, &v, 8); }

static inline uint64_t le64(const uint8_t *p)
{
	uint64_t v = load64(p);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap64(v);
#endif
	return v;
}
static inline uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }

static inline int win_byte(window_t *w, uint8_t b)
{
	if (w->at == WIN_SEG) {
		int r = win_next(w);
		if (r) return r;
	}
	w->p[w->at++] = b;
	return 0;
}

/* len bytes again from dist bytes back, which may overlap what they become;
 * -ERANGE when dist is not in reach, else what writing the output answered. */
static inline int win_match(window_t *w, uint64_t dist, size_t len)
{
	size_t at = w->at;
	if (dist - 1 >= at || dist > w->reach || (int64_t)dist > (int64_t)at + w->back || len > WIN_SEG || at + len + WIN_OVER > WIN_SEG)
		return win_match_far(w, dist, len);
	uint8_t *d = w->p + at, *e = d + len;
	const uint8_t *s = d - dist;
	w->at = at + len;
	if (dist < 8) {
		/* the first bytes one by one, until what lies eight back is the pattern again */
		size_t gap = (size_t)dist;
		for (int i = 0; i < 8; i++) d[i] = s[i];
		s = d - gap * ((gap + 7) / gap) + 8;
		d += 8;
	}
	for (; d < e; d += 8, s += 8) copy8(d, s);
	return 0;
}

/* n bytes in one piece: where they lie in the input, or gathered in buf when
 * they come in two. NULL: the input ends before. */
const uint8_t *in_take(unpack_in_t *in, size_t n, uint8_t *buf);
/* The next byte, or -1 at the end. */
static inline int in_byte(unpack_in_t *in)
{
	while (in->at == in->end)
		if (!in->more || !in->more(in)) return -1;
	return *in->at++;
}

/* One format each: in stands at its first byte. */
typedef int unpack_fn(unpack_in_t *in, unpack_out_t *out, const char **why);
unpack_fn unpack_gzip, unpack_zstd, unpack_xz, unpack_lz4;

#endif
