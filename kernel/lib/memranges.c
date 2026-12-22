/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/memranges.h>

static uint64_t page_down(uint64_t a) { return a & ~(MEMRANGES_PAGE - 1); }
static uint64_t page_up(uint64_t a)   { return page_down(a + MEMRANGES_PAGE - 1); }

static void range_del(memranges_t *m, int i)
{
	for (m->n--; i < m->n; i++) m->r[i] = m->r[i + 1];
}

/* Puts lo..hi before range i; the index after it. Full: the smallest of all,
 * the new one included, is dropped. */
static int range_ins(memranges_t *m, int i, uint64_t lo, uint64_t hi)
{
	if (m->n == MEMRANGES) {
		int s = 0;
		for (int k = 1; k < m->n; k++)
			if (m->r[k].hi - m->r[k].lo < m->r[s].hi - m->r[s].lo) s = k;
		uint64_t least = m->r[s].hi - m->r[s].lo;
		if (hi - lo <= least) { m->lost += hi - lo; return i; }
		m->lost += least;
		range_del(m, s);
		if (s < i) i--;
	}
	for (int k = m->n; k > i; k--) m->r[k] = m->r[k - 1];
	m->r[i].lo = lo;
	m->r[i].hi = hi;
	m->n++;
	return i + 1;
}

void memranges_add(memranges_t *m, uint64_t base, uint64_t size)
{
	uint64_t lo = page_up(base), hi = page_down(base + size);
	if (lo >= hi) return;
	int i = 0;
	while (i < m->n && m->r[i].hi < lo) i++;
	while (i < m->n && m->r[i].lo <= hi) {   /* touches or overlaps: one range */
		if (m->r[i].lo < lo) lo = m->r[i].lo;
		if (m->r[i].hi > hi) hi = m->r[i].hi;
		range_del(m, i);
	}
	range_ins(m, i, lo, hi);
}

void memranges_cut(memranges_t *m, uint64_t base, uint64_t size)
{
	uint64_t lo = page_down(base), hi = page_up(base + size);
	for (int i = 0; size && i < m->n; ) {
		uint64_t a = m->r[i].lo, b = m->r[i].hi;
		if (b <= lo || a >= hi) { i++; continue; }
		range_del(m, i);
		if (a < lo) i = range_ins(m, i, a, lo);
		if (b > hi) i = range_ins(m, i, hi, b);
	}
}

uint64_t memranges_take(memranges_t *m, uint64_t bytes, uint64_t limit)
{
	uint64_t n = page_up(bytes), top = page_down(limit);
	for (int i = m->n - 1; n && i >= 0; i--) {
		uint64_t hi = m->r[i].hi < top ? m->r[i].hi : top;
		if (hi <= m->r[i].lo || hi - m->r[i].lo < n) continue;
		memranges_cut(m, hi - n, n);
		return hi - n;
	}
	return 0;
}

uint64_t memranges_bytes(const memranges_t *m)
{
	uint64_t n = 0;
	for (int i = 0; i < m->n; i++) n += m->r[i].hi - m->r[i].lo;
	return n;
}
