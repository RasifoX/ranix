/* SPDX-License-Identifier: EUPL-1.2 */
/* fakehost.cpp: see fakehost.h */
#include "fakehost.h"
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <vector>
#include <xcb/xcb.h>

int fake_failed;

namespace {

struct Window { int width, height; xcb_window_t xid; UINT32 serial; bool alive; };
struct Dc { int window; void *bits; int width, height, bpp; bool topdown, alive; };

std::mutex lock;
std::vector<Window> windows(1);
std::vector<Dc> dcs(1);
xcb_connection_t *x;
xcb_screen_t *screen;
UINT32 serials;
thread_local DWORD error;

bool connected()
{
	static bool tried;
	if (!tried) {
		tried = true;
		x = xcb_connect(NULL, NULL);
		if (xcb_connection_has_error(x)) { xcb_disconnect(x); x = NULL; }
		else screen = xcb_setup_roots_iterator(xcb_get_setup(x)).data;
	}
	return x;
}

void make_native(Window *w)
{
	w->serial = ++serials;
	if (!connected()) return;
	w->xid = xcb_generate_id(x);
	uint32_t values[] = { screen->black_pixel, 1 /* override redirect: no window manager in the way */ };
	xcb_create_window(x, XCB_COPY_FROM_PARENT, w->xid, screen->root, 0, 0, w->width, w->height, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
		XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, values);
	xcb_map_window(x, w->xid);
	free(xcb_get_input_focus_reply(x, xcb_get_input_focus(x), NULL));
}

Window *window_of(HWND h)
{
	size_t i = (size_t)h;
	return i && i < windows.size() && windows[i].alive ? &windows[i] : NULL;
}

BOOL WINAPI query(HWND h, RXG_SURFACE *s)
{
	std::lock_guard<std::mutex> hold(lock);
	Window *w = window_of(h);
	s->platform = connected() ? RXG_X11 : RXG_NONE;
	s->name[0] = 0;
	if (!h) return TRUE;
	if (!w || !w->serial) return FALSE;
	s->window = w->xid;
	s->width = w->width;
	s->height = w->height;
	s->visual = x ? screen->root_visual : 0;
	s->depth = x ? screen->root_depth : 0;
	s->serial = w->serial;
	return TRUE;
}

BOOL WINAPI acquire(HWND h, UINT32, RXG_SURFACE *s)
{
	{
		std::lock_guard<std::mutex> hold(lock);
		Window *w = window_of(h);
		if (!w) return FALSE;
		if (!w->serial) make_native(w);
	}
	return query(h, s);
}

void WINAPI release(HWND) {}
void WINAPI set_error(DWORD e) { error = e; }
HWND WINAPI window_from_dc(HDC dc) { size_t i = (size_t)dc; return i && i < dcs.size() && dcs[i].alive ? (HWND)(size_t)dcs[i].window : NULL; }
BOOL WINAPI is_window(HWND h) { return window_of(h) != NULL; }
HDC WINAPI compatible_dc(HDC) { dcs.push_back({ 0, NULL, 1, 1, 1, false, true }); return (HDC)(dcs.size() - 1); }
BOOL WINAPI delete_dc(HDC dc) { dcs[(size_t)dc].alive = false; return TRUE; }

BOOL WINAPI bitmap_of(HDC dc, void **bits, INT32 *width, INT32 *height, INT32 *stride, INT32 *bpp)
{
	const Dc &d = dcs[(size_t)dc];
	if (!d.bits) return FALSE;
	int row = (d.width * d.bpp / 8 + 3) & ~3;
	*width = d.width;
	*height = d.height;
	*bpp = d.bpp;
	*stride = d.topdown ? -row : row;
	*bits = (char *)d.bits + (d.topdown ? row * (d.height - 1) : 0);
	return TRUE;
}

}

const RXG_HOST *fake_host()
{
	static const RXG_HOST h = { sizeof h, RXG_VERSION, set_error, acquire, query, release, window_from_dc, is_window, compatible_dc, delete_dc, bitmap_of };
	return &h;
}

HWND fake_window(int width, int height)
{
	std::lock_guard<std::mutex> hold(lock);
	windows.push_back({ width, height, 0, 0, true });
	return (HWND)(windows.size() - 1);
}

void fake_resize(HWND h, int width, int height)
{
	std::lock_guard<std::mutex> hold(lock);
	Window *w = window_of(h);
	w->width = width;
	w->height = height;
	if (!w->xid) return;
	uint32_t v[] = { (uint32_t)width, (uint32_t)height };
	xcb_configure_window(x, w->xid, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
	free(xcb_get_input_focus_reply(x, xcb_get_input_focus(x), NULL));
}

void fake_renew(HWND h)
{
	std::lock_guard<std::mutex> hold(lock);
	Window *w = window_of(h);
	if (w->xid) xcb_destroy_window(x, w->xid);
	w->xid = 0;
	make_native(w);
}

void fake_destroy(HWND h)
{
	std::lock_guard<std::mutex> hold(lock);
	Window *w = window_of(h);
	if (w->xid) { xcb_destroy_window(x, w->xid); free(xcb_get_input_focus_reply(x, xcb_get_input_focus(x), NULL)); }
	w->alive = false;
	for (Dc &d : dcs) if (d.window == (int)(size_t)h) d.alive = false;
}

HDC fake_dc(HWND h) { dcs.push_back({ (int)(size_t)h, NULL, 0, 0, 0, false, true }); return (HDC)(dcs.size() - 1); }
HDC fake_bitmap_dc(void *bits, int width, int height, int bpp, bool topdown) { dcs.push_back({ 0, bits, width, height, bpp, topdown, true }); return (HDC)(dcs.size() - 1); }
DWORD fake_error() { DWORD e = error; error = 0; return e; }

bool fake_screen(HWND h, unsigned *pixels)
{
	std::lock_guard<std::mutex> hold(lock);
	Window *w = window_of(h);
	if (!w || !w->xid) return false;
	xcb_get_image_reply_t *r = xcb_get_image_reply(x, xcb_get_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP, w->xid, 0, 0, w->width, w->height, ~0u), NULL);
	if (!r) return false;
	const unsigned *p = (const unsigned *)xcb_get_image_data(r);
	for (int i = 0; i < w->width * w->height; i++) pixels[i] = p[i] & 0xffffff;
	free(r);
	return true;
}
