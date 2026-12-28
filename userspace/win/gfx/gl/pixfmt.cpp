/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * pixfmt.cpp: pixel formats. The list comes from the EGL configs that fit an
 * ordinary window. The order matters to programs that walk it and take the
 * first good one: double-buffered, no multisampling, with alpha, depth and
 * stencil comes first, as Windows drivers do it.
 */
#include "pixfmt.h"
#include <algorithm>
#include <mutex>

enum {
	WGL_NUMBER_PIXEL_FORMATS = 0x2000, WGL_DRAW_TO_WINDOW, WGL_DRAW_TO_BITMAP, WGL_ACCELERATION, WGL_NEED_PALETTE, WGL_NEED_SYSTEM_PALETTE,
	WGL_SWAP_LAYER_BUFFERS, WGL_SWAP_METHOD, WGL_NUMBER_OVERLAYS, WGL_NUMBER_UNDERLAYS, WGL_TRANSPARENT,
	WGL_SHARE_DEPTH = 0x200C, WGL_SHARE_STENCIL, WGL_SHARE_ACCUM, WGL_SUPPORT_GDI, WGL_SUPPORT_OPENGL, WGL_DOUBLE_BUFFER, WGL_STEREO, WGL_PIXEL_TYPE,
	WGL_COLOR_BITS, WGL_RED_BITS, WGL_RED_SHIFT, WGL_GREEN_BITS, WGL_GREEN_SHIFT, WGL_BLUE_BITS, WGL_BLUE_SHIFT, WGL_ALPHA_BITS, WGL_ALPHA_SHIFT,
	WGL_ACCUM_BITS, WGL_ACCUM_RED_BITS, WGL_ACCUM_GREEN_BITS, WGL_ACCUM_BLUE_BITS, WGL_ACCUM_ALPHA_BITS, WGL_DEPTH_BITS, WGL_STENCIL_BITS, WGL_AUX_BUFFERS,
	WGL_NO_ACCELERATION, WGL_GENERIC_ACCELERATION, WGL_FULL_ACCELERATION, WGL_SWAP_EXCHANGE, WGL_SWAP_COPY, WGL_SWAP_UNDEFINED,
	WGL_TYPE_RGBA, WGL_TYPE_COLORINDEX, WGL_DRAW_TO_PBUFFER, WGL_MAX_PBUFFER_PIXELS, WGL_MAX_PBUFFER_WIDTH, WGL_MAX_PBUFFER_HEIGHT,
	WGL_TRANSPARENT_RED_VALUE = 0x2037, WGL_TRANSPARENT_INDEX_VALUE = 0x203B,
	WGL_SAMPLE_BUFFERS = 0x2041, WGL_SAMPLES = 0x2042,
	WGL_BIND_TO_TEXTURE_RGB = 0x2070, WGL_BIND_TO_TEXTURE_RGBA = 0x2071,
	WGL_FRAMEBUFFER_SRGB_CAPABLE = 0x20A9, WGL_TYPE_RGBA_FLOAT = 0x21A0,
};
#define PBUFFER_MAX 16384

enum : DWORD {
	PFD_DOUBLEBUFFER = 0x1, PFD_STEREO = 0x2, PFD_DRAW_TO_WINDOW = 0x4, PFD_DRAW_TO_BITMAP = 0x8, PFD_SUPPORT_GDI = 0x10, PFD_SUPPORT_OPENGL = 0x20,
	PFD_GENERIC_FORMAT = 0x40, PFD_SWAP_EXCHANGE = 0x200, PFD_SUPPORT_COMPOSITION = 0x8000,
	PFD_DEPTH_DONTCARE = 0x20000000, PFD_DOUBLEBUFFER_DONTCARE = 0x40000000, PFD_STEREO_DONTCARE = 0x80000000,
};

/* ---- the list ------------------------------------------------------------------------ */

static int attribute(EGLDisplay d, EGLConfig c, EGLint what)
{
	EGLint v = 0;
	return eglGetConfigAttrib(d, c, what, &v) ? v : 0;
}

static bool usable(const rxegl::Display *d, EGLConfig c)
{
	if (!(attribute(d->egl, c, EGL_RENDERABLE_TYPE) & EGL_OPENGL_BIT) || attribute(d->egl, c, EGL_COLOR_BUFFER_TYPE) != EGL_RGB_BUFFER) return false;
	if (attribute(d->egl, c, EGL_CONFIG_CAVEAT) == EGL_NON_CONFORMANT_CONFIG) return false;
	EGLint kinds = d->platform == RXG_NONE ? EGL_PBUFFER_BIT : EGL_WINDOW_BIT;
	if ((attribute(d->egl, c, EGL_SURFACE_TYPE) & kinds) != kinds) return false;
	/* another visual would need a window of its own kind, with transparency the program did not ask for */
	return !d->visual || (UINT32)attribute(d->egl, c, EGL_NATIVE_VISUAL_ID) == d->visual;
}

static int depth_rank(const PixelFormat &f) { return f.depth == 24 ? (f.stencil ? 0 : 1) : f.depth == 32 ? 2 : f.depth == 16 ? 3 : 4; }

static bool before(const PixelFormat &a, const PixelFormat &b)
{
	if (a.bitmap != b.bitmap) return b.bitmap;
	if (a.floating != b.floating) return b.floating;
	if ((a.red == 8) != (b.red == 8)) return a.red == 8;
	if (a.samples != b.samples) return a.samples < b.samples;
	if (a.back != b.back) return a.back;
	if (a.alpha != b.alpha) return a.alpha > b.alpha;
	return depth_rank(a) < depth_rank(b);
}

static void build(rxegl::Display *d, std::vector<PixelFormat> *out)
{
	EGLint n = 0;
	eglGetConfigs(d->egl, NULL, 0, &n);
	std::vector<EGLConfig> configs(n);
	eglGetConfigs(d->egl, configs.data(), n, &n);
	for (int i = 0; i < n; i++) {
		EGLConfig c = configs[i];
		if (!usable(d, c)) continue;
		auto get = [&](EGLint what) { return (BYTE)attribute(d->egl, c, what); };
		PixelFormat f = {};
		f.config = c;
		f.visual = attribute(d->egl, c, EGL_NATIVE_VISUAL_ID);
		f.red = get(EGL_RED_SIZE); f.green = get(EGL_GREEN_SIZE); f.blue = get(EGL_BLUE_SIZE); f.alpha = get(EGL_ALPHA_SIZE);
		f.depth = get(EGL_DEPTH_SIZE); f.stencil = get(EGL_STENCIL_SIZE); f.samples = get(EGL_SAMPLES);
		f.floating = attribute(d->egl, c, EGL_COLOR_COMPONENT_TYPE_EXT) == EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT;
		if (f.samples == 1) f.samples = 0;
		f.back = true;
		out->push_back(f);
		f.back = false;
		out->push_back(f);
		if (f.red != 8 || f.samples) continue;
		f.bitmap = true;
		out->push_back(f);
	}
	std::stable_sort(out->begin(), out->end(), before);
	/* the same thing twice (configs that differ in what wgl cannot say) helps nobody */
	auto same = [](const PixelFormat &a, const PixelFormat &b) {
		return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha && a.depth == b.depth && a.stencil == b.stencil &&
			a.samples == b.samples && a.back == b.back && a.bitmap == b.bitmap && a.floating == b.floating;
	};
	out->erase(std::unique(out->begin(), out->end(), same), out->end());
}

const std::vector<PixelFormat> &pixel_formats(rxegl::Display *d)
{
	static std::vector<PixelFormat> lists[3], none;
	static std::once_flag once[3];
	if (!d) return none;
	std::call_once(once[d->platform], [d] { build(d, &lists[d->platform]); });
	return lists[d->platform];
}

/* ---- PIXELFORMATDESCRIPTOR ------------------------------------------------------------- */

/* X8R8G8B8 counts as 32 bits, as with the drivers programs know */
static int color_bits(const PixelFormat &f) { int n = f.red + f.green + f.blue + f.alpha; return n == 24 ? 32 : n; }

static DWORD flags_of(const PixelFormat &f)
{
	if (f.bitmap) return PFD_DRAW_TO_BITMAP | PFD_SUPPORT_GDI | PFD_SUPPORT_OPENGL | PFD_GENERIC_FORMAT;
	return PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_SUPPORT_COMPOSITION | (f.back ? PFD_DOUBLEBUFFER | PFD_SWAP_EXCHANGE : 0);
}

void describe_format(const PixelFormat &f, PIXELFORMATDESCRIPTOR *p)
{
	*p = PIXELFORMATDESCRIPTOR{};
	p->nSize = sizeof *p;
	p->nVersion = 1;
	p->dwFlags = flags_of(f);
	p->cColorBits = color_bits(f);
	p->cRedBits = f.red; p->cGreenBits = f.green; p->cBlueBits = f.blue; p->cAlphaBits = f.alpha;
	p->cGreenShift = f.blue;
	p->cRedShift = f.blue + f.green;
	p->cAlphaShift = f.alpha ? f.blue + f.green + f.red : 0;
	p->cDepthBits = f.depth;
	p->cStencilBits = f.stencil;
}

/* how far `have` is from `want`: too little weighs far more than too much */
static int distance(int want, int have, int missing, int extra)
{
	return !want ? 0 : have < want ? missing + (want - have) * 8 : (have - want) * extra;
}

int choose_format(const std::vector<PixelFormat> &list, const PIXELFORMATDESCRIPTOR *p)
{
	int best = 0, least = 0;
	for (size_t i = 0; i < list.size(); i++) {
		const PixelFormat &f = list[i];
		DWORD have = flags_of(f), must = p->dwFlags & (PFD_DRAW_TO_WINDOW | PFD_DRAW_TO_BITMAP | PFD_SUPPORT_GDI | PFD_SUPPORT_OPENGL);
		if ((have & must) != must || p->iPixelType || (p->dwFlags & PFD_STEREO && !(p->dwFlags & PFD_STEREO_DONTCARE))) continue;
		if (f.floating || f.red > 8 || f.samples) continue;             /* only WGL_ARB_pixel_format can ask for these */
		int score = 0;
		if (!(p->dwFlags & PFD_DOUBLEBUFFER_DONTCARE) && !!(p->dwFlags & PFD_DOUBLEBUFFER) != f.back) score += 4096;
		score += distance(p->cColorBits, color_bits(f), 1024, 1) + distance(p->cAlphaBits, f.alpha, 512, 1);
		if (!(p->dwFlags & PFD_DEPTH_DONTCARE)) score += distance(p->cDepthBits, f.depth, 512, 1) + (!p->cDepthBits && f.depth ? 1 : 0);
		score += distance(p->cStencilBits, f.stencil, 256, 1) + (!p->cStencilBits && f.stencil ? 1 : 0);
		if (!best || score < least) { best = i + 1; least = score; }
	}
	return best;
}

/* ---- WGL_ARB_pixel_format ---------------------------------------------------------------- */

bool format_attribute(const PixelFormat *f, int count, int what, int *v)
{
	*v = 0;
	if (what == WGL_NUMBER_PIXEL_FORMATS) { *v = count; return true; }
	if (!f) return false;
	switch (what) {
	case WGL_DRAW_TO_WINDOW: *v = !f->bitmap; return true;
	case WGL_DRAW_TO_BITMAP: case WGL_SUPPORT_GDI: *v = f->bitmap; return true;
	case WGL_ACCELERATION: *v = f->bitmap ? WGL_NO_ACCELERATION : WGL_FULL_ACCELERATION; return true;
	case WGL_SWAP_METHOD: *v = f->back ? WGL_SWAP_EXCHANGE : WGL_SWAP_UNDEFINED; return true;
	case WGL_SUPPORT_OPENGL: case WGL_SHARE_DEPTH: case WGL_SHARE_STENCIL: case WGL_SHARE_ACCUM: *v = 1; return true;
	case WGL_DOUBLE_BUFFER: *v = f->back; return true;
	case WGL_PIXEL_TYPE: *v = f->floating ? WGL_TYPE_RGBA_FLOAT : WGL_TYPE_RGBA; return true;
	case WGL_COLOR_BITS: *v = color_bits(*f); return true;
	case WGL_RED_BITS: *v = f->red; return true;
	case WGL_RED_SHIFT: *v = f->blue + f->green; return true;
	case WGL_GREEN_BITS: *v = f->green; return true;
	case WGL_GREEN_SHIFT: *v = f->blue; return true;
	case WGL_BLUE_BITS: *v = f->blue; return true;
	case WGL_ALPHA_BITS: *v = f->alpha; return true;
	case WGL_ALPHA_SHIFT: *v = f->alpha ? f->blue + f->green + f->red : 0; return true;
	case WGL_DEPTH_BITS: *v = f->depth; return true;
	case WGL_STENCIL_BITS: *v = f->stencil; return true;
	case WGL_DRAW_TO_PBUFFER: *v = !f->bitmap; return true;
	case WGL_MAX_PBUFFER_PIXELS: *v = PBUFFER_MAX * PBUFFER_MAX; return true;
	case WGL_MAX_PBUFFER_WIDTH: case WGL_MAX_PBUFFER_HEIGHT: *v = PBUFFER_MAX; return true;
	case WGL_SAMPLE_BUFFERS: *v = !!f->samples; return true;
	case WGL_SAMPLES: *v = f->samples; return true;
	case WGL_FRAMEBUFFER_SRGB_CAPABLE: *v = f->red == 8; return true;
	case WGL_NEED_PALETTE: case WGL_NEED_SYSTEM_PALETTE: case WGL_SWAP_LAYER_BUFFERS: case WGL_NUMBER_OVERLAYS: case WGL_NUMBER_UNDERLAYS: case WGL_TRANSPARENT:
	case WGL_STEREO: case WGL_BLUE_SHIFT: case WGL_ACCUM_BITS: case WGL_ACCUM_RED_BITS: case WGL_ACCUM_GREEN_BITS: case WGL_ACCUM_BLUE_BITS:
	case WGL_ACCUM_ALPHA_BITS: case WGL_AUX_BUFFERS: case WGL_BIND_TO_TEXTURE_RGB: case WGL_BIND_TO_TEXTURE_RGBA: return true;
	}
	return what >= WGL_TRANSPARENT_RED_VALUE && what <= WGL_TRANSPARENT_INDEX_VALUE;
}

/* attributes where more than asked for is good too, and how much an unasked-for surplus costs */
static bool at_least(int what)
{
	switch (what) {
	case WGL_COLOR_BITS: case WGL_RED_BITS: case WGL_GREEN_BITS: case WGL_BLUE_BITS: case WGL_ALPHA_BITS: case WGL_ACCUM_BITS: case WGL_ACCUM_RED_BITS:
	case WGL_ACCUM_GREEN_BITS: case WGL_ACCUM_BLUE_BITS: case WGL_ACCUM_ALPHA_BITS: case WGL_DEPTH_BITS: case WGL_STENCIL_BITS: case WGL_AUX_BUFFERS:
	case WGL_NUMBER_OVERLAYS: case WGL_NUMBER_UNDERLAYS: case WGL_SAMPLE_BUFFERS: case WGL_SAMPLES: case WGL_MAX_PBUFFER_PIXELS:
	case WGL_MAX_PBUFFER_WIDTH: case WGL_MAX_PBUFFER_HEIGHT: return true;
	}
	return false;
}

struct Wish { int what, value; };

/* -1 = does not fit, else the smaller the better */
static int fits(const PixelFormat &f, int count, const std::vector<Wish> &wishes)
{
	int score = 0;
	bool samples = false, deep = false;
	for (const Wish &w : wishes) {
		int have;
		if (!format_attribute(&f, count, w.what, &have)) return -1;
		if (w.what == WGL_SWAP_METHOD || (w.what == WGL_FRAMEBUFFER_SRGB_CAPABLE && !w.value)) continue;      /* a hint; and FALSE = not needed */
		if (at_least(w.what) ? have < w.value : have != w.value) return -1;
		if (w.what == WGL_SAMPLES || w.what == WGL_SAMPLE_BUFFERS) samples = true;
		if (w.what == WGL_RED_BITS && w.value > 8) deep = true;
		if (at_least(w.what)) score += (have - w.value) * (w.what == WGL_SAMPLES ? 64 : 1);
	}
	/* 30 bits are nearer to 24 than 32 are, but nobody who asks for 24 means them */
	return score + (!samples && f.samples ? 1000 : 0) + (!deep && f.red != 8 ? 500 : 0);
}

bool choose_formats(const std::vector<PixelFormat> &list, const int *ints, const FLOAT *floats, std::vector<int> *out)
{
	std::vector<Wish> wishes;
	for (; ints && *ints; ints += 2) wishes.push_back({ ints[0], ints[1] });
	for (; floats && *floats; floats += 2) wishes.push_back({ (int)floats[0], (int)floats[1] });
	int unused;
	for (const Wish &w : wishes) if (!list.empty() && !format_attribute(&list[0], (int)list.size(), w.what, &unused)) return false;
	std::vector<std::pair<int, int>> good;
	for (size_t i = 0; i < list.size(); i++) {
		int score = fits(list[i], (int)list.size(), wishes);
		if (score >= 0) good.push_back({ score, (int)i + 1 });
	}
	std::stable_sort(good.begin(), good.end(), [](const std::pair<int, int> &a, const std::pair<int, int> &b) { return a.first < b.first; });
	for (auto &g : good) out->push_back(g.second);
	return true;
}
