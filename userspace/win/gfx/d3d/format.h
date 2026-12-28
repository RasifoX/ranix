/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * format.h: DXGI formats and what they are in OpenGL.
 *
 * B8G8R8A8 is stored as RGBA8 and turned around on its way in and out; A8 is
 * stored in red. Neither shows, because Direct3D lets a texture change its
 * format only within a family. Front ends with formats that DXGI does not have
 * number theirs from 1000.
 */
#ifndef RANIX_WIN_D3D_FORMAT_H
#define RANIX_WIN_D3D_FORMAT_H

#include "gl.h"

#include <stdint.h>

namespace rxd3d {

enum class Num : uint8_t { Typeless, Unorm, Srgb, Snorm, Float, Uint, Sint, Depth };
enum class Plane : uint8_t { Color, Depth, Stencil, Both };	// what a view of the format sees

struct Format {
	uint16_t id, family;	// DXGI_FORMAT; the typeless one it belongs to
	uint16_t storage;	// typeless: the format such a texture is made with
	uint16_t depth;		// typeless: likewise, if it is bound as depth buffer
	Num num;
	Plane plane;
	uint8_t bytes, block;	// of a texel, or of a block of block * block texels
	uint8_t comps;
	bool swapped;		// alpha is stored in red
	GLenum internal;	// 0: not for textures
	GLenum layout, type;	// in memory; 0 if compressed
	GLenum vertex;		// type of a vertex attribute, 0: none
	uint32_t support, support2;	// D3D11_FORMAT_SUPPORT
	uint32_t uses;		// likewise: what a texture declared with it can be, a typeless one through the formats of its family
};

const Format *FindFormat(uint32_t id);	// null: unknown to us
void ReadFormats(const Caps &);		// takes away what the driver cannot do

inline bool IsInteger(const Format *f) { return f->num == Num::Uint || f->num == Num::Sint; }
// can the format be read from a buffer?
bool IsTexelFormat(const Format *f);
// a typeless color of 32 bits: shaders may write it as R32 too, which changes an image in place
bool IsWord(const Format *f);

// bytes from one row (of blocks) to the next in memory that programs see: a multiple of 16, and of the texel
inline uint32_t RowBytes(const Format *f, uint32_t width)
{
	const uint32_t n = (width + f->block - 1) / f->block, step = f->bytes >= 16 ? 1 : f->bytes == 12 ? 4 : 16u / f->bytes;
	return (n + step - 1) / step * step * f->bytes;
}
inline uint32_t Rows(const Format *f, uint32_t height) { return (height + f->block - 1) / f->block; }

}

#endif
