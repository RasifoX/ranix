/* SPDX-License-Identifier: EUPL-1.2 */
/* win_x11_desk.c: monitors, clipboard, files dropped on a window */
#include "win_x11.h"
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

/* ---- monitors ------------------------------------------------------------------------------ */

static int hz_of(const XRRModeInfo *m) { return m && m->hTotal && m->vTotal ? (int)((double)m->dotClock * 1000 / m->hTotal / m->vTotal / (m->modeFlags & RR_DoubleScan ? 2 : 1) * (m->modeFlags & RR_Interlace ? 2 : 1) + 0.5) : 60000; }
static const XRRModeInfo *mode_of(const XRRScreenResources *r, RRMode id) { for (int i = 0; i < r->nmode; i++) if (r->modes[i].id == id) return &r->modes[i]; return NULL; }

int x_monitors(rx_monitor *o, int max)
{
	int n = 0;
	XRRScreenResources *r = randr_event >= 0 ? XRRGetScreenResourcesCurrent(dpy, root) : NULL;
	RROutput first = r ? XRRGetOutputPrimary(dpy, root) : None;
	for (int i = 0; r && i < r->noutput && n < max; i++) {
		XRROutputInfo *p = XRRGetOutputInfo(dpy, r, r->outputs[i]);
		XRRCrtcInfo *c = p && p->crtc ? XRRGetCrtcInfo(dpy, r, p->crtc) : NULL;
		if (c && c->mode && c->width) {
			rx_monitor *m = &o[n];
			memset(m, 0, sizeof *m);
			m->r = m->work = (rx_rect){ c->x, c->y, c->x + (int)c->width, c->y + (int)c->height };
			m->hz1000 = hz_of(mode_of(r, c->mode));
			m->mmw = (int)p->mm_width; m->mmh = (int)p->mm_height;
			m->depth = 32;
			m->primary = r->outputs[i] == first;
			snprintf(m->name, sizeof m->name, "%s", p->name);
			int same = 0;                           /* two that show the same picture count as one */
			for (int k = 0; k < n; k++) same |= !memcmp(&o[k].r, &m->r, sizeof m->r);
			if (!same) n++;
		}
		if (c) XRRFreeCrtcInfo(c);
		if (p) XRRFreeOutputInfo(p);
	}
	if (r) XRRFreeScreenResources(r);
	if (!n && max) {
		XWindowAttributes a;
		memset(o, 0, sizeof *o);
		if (XGetWindowAttributes(dpy, root, &a)) o->r = o->work = (rx_rect){ 0, 0, a.width, a.height };
		o->hz1000 = 60000; o->depth = 32; o->primary = 1;
		snprintf(o->name, sizeof o->name, "screen");
		n = 1;
	}
	int any = 0;
	for (int i = 0; i < n; i++) any |= o[i].primary;
	if (!any) o[0].primary = 1;
	/* what panels leave free: one rectangle for all monitors */
	unsigned char *p;
	unsigned long k = prop_get(root, atom[A_NET_WORKAREA], XA_CARDINAL, 32, &p), at = 0;
	if (k >= 4) {
		unsigned char *q;
		if (prop_get(root, atom[A_NET_CURRENT_DESKTOP], XA_CARDINAL, 32, &q)) at = (unsigned long)*(long *)q * 4;
		if (q) XFree(q);
		if (at + 4 > k) at = 0;
		const long *a = (long *)p + at;
		for (int i = 0; i < n; i++) {
			rx_rect w = { (int)a[0], (int)a[1], (int)(a[0] + a[2]), (int)(a[1] + a[3]) }, *m = &o[i].r;
			if (w.left < m->left) w.left = m->left;
			if (w.top < m->top) w.top = m->top;
			if (w.right > m->right) w.right = m->right;
			if (w.bottom > m->bottom) w.bottom = m->bottom;
			if (w.right > w.left && w.bottom > w.top) o[i].work = w;
		}
	}
	if (p) XFree(p);
	round_done();
	return n;
}

/* the output of that name, with its picture generator */
static int output_find(const char *name, XRRScreenResources **r, XRROutputInfo **o, XRRCrtcInfo **c)
{
	*r = randr_event >= 0 ? XRRGetScreenResourcesCurrent(dpy, root) : NULL;
	for (int i = 0; *r && i < (*r)->noutput; i++) {
		*o = XRRGetOutputInfo(dpy, *r, (*r)->outputs[i]);
		if (*o && (*o)->crtc && (!name || !strcmp((*o)->name, name)) && (*c = XRRGetCrtcInfo(dpy, *r, (*o)->crtc))) return 1;
		if (*o) XRRFreeOutputInfo(*o);
	}
	if (*r) XRRFreeScreenResources(*r);
	round_done();
	return 0;
}
static void output_free(XRRScreenResources *r, XRROutputInfo *o, XRRCrtcInfo *c) { XRRFreeCrtcInfo(c); XRRFreeOutputInfo(o); XRRFreeScreenResources(r); round_done(); }

int x_modes(const char *name, rx_mode *m, int max)
{
	XRRScreenResources *r;
	XRROutputInfo *o;
	XRRCrtcInfo *c;
	int n = 0;
	if (!output_find(name, &r, &o, &c)) return 0;
	for (int i = 0; i < o->nmode; i++) {
		const XRRModeInfo *k = mode_of(r, o->modes[i]);
		if (!k) continue;
		rx_mode v = { (int)k->width, (int)k->height, hz_of(k) };
		int same = 0;
		for (int j = 0; j < n && j < max; j++) same |= m[j].w == v.w && m[j].h == v.h && (m[j].hz1000 + 500) / 1000 == (v.hz1000 + 500) / 1000;
		if (!same) { if (n < max) m[n] = v; n++; }
	}
	output_free(r, o, c);
	return n;
}

/* what was there before the program changed it */
static struct { char name[32]; RRMode mode; int x, y; int set; } before[8];

int x_set_mode(const char *name, const rx_mode *m)
{
	XRRScreenResources *r;
	XRROutputInfo *o;
	XRRCrtcInfo *c;
	int k = -1, ok = 0;
	if (!output_find(name, &r, &o, &c)) return ENODEV;
	for (int i = 0; i < 8; i++) if (before[i].set && !strcmp(before[i].name, o->name)) k = i;
	RRMode want = None;
	if (!m) want = k >= 0 ? before[k].mode : c->mode;
	else {
		int best = 1 << 30;
		for (int i = 0; i < o->nmode; i++) {
			const XRRModeInfo *t = mode_of(r, o->modes[i]);
			int d = t ? abs(hz_of(t) - (m->hz1000 ? m->hz1000 : 1000000)) : 0;
			if (t && (int)t->width == m->w && (int)t->height == m->h && d < best) { best = d; want = t->id; }
		}
	}
	if (want) {
		if (m && k < 0) for (int i = 0; i < 8 && k < 0; i++) if (!before[i].set) { k = i; before[i].set = 1; before[i].mode = c->mode; snprintf(before[i].name, sizeof before[i].name, "%s", o->name); }
		ok = want == c->mode || XRRSetCrtcConfig(dpy, r, o->crtc, CurrentTime, c->x, c->y, want, c->rotation, c->outputs, c->noutput) == RRSetConfigSuccess;
		if (!m && k >= 0) before[k].set = 0;
	}
	output_free(r, o, c);
	XSync(dpy, False);
	round_done();
	return ok ? 0 : EINVAL;
}

int x_gamma(const char *name, uint16_t *rgb, int set)
{
	XRRScreenResources *r;
	XRROutputInfo *o;
	XRRCrtcInfo *c;
	int ok = 0;
	if (!output_find(name, &r, &o, &c)) return 0;
	int size = XRRGetCrtcGammaSize(dpy, o->crtc);
	XRRCrtcGamma *g = size > 1 ? (set ? XRRAllocGamma(size) : XRRGetCrtcGamma(dpy, o->crtc)) : NULL;
	if (g) {
		unsigned short *v[3] = { g->red, g->green, g->blue };
		for (int k = 0; k < 3; k++) {
			if (set) for (int i = 0; i < size; i++) v[k][i] = rgb[k * 256 + i * 255 / (size - 1)];
			else for (int i = 0; i < 256; i++) rgb[k * 256 + i] = v[k][i * (size - 1) / 255];
		}
		if (set) XRRSetCrtcGamma(dpy, o->crtc, g);
		XRRFreeGamma(g);
		ok = 1;
	}
	output_free(r, o, c);
	XFlush(dpy);
	return ok;
}

int x_dpi(void)
{
	/* what the desktop's settings say, not what the monitor claims about its size */
	unsigned char *p;
	int dpi = 96;
	if (prop_get(root, XA_RESOURCE_MANAGER, XA_STRING, 8, &p)) {
		const char *s = strstr((char *)p, "Xft.dpi:");
		if (s) { double v = strtod(s + 8, NULL); if (v >= 48 && v <= 960) dpi = (int)(v + 0.5); }
	}
	if (p) XFree(p);
	return dpi;
}

/* ---- clipboard ------------------------------------------------------------------------------------------ */

#define CHUNK 65536                             /* pieces a large text is sent in */

/* what others may ask us for */
static char *own_target[64];
static int nown;
static Time own_time;

/* requests user32 has not answered yet */
static struct ask { int used, serial; XSelectionRequestEvent r; } ask[16];
static int serial;
/* large data on its way out */
static struct out { struct out *next; Window w; Atom prop, type; uint8_t *d; size_t n, at; } *outs;
/* an answer we wait for */
static pthread_cond_t got = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t asking = PTHREAD_MUTEX_INITIALIZER;      /* one question at a time */
static struct { int state; Atom target; uint8_t *d; size_t n; int incr; } in;   /* state 0 idle, 1 asked, 2 done, 3 refused */

static void answer(const XSelectionRequestEvent *r, Atom prop)
{
	XEvent e = { .xselection = { .type = SelectionNotify, .requestor = r->requestor, .selection = r->selection, .target = r->target, .property = prop, .time = r->time } };
	XSendEvent(dpy, r->requestor, False, 0, &e);
}

int x_clip_own(uint64_t win, const char *const *t, int n)
{
	(void)win;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < nown; i++) free(own_target[i]);
	nown = 0;
	for (int i = 0; i < n && i < 64; i++) own_target[nown++] = strdup(t[i]);
	own_time = last_time;
	pthread_mutex_unlock(&lock);
	XSetSelectionOwner(dpy, atom[A_CLIPBOARD], n >= 0 ? helper : None, last_time ? last_time : CurrentTime);
	int ok = XGetSelectionOwner(dpy, atom[A_CLIPBOARD]) == (n >= 0 ? helper : None);
	round_done();
	return ok;
}

static void send_data(const XSelectionRequestEvent *r, Atom prop, Atom type, const void *d, size_t n)
{
	size_t most = (size_t)XMaxRequestSize(dpy) * 4 - 256;
	if (most > 262144) most = 262144;
	if (n <= most) { XChangeProperty(dpy, r->requestor, prop, type, 8, PropModeReplace, d, (int)n); answer(r, prop); return; }
	/* in pieces: the other side deletes the property when it wants the next */
	struct out *o = calloc(1, sizeof *o);
	long size = (long)n;
	if (!o || !(o->d = malloc(n))) { free(o); answer(r, None); return; }
	memcpy(o->d, d, n);
	o->n = n; o->w = r->requestor; o->prop = prop; o->type = type;
	pthread_mutex_lock(&lock);
	o->next = outs;
	outs = o;
	pthread_mutex_unlock(&lock);
	XSelectInput(dpy, r->requestor, PropertyChangeMask);
	XChangeProperty(dpy, r->requestor, prop, atom[A_INCR], 32, PropModeReplace, (unsigned char *)&size, 1);
	answer(r, prop);
}

void x_clip_reply(int request, const void *d, uint64_t n)
{
	XSelectionRequestEvent r;
	int have = 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 16; i++) if (ask[i].used && ask[i].serial == request) { r = ask[i].r; ask[i].used = 0; have = 1; }
	pthread_mutex_unlock(&lock);
	if (!have) return;
	if (!d) answer(&r, None); else send_data(&r, r.property ? r.property : r.target, r.target, d, n);
	XFlush(dpy);
}

/* a question to the owner; the answer comes in through the input thread */
static int question(const char *target)
{
	struct timespec t;
	Atom a = XInternAtom(dpy, target, False);
	pthread_mutex_lock(&lock);
	free(in.d);
	memset(&in, 0, sizeof in);
	in.state = 1;
	in.target = a;
	pthread_mutex_unlock(&lock);
	XConvertSelection(dpy, atom[A_CLIPBOARD], a, atom[A_RANIX_CLIP], helper, last_time ? last_time : CurrentTime);
	XFlush(dpy);
	round_done();
	pthread_mutex_lock(&lock);
	size_t seen = 0;
	/* a second without anything new: the owner is gone or does not care */
	do {
		seen = in.n;
		clock_gettime(CLOCK_REALTIME, &t);
		t.tv_sec += 1;
		while (in.state == 1 && in.n == seen && pthread_cond_timedwait(&got, &lock, &t) != ETIMEDOUT) ;
	} while (in.state == 1 && in.n != seen);
	int ok = in.state == 2;
	in.state = 0;
	pthread_mutex_unlock(&lock);
	return ok;
}

int x_clip_targets(char *buf, int size)
{
	int n = 0;
	pthread_mutex_lock(&asking);
	Window o = XGetSelectionOwner(dpy, atom[A_CLIPBOARD]);
	round_done();
	if (o && o != helper && question("TARGETS")) {
		const long *a = (long *)in.d;
		for (size_t i = 0; i < in.n / sizeof(long); i++) {
			char *s = XGetAtomName(dpy, (Atom)a[i]);
			if (s) { int k = (int)strlen(s); if (n + k + 1 < size) { memcpy(buf + n, s, (size_t)k); buf[n + k] = '\n'; n += k + 1; } XFree(s); }
		}
		round_done();
	}
	if (size) buf[n < size ? n : size - 1] = 0;
	pthread_mutex_unlock(&asking);
	return n;
}

int64_t x_clip_get(const char *target, void **data)
{
	int64_t n = -1;
	*data = NULL;
	pthread_mutex_lock(&asking);
	if (question(target)) { n = (int64_t)in.n; *data = in.d; in.d = NULL; if (!*data) *data = calloc(1, 1); }
	pthread_mutex_unlock(&asking);
	return n;
}

/* what is in our property now, added to what we have; returns its length */
static size_t take(int append)
{
	Atom t;
	int f;
	unsigned long n = 0, left;
	unsigned char *p = NULL;
	if (XGetWindowProperty(dpy, helper, atom[A_RANIX_CLIP], 0, 0x1fffffff, True, AnyPropertyType, &t, &f, &n, &left, &p) != Success || !p) return 0;
	if (t == atom[A_INCR]) { in.incr = 1; XFree(p); return 0; }
	size_t k = n * (f == 32 ? sizeof(long) : (size_t)f / 8);
	uint8_t *d = realloc(append ? in.d : NULL, in.n * !!append + k + 4);
	if (d) { if (!append) in.n = 0; memcpy(d + in.n, p, k); in.n += k; memset(d + in.n, 0, 4); in.d = d; }
	XFree(p);
	return k;
}

int clip_event(XEvent *x, rx_event *e)
{
	if (x->type == SelectionRequest) {
		XSelectionRequestEvent *r = &x->xselectionrequest;
		Atom p = r->property ? r->property : r->target;
		if (r->selection != atom[A_CLIPBOARD]) { answer(r, None); return 1; }
		if (r->target == atom[A_TARGETS]) {
			long t[66];
			int n = 0;
			t[n++] = (long)atom[A_TARGETS];
			t[n++] = (long)atom[A_TIMESTAMP];
			pthread_mutex_lock(&lock);
			for (int i = 0; i < nown; i++) t[n++] = (long)XInternAtom(dpy, own_target[i], False);
			pthread_mutex_unlock(&lock);
			XChangeProperty(dpy, r->requestor, p, XA_ATOM, 32, PropModeReplace, (unsigned char *)t, n);
			answer(r, p);
			return 1;
		}
		if (r->target == atom[A_TIMESTAMP]) { long t = (long)own_time; XChangeProperty(dpy, r->requestor, p, XA_INTEGER, 32, PropModeReplace, (unsigned char *)&t, 1); answer(r, p); return 1; }
		pthread_mutex_lock(&lock);
		int k = -1;
		for (int i = 0; i < 16 && k < 0; i++) if (!ask[i].used) k = i;
		if (k >= 0) { ask[k] = (struct ask){ 1, ++serial, *r }; e->a = serial; }
		pthread_mutex_unlock(&lock);
		if (k < 0) { answer(r, None); return 1; }
		char *s = XGetAtomName(dpy, r->target);
		e->type = RXE_CLIPASK;
		e->text = strdup(s ? s : "");
		if (s) XFree(s);
		return 1;
	}
	if (x->type == SelectionClear && x->xselectionclear.window == helper) { if (xfixes_event < 0) e->type = RXE_CLIPLOST; return 1; }
	if (x->type == xfixes_event + XFixesSelectionNotify) {
		const XFixesSelectionNotifyEvent *s = (XFixesSelectionNotifyEvent *)x;
		if (s->selection == atom[A_CLIPBOARD] && s->owner != helper) e->type = RXE_CLIPLOST;
		return 1;
	}
	if (x->type == SelectionNotify && x->xselection.requestor == helper) {
		if (x->xselection.selection != atom[A_CLIPBOARD]) return 0;
		pthread_mutex_lock(&lock);
		if (in.state == 1 && x->xselection.target == in.target) {
			if (!x->xselection.property) in.state = 3; else { take(0); if (!in.incr) in.state = 2; }
			pthread_cond_broadcast(&got);
		}
		pthread_mutex_unlock(&lock);
		return 1;
	}
	if (x->type == PropertyNotify && x->xproperty.window == helper) {
		pthread_mutex_lock(&lock);
		if (x->xproperty.atom == atom[A_RANIX_CLIP] && x->xproperty.state == PropertyNewValue && in.state == 1 && in.incr) {
			if (!take(1)) in.state = 2;             /* an empty piece is the end */
			pthread_cond_broadcast(&got);
		}
		pthread_mutex_unlock(&lock);
		return 1;
	}
	if (x->type == PropertyNotify && x->xproperty.state == PropertyDelete) {
		int ours = 0;
		pthread_mutex_lock(&lock);
		for (struct out **p = &outs; *p; p = &(*p)->next) {
			struct out *o = *p;
			if (o->w != x->xproperty.window || o->prop != x->xproperty.atom) continue;
			size_t k = o->n - o->at > CHUNK ? CHUNK : o->n - o->at;
			ours = 1;
			XChangeProperty(dpy, o->w, o->prop, o->type, 8, PropModeReplace, o->d + o->at, (int)k);
			o->at += k;
			if (!k) { *p = o->next; free(o->d); free(o); }
			break;
		}
		pthread_mutex_unlock(&lock);
		return ours;
	}
	return 0;
}

/* ---- files dropped on a window ---------------------------------------------------------------------------------- */

static struct { Window from, to; int version, files, x, y; } drag;

static void to_window(Window w, int type, long a, long b, long c, long d, long e)
{
	XEvent ev = { .xclient = { .type = ClientMessage, .window = w, .message_type = atom[type], .format = 32, .data.l = { a, b, c, d, e } } };
	XSendEvent(dpy, w, False, 0, &ev);
}

int drop_event(XClientMessageEvent *m, rx_event *e)
{
	if (m->message_type == atom[A_XdndEnter]) {
		drag.from = (Window)m->data.l[0];
		drag.to = m->window;
		drag.version = (int)(m->data.l[1] >> 24);
		drag.files = 0;
		if (m->data.l[1] & 1) {
			unsigned char *p;
			unsigned long n = prop_get(drag.from, atom[A_XdndTypeList], XA_ATOM, 32, &p);
			for (unsigned long i = 0; i < n; i++) drag.files |= ((Atom *)p)[i] == atom[A_TEXT_URI_LIST];
			if (p) XFree(p);
		} else for (int i = 2; i < 5; i++) drag.files |= (Atom)m->data.l[i] == atom[A_TEXT_URI_LIST];
		return 0;
	}
	if (m->message_type == atom[A_XdndPosition]) {
		drag.x = (int)(m->data.l[2] >> 16);
		drag.y = (int)(m->data.l[2] & 0xffff);
		to_window(drag.from, A_XdndStatus, (long)m->window, drag.files, 0, 0, drag.files ? (long)atom[A_XdndActionCopy] : 0);
		if (!drag.files) return 0;
		e->type = RXE_DRAGOVER;
		e->x = drag.x;
		e->y = drag.y;
		return 1;
	}
	if (m->message_type == atom[A_XdndLeave]) { e->type = RXE_DRAGLEAVE; return 1; }
	if (m->message_type == atom[A_XdndDrop]) {
		Atom t;
		int f, ok = 0;
		unsigned long n = 0, left;
		unsigned char *p = NULL;
		XEvent x;
		if (drag.files) {
			XConvertSelection(dpy, atom[A_XdndSelection], atom[A_TEXT_URI_LIST], atom[A_XdndSelection], m->window, (Time)m->data.l[2]);
			XFlush(dpy);
			for (int i = 0; i < 200 && !ok; i++) { if (XCheckTypedWindowEvent(dpy, m->window, SelectionNotify, &x)) ok = x.xselection.property != None; else nanosleep(&(struct timespec){ 0, 5000000 }, NULL); }
		}
		if (ok && XGetWindowProperty(dpy, m->window, atom[A_XdndSelection], 0, 0x1fffff, True, AnyPropertyType, &t, &f, &n, &left, &p) == Success && p) {
			e->type = RXE_DROP;
			e->x = drag.x;
			e->y = drag.y;
			e->text = malloc(n + 1);
			if (e->text) { memcpy(e->text, p, n); e->text[n] = 0; }
		}
		if (p) XFree(p);
		to_window(drag.from, A_XdndFinished, (long)m->window, ok, ok ? (long)atom[A_XdndActionCopy] : 0, 0, 0);
		return e->type == RXE_DROP;
	}
	return 0;
}

void desk_init(void) { if (xfixes_event >= 0) XFixesSelectSelectionInput(dpy, root, atom[A_CLIPBOARD], XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask | XFixesSelectionClientCloseNotifyMask); }

/* a changed resolution goes back when the program ends */
void desk_close(void) { for (int i = 0; i < 8; i++) if (before[i].set) x_set_mode(before[i].name, NULL); }
