/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* xz streams: "The .xz File Format" 1.2.0 for the container, the LZMA
 * specification for what is in it, and LZMA2's chunks around that. LZMA2 is the
 * only filter: a stream that has another one before it is refused. */
#include <kernel/lib/window.h>
#include <kernel/lib/crc32.h>
#include <kernel/lib/sha256.h>
#include <kernel/mm/heap.h>

#define CHUNK_MAX  65536                   /* LZMA2: compressed bytes in a chunk */
#define LIT_CTX    16                      /* 1 << (lc + lp), which LZMA2 keeps at 4 */
#define PROB_HALF  1024
#define RANGE_MIN  (1u << 24)

/* the lengths of matches, and of repeated ones */
typedef struct { uint16_t choice[2], low[16][8], mid[16][8], high[256]; } lens_t;

typedef struct {
	window_t    win;                       /* first: the output of one block */
	unpack_in_t *in;
	const char *why;
	/* the range coder, over one chunk */
	uint32_t    range, code;
	const uint8_t *p, *end;
	int         over;                      /* it read past the chunk */
	/* the state between two symbols */
	uint32_t    state, rep[4], lc, lp_mask, pb_mask;
	int         need_props;
	/* the probabilities, all of one type and in one piece: prob_reset */
	struct {
		uint16_t match[12][16], rep[12], rep0[12], rep0_long[12][16], rep1[12], rep2[12];
		uint16_t slot[4][64], dist[115], align[16];
		lens_t   len, rep_len;
		uint16_t lit[LIT_CTX][0x300];
	} pr;
	/* what the index has to repeat */
	uint64_t    blocks, sizes, outs, packed;    /* packed: compressed bytes of this block */
	uint32_t    records;                        /* a sum over the sizes of all blocks */
	/* the check over a block's output */
	int         check;
	uint32_t    crc;
	uint64_t    crc64, crc64_table[256];
	sha256_t    sha;
	uint8_t     chunk[CHUNK_MAX], head[1024];
} xz_t;

static int bad(xz_t *x, const char *why) { x->why = why; return -EINVAL; }

/* ── the range coder ─────────────────────────────────────────────────────── */

static inline void fill(xz_t *x)
{
	if (x->range >= RANGE_MIN) return;
	x->range <<= 8;
	if (x->p == x->end) {
		x->over = 1;
		x->code <<= 8;
	} else {
		x->code = x->code << 8 | *x->p++;
	}
}

static inline uint32_t bit(xz_t *x, uint16_t *prob)
{
	fill(x);
	uint32_t v = *prob, bound = (x->range >> 11) * v;
	if (x->code < bound) {
		x->range = bound;
		*prob = (uint16_t)(v + ((2048 - v) >> 5));
		return 0;
	}
	x->range -= bound;
	x->code -= bound;
	*prob = (uint16_t)(v - (v >> 5));
	return 1;
}

static inline uint32_t tree(xz_t *x, uint16_t *probs, int bits)
{
	uint32_t m = 1;
	for (int i = 0; i < bits; i++) m = m << 1 | bit(x, &probs[m]);
	return m - (1u << bits);
}

static inline uint32_t tree_reverse(xz_t *x, uint16_t *probs, int bits)
{
	uint32_t m = 1, v = 0;
	for (int i = 0; i < bits; i++) {
		uint32_t b = bit(x, &probs[m]);
		m = m << 1 | b;
		v |= b << i;
	}
	return v;
}

/* ── LZMA ────────────────────────────────────────────────────────────────── */

static void prob_reset(xz_t *x)
{
	uint16_t *p = (uint16_t *)&x->pr;
	for (size_t i = 0; i < sizeof x->pr / sizeof *p; i++) p[i] = PROB_HALF;
	x->state = 0;
	memset(x->rep, 0, sizeof x->rep);
}

static uint32_t length(xz_t *x, lens_t *l, uint32_t pos)
{
	if (!bit(x, &l->choice[0])) return 2 + tree(x, l->low[pos], 3);
	if (!bit(x, &l->choice[1])) return 10 + tree(x, l->mid[pos], 3);
	return 18 + tree(x, l->high, 8);
}

static uint32_t distance(xz_t *x, uint32_t len)
{
	uint32_t slot = tree(x, x->pr.slot[len < 6 ? len - 2 : 3], 6);
	if (slot < 4) return slot;
	int bits = (int)(slot >> 1) - 1;
	uint32_t d = (2 | (slot & 1)) << bits;
	if (slot < 14) return d + tree_reverse(x, x->pr.dist + d - slot, bits);
	uint32_t v = 0;
	for (int i = 4; i < bits; i++) {
		fill(x);
		x->range >>= 1;
		uint32_t b = x->code >= x->range;
		if (b) x->code -= x->range;
		v = v << 1 | b;
	}
	return d + (v << 4) + tree_reverse(x, x->pr.align, 4);
}

/* The byte dist back, which is known to be in reach. */
static inline uint32_t back(const window_t *w, size_t dist)
{
	if (dist <= w->at) return w->p[w->at - dist];
	size_t before = dist - w->at, k = (before + WIN_SEG - 1) >> WIN_SHIFT;
	return w->seg[(w->cur + w->nseg - k) % w->nseg][(k << WIN_SHIFT) - before];
}

static inline uint32_t literal(xz_t *x, uint32_t pos)
{
	uint32_t prev = win_held(&x->win) ? back(&x->win, 1) : 0, m = 1;
	uint16_t *probs = x->pr.lit[(((pos & x->lp_mask) << x->lc) + (prev >> (8 - x->lc))) % LIT_CTX];
	if (x->state >= 7) {
		/* after a match: the byte that would have gone on with it says what to expect */
		uint32_t like = back(&x->win, (size_t)x->rep[0] + 1), b, l;
		do {
			l = like >> 7 & 1;
			like <<= 1;
			b = bit(x, &probs[((1 + l) << 8) + m]);
			m = m << 1 | b;
		} while (b == l && m < 0x100);
	}
	while (m < 0x100) m = m << 1 | bit(x, &probs[m]);
	x->state = x->state < 4 ? 0 : x->state < 10 ? x->state - 3 : x->state - 6;
	return m & 0xFF;
}

/* One chunk: left bytes of output from x->p to x->end. */
static int lzma(xz_t *x, uint32_t left)
{
	window_t *w = &x->win;
	uint32_t pos = (uint32_t)win_held(w);
	if (x->end - x->p < 5 || *x->p) return bad(x, "an LZMA chunk that starts wrong");
	x->code = (uint32_t)x->p[1] << 24 | (uint32_t)x->p[2] << 16 | (uint32_t)x->p[3] << 8 | x->p[4];
	x->range = 0xFFFFFFFF;
	x->p += 5;
	x->over = 0;
	while (left && !x->over) {
		uint32_t s = x->state, ps = pos & x->pb_mask, len;
		int r;
		if (!bit(x, &x->pr.match[s][ps])) {
			if ((r = win_byte(w, (uint8_t)literal(x, pos)))) return r;
			pos++;
			left--;
			continue;
		}
		if (!bit(x, &x->pr.rep[s])) {
			x->rep[3] = x->rep[2];
			x->rep[2] = x->rep[1];
			x->rep[1] = x->rep[0];
			len = length(x, &x->pr.len, ps);
			x->rep[0] = distance(x, len);
			x->state = s < 7 ? 7 : 10;
		} else if (!bit(x, &x->pr.rep0[s])) {
			if (!bit(x, &x->pr.rep0_long[s][ps])) {
				len = 1;
				x->state = s < 7 ? 9 : 11;
			} else {
				len = length(x, &x->pr.rep_len, ps);
				x->state = s < 7 ? 8 : 11;
			}
		} else {
			int i = !bit(x, &x->pr.rep1[s]) ? 1 : 2 + (int)bit(x, &x->pr.rep2[s]);
			uint32_t d = x->rep[i];
			for (; i; i--) x->rep[i] = x->rep[i - 1];
			x->rep[0] = d;
			len = length(x, &x->pr.rep_len, ps);
			x->state = s < 7 ? 8 : 11;
		}
		if (len > left) return bad(x, "a match that is longer than its chunk");
		if ((r = win_match(w, (uint64_t)x->rep[0] + 1, len))) return r == -ERANGE ? bad(x, "a match from before the start") : r;
		pos += len;
		left -= len;
	}
	fill(x);
	return x->over || x->p != x->end || x->code ? bad(x, "an LZMA chunk that ends wrong") : 0;
}

/* The next n compressed bytes of a block. */
static const uint8_t *take(xz_t *x, size_t n)
{
	const uint8_t *p = in_take(x->in, n, x->chunk);
	x->packed += n;
	if (!p) x->why = "ends too early";
	return p;
}

/* The chunks of a block, until the one that says there are no more. */
static int lzma2(xz_t *x)
{
	int first = 1;
	for (;;) {
		const uint8_t *p = take(x, 1);
		if (!p) return -EINVAL;
		uint32_t c = *p;
		if (!c) return 0;
		if (c >= 0xE0 || c == 1) {
			win_forget(&x->win);
			x->need_props = 1;
			first = 0;
		} else if (first || (c > 2 && c < 0x80)) {
			return bad(x, "an LZMA2 chunk of no known kind");
		}
		if (!(p = take(x, c < 0x80 ? 2 : c < 0xC0 ? 4 : 5))) return -EINVAL;
		uint32_t size = ((uint32_t)p[0] << 8 | p[1]) + 1;
		int r;
		if (c < 0x80) {
			if (!(p = take(x, size))) return -EINVAL;
			if ((r = win_put(&x->win, p, size))) return r;
			continue;
		}
		uint32_t out = size + ((c & 0x1F) << 16);
		size = ((uint32_t)p[2] << 8 | p[3]) + 1;
		if (c >= 0xC0) {
			uint32_t d = p[4], lc = d % 9, lp = d / 9 % 5, pb = d / 45;
			if (pb > 4 || lc + lp > 4) return bad(x, "LZMA properties that cannot be");
			x->lc = lc;
			x->lp_mask = (1u << lp) - 1;
			x->pb_mask = (1u << pb) - 1;
			x->need_props = 0;
		} else if (x->need_props) {
			return bad(x, "an LZMA chunk without properties");
		}
		if (c >= 0xA0) prob_reset(x);
		if (!(p = take(x, size))) return -EINVAL;
		x->p = p;
		x->end = p + size;
		if ((r = lzma(x, out))) return r;
	}
}

/* ── the container ───────────────────────────────────────────────────────── */

enum { CHECK_NONE = 0, CHECK_CRC32 = 1, CHECK_CRC64 = 4, CHECK_SHA256 = 10 };

static void crc64_make(uint64_t *t)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint64_t c = i;
		for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xC96C5795D7870F42ULL : 0);
		t[i] = c;
	}
}

static void check_run(void *ctx, const uint8_t *p, size_t n)
{
	xz_t *x = ctx;
	if (x->check == CHECK_CRC32) x->crc = crc32_update(x->crc, p, n);
	else if (x->check == CHECK_SHA256) sha256_update(&x->sha, p, n);
	else if (x->check == CHECK_CRC64) {
		uint64_t c = x->crc64;
		for (size_t i = 0; i < n; i++) c = c >> 8 ^ x->crc64_table[(c ^ p[i]) & 0xFF];
		x->crc64 = c;
	}
}

/* The format's variable-length number, seven bits in a byte, at *p. */
static int number(const uint8_t **p, const uint8_t *end, uint64_t *v)
{
	*v = 0;
	for (int i = 0; i < 9 && *p < end; i++) {
		uint8_t b = *(*p)++;
		*v |= (uint64_t)(b & 0x7F) << 7 * i;
		if (!(b & 0x80)) return i && !b ? -1 : 0;
	}
	return -1;
}

/* Bytes the index sums up, one at a time: it may be of any length. */
typedef struct { uint32_t crc; uint64_t n; } index_t;

static int index_byte(xz_t *x, index_t *ix)
{
	int c = in_byte(x->in);
	uint8_t b = (uint8_t)c;
	if (c < 0) return bad(x, "ends too early");
	ix->crc = crc32_update(ix->crc, &b, 1);
	ix->n++;
	return c;
}

static int index_number(xz_t *x, index_t *ix, uint64_t *v)
{
	uint8_t b[9];
	const uint8_t *p = b;
	int n = 0, c;
	do {
		if ((c = index_byte(x, ix)) < 0) return c;
		b[n++] = (uint8_t)c;
	} while (c & 0x80 && n < 9);
	return number(&p, b + n, v) ? bad(x, "a damaged index") : 0;
}

/* One sum over the sizes of all blocks, in their order. */
static uint32_t record(uint32_t sum, uint64_t size, uint64_t out)
{
	uint64_t v[2] = { size, out };
	return crc32_update(sum, v, sizeof v);
}

/* The index and the footer behind the last block; the index's first byte is read. */
static int finish(xz_t *x, uint32_t flags)
{
	static const uint8_t zero;
	index_t ix = { crc32_update(0, &zero, 1), 1 };
	uint64_t count, size, out;
	uint32_t sum = 0;
	uint8_t buf[12];
	const uint8_t *p;
	int r = index_number(x, &ix, &count);
	if (r) return r;
	if (count != x->blocks) return bad(x, "its index is not that of its blocks");
	for (uint64_t i = 0; i < count; i++) {
		if ((r = index_number(x, &ix, &size)) || (r = index_number(x, &ix, &out))) return r;
		sum = record(sum, size, out);
	}
	while (ix.n & 3) {
		if ((r = index_byte(x, &ix)) < 0) return r;
		if (r) return bad(x, "a damaged index");
	}
	if (!(p = in_take(x->in, 4, buf))) return bad(x, "ends too early");
	if (le32(p) != ix.crc || sum != x->records) return bad(x, "its index is not that of its blocks");
	if (!(p = in_take(x->in, 12, buf))) return bad(x, "ends too early");
	if (p[10] != 'Y' || p[11] != 'Z' || le32(p) != crc32(p + 4, 6) || le16(p + 8) != flags ||
	    ((uint64_t)le32(p + 4) + 1) * 4 != ix.n + 4)
		return bad(x, "a damaged end");
	return 0;
}

/* One block, whose header is 4 * (size + 1) bytes long. */
static int block(xz_t *x, unpack_out_t *out, uint32_t size)
{
	uint8_t *h = x->head;
	const uint8_t *p, *end;
	size_t len = 4 * ((size_t)size + 1);
	h[0] = (uint8_t)size;
	if (!(p = in_take(x->in, len - 1, h + 1))) return bad(x, "ends too early");
	if (p != h + 1) memcpy(h + 1, p, len - 1);
	p = h + 2;
	end = h + len - 4;
	if (crc32(h, len - 4) != le32(end)) return bad(x, "a damaged block header");
	uint64_t packed = 0, plain = 0, id, props;
	if (h[1] & 0x3C) return bad(x, "a block header with an option that is not known");
	if (h[1] & 0x40 && (number(&p, end, &packed) || !packed)) return bad(x, "a damaged block header");
	if (h[1] & 0x80 && number(&p, end, &plain)) return bad(x, "a damaged block header");
	if (number(&p, end, &id) || number(&p, end, &props)) return bad(x, "a damaged block header");
	if (h[1] & 3 || id != 0x21) {
		x->why = "a filter besides LZMA2, which this kernel does not have";
		return -EOPNOTSUPP;
	}
	if (props != 1 || p == end || *p > 40) return bad(x, "a damaged block header");
	uint32_t d = *p++;
	uint64_t reach = d == 40 ? 0xFFFFFFFF : (uint64_t)(2 | (d & 1)) << (d / 2 + 11);
	while (p < end) if (*p++) return bad(x, "a damaged block header");
	if (reach > UNPACK_WINDOW_MAX) {
		x->why = "its window is larger than 128 MB";
		return -EOPNOTSUPP;
	}

	int r = win_init(&x->win, reach, out);
	x->win.sum = check_run;
	x->win.sum_ctx = x;
	x->packed = x->crc = 0;
	x->crc64 = ~0ULL;
	if (x->check == CHECK_SHA256) sha256_init(&x->sha);
	x->need_props = 1;
	if (!r) r = lzma2(x);
	if (!r) r = win_flush(&x->win);
	uint64_t made = x->win.total;
	win_free(&x->win);
	if (r) return r;
	if ((h[1] & 0x40 && packed != x->packed) || (h[1] & 0x80 && plain != made)) return bad(x, "a block that is not as long as its header says");

	packed = x->packed;
	static const uint8_t sizes[16] = { 0, 4, 4, 4, 8, 8, 8, 16, 16, 16, 32, 32, 32, 64, 64, 64 };
	uint32_t pad = (uint32_t)(0 - packed) & 3, sum = sizes[x->check];
	uint8_t want[32];
	if (pad && !(p = in_take(x->in, pad, h))) return bad(x, "ends too early");
	for (uint32_t i = 0; i < pad; i++) if (p[i]) return bad(x, "a damaged block");
	if (sum && !(p = in_take(x->in, sum, h))) return bad(x, "ends too early");
	int same = 1;                              /* a check of another kind is only passed over */
	if (x->check == CHECK_CRC32) same = le32(p) == x->crc;
	else if (x->check == CHECK_CRC64) same = le64(p) == ~x->crc64;
	else if (x->check == CHECK_SHA256) {
		sha256_final(&x->sha, want);
		same = !memcmp(p, want, 32);
	}
	if (!same) return bad(x, "the checksum does not match the data");
	x->blocks++;
	x->records = record(x->records, len + packed + sum, made);
	return 0;
}

int unpack_xz(unpack_in_t *in, unpack_out_t *out, const char **why)
{
	uint8_t buf[12];
	const uint8_t *h = in_take(in, 12, buf);
	if (!h) { *why = "ends too early"; return -EINVAL; }
	uint32_t flags = le16(h + 6), sum = le32(h + 8);
	if (memcmp(h, "\xFD" "7zXZ\0", 6) || crc32(h + 6, 2) != sum) { *why = "a damaged header"; return -EINVAL; }
	if (flags & 0xF0FF) { *why = "a header with an option that is not known"; return -EOPNOTSUPP; }
	xz_t *x = kmalloc_buf(sizeof *x);
	if (!x) return -ENOMEM;
	memset(x, 0, sizeof *x);
	x->in = in;
	x->check = (int)(flags >> 8);
	crc64_make(x->crc64_table);
	int r = 0, c;
	do {
		c = in_byte(in);
		r = c < 0 ? bad(x, "ends too early") : c ? block(x, out, (uint32_t)c) : finish(x, flags);
	} while (!r && c);
	if (x->why) *why = x->why;
	kfree(x);
	return r;
}
