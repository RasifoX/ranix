/* SPDX-License-Identifier: EUPL-1.2 */
/* pixfmt.h: the pixel formats of a display, as wgl numbers them (from 1) */
#ifndef RANIX_WIN_GFX_PIXFMT_H
#define RANIX_WIN_GFX_PIXFMT_H

#include "egl.h"
#include <vector>

struct PixelFormat {
	EGLConfig config;
	UINT32 visual;
	BYTE red, green, blue, alpha, depth, stencil, samples;
	bool back;                      /* double-buffered */
	bool bitmap;                    /* draws into the bitmap of a memory DC, not into windows */
	bool floating;                  /* 16-bit float colour */
};

const std::vector<PixelFormat> &pixel_formats(rxegl::Display *);

/* best match for a PIXELFORMATDESCRIPTOR, 0 = nothing can do it */
int choose_format(const std::vector<PixelFormat> &, const PIXELFORMATDESCRIPTOR *);
void describe_format(const PixelFormat &, PIXELFORMATDESCRIPTOR *);

/* WGL_ARB_pixel_format: the value of an attribute; false = no such attribute */
bool format_attribute(const PixelFormat *, int count, int attribute, int *value);
/* the formats that satisfy a WGL_ARB_pixel_format list, best first */
bool choose_formats(const std::vector<PixelFormat> &, const int *ints, const FLOAT *floats, std::vector<int> *out);

#endif
