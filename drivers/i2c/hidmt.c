/* SPDX-License-Identifier: ISC */
/* Adapted for Ranix from OpenBSD sys/dev/hid/hidmt.c, revision 1.16, git mirror
 * commit 95f59ea3d01d (2026-12). What was changed: drivers/i2c/NOTICE. */
/*
 * HID multitouch driver for devices conforming to Windows Precision Touchpad
 * standard
 *
 * https://msdn.microsoft.com/en-us/library/windows/hardware/dn467314%28v=vs.85%29.aspx
 * https://docs.microsoft.com/en-us/windows-hardware/design/component-guidelines/touchscreen-packet-reporting-modes
 *
 * Copyright (c) 2016 joshua stein <jcs@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "hidmt.h"
#include <kernel/input_dev.h>

/* The PTP collection's switches for what is reported; not in hid.h */
#define HUD_SURFACE_SWITCH	0x0057
#define HUD_BUTTON_SWITCH	0x0058

#define HIDMT_INPUT_MODE_MT_TOUCHPAD	0x3
#define MAX_FEATURE_LEN	32

#define IS_REPORT_LEVEL_USAGE(u) ((((u) >> 16) & 0xffff) == HUP_BUTTON || \
    (u) == HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTCOUNT))

#define HID_UNIT_CM	0x11
#define HID_UNIT_INCH	0x13

/*
 * Calculate the horizontal or vertical resolution, in device units per
 * millimeter.
 *
 * With the length unit specified by the descriptor (centimeter or inch),
 * the result is:
 *     (logical_maximum - logical_minimum) / ((physical_maximum -
 *         physical_minimum) * 10^unit_exponent)
 *
 * The descriptors should encode the unit exponent as a signed half-byte.
 * However, this function accepts the values from -8 to -1 in both the
 * 4-bit format and the usual encoding.  Other values beyond the 4-bit
 * range are treated as undefined.  Possibly a misinterpretation of
 * section 6.2.2.7 of the HID specification (v1.11) has been turned into
 * a standard here, see (from www.usb.org)
 *     HUTRR39: "HID Sensor Usage Tables", sect. 3.9, 3.10, 4.2.1
 * for an official exegesis and
 *     https://patchwork.kernel.org/patch/3033191
 * for details and a different view.
 */
static int
hidmt_get_resolution(struct hid_item *h)
{
	int log_extent = 0, phy_extent = 0, exponent = 0;

	if (h->unit != HID_UNIT_CM && h->unit != HID_UNIT_INCH)
		return (0);

	log_extent = h->logical_maximum - h->logical_minimum;
	phy_extent = h->physical_maximum - h->physical_minimum;
	if (log_extent <= 0 || phy_extent <= 0)
		return (0);

	exponent = h->unit_exponent;
	if (exponent < -8 || exponent > 15)		/* See above. */
		return (0);
	if (exponent > 7)
		exponent -= 16;

	for (; exponent < 0 && log_extent <= INT_MAX / 10; exponent++)
		log_extent *= 10;
	for (; exponent > 0 && phy_extent <= INT_MAX / 10; exponent--)
		phy_extent *= 10;
	if (exponent != 0)
		return (0);

	if (h->unit == HID_UNIT_INCH) {			/* Map inches to mm. */
		if ((phy_extent > INT_MAX / 127)
		    || (log_extent > INT_MAX / 5))
			return (0);
		log_extent *= 5;
		phy_extent *= 127;
	} else {					/* Map cm to mm. */
		if (phy_extent > INT_MAX / 10)
			return (0);
		phy_extent *= 10;
	}

	return (log_extent / phy_extent);
}


/* The three reports of a Precision Touchpad: fingers, configuration, capabilities */
static int
hidmt_find_winptp_reports(const void *desc, int len, int *input_rid,
    int *config_rid, int *cap_rid)
{
	int32_t ptp_collections[] = {
		HID_USAGE2(HUP_DIGITIZERS, HUD_FINGER), 0
	};
	int32_t input_usages[] = {
		/* report-level */
		HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTCOUNT),
		/* contact-level */
		HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_X),
		HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_Y),
		HID_USAGE2(HUP_DIGITIZERS, HUD_CONFIDENCE),
		HID_USAGE2(HUP_DIGITIZERS, HUD_TIP_SWITCH),
		HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTID),
	};
	int32_t cfg_usages[] = {
		HID_USAGE2(HUP_DIGITIZERS, HUD_INPUT_MODE),
	};
	int32_t cap_usages[] = {
		HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACT_MAX),
	};

	*input_rid = hid_find_report(desc, len, hid_input,
	    HID_USAGE2(HUP_DIGITIZERS, HUD_TOUCHPAD),
	    nitems(input_usages), input_usages, ptp_collections);
	*config_rid = hid_find_report(desc, len, hid_feature,
	    HID_USAGE2(HUP_DIGITIZERS, HUD_CONFIG),
	    nitems(cfg_usages), cfg_usages, ptp_collections);
	*cap_rid = hid_find_report(desc, len, hid_feature,
	    HID_USAGE2(HUP_DIGITIZERS, HUD_TOUCHPAD),
	    nitems(cap_usages), cap_usages, ptp_collections);
	return (*input_rid > 0 && *config_rid > 0 && *cap_rid > 0);
}

int
hidmt_setup(struct hidmt *mt, const void *desc, int dlen)
{
	struct hid_location cap;
	int32_t d = 0;
	uint8_t rep[MAX_FEATURE_LEN] = { 0 };
	int capsize = 0;
	struct hid_data *hd = NULL;
	struct hid_item h;

	memset(&cap, 0, sizeof(cap));
	memset(&h, 0, sizeof(h));
	if (!hidmt_find_winptp_reports(desc, dlen, &mt->sc_rep_input,
	    &mt->sc_rep_config, &mt->sc_rep_cap))
		return 1;

	mt->sc_rep_input_size = hid_report_size(desc, dlen, hid_input,
	    (uint8_t)mt->sc_rep_input);
	if (mt->sc_rep_input_size <= 0 || mt->sc_rep_input_size > HIDMT_MAX_REPORT)
		return 1;
	mt->sc_minx = mt->sc_miny = mt->sc_maxx = mt->sc_maxy = 0;
	mt->sc_resx = mt->sc_resy = 0;

	capsize = hid_report_size(desc, dlen, hid_feature, (uint8_t)mt->sc_rep_cap);
	if (capsize <= 0 || capsize > (int)sizeof(rep) ||
	    mt->get_report(mt->cookie, mt->sc_rep_cap, rep, capsize))
		return 1;

	/* find maximum number of contacts being reported per input report */
	mt->sc_num_contacts = HIDMT_MAX_CONTACTS;
	if (hid_locate(desc, dlen, HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACT_MAX),
	    (uint8_t)mt->sc_rep_cap, hid_feature, &cap, NULL)) {
		d = (int32_t)hid_get_udata(rep, capsize, &cap);
		if (d > 0 && d < HIDMT_MAX_CONTACTS)
			mt->sc_num_contacts = d;
	}

	/* find whether this is a clickpad or not */
	if (hid_locate(desc, dlen, HID_USAGE2(HUP_DIGITIZERS, HUD_BUTTON_TYPE),
	    (uint8_t)mt->sc_rep_cap, hid_feature, &cap, NULL)) {
		d = (int32_t)hid_get_udata(rep, capsize, &cap);
		mt->sc_clickpad = (d == 0);
	} else {
		mt->sc_clickpad = !hid_locate(desc, dlen,
		    HID_USAGE2(HUP_BUTTON, 2), (uint8_t)mt->sc_rep_input,
		    hid_input, &cap, NULL);
	}

	/*
	 * Walk HID descriptor and store usages we care about to know what to
	 * pluck out of input reports.
	 */
	mt->sc_ninputs = 0;
	hd = hid_start_parse(desc, dlen, hid_input);
	while (mt->sc_ninputs < HIDMT_MAX_INPUTS && hid_get_item(hd, &h)) {
		if ((int)h.report_ID != mt->sc_rep_input)
			continue;
		if (h.kind != hid_input)
			continue;

		switch (h.usage) {
		/* contact level usages */
		case HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_X):
			if (h.logical_maximum > h.logical_minimum) {
				mt->sc_minx = h.logical_minimum;
				mt->sc_maxx = h.logical_maximum;
				mt->sc_resx = hidmt_get_resolution(&h);
			}
			break;
		case HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_Y):
			if (h.logical_maximum > h.logical_minimum) {
				mt->sc_miny = h.logical_minimum;
				mt->sc_maxy = h.logical_maximum;
				mt->sc_resy = hidmt_get_resolution(&h);
			}
			break;
		case HID_USAGE2(HUP_DIGITIZERS, HUD_TIP_SWITCH):
		case HID_USAGE2(HUP_DIGITIZERS, HUD_CONFIDENCE):
		case HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTID):

		/* report level usages */
		case HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTCOUNT):
		case HID_USAGE2(HUP_BUTTON, 0x01):
		case HID_USAGE2(HUP_BUTTON, 0x02):
		case HID_USAGE2(HUP_BUTTON, 0x03):
			break;
		default:
			continue;
		}

		mt->sc_inputs[mt->sc_ninputs].usage = (int32_t)h.usage;
		mt->sc_inputs[mt->sc_ninputs].loc = h.loc;
		mt->sc_ninputs++;
	}
	hid_end_parse(hd);

	return mt->sc_maxx <= 0 || mt->sc_maxy <= 0;
}

/* Sets the fields of a feature report by their usages, from what is there now */
static int
hidmt_set_feature(struct hidmt *mt, const void *desc, int dlen, int id,
    const int32_t *usage, const uint32_t *val, int n)
{
	struct hid_location loc;
	uint8_t rep[MAX_FEATURE_LEN] = { 0 };
	int size = hid_report_size(desc, dlen, hid_feature, (uint8_t)id);
	int found = 0;

	memset(&loc, 0, sizeof(loc));
	if (size <= 0 || size > (int)sizeof(rep))
		return 1;
	for (int i = 0; i < n; i++) {
		if (!hid_locate(desc, dlen, (uint32_t)usage[i], (uint8_t)id,
		    hid_feature, &loc, NULL))
			continue;
		for (uint32_t b = 0; b < loc.size && b < 32; b++)
			if ((val[i] >> b & 1) && loc.pos + b < (uint32_t)size * 8)
				rep[(loc.pos + b) / 8] |= (uint8_t)(1 << (loc.pos + b) % 8);
		found = 1;
	}
	return !found || mt->set_report(mt->cookie, id, rep, size);
}

int
hidmt_set_modes(struct hidmt *mt, const void *desc, int dlen)
{
	int32_t mode[] = { HID_USAGE2(HUP_DIGITIZERS, HUD_INPUT_MODE) };
	uint32_t modeval[] = { HIDMT_INPUT_MODE_MT_TOUCHPAD };
	int32_t what[] = { HID_USAGE2(HUP_DIGITIZERS, HUD_SURFACE_SWITCH),
	    HID_USAGE2(HUP_DIGITIZERS, HUD_BUTTON_SWITCH) };
	uint32_t whatval[] = { 1, 1 };
	int32_t fingers[] = { HID_USAGE2(HUP_DIGITIZERS, HUD_FINGER), 0 };
	int id = 0;

	if (hidmt_set_feature(mt, desc, dlen, mt->sc_rep_config, mode, modeval, 1))
		return 1;
	/* fingers and button both reported: how a device starts, so a pad without
	 * the switches, or one that refuses them, works as well */
	id = hid_find_report(desc, dlen, hid_feature,
	    HID_USAGE2(HUP_DIGITIZERS, HUD_CONFIG), nitems(what), what, fingers);
	if (id > 0)
		(void)hidmt_set_feature(mt, desc, dlen, id, what, whatval, 2);
	return 0;
}

static void
hidmt_axis(input_dev_info_t *i, unsigned code, int min, int max, int res)
{
	i->absbits |= 1ULL << code;
	i->absmin[code] = min;
	i->absmax[code] = max;
	i->absres[code] = res;
}

int
hidmt_attach(struct hidmt *mt, const char *name, uint16_t vendor,
    uint16_t product, uint16_t version)
{
	input_dev_info_t *i = tp_zalloc(sizeof(*i));
	size_t n = strlen(name);

	if (i == NULL)
		return 1;
	memcpy(i->name, name, n < sizeof(i->name) ? n : sizeof(i->name) - 1);
	strcpy(i->phys, "i2c-hid/input0");
	i->bustype = INPUT_BUS_I2C;
	i->vendor = vendor;
	i->product = product;
	i->version = version;
	i->propbits = 1u << INPUT_PROP_POINTER;
	input_dev_setkey(i, INPUT_BTN_LEFT);
	if (mt->sc_clickpad) {
		i->propbits |= 1u << INPUT_PROP_BUTTONPAD;
	} else {
		input_dev_setkey(i, INPUT_BTN_RIGHT);
		input_dev_setkey(i, INPUT_BTN_MIDDLE);
	}
	input_dev_setkey(i, INPUT_BTN_TOUCH);
	input_dev_setkey(i, INPUT_BTN_TOOL_FINGER);
	if (mt->sc_num_contacts >= 2) input_dev_setkey(i, INPUT_BTN_TOOL_DOUBLETAP);
	if (mt->sc_num_contacts >= 3) input_dev_setkey(i, INPUT_BTN_TOOL_TRIPLETAP);
	if (mt->sc_num_contacts >= 4) input_dev_setkey(i, INPUT_BTN_TOOL_QUADTAP);
	if (mt->sc_num_contacts >= 5) input_dev_setkey(i, INPUT_BTN_TOOL_QUINTTAP);
	hidmt_axis(i, INPUT_ABS_X, mt->sc_minx, mt->sc_maxx, mt->sc_resx);
	hidmt_axis(i, INPUT_ABS_Y, mt->sc_miny, mt->sc_maxy, mt->sc_resy);
	hidmt_axis(i, INPUT_ABS_MT_SLOT, 0, mt->sc_num_contacts - 1, 0);
	hidmt_axis(i, INPUT_ABS_MT_POSITION_X, mt->sc_minx, mt->sc_maxx, mt->sc_resx);
	hidmt_axis(i, INPUT_ABS_MT_POSITION_Y, mt->sc_miny, mt->sc_maxy, mt->sc_resy);
	hidmt_axis(i, INPUT_ABS_MT_TOOL_TYPE, 0, INPUT_MT_TOOL_PALM, 0);
	hidmt_axis(i, INPUT_ABS_MT_TRACKING_ID, 0, 65535, 0);
	mt->dev = input_dev_add(i);
	tp_free(i);
	return mt->dev == NULL;
}

/* The slots as they are now, and the one-finger view of them, as one evdev report */
static void
hidmt_sync(struct hidmt *mt)
{
	static const uint16_t tool[HIDMT_MAX_CONTACTS] = {
		INPUT_BTN_TOOL_FINGER, INPUT_BTN_TOOL_DOUBLETAP, INPUT_BTN_TOOL_TRIPLETAP,
		INPUT_BTN_TOOL_QUADTAP, INPUT_BTN_TOOL_QUINTTAP
	};
	struct input_dev *dev = mt->dev;
	const struct hidmt_contact *first = NULL;
	int down = 0;

	for (int s = 0; s < mt->sc_num_contacts; s++) {
		const struct hidmt_contact *c = &mt->sc_contacts[s];

		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_MT_SLOT, s);
		if (!c->used) {
			input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_MT_TRACKING_ID, -1);
			continue;
		}
		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_MT_TRACKING_ID, c->tracking);
		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_MT_TOOL_TYPE,
		    c->confidence ? INPUT_MT_TOOL_FINGER : INPUT_MT_TOOL_PALM);
		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_MT_POSITION_X, c->x);
		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_MT_POSITION_Y, c->y);
		/* the finger that has been down longest; the numbers go round */
		if (first == NULL || ((c->tracking - first->tracking) & 0xffff) > 0x7fff)
			first = c;
		down++;
	}
	input_dev_report(dev, INPUT_EV_KEY, INPUT_BTN_TOUCH, down > 0);
	for (int t = 0; t < HIDMT_MAX_CONTACTS; t++)
		input_dev_report(dev, INPUT_EV_KEY, tool[t], down == t + 1);
	if (first != NULL) {
		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_X, first->x);
		input_dev_report(dev, INPUT_EV_ABS, INPUT_ABS_Y, first->y);
	}
	input_dev_report(dev, INPUT_EV_KEY, INPUT_BTN_LEFT, mt->sc_buttons & 1);
	input_dev_report(dev, INPUT_EV_KEY, INPUT_BTN_RIGHT, mt->sc_buttons >> 1 & 1);
	input_dev_report(dev, INPUT_EV_KEY, INPUT_BTN_MIDDLE, mt->sc_buttons >> 2 & 1);
	input_dev_sync(dev);
	mt->sc_down = down;
}

/* One contact of a report into the slot that is its, or a free one */
static void
hidmt_contact(struct hidmt *mt, const struct hidmt_contact *hc)
{
	struct hidmt_contact *c = NULL;

	for (int s = 0; s < mt->sc_num_contacts; s++)
		if (mt->sc_contacts[s].used && mt->sc_contacts[s].contactid == hc->contactid)
			c = &mt->sc_contacts[s];
	if (!hc->tip) {
		if (c != NULL)
			c->used = 0;
		return;
	}
	for (int s = 0; s < mt->sc_num_contacts && c == NULL; s++) {
		if (mt->sc_contacts[s].used)
			continue;
		c = &mt->sc_contacts[s];
		c->used = 1;
		c->contactid = hc->contactid;
		c->tracking = mt->sc_next_tracking;
		mt->sc_next_tracking = (mt->sc_next_tracking + 1) & 0xffff;
	}
	if (c == NULL)
		return;		/* all taken; if one of them goes with this frame, the next brings it */
	c->x = hc->x < mt->sc_minx ? mt->sc_minx : hc->x > mt->sc_maxx ? mt->sc_maxx : hc->x;
	c->y = hc->y < mt->sc_miny ? mt->sc_miny : hc->y > mt->sc_maxy ? mt->sc_maxy : hc->y;
	c->confidence = hc->confidence;
	c->seen = 1;
}

void
hidmt_input(struct hidmt *mt, const uint8_t *rep, int len)
{
	struct hidmt_data *hi = NULL;
	struct hidmt_contact hc;
	const uint8_t *data = rep + 1;
	int32_t d = 0, firstu = 0;
	int contactcount = 0, buttons = 0, open = 0, i = 0;

	/* the mouse report of the time before the mode was set, or a short one */
	if (len < 1 || rep[0] != mt->sc_rep_input || len - 1 < mt->sc_rep_input_size)
		return;
	len = mt->sc_rep_input_size;

	/*
	 * "In Parallel mode, devices report all contact information in a
	 * single packet. Each physical contact is represented by a logical
	 * collection that is embedded in the top-level collection."
	 *
	 * Since additional contacts that were not present will still be in the
	 * report with contactid=0 but contactids are zero-based, find
	 * contactcount first.
	 */
	for (i = 0; i < mt->sc_ninputs; i++) {
		hi = &mt->sc_inputs[i];
		d = (int32_t)hid_get_udata(data, len, &hi->loc);
		if (hi->usage == HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTCOUNT))
			contactcount = d;
		else if (hi->usage == HID_USAGE2(HUP_BUTTON, 0x01) && d)
			buttons |= 1;
		else if (hi->usage == HID_USAGE2(HUP_BUTTON, 0x02) && d)
			buttons |= mt->sc_clickpad ? 1 : 2;
		else if (hi->usage == HID_USAGE2(HUP_BUTTON, 0x03) && d)
			buttons |= mt->sc_clickpad ? 1 : 4;
	}

	/*
	 * "In Hybrid mode, the number of contacts that can be reported
	 * in one report is less than the maximum number of contacts
	 * that the device supports. [...]
	 *
	 * "When a device delivers data in this manner, the Contact
	 * Count usage value in the first report should reflect the
	 * total number of contacts that are being delivered in the
	 * hybrid reports. The other serial reports should have a
	 * contact count of zero (0)."
	 */
	if (contactcount) {
		mt->sc_expected = contactcount;
		mt->sc_got = 0;
		for (i = 0; i < mt->sc_num_contacts; i++)
			mt->sc_contacts[i].seen = 0;
	}
	mt->sc_buttons = buttons;

	/*
	 * Walk through each input we know about and fetch its data from the
	 * report, storing it in a temporary contact.  Once we see our first
	 * usage again, we'll know we saw all usages being presented for that
	 * contact.
	 */
	memset(&hc, 0, sizeof(hc));
	for (i = 0; i < mt->sc_ninputs; i++) {
		hi = &mt->sc_inputs[i];
		if (IS_REPORT_LEVEL_USAGE(hi->usage))
			continue;
		if (open && hi->usage == firstu) {
			if (mt->sc_got < mt->sc_expected) {
				hidmt_contact(mt, &hc);
				mt->sc_got++;
			}
			memset(&hc, 0, sizeof(hc));
		}
		if (!open) {
			firstu = hi->usage;
			open = 1;
		}
		d = (int32_t)hid_get_udata(data, len, &hi->loc);
		switch (hi->usage) {
		case HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_X):
			hc.x = d;
			break;
		case HID_USAGE2(HUP_GENERIC_DESKTOP, HUG_Y):
			hc.y = d;
			break;
		case HID_USAGE2(HUP_DIGITIZERS, HUD_TIP_SWITCH):
			hc.tip = d;
			break;
		case HID_USAGE2(HUP_DIGITIZERS, HUD_CONFIDENCE):
			hc.confidence = d;
			break;
		case HID_USAGE2(HUP_DIGITIZERS, HUD_CONTACTID):
			hc.contactid = d;
			break;
		}
	}
	if (open && mt->sc_got < mt->sc_expected) {
		hidmt_contact(mt, &hc);
		mt->sc_got++;
	}

	if (mt->sc_got < mt->sc_expected)
		return;			/* the rest of the frame is in the next report */

	/* who is not in a whole frame has gone */
	if (mt->sc_expected)
		for (i = 0; i < mt->sc_num_contacts; i++)
			if (!mt->sc_contacts[i].seen)
				mt->sc_contacts[i].used = 0;
	mt->sc_expected = mt->sc_got = 0;
	hidmt_sync(mt);
}

void
hidmt_release(struct hidmt *mt)
{
	for (int s = 0; s < HIDMT_MAX_CONTACTS; s++)
		mt->sc_contacts[s].used = 0;
	mt->sc_buttons = 0;
	mt->sc_expected = mt->sc_got = 0;
	if (mt->dev != NULL)
		hidmt_sync(mt);
}
