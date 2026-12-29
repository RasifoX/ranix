/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Where a USB keyboard's report descriptor puts its keys. A gaming mouse or keyboard has
 * interfaces that call themselves boot keyboards and send numbered reports all the same:
 * read as a boot report, the number of one is Ctrl and Alt held. Plain arithmetic
 * (tests/host_hidkbd.c). */
#ifndef DRIVERS_USB_HID_KBDMAP_H
#define DRIVERS_USB_HID_KBDMAP_H
#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define HID_KBD_FIELDS 12
#define HID_KBD_IDS    3
struct hid_kbdmap {
	struct {
		uint16_t off;          /* bit of the report, its number included */
		uint16_t count;
		uint8_t  size, id, umin, lmin, array;
	} f[HID_KBD_FIELDS];
	uint8_t nf, inputs, numbered, leds, led_id;
	uint8_t nid, id[HID_KBD_IDS];
	uint8_t down[HID_KBD_IDS][32];     /* the usages held, by the report that said so */
};

/* p, n: the report descriptor. 1: it has a keyboard's keys. m->inputs says whether it had
 * any input at all, so 0 there is no descriptor */
int hid_kbdmap_parse(const uint8_t *p, uint32_t n, struct hid_kbdmap *m);
/* the 8 bytes of a boot keyboard and nothing else? */
int hid_kbdmap_is_boot(const struct hid_kbdmap *m);
/* A report: 1 and now, every usage held after it; 0: not of the keys, or too many held */
int hid_kbdmap_report(struct hid_kbdmap *m, const uint8_t *r, uint32_t len, uint8_t now[32]);

#endif
