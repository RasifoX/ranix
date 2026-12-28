/* SPDX-License-Identifier: EUPL-1.2 */
/* win_x11_input.c: keyboard, layouts, raw mouse, cursors, grabs, input methods */
#include "win_x11.h"
#include <X11/Xcursor/Xcursor.h>
#include <X11/extensions/XInput2.h>
#include <X11/keysym.h>
#include <locale.h>
#include <stdio.h>
#include <time.h>
#include <xkbcommon/xkbcommon.h>

/* ---- keys: the name XKB gives a key says where it is, whatever number the server uses ------------------------ */

static const struct { char name[5]; uint8_t code; } key_name[] = {
	{ "ESC", 1 }, { "AE01", 2 }, { "AE02", 3 }, { "AE03", 4 }, { "AE04", 5 }, { "AE05", 6 }, { "AE06", 7 }, { "AE07", 8 }, { "AE08", 9 }, { "AE09", 10 }, { "AE10", 11 }, { "AE11", 12 },
	{ "AE12", 13 }, { "BKSP", 14 }, { "TAB", 15 }, { "AD01", 16 }, { "AD02", 17 }, { "AD03", 18 }, { "AD04", 19 }, { "AD05", 20 }, { "AD06", 21 }, { "AD07", 22 }, { "AD08", 23 },
	{ "AD09", 24 }, { "AD10", 25 }, { "AD11", 26 }, { "AD12", 27 }, { "RTRN", 28 }, { "LCTL", 29 }, { "AC01", 30 }, { "AC02", 31 }, { "AC03", 32 }, { "AC04", 33 }, { "AC05", 34 },
	{ "AC06", 35 }, { "AC07", 36 }, { "AC08", 37 }, { "AC09", 38 }, { "AC10", 39 }, { "AC11", 40 }, { "TLDE", 41 }, { "LFSH", 42 }, { "BKSL", 43 }, { "AC12", 43 }, { "AB01", 44 },
	{ "AB02", 45 }, { "AB03", 46 }, { "AB04", 47 }, { "AB05", 48 }, { "AB06", 49 }, { "AB07", 50 }, { "AB08", 51 }, { "AB09", 52 }, { "AB10", 53 }, { "RTSH", 54 }, { "KPMU", 55 },
	{ "LALT", 56 }, { "SPCE", 57 }, { "CAPS", 58 }, { "FK01", 59 }, { "FK02", 60 }, { "FK03", 61 }, { "FK04", 62 }, { "FK05", 63 }, { "FK06", 64 }, { "FK07", 65 }, { "FK08", 66 },
	{ "FK09", 67 }, { "FK10", 68 }, { "NMLK", 69 }, { "SCLK", 70 }, { "KP7", 71 }, { "KP8", 72 }, { "KP9", 73 }, { "KPSU", 74 }, { "KP4", 75 }, { "KP5", 76 }, { "KP6", 77 },
	{ "KPAD", 78 }, { "KP1", 79 }, { "KP2", 80 }, { "KP3", 81 }, { "KP0", 82 }, { "KPDL", 83 }, { "LSGT", 86 }, { "FK11", 87 }, { "FK12", 88 }, { "AB11", 89 }, { "KATA", 90 },
	{ "HIRA", 91 }, { "HENK", 92 }, { "HKTG", 93 }, { "MUHE", 94 }, { "KPEN", 96 }, { "RCTL", 97 }, { "KPDV", 98 }, { "PRSC", 99 }, { "RALT", 100 }, { "ALGR", 100 }, { "LNFD", 101 },
	{ "HOME", 102 }, { "UP", 103 }, { "PGUP", 104 }, { "LEFT", 105 }, { "RGHT", 106 }, { "END", 107 }, { "DOWN", 108 }, { "PGDN", 109 }, { "INS", 110 }, { "DELE", 111 }, { "MUTE", 113 },
	{ "VOL-", 114 }, { "VOL+", 115 }, { "POWR", 116 }, { "KPEQ", 117 }, { "PAUS", 119 }, { "KPPT", 121 }, { "HNGL", 122 }, { "HJCV", 123 }, { "AE13", 124 }, { "LWIN", 125 },
	{ "LMTA", 125 }, { "RWIN", 126 }, { "RMTA", 126 }, { "COMP", 127 }, { "MENU", 127 }, { "FK13", 183 }, { "FK14", 184 }, { "FK15", 185 }, { "FK16", 186 }, { "FK17", 187 }, { "FK18", 188 },
	{ "FK19", 189 }, { "FK20", 190 }, { "FK21", 191 }, { "FK22", 192 }, { "FK23", 193 }, { "FK24", 194 },
};
static uint8_t code_of[256];

void keys_init(void)
{
	uint8_t t[256] = { 0 };
	XkbDescPtr k = XkbGetMap(dpy, 0, XkbUseCoreKbd);
	for (int i = 8; i < 256; i++) t[i] = (uint8_t)(i - 8);
	if (k && XkbGetNames(dpy, XkbKeyNamesMask, k) == Success && k->names && k->names->keys)
		for (int i = k->min_key_code; i <= k->max_key_code && i < 256; i++) {
			char n[5] = { 0 };
			memcpy(n, k->names->keys[i].name, 4);
			for (size_t j = 0; j < sizeof key_name / sizeof *key_name; j++) if (!strcmp(n, key_name[j].name)) { t[i] = key_name[j].code; break; }
		}
	round_done();
	if (k) XkbFreeKeyboard(k, 0, True);
	memcpy(code_of, t, sizeof code_of);
	static int once;
	if (!once) {
		int op, er, mj = XkbMajorVersion, mn = XkbMinorVersion;
		Bool ok;
		once = 1;
		if (!XkbQueryExtension(dpy, &op, &xkb_event, &er, &mj, &mn)) xkb_event = -1;
		XkbSetDetectableAutoRepeat(dpy, True, &ok);     /* a repeated key has no release in between */
		XkbSelectEvents(dpy, XkbUseCoreKbd, XkbNewKeyboardNotifyMask | XkbMapNotifyMask, XkbNewKeyboardNotifyMask | XkbMapNotifyMask);
		XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbStateNotify, XkbGroupStateMask, XkbGroupStateMask);
	}
}
int key_of(int keycode) { return code_of[keycode & 255]; }

int key_group(void) { XkbStateRec s; int ok = XkbGetState(dpy, XkbUseCoreKbd, &s) == Success; round_done(); return ok ? s.group : 0; }

/* dead keys and the character they show alone */
static const struct { uint16_t sym, ch; } dead[] = {
	{ XK_dead_grave, '`' }, { XK_dead_acute, 0xb4 }, { XK_dead_circumflex, '^' }, { XK_dead_tilde, '~' }, { XK_dead_macron, 0xaf }, { XK_dead_breve, 0x2d8 }, { XK_dead_abovedot, 0x2d9 },
	{ XK_dead_diaeresis, 0xa8 }, { XK_dead_abovering, 0x2da }, { XK_dead_doubleacute, 0x2dd }, { XK_dead_caron, 0x2c7 }, { XK_dead_cedilla, 0xb8 }, { XK_dead_ogonek, 0x2db }, { XK_dead_iota, 0x37a },
	{ XK_dead_stroke, '/' }, { XK_dead_belowdot, '.' }, { XK_dead_hook, 0x309 }, { XK_dead_horn, 0x31b },
};
static uint32_t char_of(KeySym s)
{
	if (s == NoSymbol) return 0;
	for (size_t i = 0; i < sizeof dead / sizeof *dead; i++) if (dead[i].sym == s) return dead[i].ch | RXK_DEAD;
	return xkb_keysym_to_utf32((xkb_keysym_t)s);
}

int x_keymap(rx_keymap *m, int group)
{
	memset(m, 0, sizeof *m);
	XkbDescPtr k = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
	if (!k) return 0;
	XkbGetControls(dpy, XkbGroupsWrapMask, k);
	m->groups = k->ctrls && k->ctrls->num_groups ? k->ctrls->num_groups : 1;
	m->group = (uint32_t)(group < 0 ? key_group() : group);
	unsigned alt = XkbKeysymToModifiers(dpy, XK_ISO_Level3_Shift), num = XkbKeysymToModifiers(dpy, XK_Num_Lock);
	if (!alt) alt = XkbKeysymToModifiers(dpy, XK_Mode_switch);
	for (int kc = k->min_key_code; kc <= k->max_key_code && kc < 256; kc++) {
		int c = code_of[kc];
		if (!c) continue;
		for (unsigned v = 0; v < 16; v++) {
			unsigned mods = (v & RXK_SHIFT ? ShiftMask : 0) | (v & RXK_ALTGR ? alt : 0) | (v & RXK_CAPS ? LockMask : 0) | (v & RXK_NUM ? num : 0), used = 0;
			KeySym s = NoSymbol, lower, upper;
			if (v & RXK_ALTGR && !alt) continue;
			if (!XkbTranslateKeyCode(k, (KeyCode)kc, XkbBuildCoreState(mods, m->group), &used, &s)) continue;
			/* a level the key does not have repeats the one below: Windows says there is nothing */
			if (v & RXK_ALTGR && !(used & alt)) continue;
			if (v & RXK_CAPS && !(used & LockMask)) { XConvertCase(s, &lower, &upper); s = upper; }
			m->ch[c][v] = char_of(s);
		}
	}
	XkbFreeKeyboard(k, 0, True);
	unsigned char *p;
	unsigned long n = prop_get(root, XInternAtom(dpy, "_XKB_RULES_NAMES", False), XA_STRING, 8, &p);
	if (n) {
		/* rules, model, layouts, variants, options, each ended with 0 */
		const char *part[5] = { "", "", "", "", "" }, *s = (char *)p;
		for (int i = 0; i < 5 && s < (char *)p + n; i++) { part[i] = s; s += strlen(s) + 1; }
		char l[2][16] = { "", "" };
		for (int j = 0; j < 2; j++) {
			const char *q = part[2 + j];
			for (uint32_t g = m->group; g && q; g--) { q = strchr(q, ','); if (q) q++; }
			for (int i = 0; q && q[i] && q[i] != ',' && i < 15; i++) l[j][i] = q[i];
		}
		snprintf(m->layout, sizeof m->layout, l[1][0] ? "%s(%s)" : "%s", l[0][0] ? l[0] : "us", l[1]);
	} else strcpy(m->layout, "us");
	if (p) XFree(p);
	round_done();
	return 1;
}

void x_leds(uint32_t *v)
{
	XkbStateRec s;
	unsigned led = 0, num = XkbKeysymToModifiers(dpy, XK_Num_Lock);
	*v = 0;
	if (XkbGetState(dpy, XkbUseCoreKbd, &s) == Success) *v = (s.locked_mods & LockMask ? 1u : 0) | (s.locked_mods & num ? 2u : 0);
	if (XkbGetIndicatorState(dpy, XkbUseCoreKbd, &led) == Success && led & 4) *v |= 4;
	round_done();
}

/* ---- the mouse as it is, without acceleration ---------------------------------------------------------------------- */

static struct { int id, absolute, have; double range[2], last[2], rest[2]; } dev[32];

static int device(int id)
{
	int i = 0;
	while (i < 31 && dev[i].id && dev[i].id != id) i++;
	if (dev[i].id == id) return i;
	int n = 0;
	XIDeviceInfo *d = XIQueryDevice(dpy, id, &n);
	memset(&dev[i], 0, sizeof dev[i]);
	dev[i].id = id;
	for (int k = 0; d && k < d->num_classes; k++) if (d->classes[k]->type == XIValuatorClass) {
		const XIValuatorClassInfo *v = (XIValuatorClassInfo *)d->classes[k];
		if (v->number > 1) continue;
		dev[i].absolute |= v->mode == XIModeAbsolute;
		dev[i].range[v->number] = v->max > v->min ? v->max - v->min : 1;
	}
	if (d) XIFreeDeviceInfo(d);
	return i;
}

void raw_event(XGenericEventCookie *c, rx_event *e)
{
	const XIRawEvent *r = c->data;
	if (c->evtype == XI_RawMotion) {
		int k = device(r->sourceid), at = 0, any = 0;
		double v[2] = { 0, 0 };
		int have[2] = { 0, 0 };
		for (int i = 0; i < r->valuators.mask_len * 8 && i < 2; i++) if (XIMaskIsSet(r->valuators.mask, i)) { v[i] = r->raw_values[at++]; have[i] = any = 1; }
		if (!any) return;
		if (dev[k].absolute) {
			/* a tablet, or the mouse of a virtual machine: what changed, in pixels */
			int size[2] = { DisplayWidth(dpy, DefaultScreen(dpy)), DisplayHeight(dpy, DefaultScreen(dpy)) };
			for (int i = 0; i < 2; i++) {
				double now = have[i] ? v[i] * size[i] / dev[k].range[i] : dev[k].last[i];
				v[i] = dev[k].have ? now - dev[k].last[i] : 0;
				dev[k].last[i] = now;
			}
			dev[k].have = 1;
		}
		int out[2];
		for (int i = 0; i < 2; i++) { dev[k].rest[i] += v[i]; out[i] = (int)dev[k].rest[i]; dev[k].rest[i] -= out[i]; }
		if (!out[0] && !out[1]) return;
		e->type = RXE_RAWMOTION;
		e->x = out[0];
		e->y = out[1];
	} else if (c->evtype == XI_RawButtonPress || c->evtype == XI_RawButtonRelease) {
		static const uint8_t which[10] = { 0, 1, 3, 2, 0, 0, 0, 0, 4, 5 };
		int b = r->detail;
		if (b >= 4 && b <= 7) {
			if (c->evtype == XI_RawButtonRelease) return;
			e->type = RXE_RAWWHEEL;
			e->a = b == 4 || b == 7 ? 120 : -120;
			e->b = b >= 6;
		} else if (b > 0 && b < 10 && which[b]) { e->type = RXE_RAWBUTTON; e->a = which[b]; e->b = c->evtype == XI_RawButtonPress; }
	}
}

void x_raw_input(int on)
{
	unsigned char m[XIMaskLen(XI_LASTEVENT)] = { 0 };
	XIEventMask em = { XIAllMasterDevices, sizeof m, m };
	if (xi_opcode < 0) return;
	if (on) { XISetMask(m, XI_RawMotion); XISetMask(m, XI_RawButtonPress); XISetMask(m, XI_RawButtonRelease); }
	XISelectEvents(dpy, root, &em, 1);
	XFlush(dpy);
}

/* ---- cursors ---------------------------------------------------------------------------------------------------------------- */

uint64_t x_cursor(const uint32_t *argb, int w, int h, int hx, int hy)
{
	XcursorImage *i = XcursorImageCreate(w, h);
	if (!i) return 0;
	i->xhot = (XcursorDim)(hx < 0 ? 0 : hx >= w ? w - 1 : hx);
	i->yhot = (XcursorDim)(hy < 0 ? 0 : hy >= h ? h - 1 : hy);
	memcpy(i->pixels, argb, (size_t)w * h * 4);
	Cursor c = XcursorImageLoadCursor(dpy, i);
	XcursorImageDestroy(i);
	round_done();
	return c;
}
uint64_t x_cursor_named(const char *name) { Cursor c = XcursorLibraryLoadCursor(dpy, name); round_done(); return c; }
void x_cursor_free(uint64_t c) { if (c) XFreeCursor(dpy, (Cursor)c); }
void x_cursor_set(uint64_t win, uint64_t cursor)
{
	static Cursor none;
	if (!cursor && !none) { uint32_t zero = 0; none = (Cursor)x_cursor(&zero, 1, 1, 0, 0); }
	XDefineCursor(dpy, ((struct win *)win)->id, cursor ? (Cursor)cursor : none);
	XFlush(dpy);
}

void x_pointer(int *x, int *y, uint32_t *buttons)
{
	Window r, c;
	int wx, wy;
	unsigned m = 0;
	*x = *y = 0;
	XQueryPointer(dpy, root, &r, &c, x, y, &wx, &wy, &m);
	round_done();
	if (buttons) *buttons = (m & Button1Mask ? 1u : 0) | (m & Button3Mask ? 2u : 0) | (m & Button2Mask ? 4u : 0);
}
void x_warp(int x, int y) { XWarpPointer(dpy, None, root, 0, 0, 0, 0, x, y); XFlush(dpy); }

static Window fence;                    /* the pointer cannot leave it */
int x_grab(uint64_t win, const rx_rect *r)
{
	struct win *w = (struct win *)win;
	if (r) {
		int cw = r->right - r->left > 0 ? r->right - r->left : 1, ch = r->bottom - r->top > 0 ? r->bottom - r->top : 1;
		if (!fence) { XSetWindowAttributes a = { .override_redirect = True }; fence = XCreateWindow(dpy, root, r->left, r->top, (unsigned)cw, (unsigned)ch, 0, 0, InputOnly, CopyFromParent, CWOverrideRedirect, &a); }
		XMoveResizeWindow(dpy, fence, r->left, r->top, (unsigned)cw, (unsigned)ch);
		XLowerWindow(dpy, fence);
		XMapWindow(dpy, fence);
	}
	int e = GrabNotViewable;
	for (int i = 0; i < 10 && e != GrabSuccess; i++) {
		/* a window just shown may not be there yet, a menu of the desktop may still hold the pointer */
		if (i) nanosleep(&(struct timespec){ 0, 5000000 }, NULL);
		e = XGrabPointer(dpy, w->id, True, ButtonPressMask | ButtonReleaseMask | PointerMotionMask | EnterWindowMask | LeaveWindowMask, GrabModeAsync, GrabModeAsync, r ? fence : None, None, CurrentTime);
		round_done();
	}
	if (!r && fence) XUnmapWindow(dpy, fence);
	XFlush(dpy);
	return e == GrabSuccess;
}
void x_ungrab(void) { XUngrabPointer(dpy, CurrentTime); if (fence) XUnmapWindow(dpy, fence); XFlush(dpy); }

/* ---- input methods -------------------------------------------------------------------------------------------------------------- */

static XIM im;

void im_open(void)
{
	/* only when the user runs one: without it our own dead keys do */
	const char *m = getenv("XMODIFIERS"), *n = m ? strstr(m, "@im=") : NULL;
	if (!n || !n[4] || !strcmp(n + 4, "none")) return;
	if (!setlocale(LC_CTYPE, "") || !XSupportsLocale() || !XSetLocaleModifiers("")) return;
	im = XOpenIM(dpy, NULL, NULL, NULL);
}

XIC im_context(struct win *w)
{
	if (!w->ic && im) {
		w->ic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow, w->id, XNFocusWindow, w->id, NULL);
		round_done();
	}
	return w->ic;
}

void x_text_input(uint64_t win, int on, const rx_rect *caret)
{
	struct win *w = (struct win *)win;
	if (!im) return;
	XIC ic = im_context(w);
	if (!ic) return;
	if (on) {
		if (caret) {
			XPoint p = { (short)caret->left, (short)caret->bottom };
			XVaNestedList l = XVaCreateNestedList(0, XNSpotLocation, &p, NULL);
			XSetICValues(ic, XNPreeditAttributes, l, NULL);
			XFree(l);
		}
		XSetICFocus(ic);
	} else XUnsetICFocus(ic);
	XFlush(dpy);
}
