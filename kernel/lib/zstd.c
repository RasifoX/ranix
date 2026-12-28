/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Zstandard frames, from RFC 8878; the section numbers below are its. No
 * dictionaries. */
#include <kernel/lib/window.h>
#include <kernel/lib/xxh64.h>
#include <kernel/mm/heap.h>

#define BLOCK_MAX   (128u << 10)     /* a block holds no more than this, packed or not */
#define LIT_SPARE   16               /* room behind the literals for a copy in whole words */
#define HUF_LOG_MAX 11
#define SEQ_LOG_MAX 9
#define SYM_MAX     256

/* a cell of a sequence table: the value it stands for, and where to go next */
typedef struct { uint32_t base; uint16_t next; uint8_t bits, extra; } cell_t;
typedef struct { cell_t cell[1 << SEQ_LOG_MAX]; int log; } table_t;     /* log -1: none yet */
typedef struct { uint8_t sym, bits; } huf_t;

typedef struct {
	unpack_in_t *in;
	const char  *why;
	window_t     w;
	xxh64_t      sum;
	uint32_t     rep[3];             /* 3.1.1.5: the last three offsets */
	size_t       block_max;
	table_t      ll, of, ml;
	int          huf_log;            /* 0: no tree yet */
	huf_t        huf[1 << HUF_LOG_MAX];
	int16_t      norm[SYM_MAX];
	uint16_t     next[SYM_MAX];
	uint8_t      sym[1 << SEQ_LOG_MAX], weight[SYM_MAX];
	uint8_t      lit[BLOCK_MAX + LIT_SPARE];
	uint8_t     *gather;             /* a block that lies in two pieces of the input; made when one does */
} zstd_t;

static int bad(zstd_t *z, const char *why) { z->why = why; return -EINVAL; }
static int cut(zstd_t *z) { return bad(z, "ends too early"); }
static inline int high_bit(uint32_t v) { return 31 - __builtin_clz(v); }   /* v is not 0 */

/* ── bits read from the end of a stream to its start (4.1, 4.2.2) ────────── */

typedef struct {
	const uint8_t *start, *p;
	uint64_t       hold;             /* the 8 bytes at p */
	unsigned       used;             /* bits of it that are gone, from the top; past 64: more than there were */
} back_t;

static int back_open(back_t *b, const uint8_t *p, size_t n)
{
	if (!n || !p[n - 1]) return -1;      /* the last byte marks where the bits begin */
	b->start = b->p = p;
	b->used = (unsigned)(8 - high_bit(p[n - 1]));
	if (n >= 8) {
		b->p = p + n - 8;
		b->hold = le64(b->p);
	} else {
		b->hold = 0;
		for (size_t i = 0; i < n; i++) b->hold |= (uint64_t)p[i] << (8 * i);
		b->used += (unsigned)(8 - n) * 8;
	}
	return 0;
}
/* 57 bits or more in hold, unless the stream has no more */
static inline void back_fill(back_t *b)
{
	size_t k = b->used >> 3, room = (size_t)(b->p - b->start);
	if (k > room) k = room;
	if (!k) return;
	b->p -= k;
	b->used -= (unsigned)k * 8;
	b->hold = le64(b->p);
}
static inline uint32_t back_peek(const back_t *b, unsigned n) { return (uint32_t)(b->hold << (b->used & 63) >> 1 >> (63 - n)); }
static inline uint32_t back_take(back_t *b, unsigned n)
{
	uint32_t v = back_peek(b, n);
	b->used += n;
	return v;
}
static inline long back_left(const back_t *b) { return (long)(b->p - b->start) * 8 + 64 - (long)b->used; }

/* ── FSE tables (4.1) ─────────────────────────────────────────────────────── */

/* k bits (16 at most) from bit on, zeros behind the end */
static inline uint32_t ahead(const uint8_t *p, size_t n, size_t bit, int k)
{
	uint32_t v = 0;
	for (size_t i = 0, at = bit >> 3; i < 3 && at + i < n; i++) v |= (uint32_t)p[at + i] << (8 * i);
	return v >> (bit & 7) & ((1u << k) - 1);
}

/* The probabilities of a table's symbols (4.1.1) into norm; the bytes they
 * took, or an error. */
static long fse_norm(zstd_t *z, const uint8_t *p, size_t n, int sym_max, int log_max, int *log, int *nsym)
{
	size_t bit = 4;
	if (!n) return cut(z);
	*log = (p[0] & 15) + 5;
	if (*log > log_max) return bad(z, "a table larger than allowed");
	int left = 1 << *log, s = 0;
	while (left > 0) {
		if (s > sym_max) return bad(z, "a table with more symbols than there are");
		/* a value up to left + 1; the small ones take a bit less */
		int k = high_bit((uint32_t)left + 1) + 1;
		uint32_t v = ahead(p, n, bit, k), half = 1u << (k - 1), shorter = (1u << k) - 1 - ((uint32_t)left + 1);
		if ((v & (half - 1)) < shorter) {
			v &= half - 1;
			bit += (size_t)k - 1;
		} else {
			if (v >= half) v -= shorter;
			bit += (size_t)k;
		}
		int prob = (int)v - 1;               /* -1: rarer than one cell's worth, and gets one */
		left -= prob < 0 ? 1 : prob;
		z->norm[s++] = (int16_t)prob;
		if (prob) continue;
		uint32_t zeros;
		do {
			zeros = ahead(p, n, bit, 2);
			bit += 2;
			if (s + (int)zeros > sym_max + 1) return bad(z, "a table with more symbols than there are");
			for (uint32_t i = 0; i < zeros; i++) z->norm[s++] = 0;
		} while (zeros == 3 && bit >> 3 < n);
	}
	if (left < 0) return bad(z, "a table's probabilities do not add up");
	if ((bit + 7) >> 3 > n) return cut(z);
	*nsym = s;
	return (long)((bit + 7) >> 3);
}

/* Which symbol each cell of the table stands for, into sym, and into next where
 * each symbol's states start (4.1.1). */
static int fse_spread(zstd_t *z, int nsym, int log)
{
	uint32_t size = 1u << log, mask = size - 1, step = (size >> 1) + (size >> 3) + 3, high = size, at = 0;
	for (int s = 0; s < nsym; s++) {
		z->next[s] = (uint16_t)(z->norm[s] < 0 ? 1 : z->norm[s]);
		if (z->norm[s] < 0) z->sym[--high] = (uint8_t)s;
	}
	for (int s = 0; s < nsym; s++)
		for (int i = 0; i < z->norm[s]; i++) {
			z->sym[at] = (uint8_t)s;
			do at = (at + step) & mask; while (at >= high);
		}
	return at ? bad(z, "a table's probabilities do not add up") : 0;
}

/* ── literals (3.1.1.3.1) ─────────────────────────────────────────────────── */

/* The weights of a tree, packed with FSE (4.2.1.2); how many, or an error. */
static long weights_fse(zstd_t *z, const uint8_t *p, size_t n)
{
	int log, nsym;
	long k = fse_norm(z, p, n, HUF_LOG_MAX + 1, 6, &log, &nsym);
	if (k < 0) return k;
	if (fse_spread(z, nsym, log)) return -EINVAL;
	struct { uint8_t bits; uint16_t next; } cell[64];
	for (int i = 0; i < 1 << log; i++) {
		uint32_t v = z->next[z->sym[i]]++;
		cell[i].bits = (uint8_t)(log - high_bit(v));
		cell[i].next = (uint16_t)((v << cell[i].bits) - (1u << log));
	}
	back_t b;
	if (back_open(&b, p + k, n - (size_t)k)) return cut(z);
	back_fill(&b);
	/* two states take turns; the stream ends where one would need more bits than are left */
	uint32_t s[2];
	s[0] = back_take(&b, (unsigned)log);
	s[1] = back_take(&b, (unsigned)log);
	if (back_left(&b) < 0) return cut(z);
	for (int i = 0; i < SYM_MAX - 2; i++) {
		uint32_t *st = &s[i & 1];
		z->weight[i] = z->sym[*st];
		if (back_left(&b) < cell[*st].bits) {
			z->weight[i + 1] = z->sym[s[~i & 1]];
			return i + 2;
		}
		back_fill(&b);
		*st = cell[*st].next + back_take(&b, cell[*st].bits);
	}
	return bad(z, "a literal code with too many symbols");
}

/* A tree description (4.2.1); the bytes it took, or an error. */
static long huf_read(zstd_t *z, const uint8_t *p, size_t n)
{
	if (!n) return cut(z);
	size_t took = p[0];
	long count;
	z->huf_log = 0;
	if (took < 128) {
		if (took > n - 1) return cut(z);
		if ((count = weights_fse(z, p + 1, took)) < 0) return count;
	} else {
		count = (long)took - 127;
		took = (size_t)(count + 1) / 2;
		if (took > n - 1) return cut(z);
		for (long i = 0; i < count; i++) z->weight[i] = i & 1 ? p[1 + i / 2] & 15 : p[1 + i / 2] >> 4;
	}
	/* weight w is worth 2^(w-1); the last symbol's fills up to a power of two */
	uint32_t sum = 0, at[HUF_LOG_MAX + 2] = {0};
	for (long i = 0; i < count; i++) {
		int w = z->weight[i];
		if (w > HUF_LOG_MAX) return bad(z, "a literal code longer than allowed");
		if (w) {
			sum += 1u << (w - 1);
			at[w + 1] += 1u << (w - 1);
		}
	}
	int log = sum ? high_bit(sum) + 1 : 0;
	uint32_t last = (1u << log) - sum;
	if (!sum || log > HUF_LOG_MAX || last & (last - 1)) return bad(z, "a literal code that is not complete");
	z->weight[count++] = (uint8_t)(high_bit(last) + 1);
	at[high_bit(last) + 2] += last;
	for (int w = 2; w <= HUF_LOG_MAX + 1; w++) at[w] += at[w - 1];
	for (long i = 0; i < count; i++) {
		int w = z->weight[i];
		if (!w) continue;
		huf_t e = { (uint8_t)i, (uint8_t)(log + 1 - w) };
		for (uint32_t k = 1u << (w - 1); k; k--) z->huf[at[w]++] = e;
	}
	z->huf_log = log;
	return (long)took + 1;
}

/* One stream of n literals into d. */
static int huf_stream(const zstd_t *z, back_t *b, uint8_t *d, size_t n)
{
	unsigned log = (unsigned)z->huf_log;
#define ONE do { huf_t e = z->huf[back_peek(b, log)]; b->used += e.bits; *d++ = e.sym; } while (0)
	for (; n >= 5; n -= 5) {
		back_fill(b);                       /* 57 bits: five codes of 11 */
		ONE; ONE; ONE; ONE; ONE;
		if (b->used > 64) return -1;
	}
	back_fill(b);
	for (; n; n--) ONE;
#undef ONE
	back_fill(b);
	return b->p == b->start && b->used == 64 ? 0 : -1;
}

/* The literals section into lit; the bytes it took, or an error. */
static long literals(zstd_t *z, const uint8_t *p, size_t n, size_t *count)
{
	if (!n) return cut(z);
	int kind = p[0] & 3, form = p[0] >> 2 & 3;
	if (kind < 2) {
		size_t head = form == 1 ? 2 : form == 3 ? 3 : 1;
		if (n < head) return cut(z);
		size_t size = head == 1 ? p[0] >> 3 : head == 2 ? le16(p) >> 4 : (le16(p) | (uint32_t)p[2] << 16) >> 4;
		size_t took = kind ? 1 : size;
		if (size > z->block_max) return bad(z, "more literals than a block may have");
		if (took > n - head) return cut(z);
		if (kind) memset(z->lit, p[head], size);
		else memcpy(z->lit, p + head, size);
		*count = size;
		return (long)(head + took);
	}
	size_t head = form < 2 ? 3 : (size_t)form + 2;
	unsigned bits = form < 2 ? 10 : form == 2 ? 14 : 18;
	if (n < head) return cut(z);
	uint64_t h = 0;
	for (size_t i = 0; i < head; i++) h |= (uint64_t)p[i] << (8 * i);
	size_t size = h >> 4 & ((1u << bits) - 1), packed = h >> (4 + bits) & ((1u << bits) - 1);
	if (size > z->block_max) return bad(z, "more literals than a block may have");
	if (packed > n - head) return cut(z);
	const uint8_t *q = p + head, *end = q + packed;
	if (kind == 2) {
		long k = huf_read(z, q, packed);
		if (k < 0) return k;
		q += k;
	} else if (!z->huf_log) {
		return bad(z, "literals in a code that was never given");
	}
	back_t b;
	*count = size;
	if (!form) {
		if (back_open(&b, q, (size_t)(end - q)) || huf_stream(z, &b, z->lit, size)) return bad(z, "damaged literals");
		return (long)(head + packed);
	}
	/* four streams: three lengths, then the streams (4.2.2) */
	size_t part = (size + 3) / 4;
	if (end - q < 6 || part * 3 > size) return bad(z, "damaged literals");
	const uint8_t *s = q + 6;
	uint8_t *d = z->lit;
	for (int i = 0; i < 4; i++) {
		size_t len = i < 3 ? le16(q + 2 * i) : (size_t)(end - s);
		if (len > (size_t)(end - s) || back_open(&b, s, len) || huf_stream(z, &b, d, i < 3 ? part : size - 3 * part))
			return bad(z, "damaged literals");
		s += len;
		d += part;
	}
	return (long)(head + packed);
}

/* ── sequences (3.1.1.3.2) ────────────────────────────────────────────────── */

/* 3.1.1.3.2.1.1: what the codes for a literal and a match length stand for */
static const uint32_t ll_base[36] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40,
	48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536 };
static const uint8_t ll_extra[36] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3,
	4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
static const uint32_t ml_base[53] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26,
	27, 28, 29, 30, 31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539 };
static const uint8_t ml_extra[53] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
/* 3.1.1.3.2.2: the tables a block may take as given */
static const int16_t ll_norm[36] = { 4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1,
	-1, -1, -1, -1 };
static const int16_t ml_norm[53] = { 1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1 };
static const int16_t of_norm[29] = { 1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1 };

typedef struct {
	const uint32_t *base;            /* NULL: offsets, code c is 2^c and c bits */
	const uint8_t  *extra;
	const int16_t  *norm;
	int syms, given, log, log_max;   /* given: symbols in norm */
} kind_t;
static const kind_t kinds[3] = {
	{ ll_base, ll_extra, ll_norm, 36, 36, 6, 9 },
	{ NULL,    NULL,     of_norm, 32, 29, 5, 8 },
	{ ml_base, ml_extra, ml_norm, 53, 53, 6, 9 },
};

static void set_cell(cell_t *c, const kind_t *k, int s)
{
	c->base = k->base ? k->base[s] : 1u << s;
	c->extra = k->base ? k->extra[s] : (uint8_t)s;
}

/* One of a block's three tables, as its two bits of mode say; the bytes its
 * description took, or an error. */
static long table_read(zstd_t *z, table_t *t, const kind_t *k, int mode, const uint8_t *p, size_t n)
{
	long took = 0;
	int log = k->log, nsym = k->given;
	if (mode == 3) return t->log < 0 ? bad(z, "a table again that was never given") : 0;
	t->log = -1;
	if (mode == 1) {
		if (!n) return cut(z);
		if (p[0] >= k->syms) return bad(z, "a table with more symbols than there are");
		set_cell(&t->cell[0], k, p[0]);
		t->cell[0].bits = 0;
		t->cell[0].next = 0;
		t->log = 0;
		return 1;
	}
	if (mode == 0) memcpy(z->norm, k->norm, (size_t)nsym * sizeof z->norm[0]);
	else if ((took = fse_norm(z, p, n, k->syms - 1, k->log_max, &log, &nsym)) < 0) return took;
	int r = fse_spread(z, nsym, log);
	if (r) return r;
	for (int i = 0; i < 1 << log; i++) {
		uint32_t v = z->next[z->sym[i]]++;
		cell_t *c = &t->cell[i];
		set_cell(c, k, z->sym[i]);
		c->bits = (uint8_t)(log - high_bit(v));
		c->next = (uint16_t)((v << c->bits) - (1u << log));
	}
	t->log = log;
	return took;
}

/* The offset a sequence means, 1 to 3 being one of the last three (3.1.1.5). */
static inline uint32_t offset(zstd_t *z, uint32_t v, uint32_t lits)
{
	uint32_t *r = z->rep, o;
	if (v > 3) {
		o = v - 3;
	} else {
		if (!lits) v++;
		if (v == 1) return r[0];
		o = v == 4 ? r[0] - 1 : r[v - 1];
		if (v == 2) {
			r[1] = r[0];
			r[0] = o;
			return o;
		}
	}
	r[2] = r[1];
	r[1] = r[0];
	r[0] = o;
	return o;
}

static int packed_block(zstd_t *z, const uint8_t *p, size_t n)
{
	size_t lits;
	long k = literals(z, p, n, &lits);
	if (k < 0) return (int)k;
	const uint8_t *end = p + n, *lit = z->lit;
	p += k;
	if (p == end) return cut(z);
	uint32_t count = *p++;
	if (count >= 128) {
		size_t more = count == 255 ? 2 : 1;
		if ((size_t)(end - p) < more) return cut(z);
		count = count == 255 ? le16(p) + 0x7F00 : ((count - 128) << 8) + p[0];
		p += more;
	}
	if (!count) return p == end ? win_put(&z->w, lit, lits) : bad(z, "a block with something behind its end");

	if (p == end) return cut(z);
	int modes = *p++;
	if (modes & 3) return bad(z, "damaged sequences");
	table_t *t[3] = { &z->ll, &z->of, &z->ml };
	for (int i = 0; i < 3; i++) {
		k = table_read(z, t[i], &kinds[i], modes >> (6 - 2 * i) & 3, p, (size_t)(end - p));
		if (k < 0) return (int)k;
		p += k;
	}
	back_t b;
	if (back_open(&b, p, (size_t)(end - p))) return cut(z);
	back_fill(&b);
	uint32_t sl = back_take(&b, (unsigned)z->ll.log), so = back_take(&b, (unsigned)z->of.log), sm = back_take(&b, (unsigned)z->ml.log);
	size_t room = z->block_max;
	window_t *w = &z->w;
	while (count--) {
		const cell_t *l = &z->ll.cell[sl], *o = &z->of.cell[so], *m = &z->ml.cell[sm];
		back_fill(&b);
		uint32_t ov = o->base + back_take(&b, o->extra), mlen = m->base + back_take(&b, m->extra);
		back_fill(&b);
		uint32_t llen = l->base + back_take(&b, l->extra);
		if (count) {
			sl = l->next + back_take(&b, l->bits);
			sm = m->next + back_take(&b, m->bits);
			so = o->next + back_take(&b, o->bits);
		}
		if (b.used > 64) return bad(z, "damaged sequences");
		if (llen > lits) return bad(z, "sequences want more literals than there are");
		if (room < (size_t)llen + mlen) return bad(z, "a block larger than allowed");
		room -= (size_t)llen + mlen;
		if (llen <= 16 && w->at + 16 <= WIN_SEG) {
			copy8(w->p + w->at, lit);
			copy8(w->p + w->at + 8, lit + 8);
			w->at += llen;
		} else {
			int r = win_put(w, lit, llen);
			if (r) return r;
		}
		lit += llen;
		lits -= llen;
		int r = win_match(w, offset(z, ov, llen), mlen);
		if (r) return r == -ERANGE ? bad(z, "a match from outside the window") : r;
	}
	back_fill(&b);
	if (b.p != b.start || b.used != 64) return bad(z, "damaged sequences");
	if (lits > room) return bad(z, "a block larger than allowed");
	return win_put(w, lit, lits);
}

/* ── frames (3.1.1, 3.1.2) ────────────────────────────────────────────────── */

static void sum(void *ctx, const uint8_t *data, size_t n) { xxh64_update(&((zstd_t *)ctx)->sum, data, n); }

static int raw_block(zstd_t *z, size_t n)
{
	while (n) {
		if (in_byte(z->in) < 0) return cut(z);
		z->in->at--;
		size_t k = (size_t)(z->in->end - z->in->at) < n ? (size_t)(z->in->end - z->in->at) : n;
		int r = win_put(&z->w, z->in->at, k);
		if (r) return r;
		z->in->at += k;
		n -= k;
	}
	return 0;
}

static int blocks(zstd_t *z)
{
	for (int last = 0; !last; ) {
		uint8_t buf[3];
		const uint8_t *p = in_take(z->in, 3, buf);
		if (!p) return cut(z);
		uint32_t h = le16(p) | (uint32_t)p[2] << 16;
		int kind = h >> 1 & 3, r;
		size_t n = h >> 3;
		last = h & 1;
		if (kind == 3) return bad(z, "a block of no known kind");
		if (n > z->block_max) return bad(z, "a block larger than allowed");
		if (kind == 0) {
			r = raw_block(z, n);
		} else if (kind == 1) {
			int c = in_byte(z->in);
			if (c < 0) return cut(z);
			r = win_fill(&z->w, (uint8_t)c, n);
		} else {
			if ((size_t)(z->in->end - z->in->at) < n && !z->gather && !(z->gather = kmalloc_buf(BLOCK_MAX))) return -ENOMEM;
			if (!(p = in_take(z->in, n, z->gather))) return cut(z);
			r = packed_block(z, p, n);
		}
		if (r) return r;
	}
	return 0;
}

static int frame(zstd_t *z, unpack_out_t *out)
{
	uint8_t buf[8];
	const uint8_t *p = in_take(z->in, 4, buf);
	if (!p) return cut(z);
	uint32_t magic = le32(p);
	if ((magic & 0xFFFFFFF0) == 0x184D2A50) {        /* a frame to be skipped (3.1.2) */
		if (!(p = in_take(z->in, 4, buf))) return cut(z);
		for (uint32_t n = le32(p); n; ) {
			if (in_byte(z->in) < 0) return cut(z);
			n--;
			size_t k = (size_t)(z->in->end - z->in->at) < n ? (size_t)(z->in->end - z->in->at) : n;
			z->in->at += k;
			n -= (uint32_t)k;
		}
		return 0;
	}
	if (magic != 0xFD2FB528) return bad(z, "not a zstd frame");

	int d = in_byte(z->in), single = d >> 5 & 1;
	uint64_t window = 0, size = 0;
	if (d < 0) return cut(z);
	if (d & 8) return bad(z, "a damaged frame header");
	if (!single) {
		int c = in_byte(z->in);
		if (c < 0) return cut(z);
		window = 1ULL << (10 + (c >> 3));
		window += window / 8 * (uint32_t)(c & 7);
	}
	static const uint8_t dict_bytes[4] = { 0, 1, 2, 4 }, size_bytes[4] = { 0, 2, 4, 8 };
	size_t nd = dict_bytes[d & 3], ns = d >> 6 ? size_bytes[d >> 6] : (size_t)single;
	if (!(p = in_take(z->in, nd, buf))) return cut(z);
	for (size_t i = 0; i < nd; i++)
		if (p[i]) { z->why = "it needs a dictionary"; return -EOPNOTSUPP; }
	if (!(p = in_take(z->in, ns, buf))) return cut(z);
	for (size_t i = 0; i < ns; i++) size |= (uint64_t)p[i] << (8 * i);
	if (ns == 2) size += 256;
	if (single) window = size;
	if (window > UNPACK_WINDOW_MAX) { z->why = "its window is larger than 128 MB"; return -EOPNOTSUPP; }
	z->block_max = window < BLOCK_MAX ? (size_t)window : BLOCK_MAX;
	z->rep[0] = 1;
	z->rep[1] = 4;
	z->rep[2] = 8;
	z->ll.log = z->of.log = z->ml.log = -1;
	z->huf_log = 0;
	int r = win_init(&z->w, window, out);
	if (r) return r;
	if (d & 4) {
		xxh64_init(&z->sum);
		z->w.sum = sum;
		z->w.sum_ctx = z;
	}
	if ((r = blocks(z)) || (r = win_flush(&z->w))) return r;
	if (ns && size != win_held(&z->w)) return bad(z, "the length does not match the data");
	if (d & 4) {
		if (!(p = in_take(z->in, 4, buf))) return cut(z);
		if (le32(p) != (uint32_t)xxh64_final(&z->sum)) return bad(z, "the checksum does not match the data");
	}
	return 0;
}

int unpack_zstd(unpack_in_t *in, unpack_out_t *out, const char **why)
{
	zstd_t *z = kmalloc_buf(sizeof *z);
	if (!z) return -ENOMEM;
	z->in = in;
	z->why = NULL;
	z->gather = NULL;
	memset(&z->w, 0, sizeof z->w);
	int r = frame(z, out);
	if (z->why) *why = z->why;
	win_free(&z->w);
	kfree(z->gather);
	kfree(z);
	return r;
}
