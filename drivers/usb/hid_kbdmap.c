/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A keyboard's report descriptor and its reports: include/drivers/usb/hid_kbdmap.h */
#include <drivers/usb/hid_kbdmap.h>

#define PAGE_KEYS 7u
#define PAGE_LEDS 8u

static void take(struct hid_kbdmap *m, uint32_t off, uint32_t count, uint32_t size, uint32_t id, uint32_t umin, uint32_t lmin, int array)
{
	if (m->nf >= HID_KBD_FIELDS || !count || off + count * size > 0xffff || umin > 0xff || id > 0xff || lmin > 0xff) return;
	int k = 0;
	while (k < m->nid && m->id[k] != id) k++;
	if (k == m->nid) {
		if (k == HID_KBD_IDS) return;
		m->id[m->nid++] = (uint8_t)id;
	}
	m->f[m->nf].off = (uint16_t)off;
	m->f[m->nf].count = (uint16_t)count;
	m->f[m->nf].size = (uint8_t)size;
	m->f[m->nf].id = (uint8_t)id;
	m->f[m->nf].umin = (uint8_t)umin;
	m->f[m->nf].lmin = (uint8_t)lmin;
	m->f[m->nf].array = (uint8_t)array;
	m->nf++;
}

int hid_kbdmap_parse(const uint8_t *p, uint32_t n, struct hid_kbdmap *m)
{
	struct { uint32_t page, lmin, size, id, count; } g = { 0, 0, 0, 0, 0 }, kept[4];
	uint32_t usage[8], nu = 0, umin = 0, umax = 0, nkept = 0;
	uint16_t off[256];
	int range = 0;
	for (uint32_t i = 0; i < 256; i++) off[i] = 0;
	for (uint32_t i = 0; i < sizeof *m; i++) ((uint8_t *)m)[i] = 0;
	for (uint32_t i = 0; i < n; ) {
		uint8_t it = p[i++];
		if (it == 0xFE) {              /* long item */
			if (i + 1 >= n) break;
			i += 2u + p[i];
			continue;
		}
		uint32_t sz = (it & 3) == 3 ? 4 : (it & 3), v = 0;
		if (sz > n - i) break;
		for (uint32_t k = 0; k < sz; k++) v |= (uint32_t)p[i + k] << (k * 8);
		i += sz;
		uint8_t type = (it >> 2) & 3, tag = it >> 4;
		if (type == 1) {               /* global */
			if (tag == 0) g.page = v;
			else if (tag == 1) g.lmin = v;
			else if (tag == 7) g.size = v;
			else if (tag == 8) { g.id = v & 0xff; m->numbered = 1; }
			else if (tag == 9) g.count = v;
			else if (tag == 10 && nkept < 4) kept[nkept++] = g;
			else if (tag == 11 && nkept) g = kept[--nkept];
			continue;
		}
		if (type == 2) {               /* local; four bytes bring their page */
			if (sz < 4) v |= g.page << 16;
			if (tag == 0 && nu < 8) usage[nu++] = v;
			else if (tag == 1) { umin = v; range = 1; }
			else if (tag == 2) umax = v;
			continue;
		}
		if (type) continue;
		int one = (v >> 1) & 1, cnst = v & 1;
		if (tag == 9 && !cnst && (g.page == PAGE_LEDS || (nu && usage[0] >> 16 == PAGE_LEDS)) && !m->leds) {
			m->leds = 1;
			m->led_id = (uint8_t)g.id;
		}
		if (tag == 8) {
			uint32_t at = off[g.id] + (g.id ? 8u : 0u);
			if (g.size > 32 || g.count > 4096) return 0;
			m->inputs = 1;
			if (!cnst && range && umin >> 16 == PAGE_KEYS && umax >= umin && (one ? g.size == 1 : g.size == 8 || g.size == 16)) {
				uint32_t c = g.count, all = umax - umin + 1;
				take(m, at, one && c > all ? all : c, g.size, g.id, umin & 0xffff, one ? 0 : g.lmin, !one);
			} else if (!cnst && !range && one && g.size == 1) {
				for (uint32_t k = 0; k < nu && k < g.count; k++)
					if (usage[k] >> 16 == PAGE_KEYS) take(m, at + k, 1, 1, g.id, usage[k] & 0xffff, 0, 0);
			}
			if (off[g.id] + g.size * g.count > 0xfff0) return 0;
			off[g.id] = (uint16_t)(off[g.id] + g.size * g.count);
		}
		nu = 0; umin = umax = 0; range = 0;
	}
	return m->nf != 0;
}

int hid_kbdmap_is_boot(const struct hid_kbdmap *m)
{
	return !m->numbered && m->nf == 2 &&
	       !m->f[0].array && m->f[0].off == 0 && m->f[0].count == 8 && m->f[0].umin == 0xE0 &&
	       m->f[1].array && m->f[1].off == 16 && m->f[1].count == 6 && m->f[1].size == 8 && m->f[1].umin == m->f[1].lmin;
}

static uint32_t bits(const uint8_t *r, uint32_t off, uint32_t size)
{
	uint32_t v = 0;
	for (uint32_t i = 0; i < size; i++) v |= (uint32_t)(r[(off + i) / 8] >> ((off + i) % 8) & 1) << i;
	return v;
}

int hid_kbdmap_report(struct hid_kbdmap *m, const uint8_t *r, uint32_t len, uint8_t now[32])
{
	uint8_t id = m->numbered && len ? r[0] : 0, held[32] = { 0 };
	int k = 0, any = 0;
	while (k < m->nid && m->id[k] != id) k++;
	if (k == m->nid) return 0;             /* another report's number: media keys, the maker's own */
	for (int i = 0; i < m->nf; i++) {
		if (m->f[i].id != id) continue;
		for (uint32_t c = 0; c < m->f[i].count; c++) {
			uint32_t at = m->f[i].off + c * m->f[i].size;
			if (at + m->f[i].size > len * 8) break;
			any = 1;
			uint32_t v = bits(r, at, m->f[i].size), u;
			if (!m->f[i].array) {
				if (!v) continue;
				u = m->f[i].umin + c;
			} else {
				if (v < m->f[i].lmin) continue;
				u = m->f[i].umin + v - m->f[i].lmin;
				if (u == 1) return 0;          /* too many keys held: nothing is known */
			}
			if (u > 3 && u < 256) held[u / 8] |= (uint8_t)(1u << (u % 8));
		}
	}
	if (!any) return 0;
	for (int i = 0; i < 32; i++) {
		m->down[k][i] = held[i];
		now[i] = 0;
		for (int j = 0; j < m->nid; j++) now[i] |= m->down[j][i];
	}
	return 1;
}
