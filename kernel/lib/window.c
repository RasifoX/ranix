/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/window.h>
#include <kernel/mm/heap.h>
#ifdef HOST_TEST
static uint8_t *seg_new(void)       { return kmalloc_buf(WIN_SEG); }
static void     seg_free(uint8_t *p) { kfree(p); }
#else
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#define SEG_ORDER (WIN_SHIFT - PAGE_SHIFT)
/* whole pages: a kmalloc of 64 KB takes 128 */
static uint8_t *seg_new(void)
{
	void *pa = buddy_alloc(SEG_ORDER);
	return pa ? (uint8_t *)PHYS_TO_VIRT(pa) : NULL;
}
static void seg_free(uint8_t *p) { if (p) buddy_free(VIRT_TO_PHYS(p), SEG_ORDER); }
#endif

int win_init(window_t *w, uint64_t reach, unpack_out_t *out)
{
	memset(w, 0, sizeof *w);
	w->out = out;
	w->reach = reach;
	w->nseg = (uint32_t)((reach + WIN_SEG - 1) >> WIN_SHIFT) + 1;
	w->seg = kmalloc_buf(w->nseg * sizeof *w->seg);
	if (!w->seg) return -ENOMEM;
	memset(w->seg, 0, w->nseg * sizeof *w->seg);
	w->p = w->seg[0] = seg_new();
	return w->p ? 0 : -ENOMEM;
}

void win_free(window_t *w)
{
	for (uint32_t i = 0; w->seg && i < w->nseg; i++) seg_free(w->seg[i]);
	kfree(w->seg);
	w->seg = NULL;
}

int win_flush(window_t *w)
{
	size_t n = w->at - w->sent;
	if (!n) return 0;
	const uint8_t *from = w->p + w->sent;
	w->sent = w->at;
	w->total += n;
	if (w->sum) w->sum(w->sum_ctx, from, n);
	return w->out->write(w->out, from, n);
}

int win_next(window_t *w)
{
	int r = win_flush(w);
	if (r) return r;
	uint32_t n = w->cur + 1 < w->nseg ? w->cur + 1 : 0;
	if (!w->seg[n] && !(w->seg[n] = seg_new())) return -ENOMEM;
	w->cur = n;
	w->p = w->seg[n];
	w->back += (int64_t)WIN_SEG;
	w->at = w->sent = 0;
	return 0;
}

int win_put(window_t *w, const uint8_t *src, size_t n)
{
	while (n) {
		int r = w->at == WIN_SEG ? win_next(w) : 0;
		if (r) return r;
		size_t k = WIN_SEG - w->at < n ? WIN_SEG - w->at : n;
		memcpy(w->p + w->at, src, k);
		w->at += k;
		src += k;
		n -= k;
	}
	return 0;
}

int win_fill(window_t *w, uint8_t byte, size_t n)
{
	while (n) {
		int r = w->at == WIN_SEG ? win_next(w) : 0;
		if (r) return r;
		size_t k = WIN_SEG - w->at < n ? WIN_SEG - w->at : n;
		memset(w->p + w->at, byte, k);
		w->at += k;
		n -= k;
	}
	return 0;
}

/* The match of any kind: from or into two segments, or out of reach. */
int win_match_far(window_t *w, uint64_t dist, size_t len)
{
	if (!dist || dist > w->reach || (int64_t)dist > (int64_t)w->at + w->back) return -ERANGE;
	while (len) {
		int r = w->at == WIN_SEG ? win_next(w) : 0;
		if (r) return r;
		uint8_t *d = w->p + w->at;
		size_t run = WIN_SEG - w->at < len ? WIN_SEG - w->at : len;
		if (dist <= w->at) {
			/* what was copied repeats the pattern: each step takes twice as much */
			size_t gap = (size_t)dist, left = run;
			while (left) {
				size_t k = left < gap ? left : gap;
				memcpy(d, d - gap, k);
				d += k;
				left -= k;
				gap += k;
			}
		} else {
			size_t before = (size_t)dist - w->at;           /* bytes before this segment */
			size_t k = (before + WIN_SEG - 1) >> WIN_SHIFT, off = (k << WIN_SHIFT) - before;
			const uint8_t *s = w->seg[(w->cur + w->nseg - k) % w->nseg] + off;
			if (run > WIN_SEG - off) run = WIN_SEG - off;
			memcpy(d, s, run);
		}
		w->at += run;
		len -= run;
	}
	return 0;
}

const uint8_t *in_take(unpack_in_t *in, size_t n, uint8_t *buf)
{
	if ((size_t)(in->end - in->at) >= n) {
		in->at += n;
		return in->at - n;
	}
	for (size_t got = 0; got < n; ) {
		if (in->at == in->end && (!in->more || !in->more(in))) return NULL;
		size_t k = (size_t)(in->end - in->at) < n - got ? (size_t)(in->end - in->at) : n - got;
		memcpy(buf + got, in->at, k);
		in->at += k;
		got += k;
	}
	return buf;
}
