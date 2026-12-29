/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The touchpad's side of drivers/i2c: how it is found and when it is asked.
 *
 * It has an attention line, low while a report waits. There is no GPIO driver to
 * take an interrupt from it, so the line's state is read: one register, some
 * microseconds of nothing else. Until the line has been seen to rise and fall
 * with a report (the answer to the reset is the first), and for good once it is
 * caught not doing so, the device itself is asked instead, over the bus.
 *
 * A finger on the pad reports every 7 to 8 ms, so a quiet tenth of a second means
 * every finger is up, whether or not that report came.
 */
#include "i2c_touchpad.h"

#define MS              1000000ULL
#define US_PER_MS       1000u

#define ACTIVE_NS       (1000 * MS)    /* after a report: look often */
#define RELEASE_NS      (100 * MS)
#define RECHECK_NS      (1000 * MS)    /* the line says nothing: ask the device all the same */

#define LINE_ACTIVE_US  (3 * US_PER_MS)
#define LINE_IDLE_US    (15 * US_PER_MS)
#define BUS_ACTIVE_US   (5 * US_PER_MS)
#define BUS_IDLE_US     (30 * US_PER_MS)

#define MAX_ERRORS      10
#define LINE_PROOFS     3
#define LINE_STUCK      50

static int get_feature(void *cookie, int id, void *data, int len)
{
	return ihidev_get_feature(cookie, id, data, len);
}

static int set_feature(void *cookie, int id, const void *data, int len)
{
	return ihidev_set_feature(cookie, id, data, len);
}

static int put_hex4(char *o, unsigned v)
{
	for (int i = 0; i < 4; i++) o[i] = "0123456789ABCDEF"[v >> (12 - 4 * i) & 15];
	return 4;
}

/* As Linux names it: "ELAN07C8:00 04F3:3298 Touchpad" */
static void make_name(const i2c_tp_t *tp, char o[64])
{
	const char *a = tp->acpi_name ? tp->acpi_name : "i2c-hid";
	int n = 0;
	while (*a && n < 40) o[n++] = *a++;
	o[n++] = ' ';
	n += put_hex4(o + n, tp->hid.hid_desc[IHD_VENDOR]);
	o[n++] = ':';
	n += put_hex4(o + n, tp->hid.hid_desc[IHD_PRODUCT]);
	memcpy(o + n, " Touchpad", 10);
}

int i2c_tp_attach(i2c_tp_t *tp, uint64_t now)
{
	struct ihidev_softc *h = &tp->hid;
	char name[64] = { 0 };
	int bad = 0;

	h->sc_tag = &tp->bus;
	h->sc_why = NULL;
	tp->errors = tp->good = tp->silent = tp->empty = 0;
	tp->attn_ok = tp->attn_bad = 0;
	tp->last_report = tp->last_look = now;
	if (dwiic_init(&tp->bus)) { h->sc_why = "no DesignWare I2C controller"; return 1; }
	if (ihidev_attach(h, tp->want_vendor)) return 1;
	tp->attn_ok = h->sc_attn_seen;

	tp->mt.cookie = h;
	tp->mt.get_report = get_feature;
	tp->mt.set_report = set_feature;
	hidmt_release(&tp->mt);                   /* after a sleep: what was down is not */
	bad = hidmt_setup(&tp->mt, h->sc_report, h->sc_reportlen);
	if (bad) h->sc_why = "not a Precision Touchpad";
	if (!bad && (bad = hidmt_set_modes(&tp->mt, h->sc_report, h->sc_reportlen)))
		h->sc_why = "it did not take the multitouch mode";
	ihidev_free(h);
	if (!bad && !tp->mt.dev) {
		make_name(tp, name);
		bad = hidmt_attach(&tp->mt, name, h->hid_desc[IHD_VENDOR], h->hid_desc[IHD_PRODUCT],
		                   h->hid_desc[IHD_VERSION]);
		if (bad) h->sc_why = "no input device to be had";
	}
	if (bad) ihidev_power(h, 0);
	return bad;
}

unsigned i2c_tp_step(i2c_tp_t *tp, uint64_t now)
{
	const uint8_t *rep = NULL;
	int active = now - tp->last_report < ACTIVE_NS;
	int line = tp->hid.sc_attn && !tp->attn_bad ? tp->hid.sc_attn(tp->hid.sc_cookie) : -1;
	int len = 0;

	tp->n_looks++;
	if (line < 0) tp->attn_ok = 0;
	if (tp->mt.sc_down && now - tp->last_report > RELEASE_NS) {
		hidmt_release(&tp->mt);
		tp->n_released++;
	}
	if (tp->attn_ok && line == 0 && now - tp->last_look < RECHECK_NS)
		return active ? LINE_ACTIVE_US : LINE_IDLE_US;

	tp->last_look = now;
	tp->n_reads++;
	len = ihidev_input(&tp->hid, &rep);
	if (len < 0) {
		tp->n_errors++;
		if (++tp->errors >= MAX_ERRORS) return 0;
		return 20 * US_PER_MS * (unsigned)tp->errors;
	}
	tp->errors = 0;
	if (len == 0) {
		if (line == 1 && ++tp->empty >= LINE_STUCK) tp->attn_bad = 1;
		if (line == 0) tp->empty = 0;
		if (tp->attn_ok) return active ? LINE_ACTIVE_US : LINE_IDLE_US;
		return active ? BUS_ACTIVE_US : BUS_IDLE_US;
	}

	tp->n_reports++;
	tp->last_report = now;
	tp->empty = 0;
	if (line == 1) {
		tp->silent = 0;
		if (++tp->good >= LINE_PROOFS) tp->attn_ok = 1;
	} else if (line == 0) {
		/* it may have come between the two looks; not every time */
		tp->good = 0;
		if (++tp->silent >= LINE_PROOFS) tp->attn_ok = 0;
	}
	hidmt_input(&tp->mt, rep, len);
	return tp->attn_ok ? LINE_ACTIVE_US : BUS_ACTIVE_US;
}
