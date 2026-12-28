/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_d3d11.cpp: Direct3D 11, scene by scene. One source for two programs: a
 * Windows program that loads d3d11.dll, and a native one linked with
 * win_d3d.so (a debugger and the address sanitizer work there). Pixels whose
 * colour is known are checked; all pictures go to a file, for a comparison of
 * two implementations with piccmp.py.
 *
 *   t_d3d11 SHADERS [PICTURES|- [SCENE|-SCENE]]	one scene, or all but one
 */
#define INITGUID
#ifdef _WIN32
#include <windows.h>
#else
#include "../fakehost.h"
#endif
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#include <unistd.h>
#endif

typedef HRESULT (WINAPI *CREATE)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static const char *shaders, *only, *scene = "";
static FILE *pictures;
static int failed, checks;
static const UINT W = 128, H = 128;

#define CHECK_(x) do { checks++; if (!(x)) { failed++; printf("FAIL %s, line %d: %s\n", scene, __LINE__, #x); } } while (0)
#define OK(x) do { checks++; const HRESULT hr_ = (x); if (hr_ != S_OK) { failed++; printf("FAIL %s, line %d: %s: %08lx\n", scene, __LINE__, #x, (unsigned long)(UINT)hr_); } } while (0)

// ---- helpers ---------------------------------------------------------------------------------

struct Code { char data[65536]; size_t size; };
static const Code &code(const char *name)
{
	static Code c;
	char path[600];
	snprintf(path, sizeof path, "%s/s_%s.dxbc", shaders, name);
	FILE *f = fopen(path, "rb");
	c.size = f ? fread(c.data, 1, sizeof c.data, f) : 0;
	if (f)
		fclose(f);
	if (!c.size) {
		printf("cannot read %s\n", path);
		exit(2);
	}
	return c;
}
#define SHADER(fn, Stage) static ID3D11##Stage##Shader *fn(const char *name) \
{ \
	const Code &c = code(name); \
	ID3D11##Stage##Shader *s = NULL; \
	OK(dev->Create##Stage##Shader(c.data, c.size, NULL, &s)); \
	return s; \
}
SHADER(vs, Vertex) SHADER(ps, Pixel) SHADER(gs, Geometry) SHADER(hs, Hull) SHADER(ds, Domain) SHADER(cs, Compute)

struct V { float p[3], color[4], uv[2]; };
static const D3D11_INPUT_ELEMENT_DESC elements[] = {
	{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	{ "SHIFT", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
	{ "PAINT", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 8, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
};
static ID3D11InputLayout *layout(const char *shader, UINT n = 3)
{
	const Code &c = code(shader);
	ID3D11InputLayout *l = NULL;
	OK(dev->CreateInputLayout(elements, n, c.data, c.size, &l));
	return l;
}

static ID3D11Buffer *buffer(UINT bind, const void *data, UINT size, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT misc = 0, UINT stride = 0)
{
	const D3D11_BUFFER_DESC d = { size, usage, bind, (UINT)(usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE : 0), misc, stride };
	const D3D11_SUBRESOURCE_DATA s = { data, 0, 0 };
	ID3D11Buffer *b = NULL;
	OK(dev->CreateBuffer(&d, data ? &s : NULL, &b));
	return b;
}

static ID3D11Texture2D *texture(UINT w, UINT h, DXGI_FORMAT f, UINT bind, const D3D11_SUBRESOURCE_DATA *data = NULL, UINT mips = 1, UINT layers = 1, UINT samples = 1, UINT misc = 0)
{
	const D3D11_TEXTURE2D_DESC d = { w, h, mips, layers, f, { samples, 0 }, D3D11_USAGE_DEFAULT, bind, 0, misc };
	ID3D11Texture2D *t = NULL;
	OK(dev->CreateTexture2D(&d, data, &t));
	return t;
}

struct Target { ID3D11Texture2D *t; ID3D11RenderTargetView *v; };
static Target target(DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM, UINT samples = 1, UINT w = W, UINT h = H)
{
	Target t = { texture(w, h, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, NULL, 1, 1, samples), NULL };
	OK(dev->CreateRenderTargetView(t.t, NULL, &t.v));
	return t;
}
static ID3D11ShaderResourceView *view(ID3D11Resource *r, const D3D11_SHADER_RESOURCE_VIEW_DESC *d = NULL)
{
	ID3D11ShaderResourceView *v = NULL;
	OK(dev->CreateShaderResourceView(r, d, &v));
	return v;
}
static ID3D11SamplerState *sampler(D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE a = D3D11_TEXTURE_ADDRESS_WRAP, D3D11_COMPARISON_FUNC compare = D3D11_COMPARISON_NEVER)
{
	const D3D11_SAMPLER_DESC d = { f, a, a, a, 0, 1, compare, { 1, 0.5f, 0, 1 }, 0, D3D11_FLOAT32_MAX };
	ID3D11SamplerState *s = NULL;
	OK(dev->CreateSamplerState(&d, &s));
	return s;
}

static void viewport(float x, float y, float w, float h, float near_ = 0, float far_ = 1)
{
	const D3D11_VIEWPORT v = { x, y, w, h, near_, far_ };
	ctx->RSSetViewports(1, &v);
}

// the usual start of a scene: everything unbound, one cleared target
static Target start(DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM, ID3D11DepthStencilView *depth = NULL)
{
	const float grey[4] = { 0.2f, 0.2f, 0.2f, 1 };
	ctx->ClearState();
	const Target t = target(f);
	ctx->ClearRenderTargetView(t.v, grey);
	ctx->OMSetRenderTargets(1, &t.v, depth);
	viewport(0, 0, W, H);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	return t;
}
static void stream(const V *v, UINT n, const char *shader)
{
	ID3D11Buffer *b = buffer(D3D11_BIND_VERTEX_BUFFER, v, n * sizeof *v);
	const UINT stride = sizeof *v, offset = 0;
	ctx->IASetVertexBuffers(0, 1, &b, &stride, &offset);
	ctx->IASetInputLayout(layout(shader));
	b->Release();			// the context has its own reference
}

// ---- pictures: read back, written to the file, single pixels checked

static UINT pw, ph, saved;
static BYTE *pixels;
static UINT64 hash = 0xcbf29ce484222325;		// of all pictures, FNV-1a: equal pictures, equal number
static void save(const char *name, ID3D11Texture2D *t, UINT sub = 0, UINT bytes = 4)	// of a pixel; 16: four numbers side by side
{
	D3D11_TEXTURE2D_DESC d;
	t->GetDesc(&d);
	const UINT mip = sub % d.MipLevels;
	d.Width = d.Width >> mip ? d.Width >> mip : 1;
	d.Height = d.Height >> mip ? d.Height >> mip : 1;
	d.MipLevels = d.ArraySize = 1;
	d.Usage = D3D11_USAGE_STAGING;
	d.BindFlags = d.MiscFlags = 0;
	d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Texture2D *s = NULL;
	D3D11_MAPPED_SUBRESOURCE m = {};
	OK(dev->CreateTexture2D(&d, NULL, &s));
	if (!s)
		return;
	ctx->CopySubresourceRegion(s, 0, 0, 0, 0, t, sub, NULL);
	OK(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m));
	if (!m.pData)
		return;
	pw = d.Width * bytes / 4;
	ph = d.Height;
	pixels = (BYTE *)realloc(pixels, pw * ph * 4);
	for (UINT y = 0; y < ph; y++)
		memcpy(pixels + y * pw * 4, (BYTE *)m.pData + y * m.RowPitch, pw * 4);
	ctx->Unmap(s, 0);
	s->Release();
	saved++;
	for (UINT i = 0; i < pw * ph * 4; i++)
		hash = (hash ^ pixels[i]) * 0x100000001b3;
	if (pictures) {
		fprintf(pictures, "%s %u %u\n", name, pw, ph);
		fwrite(pixels, 4, pw * ph, pictures);
	}
}
static void at(int line, UINT x, UINT y, int r, int g, int b, int a, int off = 1)
{
	const BYTE *p = pixels + (y * pw + x) * 4;
	checks++;
	if (abs(p[0] - r) > off || abs(p[1] - g) > off || abs(p[2] - b) > off || (a >= 0 && abs(p[3] - a) > off)) {
		failed++;
		printf("FAIL %s, line %d: pixel %u,%u is %d %d %d %d, not %d %d %d %d\n", scene, line, x, y, p[0], p[1], p[2], p[3], r, g, b, a);
	}
}
#define AT(...) at(__LINE__, __VA_ARGS__)

// ---- scenes --------------------------------------------------------------------------------------

static void Clear()
{
	const float c[4] = { 0.25f, 0.5f, 0.75f, 1 };
	Target t = target();
	ctx->ClearRenderTargetView(t.v, c);
	save("clear", t.t);
	AT(0, 0, 64, 128, 191, 255);
	AT(127, 127, 64, 128, 191, 255);
	CHECK_(t.v->Release() == 0);
	CHECK_(t.t->Release() == 0);
}

static const V triangle[] = { { { -0.8f, -0.8f, 0 }, { 1, 0, 0, 1 }, { 0, 1 } }, { { 0, 0.8f, 0 }, { 0, 1, 0, 1 }, { 0.5f, 0 } }, { { 0.8f, -0.8f, 0 }, { 0, 0, 1, 1 }, { 1, 1 } } };

static void Triangle()
{
	Target t = start();
	stream(triangle, 3, "vs_bare");
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->Draw(3, 0);
	save("triangle", t.t);
	AT(2, 2, 51, 51, 51, 255);
	AT(64, 64, 64, 127, 64, 255, 3);
	CHECK_(pixels[(110 * W + 20) * 4] > 200);		// red at the left, blue at the right, green on top
	CHECK_(pixels[(110 * W + 108) * 4 + 2] > 200);
	CHECK_(pixels[(18 * W + 64) * 4 + 1] > 200);
}

static void Constants()
{
	Target t = start();
	struct { float place[16], tint[4], more[4]; } k = { { 0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, -0.5f, 0.5f, 0, 1 }, { 1, 1, 1, 1 }, {} };
	ID3D11Buffer *fixed = buffer(D3D11_BIND_CONSTANT_BUFFER, &k, sizeof k), *moving = buffer(D3D11_BIND_CONSTANT_BUFFER, NULL, sizeof k, D3D11_USAGE_DYNAMIC);
	const V quad[] = { { { -1, 1, 0 }, { 1, 1, 1, 1 }, {} }, { { 1, 1, 0 }, { 1, 1, 1, 1 }, {} }, { { -1, -1, 0 }, { 1, 1, 1, 1 }, {} }, { { 1, -1, 0 }, { 1, 1, 1, 1 }, {} } };
	stream(quad, 4, "vs_flat");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->VSSetShader(vs("vs_flat"), NULL, 0);
	ctx->PSSetShader(ps("ps_color"), NULL, 0);
	ctx->VSSetConstantBuffers(0, 1, &fixed);
	ctx->PSSetConstantBuffers(0, 1, &fixed);
	ctx->Draw(4, 0);					// top left, white
	k.place[12] = 0.5f;
	k.tint[1] = 0;
	ctx->UpdateSubresource(fixed, 0, NULL, &k, 0, 0);
	ctx->Draw(4, 0);					// top right, magenta
	ctx->VSSetConstantBuffers(0, 1, &moving);
	ctx->PSSetConstantBuffers(0, 1, &moving);
	for (int i = 0; i < 8; i++) {				// eight stripes below, each with its own contents of one buffer
		D3D11_MAPPED_SUBRESOURCE m;
		k.place[0] = 0.125f;
		k.place[12] = -0.875f + 0.25f * (float)i;
		k.place[13] = -0.5f;
		k.tint[0] = (float)i / 7;
		k.tint[1] = 1 - (float)i / 7;
		k.tint[2] = 0;
		OK(ctx->Map(moving, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
		memcpy(m.pData, &k, sizeof k);
		ctx->Unmap(moving, 0);
		ctx->Draw(4, 0);
	}
	save("constants", t.t);
	AT(32, 32, 255, 255, 255, 255);
	AT(96, 32, 255, 0, 255, 255);
	for (int i = 0; i < 8; i++)
		AT((UINT)(8 + 16 * i), 96, 255 * i / 7, 255 - 255 * i / 7, 0, 255, 2);
}

static UINT checker[16 * 16];
static ID3D11Texture2D *Checker(UINT extra = 0, UINT mips = 1)
{
	for (UINT i = 0; i < 256; i++)
		checker[i] = ((i ^ i >> 4) & 1) ? 0xff000000 | i : 0xffffffff - (i << 8);
	const D3D11_SUBRESOURCE_DATA d = { checker, 64, 0 };
	return texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | extra, mips == 1 ? &d : NULL, mips, 1, 1, mips == 1 ? 0 : D3D11_RESOURCE_MISC_GENERATE_MIPS);
}

static void Textures()
{
	static const struct { const char *name; D3D11_FILTER f; D3D11_TEXTURE_ADDRESS_MODE a; } kind[] = {
		{ "point_wrap", D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP }, { "point_mirror", D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_MIRROR },
		{ "point_clamp", D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP }, { "point_border", D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_BORDER },
		{ "point_once", D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_MIRROR_ONCE }, { "linear_wrap", D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP },
		{ "linear_border", D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_BORDER },
	};
	ID3D11Texture2D *c = Checker();
	ID3D11ShaderResourceView *v = view(c);
	const V quad[] = { { { -1, 1, 0 }, { 1, 1, 1, 1 }, { -0.5f, -0.5f } }, { { 1, 1, 0 }, { 1, 1, 1, 1 }, { 1.5f, -0.5f } }, { { -1, -1, 0 }, { 1, 1, 1, 1 }, { -0.5f, 1.5f } }, { { 1, -1, 0 }, { 1, 1, 1, 1 }, { 1.5f, 1.5f } } };
	for (const auto &k : kind) {
		Target t = start();
		ID3D11SamplerState *s = sampler(k.f, k.a);
		stream(quad, 4, "vs_bare");
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		ctx->VSSetShader(vs("vs_bare"), NULL, 0);
		ctx->PSSetShader(ps("ps_tex"), NULL, 0);
		ctx->PSSetShaderResources(0, 1, &v);
		ctx->PSSetSamplers(0, 1, &s);
		ctx->Draw(4, 0);
		save(k.name, t.t);
		if (k.f == D3D11_FILTER_MIN_MAG_MIP_POINT) {		// the middle quarter is the texture itself, 4 pixels to a texel
			const UINT p = checker[3 * 16 + 5];
			AT(32 + 5 * 4 + 2, 32 + 3 * 4 + 2, p & 255, p >> 8 & 255, p >> 16 & 255, 255);
		}
		if (k.a == D3D11_TEXTURE_ADDRESS_BORDER)
			AT(4, 4, 255, 128, 0, 255);
	}
}

static void Indexed()
{
	Target t = start();
	V v[8] = {};
	for (int i = 0; i < 8; i++) {
		const float x = i & 1 ? 0.9f : 0.1f, y = i & 2 ? -0.9f : 0.9f;
		v[i] = { { i & 4 ? x : x - 1, y, 0 }, { i & 4 ? 1.f : 0.f, 1, 0, 1 }, {} };
	}
	const WORD small[] = { 99, 0, 1, 2, 2, 1, 3 };
	const UINT large[] = { 0, 1, 2, 2, 1, 3 };
	ID3D11Buffer *i16 = buffer(D3D11_BIND_INDEX_BUFFER, small, sizeof small), *i32 = buffer(D3D11_BIND_INDEX_BUFFER, large, sizeof large);
	stream(v, 8, "vs_bare");
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->IASetIndexBuffer(i16, DXGI_FORMAT_R16_UINT, 2);
	ctx->DrawIndexed(6, 0, 0);
	ctx->IASetIndexBuffer(i32, DXGI_FORMAT_R32_UINT, 0);
	ctx->DrawIndexed(6, 0, 4);
	save("indexed", t.t);
	AT(32, 64, 0, 255, 0, 255);
	AT(96, 64, 255, 255, 0, 255);
	AT(64, 64, 51, 51, 51, 255);
}

static void Instances()
{
	Target t = start();
	struct { float shift[2]; UINT paint; } each[9];
	for (int i = 0; i < 9; i++) {
		each[i].shift[0] = -0.6f + 0.6f * (float)(i % 3);
		each[i].shift[1] = 0.6f - 0.6f * (float)(i / 3);
		each[i].paint = 0xff000000u | (UINT)(i * 28) | (UINT)(255 - i * 28) << 8;
	}
	stream(triangle, 3, "vs_bare");
	ID3D11Buffer *b = buffer(D3D11_BIND_VERTEX_BUFFER, each, sizeof each);
	const UINT stride = sizeof each[0], offset = 0;
	ctx->IASetVertexBuffers(1, 1, &b, &stride, &offset);
	ctx->IASetInputLayout(layout("vs_many", 5));
	ctx->VSSetShader(vs("vs_many"), NULL, 0);
	ctx->PSSetShader(ps("ps_ids"), NULL, 0);
	ctx->DrawInstanced(3, 6, 0, 3);			// the lower six; SV_InstanceID still starts at 0
	save("instances", t.t);
	AT(26, 26, 51, 51, 51, 255);
	for (int i = 3; i < 9; i++)
		AT((UINT)(25.6f + 38.4f * (float)(i % 3)), (UINT)(25.6f + 38.4f * (float)(i / 3)), i * 28, 255 - i * 28, 0, (i - 3) * 255 / 8);
}

static ID3D11DepthStencilView *Depth(DXGI_FORMAT f = DXGI_FORMAT_D24_UNORM_S8_UINT)
{
	ID3D11DepthStencilView *v = NULL;
	ID3D11Texture2D *t = texture(W, H, f, D3D11_BIND_DEPTH_STENCIL);
	OK(dev->CreateDepthStencilView(t, NULL, &v));
	ctx->ClearDepthStencilView(v, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
	return v;
}

static void rect(float x0, float y0, float x1, float y1, float z, float r, float g, float b, float a = 1)
{
	const V q[] = { { { x0, y1, z }, { r, g, b, a }, { 0, 0 } }, { { x1, y1, z }, { r, g, b, a }, { 1, 0 } }, { { x0, y0, z }, { r, g, b, a }, { 0, 1 } }, { { x1, y0, z }, { r, g, b, a }, { 1, 1 } } };
	stream(q, 4, "vs_bare");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->Draw(4, 0);
}

static void DepthTest()
{
	ID3D11DepthStencilView *z = Depth();
	Target t = start(DXGI_FORMAT_R8G8B8A8_UNORM, z);
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	rect(-0.8f, -0.8f, 0.4f, 0.4f, 0.5f, 1, 0, 0);
	rect(-0.4f, -0.4f, 0.8f, 0.8f, 0.7f, 0, 1, 0);		// behind
	rect(-0.1f, -0.1f, 0.1f, 0.1f, 0.2f, 0, 0, 1);		// in front
	D3D11_DEPTH_STENCIL_DESC d = { TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_GREATER, FALSE, 0xff, 0xff, {}, {} };
	d.FrontFace = d.BackFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS };
	ID3D11DepthStencilState *s = NULL;
	OK(dev->CreateDepthStencilState(&d, &s));
	ctx->OMSetDepthStencilState(s, 0);
	rect(-1, -0.7f, 1, -0.6f, 0.6f, 1, 1, 1);			// only where something nearer lies: over the red one
	save("depth", t.t);
	AT(20, 100, 255, 0, 0, 255);
	AT(50, 50, 255, 0, 0, 255);
	AT(100, 20, 0, 255, 0, 255);
	AT(64, 64, 0, 0, 255, 255);
	AT(30, 105, 255, 255, 255, 255);
	AT(110, 105, 51, 51, 51, 255);
}

static void Stencil()
{
	ID3D11DepthStencilView *z = Depth();
	Target t = start(DXGI_FORMAT_R8G8B8A8_UNORM, z);
	D3D11_DEPTH_STENCIL_DESC d = { FALSE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS, TRUE, 0xff, 0xff, {}, {} };
	d.FrontFace = d.BackFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_INCR, D3D11_COMPARISON_ALWAYS };
	ID3D11DepthStencilState *count = NULL, *equal = NULL;
	OK(dev->CreateDepthStencilState(&d, &count));
	d.FrontFace = d.BackFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL };
	OK(dev->CreateDepthStencilState(&d, &equal));
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->OMSetDepthStencilState(count, 0);			// without a pixel shader: only the stencil is written
	rect(-0.8f, -0.8f, 0.4f, 0.4f, 0, 0, 0, 0);
	rect(-0.4f, -0.4f, 0.8f, 0.8f, 0, 0, 0, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->OMSetDepthStencilState(equal, 1);
	rect(-1, -1, 1, 1, 0, 0, 1, 1);
	ctx->OMSetDepthStencilState(equal, 2);
	rect(-1, -1, 1, 1, 0, 1, 1, 0);
	save("stencil", t.t);
	AT(20, 100, 0, 255, 255, 255);
	AT(100, 20, 0, 255, 255, 255);
	AT(64, 64, 255, 255, 0, 255);
	AT(4, 4, 51, 51, 51, 255);
}

static void Blend()
{
	Target t = start();
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	static const D3D11_RENDER_TARGET_BLEND_DESC way[] = {
		{ TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15 },
		{ TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15 },
		{ TRUE, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15 },
		{ TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15 },
		{ TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MAX, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MIN, 15 },
		{ TRUE, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, 15 },
		{ FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_GREEN },
	};
	const float factor[4] = { 1, 0, 0.5f, 1 };
	for (UINT i = 0; i < 7; i++) {
		D3D11_BLEND_DESC d = {};
		d.RenderTarget[0] = way[i];
		ID3D11BlendState *b = NULL;
		OK(dev->CreateBlendState(&d, &b));
		ctx->OMSetBlendState(b, factor, ~0u);
		const float x = -1 + 0.25f * (float)i;
		rect(x, -1, x + 0.25f, 1, 0, 0.8f, 0.4f, 0.1f, 0.5f);
	}
	save("blend", t.t);
	AT(8, 64, 128, 77, 38, 128, 2);			// 0.8 * 0.5 + 0.2 * 0.5 ...
	AT(24, 64, 255, 153, 77, 255, 2);
	AT(40, 64, 41, 20, 5, 128, 2);
	AT(56, 64, 0, 0, 26, 255, 2);
	AT(72, 64, 204, 102, 51, 128, 2);
	AT(88, 64, 204, 51, 38, 128, 2);
	AT(104, 64, 51, 102, 51, 255, 2);
	AT(120, 64, 51, 51, 51, 255);
}

static void Rasterizer()
{
	Target t = start();
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_front"), NULL, 0);
	const V two[] = { { { -0.9f, -0.5f, 0 }, {}, {} }, { { -0.5f, 0.5f, 0 }, {}, {} }, { { -0.1f, -0.5f, 0 }, {}, {} }, { { 0.9f, -0.5f, 0 }, {}, {} }, { { 0.5f, 0.5f, 0 }, {}, {} }, { { 0.1f, -0.5f, 0 }, {}, {} } };
	static const struct { D3D11_CULL_MODE cull; BOOL ccw; D3D11_FILL_MODE fill; const char *name; int left[4], right[4]; } way[] = {
		{ D3D11_CULL_NONE, FALSE, D3D11_FILL_SOLID, "cull_none", { 0, 255, 0, 255 }, { 255, 0, 0, 255 } },
		{ D3D11_CULL_BACK, FALSE, D3D11_FILL_SOLID, "cull_back", { 0, 255, 0, 255 }, { 51, 51, 51, 255 } },
		{ D3D11_CULL_FRONT, FALSE, D3D11_FILL_SOLID, "cull_front", { 51, 51, 51, 255 }, { 255, 0, 0, 255 } },
		{ D3D11_CULL_BACK, TRUE, D3D11_FILL_SOLID, "cull_back_ccw", { 51, 51, 51, 255 }, { 0, 255, 0, 255 } },
		{ D3D11_CULL_NONE, FALSE, D3D11_FILL_WIREFRAME, "wireframe", { 51, 51, 51, 255 }, { 51, 51, 51, 255 } },
	};
	for (const auto &w : way) {
		const float grey[4] = { 0.2f, 0.2f, 0.2f, 1 };
		D3D11_RASTERIZER_DESC d = { w.fill, w.cull, w.ccw, 0, 0, 0, TRUE, FALSE, FALSE, FALSE };
		ID3D11RasterizerState *s = NULL;
		OK(dev->CreateRasterizerState(&d, &s));
		ctx->RSSetState(s);
		ctx->ClearRenderTargetView(t.v, grey);
		stream(two, 6, "vs_bare");
		ctx->Draw(6, 0);
		save(w.name, t.t);
		AT(32, 70, w.left[0], w.left[1], w.left[2], w.left[3]);
		AT(96, 70, w.right[0], w.right[1], w.right[2], w.right[3]);
	}
	// scissor and a viewport of its own
	const float grey[4] = { 0.2f, 0.2f, 0.2f, 1 };
	D3D11_RASTERIZER_DESC d = { D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, TRUE, TRUE, FALSE, FALSE };
	ID3D11RasterizerState *s = NULL;
	OK(dev->CreateRasterizerState(&d, &s));
	ctx->RSSetState(s);
	const D3D11_RECT r = { 10, 20, 50, 60 };
	ctx->RSSetScissorRects(1, &r);
	ctx->ClearRenderTargetView(t.v, grey);
	viewport(0, 0, 64, 64);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	rect(-1, -1, 1, 1, 0, 1, 1, 0);
	save("scissor", t.t);
	AT(10, 20, 255, 255, 0, 255);
	AT(49, 59, 255, 255, 0, 255);
	AT(9, 20, 51, 51, 51, 255);
	AT(50, 59, 51, 51, 51, 255);
	AT(49, 60, 51, 51, 51, 255);
}

// edges that run exactly through the centres of pixels: which side gets the pixel is a rule
static float ndc(float x) { return x / (float)W * 2 - 1; }
static void Ties()
{
	Target t = start();
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	rect(ndc(10.5f), -ndc(30.5f), ndc(40.5f), -ndc(10.5f), 0, 1, 1, 0);		// top and left edges own their pixels: columns 10-39, rows 10-29
	rect(ndc(50), -ndc(30), ndc(80), -ndc(10), 0, 1, 0, 0);
	const float line[][4] = { { 10, 50, 60, 50 }, { 60, 54, 10, 54 }, { 10.5f, 58.5f, 60.5f, 58.5f }, { 70, 50, 70, 100 }, { 74, 100, 74, 50 }, { 78.5f, 50.5f, 78.5f, 100.5f }, { 90, 50, 120, 80 }, { 90, 100, 120, 85 },
		{ 10, 70, 60, 75 }, { 60, 80, 10, 75 }, { 20, 90, 25, 120 } };
	V v[22] = {};
	for (int i = 0; i < 11; i++)
		for (int k = 0; k < 2; k++)
			v[i * 2 + k] = { { ndc(line[i][k * 2]), -ndc(line[i][k * 2 + 1]), 0 }, { 0, 1, 1, 1 }, {} };
	stream(v, 22, "vs_bare");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
	ctx->Draw(22, 0);
	const float point[][2] = { { 90, 20 }, { 94.5f, 20.5f }, { 98, 20.5f }, { 102.5f, 20 }, { 106.25f, 20.75f } };
	for (int i = 0; i < 5; i++)
		v[i] = { { ndc(point[i][0]), -ndc(point[i][1]), 0 }, { 1, 1, 1, 1 }, {} };
	stream(v, 5, "vs_bare");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
	ctx->Draw(5, 0);
	save("ties", t.t);
	AT(10, 10, 255, 255, 0, 255);
	AT(39, 29, 255, 255, 0, 255);
	AT(40, 29, 51, 51, 51, 255);
	AT(39, 30, 51, 51, 51, 255);
	AT(30, 49, 0, 255, 255, 255);			// between two rows: the upper one
	AT(30, 50, 51, 51, 51, 255);
	AT(30, 53, 0, 255, 255, 255);
	AT(30, 58, 0, 255, 255, 255);
}

static void FourTargets()
{
	ctx->ClearState();
	Target t[4] = { target(), target(DXGI_FORMAT_B8G8R8A8_UNORM), target(DXGI_FORMAT_R10G10B10A2_UNORM), target(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) };
	ID3D11RenderTargetView *v[4] = { t[0].v, t[1].v, t[2].v, t[3].v };
	ctx->OMSetRenderTargets(4, v, NULL);
	viewport(0, 0, W, H);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(vs("vs_full"), NULL, 0);
	ctx->PSSetShader(ps("ps_four"), NULL, 0);
	ctx->Draw(3, 0);
	save("four_rgba", t[0].t);
	AT(64, 64, 255, 0, 0, 255);
	save("four_bgra", t[1].t);				// bytes: blue first
	AT(0, 0, 0, 1, 1, 255);
	AT(127, 0, 0, 1, 254, 255);
	AT(0, 127, 0, 254, 1, 255);
	save("four_1010102", t[2].t);
	CHECK_(*(UINT *)pixels >> 30 == 2 || *(UINT *)pixels >> 30 == 1);
	CHECK_((*(UINT *)pixels & 0x3fffffff) == 0x3ff00000);
	save("four_srgb", t[3].t);
	AT(64, 64, 137, 137, 137, 64);
}

static void PixelDepth()
{
	ID3D11DepthStencilView *z = Depth(DXGI_FORMAT_D32_FLOAT);
	Target t = start(DXGI_FORMAT_R8G8B8A8_UNORM, z);
	ctx->VSSetShader(vs("vs_full"), NULL, 0);
	ctx->PSSetShader(ps("ps_depth"), NULL, 0);
	ctx->Draw(3, 0);						// depth grows from the left to the right
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	rect(-1, -1, 1, 1, 0.5f, 1, 0, 0);
	save("pixel_depth", t.t);
	AT(60, 64, 0, 255, 0, 255);
	AT(67, 64, 255, 0, 0, 255);
}

static void Geometry()
{
	Target t = start();
	V v[4] = {};
	for (int i = 0; i < 4; i++)
		v[i] = { { i & 1 ? 0.5f : -0.5f, i & 2 ? -0.5f : 0.5f, 0 }, { i & 1 ? 1.f : 0.f, i & 2 ? 1.f : 0.f, 0.5f, 1 }, {} };
	stream(v, 4, "vs_dot");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
	ctx->VSSetShader(vs("vs_dot"), NULL, 0);
	ctx->GSSetShader(gs("gs_square"), NULL, 0);
	ctx->PSSetShader(ps("ps_dot"), NULL, 0);
	ctx->Draw(4, 0);
	save("geometry", t.t);
	AT(32, 32, 0, 0, 128, 255);
	AT(96, 32, 255, 0, 128, 255);
	AT(32, 96, 0, 255, 128, 255);
	AT(96, 96, 255, 255, 128, 255);
	AT(64, 64, 51, 51, 51, 255);
}

static void Tessellation()
{
	Target t = start();
	float k[24] = {};
	k[20] = k[21] = 8;		// more.xy: eight parts to each edge and inside
	ID3D11Buffer *b = buffer(D3D11_BIND_CONSTANT_BUFFER, k, sizeof k);
	V v[4] = {};
	for (int i = 0; i < 4; i++)
		v[i] = { { i & 1 ? 0.5f : -0.5f, i & 2 ? -0.5f : 0.5f, 0 }, { i & 1 ? 1.f : 0.f, i & 2 ? 1.f : 0.f, 0, 1 }, {} };
	stream(v, 4, "vs_corner");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
	ctx->VSSetShader(vs("vs_corner"), NULL, 0);
	ctx->HSSetShader(hs("hs_quad"), NULL, 0);
	ctx->HSSetConstantBuffers(0, 1, &b);
	ctx->DSSetShader(ds("ds_quad"), NULL, 0);
	ctx->PSSetShader(ps("ps_dot"), NULL, 0);
	ctx->Draw(4, 0);				// the default state culls: seen only if the winding is right
	save("tessellation", t.t);
	AT(64, 64, 128, 128, 0, 255, 4);
	AT(40, 40, 32, 32, 0, 255, 24);
	AT(4, 64, 51, 51, 51, 255);
}

static void Compute()
{
	ctx->ClearState();
	ID3D11Texture2D *t = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
	ID3D11UnorderedAccessView *u = NULL, *none = NULL;
	OK(dev->CreateUnorderedAccessView(t, NULL, &u));
	ctx->CSSetShader(cs("cs_picture"), NULL, 0);
	ctx->CSSetUnorderedAccessViews(0, 1, &u, NULL);
	ctx->Dispatch(W / 8, H / 8, 1);
	ctx->CSSetUnorderedAccessViews(0, 1, &none, NULL);
	save("compute", t);
	AT(0, 0, 0, 0, 0, 255);
	AT(64, 32, 128, 64, 0, 255);
	AT(16, 0, 32, 0, 255, 255);

	struct Item { UINT n; float v; } in[64], *got;
	UINT sum = 0;
	for (UINT i = 0; i < 64; i++) {
		in[i] = { i, (float)(i * i) };
		sum += i * 3 + 1;
	}
	const UINT zero[4] = {};
	ID3D11Buffer *from = buffer(D3D11_BIND_SHADER_RESOURCE, in, sizeof in, D3D11_USAGE_DEFAULT, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 8);
	ID3D11Buffer *to = buffer(D3D11_BIND_UNORDERED_ACCESS, NULL, sizeof in, D3D11_USAGE_DEFAULT, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 8);
	ID3D11Buffer *raw = buffer(D3D11_BIND_UNORDERED_ACCESS, zero, 16, D3D11_USAGE_DEFAULT, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
	ID3D11UnorderedAccessView *w[2] = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
	d.Format = DXGI_FORMAT_R32_TYPELESS;
	d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	d.Buffer.NumElements = 4;
	d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
	OK(dev->CreateUnorderedAccessView(to, NULL, &w[0]));
	OK(dev->CreateUnorderedAccessView(raw, &d, &w[1]));
	ID3D11ShaderResourceView *v = view(from);
	ctx->CSSetShader(cs("cs_items"), NULL, 0);
	ctx->CSSetShaderResources(0, 1, &v);
	ctx->CSSetUnorderedAccessViews(0, 2, w, NULL);
	ctx->Dispatch(1, 1, 1);
	ID3D11Buffer *back = buffer(0, NULL, sizeof in, D3D11_USAGE_STAGING);
	D3D11_MAPPED_SUBRESOURCE m = {};
	ctx->CopyResource(back, to);
	OK(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m));
	got = (Item *)m.pData;
	int wrong = 0;
	for (UINT i = 0; got && i < 64; i++)
		wrong += got[i].n != i * 3 + 1 || fabsf(got[i].v - (float)i) > 1e-4f;
	CHECK_(got && !wrong);
	ctx->Unmap(back, 0);
	const D3D11_BOX box = { 0, 0, 0, 16, 1, 1 };
	ctx->CopySubresourceRegion(back, 0, 32, 0, 0, raw, 0, &box);
	OK(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m));
	CHECK_(m.pData && ((UINT *)m.pData)[8] == sum);
	ctx->Unmap(back, 0);

	// appended: 22 numbers, and their count
	ID3D11Buffer *list = buffer(D3D11_BIND_UNORDERED_ACCESS, NULL, 256, D3D11_USAGE_DEFAULT, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4);
	d.Format = DXGI_FORMAT_UNKNOWN;
	d.Buffer.NumElements = 64;
	d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND;
	ID3D11UnorderedAccessView *a[2] = {};
	OK(dev->CreateUnorderedAccessView(list, &d, &a[0]));
	const UINT first[2] = { 0, 0 };
	ctx->CSSetShader(cs("cs_append"), NULL, 0);
	ctx->CSSetUnorderedAccessViews(0, 2, a, first);
	ctx->Dispatch(1, 1, 1);
	ctx->CopyStructureCount(back, 0, a[0]);
	OK(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m));
	CHECK_(m.pData && *(UINT *)m.pData == 22);
	ctx->Unmap(back, 0);
	const D3D11_BOX all = { 0, 0, 0, 88, 1, 1 };
	ctx->CopySubresourceRegion(back, 0, 0, 0, 0, list, 0, &all);
	OK(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m));
	UINT total = 0;
	for (UINT i = 0; m.pData && i < 22; i++)
		total += ((UINT *)m.pData)[i];
	CHECK_(total == 3 * 21 * 22 / 2);
	ctx->Unmap(back, 0);
}

// ---- the second half: shapes, formats, copies, what runs beside the drawing

static UINT rnd()			// the same numbers everywhere
{
	static UINT x = 1;
	x = x * 1664525 + 1013904223;
	return x >> 8 ^ x << 20;
}

static ID3D11Buffer *constants(float x, float y = 0)
{
	float k[24] = {};
	k[20] = x;
	k[21] = y;
	return buffer(D3D11_BIND_CONSTANT_BUFFER, k, sizeof k);
}

// a picture over the whole target by one pixel shader
static void full(const char *shader, ID3D11ShaderResourceView *v, ID3D11SamplerState *s = NULL, float x = 0)
{
	ID3D11Buffer *b = constants(x);
	ctx->IASetInputLayout(NULL);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(vs("vs_full"), NULL, 0);
	ctx->PSSetShader(ps(shader), NULL, 0);
	ctx->PSSetShaderResources(0, 1, &v);
	ctx->PSSetSamplers(0, 1, &s);
	ctx->PSSetConstantBuffers(0, 1, &b);
	ctx->Draw(3, 0);
	b->Release();
}

static void Shapes()
{
	static UINT data[6][32 * 32];
	D3D11_SUBRESOURCE_DATA d[6];
	for (int f = 0; f < 6; f++) {
		for (int i = 0; i < 32 * 32; i++)
			data[f][i] = 0xff000000u | (UINT)(i % 32 * 8) | (UINT)(i / 32 * 8) << 8 | (UINT)(f * 50) << 16;
		d[f] = { data[f], 128, 0 };
	}
	ID3D11SamplerState *s = sampler(D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP);
	Target t = start();
	ID3D11Texture2D *c = texture(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, d, 1, 6, 1, D3D11_RESOURCE_MISC_TEXTURECUBE);
	full("ps_cube", view(c), s, 0);
	save("cube_front", t.t);
	AT(64, 64, 124, 124, 0, 255, 8);			// the face +x is the first one
	full("ps_cube", view(c), s, 1);
	save("cube_around", t.t);
	t = start();
	ID3D11Texture2D *a = texture(32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, d, 1, 6);
	full("ps_sheet", view(a), s);
	save("array", t.t);
	for (int i = 0; i < 4; i++)
		AT((UINT)(16 + 32 * i), 64, (4 + 8 * i) * 8, 128, i * 50, 255);
	static UINT cube[16 * 16 * 16];
	for (int i = 0; i < 16 * 16 * 16; i++)
		cube[i] = 0xff000000u | (UINT)(i % 16 * 16) | (UINT)(i / 16 % 16 * 16) << 8 | (UINT)(i / 256 * 16) << 16;
	const D3D11_TEXTURE3D_DESC e = { 16, 16, 16, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
	const D3D11_SUBRESOURCE_DATA ed = { cube, 64, 1024 };
	ID3D11Texture3D *solid = NULL;
	OK(dev->CreateTexture3D(&e, &ed, &solid));
	t = start();
	full("ps_solid", view(solid), sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP), 0.5f);
	save("solid", t.t);
	AT(64, 64, 122, 122, 120, 255, 3);
}

static void Mips()
{
	ID3D11Texture2D *t = Checker(D3D11_BIND_RENDER_TARGET, 5);
	ID3D11ShaderResourceView *v = view(t);
	ctx->UpdateSubresource(t, 0, NULL, checker, 64, 0);
	ctx->GenerateMips(v);
	for (UINT i = 0; i < 5; i++) {
		char name[16];
		snprintf(name, sizeof name, "mip%u", i);
		save(name, t, i);
	}
	Target o = start();
	full("ps_level", v, sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR), 1.5f);
	save("between_mips", o.t);
}

static const struct { DXGI_FORMAT f; UINT bytes; char kind; UINT keep, set; const char *name; } formats[] = {	// bytes: of a pixel or a block of 16; keep, set: no infinities and no denormals
#define F(f, bytes, kind, keep, set) { DXGI_FORMAT_##f, bytes, kind, keep, set, #f }
	F(R32G32B32A32_FLOAT, 16, 'f', 0xbfffffff, 0x20000000), F(R32G32B32_FLOAT, 12, 'f', 0xbfffffff, 0x20000000), F(R16G16B16A16_FLOAT, 8, 'f', 0xbfffbfff, 0x20002000), F(R16G16B16A16_UNORM, 8, 'f', ~0u, 0),
	F(R16G16B16A16_SNORM, 8, 'f', ~0u, 0), F(R32G32_FLOAT, 8, 'f', 0xbfffffff, 0x20000000), F(R10G10B10A2_UNORM, 4, 'f', ~0u, 0), F(R11G11B10_FLOAT, 4, 'f', 0x7fdffbff, 0), F(R8G8B8A8_UNORM, 4, 'f', ~0u, 0),
	F(R8G8B8A8_UNORM_SRGB, 4, 'f', ~0u, 0), F(R8G8B8A8_SNORM, 4, 'f', ~0u, 0), F(R16G16_FLOAT, 4, 'f', 0xbfffbfff, 0x20002000), F(R16G16_UNORM, 4, 'f', ~0u, 0), F(R16G16_SNORM, 4, 'f', ~0u, 0),
	F(R32_FLOAT, 4, 'f', 0xbfffffff, 0x20000000), F(R8G8_UNORM, 2, 'f', ~0u, 0), F(R8G8_SNORM, 2, 'f', ~0u, 0), F(R16_FLOAT, 2, 'f', 0xbfffbfff, 0x20002000), F(R16_UNORM, 2, 'f', ~0u, 0), F(R16_SNORM, 2, 'f', ~0u, 0),
	F(R8_UNORM, 1, 'f', ~0u, 0), F(R8_SNORM, 1, 'f', ~0u, 0), F(A8_UNORM, 1, 'f', ~0u, 0), F(R9G9B9E5_SHAREDEXP, 4, 'f', ~0u, 0), F(B8G8R8A8_UNORM, 4, 'f', ~0u, 0), F(B8G8R8X8_UNORM, 4, 'f', ~0u, 0),
	F(B8G8R8A8_UNORM_SRGB, 4, 'f', ~0u, 0), F(B8G8R8X8_UNORM_SRGB, 4, 'f', ~0u, 0), F(B5G6R5_UNORM, 2, 'f', ~0u, 0), F(B5G5R5A1_UNORM, 2, 'f', ~0u, 0), F(B4G4R4A4_UNORM, 2, 'f', ~0u, 0),
	F(BC1_UNORM, 8, 'b', ~0u, 0), F(BC1_UNORM_SRGB, 8, 'b', ~0u, 0), F(BC2_UNORM, 16, 'b', ~0u, 0), F(BC2_UNORM_SRGB, 16, 'b', ~0u, 0), F(BC3_UNORM, 16, 'b', ~0u, 0), F(BC3_UNORM_SRGB, 16, 'b', ~0u, 0),
	F(BC4_UNORM, 8, 'b', ~0u, 0), F(BC4_SNORM, 8, 'b', ~0u, 0), F(BC5_UNORM, 16, 'b', ~0u, 0), F(BC5_SNORM, 16, 'b', ~0u, 0), F(BC6H_UF16, 16, 'b', ~0u, 0), F(BC6H_SF16, 16, 'b', ~0u, 0), F(BC7_UNORM, 16, 'b', ~0u, 0),
	F(BC7_UNORM_SRGB, 16, 'b', ~0u, 0),
	F(R32G32B32A32_UINT, 16, 'u', ~0u, 0), F(R32G32B32_UINT, 12, 'u', ~0u, 0), F(R16G16B16A16_UINT, 8, 'u', ~0u, 0), F(R32G32_UINT, 8, 'u', ~0u, 0), F(R10G10B10A2_UINT, 4, 'u', ~0u, 0), F(R8G8B8A8_UINT, 4, 'u', ~0u, 0),
	F(R16G16_UINT, 4, 'u', ~0u, 0), F(R32_UINT, 4, 'u', ~0u, 0), F(R8G8_UINT, 2, 'u', ~0u, 0), F(R16_UINT, 2, 'u', ~0u, 0), F(R8_UINT, 1, 'u', ~0u, 0),
	F(R32G32B32A32_SINT, 16, 's', ~0u, 0), F(R16G16B16A16_SINT, 8, 's', ~0u, 0), F(R8G8B8A8_SINT, 4, 's', ~0u, 0), F(R16G16_SINT, 4, 's', ~0u, 0), F(R32_SINT, 4, 's', ~0u, 0), F(R16_SINT, 2, 's', ~0u, 0), F(R8_SINT, 1, 's', ~0u, 0),
#undef F
};

static void Formats()
{
	static UINT data[1024];
	for (const auto &f : formats) {
		UINT support = 0;
		OK(dev->CheckFormatSupport(f.f, &support));
		CHECK_(support & D3D11_FORMAT_SUPPORT_TEXTURE2D);
		for (UINT &x : data)
			x = (rnd() & f.keep) | f.set;
		const bool blocks = f.kind == 'b';
		const D3D11_SUBRESOURCE_DATA d = { data, blocks ? f.bytes * 4 : f.bytes * 16, 0 };
		ID3D11Texture2D *t = texture(16, 16, f.f, D3D11_BIND_SHADER_RESOURCE, &d);
		if (!t)
			continue;
		ctx->ClearState();
		Target o = target(f.kind == 'u' ? DXGI_FORMAT_R32G32B32A32_UINT : f.kind == 's' ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, 16);
		ctx->OMSetRenderTargets(1, &o.v, NULL);
		viewport(0, 0, 16, 16);
		full(f.kind == 'u' ? "ps_uint" : f.kind == 's' ? "ps_sint" : "ps_load", view(t));
		save(f.name, o.t, 0, 16);
	}
}

static void Samples()
{
	ctx->ClearState();
	UINT levels = 0;
	OK(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &levels));
	CHECK_(levels >= 1);
	const float grey[4] = { 0.2f, 0.2f, 0.2f, 1 };
	Target m = target(DXGI_FORMAT_R8G8B8A8_UNORM, 4), t = target();
	ctx->ClearRenderTargetView(m.v, grey);
	ctx->OMSetRenderTargets(1, &m.v, NULL);
	viewport(0, 0, W, H);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	stream(triangle, 3, "vs_bare");
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->Draw(3, 0);
	ctx->ResolveSubresource(t.t, 0, m.t, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
	save("resolved", t.t);
	AT(2, 2, 51, 51, 51, 255);
	AT(64, 64, 64, 127, 64, 255, 3);
	ctx->OMSetRenderTargets(1, &t.v, NULL);
	for (int i = 0; i < 4; i++) {
		char name[16];
		snprintf(name, sizeof name, "sample%d", i);
		full("ps_sample", view(m.t), NULL, (float)i);
		save(name, t.t);
	}
}

static void Copies()
{
	ctx->ClearState();
	ID3D11Texture2D *from = Checker(), *to = texture(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
	ID3D11RenderTargetView *v = NULL;
	OK(dev->CreateRenderTargetView(to, NULL, &v));
	const float blue[4] = { 0, 0, 1, 1 };
	ctx->ClearRenderTargetView(v, blue);
	const D3D11_BOX box = { 4, 2, 0, 12, 10, 1 };
	ctx->CopySubresourceRegion(to, 0, 20, 30, 0, from, 0, &box);
	ctx->CopySubresourceRegion(to, 0, 60, 30, 0, from, 0, NULL);
	static UINT data[32 * 32];
	for (UINT i = 0; i < 1024; i++)
		data[i] = 0xff00ff00 | i;
	const D3D11_BOX part = { 90, 100, 0, 110, 110, 1 };
	ctx->UpdateSubresource(to, 0, &part, data, 128, 0);
	// written through a staging texture, in two maps
	const D3D11_TEXTURE2D_DESC d = { 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0 };
	ID3D11Texture2D *s = NULL;
	D3D11_MAPPED_SUBRESOURCE m = {};
	OK(dev->CreateTexture2D(&d, NULL, &s));
	for (int half = 0; half < 2; half++) {
		OK(ctx->Map(s, 0, half ? D3D11_MAP_READ_WRITE : D3D11_MAP_WRITE, 0, &m));
		for (int y = half * 8; y < half * 8 + 8; y++)
			for (int x = 0; x < 16; x++)
				((UINT *)((BYTE *)m.pData + (UINT)y * m.RowPitch))[x] = half ? 0xff00ffff : 0xffff00ff;
		ctx->Unmap(s, 0);
	}
	ctx->CopySubresourceRegion(to, 0, 5, 100, 0, s, 0, NULL);
	save("copies", to);
	AT(0, 0, 0, 0, 255, 255);
	AT(90, 100, 0, 255, 0, 255);
	AT(109, 109, (9 * 32 + 19) & 255, 255, 0, 255);
	AT(6, 101, 255, 0, 255, 255);
	AT(6, 110, 255, 255, 0, 255);
	const UINT p = checker[2 * 16 + 4];
	AT(20, 30, p & 255, p >> 8 & 255, p >> 16 & 255, 255);
	// dynamic texture: new contents for each draw
	const D3D11_TEXTURE2D_DESC e = { 4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0 };
	ID3D11Texture2D *n = NULL;
	OK(dev->CreateTexture2D(&e, NULL, &n));
	ID3D11ShaderResourceView *nv = view(n);
	Target t = start();
	for (int i = 0; i < 4; i++) {
		OK(ctx->Map(n, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
		for (int y = 0; y < 4; y++)
			for (int x = 0; x < 4; x++)
				((UINT *)((BYTE *)m.pData + (UINT)y * m.RowPitch))[x] = 0xff000000u | (UINT)(i * 60) | (UINT)(x * 60) << 8 | (UINT)(y * 60) << 16;
		ctx->Unmap(n, 0);
		viewport((float)(i % 2 * 64), (float)(i / 2 * 64), 64, 64);
		full("ps_full_tex", nv, sampler(D3D11_FILTER_MIN_MAG_MIP_POINT));
	}
	save("dynamic", t.t);
	for (UINT i = 0; i < 4; i++)
		AT(i % 2 * 64 + 40, i / 2 * 64 + 24, (int)i * 60, 120, 60, 255);
}

static void Queries()
{
	Target t = start();
	ID3D11Query *q[4] = {};
	static const D3D11_QUERY kind[4] = { D3D11_QUERY_OCCLUSION, D3D11_QUERY_PIPELINE_STATISTICS, D3D11_QUERY_TIMESTAMP_DISJOINT, D3D11_QUERY_EVENT };
	for (int i = 0; i < 4; i++) {
		const D3D11_QUERY_DESC d = { kind[i], 0 };
		OK(dev->CreateQuery(&d, &q[i]));
	}
	const D3D11_QUERY_DESC td = { D3D11_QUERY_TIMESTAMP, 0 }, pd = { D3D11_QUERY_OCCLUSION_PREDICATE, 0 };
	ID3D11Query *stamp[2] = {};
	ID3D11Predicate *seen = NULL, *unseen = NULL;
	OK(dev->CreateQuery(&td, &stamp[0]));
	OK(dev->CreateQuery(&td, &stamp[1]));
	OK(dev->CreatePredicate(&pd, &seen));
	OK(dev->CreatePredicate(&pd, &unseen));
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->Begin(q[2]);
	ctx->End(stamp[0]);
	ctx->Begin(q[0]);
	ctx->Begin(q[1]);
	ctx->Begin(seen);
	rect(-0.5f, -0.5f, 0.5f, 0.5f, 0, 1, 0, 0);
	ctx->End(seen);
	ctx->End(q[1]);
	ctx->End(q[0]);
	ctx->Begin(unseen);
	rect(2, 2, 3, 3, 0, 1, 0, 0);
	ctx->End(unseen);
	ctx->End(stamp[1]);
	ctx->End(q[2]);
	ctx->End(q[3]);
	UINT64 n = 0, at0 = 0, at1 = 0;
	BOOL done = FALSE;
	D3D11_QUERY_DATA_PIPELINE_STATISTICS s = {};
	D3D11_QUERY_DATA_TIMESTAMP_DISJOINT f = {};
	while (ctx->GetData(q[3], &done, sizeof done, 0) == S_FALSE) {}
	CHECK_(done);
	OK(ctx->GetData(q[0], &n, sizeof n, 0));
	CHECK_(n == 64 * 64);
	OK(ctx->GetData(q[1], &s, sizeof s, 0));
	CHECK_(s.IAVertices == 4 && s.IAPrimitives == 2 && s.VSInvocations >= 3 && s.CInvocations == 2 && s.CPrimitives == 2 && s.PSInvocations >= 64 * 64);
	if (getenv("SHOW"))
		printf("vertices %u primitives %u vs %u clipper %u %u ps %u\n", (UINT)s.IAVertices, (UINT)s.IAPrimitives, (UINT)s.VSInvocations, (UINT)s.CInvocations, (UINT)s.CPrimitives, (UINT)s.PSInvocations);
	OK(ctx->GetData(q[2], &f, sizeof f, 0));
	OK(ctx->GetData(stamp[0], &at0, sizeof at0, 0));
	OK(ctx->GetData(stamp[1], &at1, sizeof at1, 0));
	CHECK_(f.Frequency && at1 >= at0);
	ctx->SetPredication(unseen, FALSE);				// draws while the predicate is not FALSE
	rect(-1, 0.5f, 0, 1, 0, 0, 1, 0);
	ctx->SetPredication(seen, FALSE);
	rect(0, 0.5f, 1, 1, 0, 0, 0, 1);
	ctx->SetPredication(NULL, FALSE);
	save("queries", t.t);
	AT(32, 16, 51, 51, 51, 255);
	AT(96, 16, 0, 0, 255, 255);
	AT(64, 64, 255, 0, 0, 255);
}

static void Lists()
{
	Target t = start();
	ID3D11DeviceContext *d = NULL;
	ID3D11CommandList *list[2] = {};
	OK(dev->CreateDeferredContext(0, &d));
	ID3D11Buffer *k = buffer(D3D11_BIND_CONSTANT_BUFFER, NULL, 96, D3D11_USAGE_DYNAMIC);
	const V quad[] = { { { -1, 1, 0 }, { 1, 1, 1, 1 }, {} }, { { 1, 1, 0 }, { 1, 1, 1, 1 }, {} }, { { -1, -1, 0 }, { 1, 1, 1, 1 }, {} }, { { 1, -1, 0 }, { 1, 1, 1, 1 }, {} } };
	ID3D11DeviceContext *now = ctx;
	ctx = d;
	for (int l = 0; l < 2; l++) {
		d->OMSetRenderTargets(1, &t.v, NULL);
		viewport(0, 0, W, H);
		stream(quad, 4, "vs_flat");
		d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		d->VSSetShader(vs("vs_flat"), NULL, 0);
		d->PSSetShader(ps("ps_color"), NULL, 0);
		d->VSSetConstantBuffers(0, 1, &k);
		d->PSSetConstantBuffers(0, 1, &k);
		for (int i = 0; i < 4; i++) {
			const float c[24] = { 0.2f, 0, 0, 0, 0, 0.4f, 0, 0, 0, 0, 1, 0, -0.75f + 0.5f * (float)i, l ? -0.5f : 0.5f, 0, 1, (float)i / 3, l ? 1.f : 0.f, 1, 1 };
			D3D11_MAPPED_SUBRESOURCE m = {};
			OK(d->Map(k, 0, D3D11_MAP_WRITE_DISCARD, 0, &m));
			memcpy(m.pData, c, sizeof c);
			d->Unmap(k, 0);
			d->Draw(4, 0);
		}
		OK(d->FinishCommandList(FALSE, &list[l]));
	}
	ctx = now;
	const float black[4] = { 0, 0, 0, 1 };
	ctx->ExecuteCommandList(list[0], TRUE);
	ctx->ClearRenderTargetView(t.v, black);			// gone; the second run draws it again
	ctx->ExecuteCommandList(list[1], FALSE);
	ctx->ExecuteCommandList(list[0], FALSE);
	save("lists", t.t);
	for (int i = 0; i < 4; i++) {
		AT((UINT)(16 + 32 * i), 32, i * 85, 0, 255, 255);
		AT((UINT)(16 + 32 * i), 96, i * 85, 255, 255, 255);
	}
	AT(0, 64, 0, 0, 0, 255);
}

static void StreamOut()
{
	Target t = start();
	const D3D11_SO_DECLARATION_ENTRY e[] = { { 0, "SV_Position", 0, 0, 4, 0 }, { 0, "COLOR", 0, 0, 4, 0 } };
	const UINT stride = 32, offset = 0;
	const Code &c = code("gs_square");
	ID3D11GeometryShader *g = NULL;
	OK(dev->CreateGeometryShaderWithStreamOutput(c.data, c.size, e, 2, &stride, 1, 0, NULL, &g));
	ID3D11Buffer *b = buffer(D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER, NULL, 4096), *none = NULL;
	V v[2] = { { { -0.5f, 0.5f, 0 }, { 1, 0, 0, 1 }, {} }, { { 0.5f, -0.5f, 0 }, { 0, 1, 0, 1 }, {} } };
	stream(v, 2, "vs_dot");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
	ctx->VSSetShader(vs("vs_dot"), NULL, 0);
	ctx->GSSetShader(g, NULL, 0);
	ctx->SOSetTargets(1, &b, &offset);
	ctx->Draw(2, 0);				// two strips of two triangles: twelve vertices
	ctx->SOSetTargets(1, &none, &offset);
	ctx->GSSetShader(NULL, NULL, 0);
	ID3D11Buffer *back = buffer(0, NULL, 4096, D3D11_USAGE_STAGING);
	D3D11_MAPPED_SUBRESOURCE m = {};
	ctx->CopyResource(back, b);
	OK(ctx->Map(back, 0, D3D11_MAP_READ, 0, &m));
	const float *f = (const float *)m.pData;
	CHECK_(f && fabsf(f[0] + 0.7f) < 1e-5f && fabsf(f[1] - 0.7f) < 1e-5f && f[3] == 1 && f[4] == 1 && f[5] == 0);
	CHECK_(f && fabsf(f[6 * 8] - 0.3f) < 1e-5f && fabsf(f[6 * 8 + 1] + 0.3f) < 1e-5f && f[6 * 8 + 5] == 1);
	ctx->Unmap(back, 0);
	// drawn from there, as many as were written
	static const D3D11_INPUT_ELEMENT_DESC in[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
	const Code &w = code("vs_bare");
	ID3D11InputLayout *l = NULL;
	OK(dev->CreateInputLayout(in, 3, w.data, w.size, &l));
	ctx->IASetInputLayout(l);
	ctx->IASetVertexBuffers(0, 1, &b, &stride, &offset);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->DrawAuto();
	save("stream_out", t.t);
	AT(32, 32, 255, 0, 0, 255);
	AT(96, 96, 0, 255, 0, 255);
	AT(64, 64, 51, 51, 51, 255);
}

static void Indirect()
{
	Target t = start();
	const UINT args[] = { 0, 3, 1, 0, 0, 6, 1, 0, 0, 0 };
	ID3D11Buffer *a = buffer(0, args, sizeof args, D3D11_USAGE_DEFAULT, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS);
	const WORD index[] = { 0, 1, 2, 2, 1, 3 };
	ID3D11Buffer *i = buffer(D3D11_BIND_INDEX_BUFFER, index, sizeof index);
	stream(triangle, 3, "vs_bare");
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	viewport(0, 0, 64, 128);
	ctx->DrawInstancedIndirect(a, 4);
	const V quad[] = { { { -1, 1, 0 }, { 1, 1, 0, 1 }, {} }, { { 1, 1, 0 }, { 1, 1, 0, 1 }, {} }, { { -1, -1, 0 }, { 1, 1, 0, 1 }, {} }, { { 1, -1, 0 }, { 1, 1, 0, 1 }, {} } };
	stream(quad, 4, "vs_bare");
	viewport(70, 10, 50, 50);
	ctx->IASetIndexBuffer(i, DXGI_FORMAT_R16_UINT, 0);
	ctx->DrawIndexedInstancedIndirect(a, 20);
	save("indirect", t.t);
	AT(32, 64, 64, 127, 64, 255, 4);
	AT(95, 35, 255, 255, 0, 255);
}

static void Shadow()
{
	ctx->ClearState();
	ID3D11Texture2D *z = texture(W, H, DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
	D3D11_DEPTH_STENCIL_VIEW_DESC d = { DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_DSV_DIMENSION_TEXTURE2D, 0, {} };
	D3D11_SHADER_RESOURCE_VIEW_DESC v = {};
	ID3D11DepthStencilView *dv = NULL;
	OK(dev->CreateDepthStencilView(z, &d, &dv));
	ctx->ClearDepthStencilView(dv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 7);
	ctx->OMSetRenderTargets(0, NULL, dv);
	viewport(0, 0, W, H);
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	rect(-0.5f, -0.5f, 0.5f, 0.5f, 0.25f, 0, 0, 0);
	Target t = start();
	v.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	v.Texture2D.MipLevels = 1;
	full("ps_shadow", view(z, &v), sampler(D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_COMPARISON_LESS));
	save("shadow", t.t);			// lit where 0.5 < depth
	AT(64, 64, 0, 0, 0, 0);
	AT(8, 8, 255, 255, 255, 255);
	full("ps_load", view(z, &v));
	save("depth_as_red", t.t);
	AT(64, 64, 64, 0, 0, 255);
	Target u = target(DXGI_FORMAT_R32G32B32A32_UINT);
	ctx->OMSetRenderTargets(1, &u.v, NULL);
	v.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
	full("ps_uint", view(z, &v));
	save("stencil_as_green", u.t, 0, 16);
	CHECK_(((UINT *)pixels)[1] == 7);
}

static void Views()
{
	// a buffer read with a format, and counters written by a pixel shader beside its colour
	Target t = start();
	static BYTE data[16 * 16 * 4];
	for (BYTE &b : data)
		b = (BYTE)rnd();
	ID3D11Buffer *b = buffer(D3D11_BIND_SHADER_RESOURCE, data, sizeof data);
	D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
	d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	d.Buffer.NumElements = 256;
	full("ps_words", view(b, &d));
	save("words", t.t);
	AT(8 * 5 + 3, 8 * 7 + 3, data[(7 * 16 + 5) * 4], data[(7 * 16 + 5) * 4 + 1], data[(7 * 16 + 5) * 4 + 2], data[(7 * 16 + 5) * 4 + 3]);
	t = start();
	ID3D11Texture2D *n = texture(16, 16, DXGI_FORMAT_R32_UINT, D3D11_BIND_UNORDERED_ACCESS);
	ID3D11UnorderedAccessView *u = NULL;
	OK(dev->CreateUnorderedAccessView(n, NULL, &u));
	const UINT zero[4] = {};
	ctx->ClearUnorderedAccessViewUint(u, zero);
	ctx->OMSetRenderTargetsAndUnorderedAccessViews(1, &t.v, NULL, 1, 1, &u, NULL);
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_touch"), NULL, 0);
	rect(-1, -1, 0, 1, 0, 1, 0, 0);
	rect(-1, 0, 1, 1, 0, 0, 1, 0);
	save("touched", n);
	CHECK_(((UINT *)pixels)[0] == 128 && ((UINT *)pixels)[15] == 64 && ((UINT *)pixels)[15 * 16] == 64 && ((UINT *)pixels)[255] == 0);
	save("touching", t.t);
	AT(96, 32, 0, 255, 0, 255);
}

// ---- windows ------------------------------------------------------------------------------------------

static HWND window(UINT w, UINT h)
{
#ifdef _WIN32
	HMODULE u = LoadLibraryA("user32.dll");
	auto make = (HWND (WINAPI *)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID))(void *)GetProcAddress(u, "CreateWindowExA");
	auto desktop = (HWND (WINAPI *)(void))(void *)GetProcAddress(u, "GetDesktopWindow");
	return make ? make(0, "STATIC", "t_d3d11", WS_POPUP | WS_VISIBLE, 0, 0, (int)w, (int)h, NULL, NULL, NULL, NULL) : desktop();
#else
	return fake_window((int)w, (int)h);
#endif
}

// the window shows what save() read last; a while may pass until the display server has it
static bool shows(HWND h, UINT w, UINT hh)
{
#ifndef _WIN32
	static UINT got[512 * 512];
	for (int tries = 0; tries < 200; tries++) {
		if (!fake_screen(h, got))
			return true;			// no display server
		UINT wrong = 0;
		for (UINT i = 0; i < w * hh; i++)
			wrong += got[i] != ((UINT)pixels[i * 4] << 16 | (UINT)pixels[i * 4 + 1] << 8 | pixels[i * 4 + 2]);
		if (!wrong)
			return true;
		usleep(5000);
	}
	for (UINT i = 0, told = 0; i < w * hh && told < 1; i++)
		if (got[i] != ((UINT)pixels[i * 4] << 16 | (UINT)pixels[i * 4 + 1] << 8 | pixels[i * 4 + 2])) {
			printf("     the window has %06x at %u,%u, the back buffer %02x%02x%02x\n", got[i], i % w, i / w, pixels[i * 4], pixels[i * 4 + 1], pixels[i * 4 + 2]);
			told++;
		}
	return false;
#else
	(void)h; (void)w; (void)hh;
	return true;
#endif
}

static IDXGIFactory2 *factory()
{
	IDXGIDevice *d = NULL;
	IDXGIAdapter *a = NULL;
	IDXGIFactory2 *f = NULL;
	OK(dev->QueryInterface(IID_IDXGIDevice, (void **)&d));
	OK(d->GetAdapter(&a));
	OK(a->GetParent(IID_IDXGIFactory2, (void **)&f));
	d->Release();
	a->Release();
	return f;
}

static ID3D11Texture2D *backbuffer(IDXGISwapChain *s, ID3D11RenderTargetView **v)
{
	ID3D11Texture2D *t = NULL;
	OK(s->GetBuffer(0, IID_ID3D11Texture2D, (void **)&t));
	OK(dev->CreateRenderTargetView(t, NULL, v));
	return t;
}

static void Swap()
{
	const HWND w = window(W, H);
	IDXGIFactory2 *f = factory();
	DXGI_SWAP_CHAIN_DESC d = { { W, H, { 60, 1 }, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED }, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, 1, w, TRUE, DXGI_SWAP_EFFECT_DISCARD, 0 };
	IDXGISwapChain *s = NULL;
	ID3D11RenderTargetView *v = NULL;
	OK(f->CreateSwapChain(dev, &d, &s));
	if (!s)
		return;
	ID3D11Texture2D *t = backbuffer(s, &v);
	const float grey[4] = { 0.2f, 0.2f, 0.2f, 1 };
	ctx->ClearState();
	ctx->ClearRenderTargetView(v, grey);
	ctx->OMSetRenderTargets(1, &v, NULL);
	viewport(0, 0, W, H);
	stream(triangle, 3, "vs_bare");
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_bare"), NULL, 0);
	ctx->Draw(3, 0);
	save("swap", t);
	AT(64, 64, 64, 127, 64, 255, 3);
	OK(s->Present(0, 0));
	CHECK_(shows(w, W, H));
	for (int i = 0; i < 60; i++) {			// frame after frame; the last one stays
		const float c[4] = { (float)i / 59, 0, 1 - (float)i / 59, 1 };
		ctx->ClearRenderTargetView(v, c);
		if (i == 59)
			save("swap_last", t);
		OK(s->Present(0, 0));
	}
	CHECK_(shows(w, W, H));
	AT(5, 5, 255, 0, 0, 255);

	CHECK_(s->ResizeBuffers(0, 64, 48, DXGI_FORMAT_UNKNOWN, 0) == DXGI_ERROR_INVALID_CALL);	// the program still holds the old buffer
	ctx->ClearState();
	v->Release();
	t->Release();
	OK(s->ResizeBuffers(0, 64, 48, DXGI_FORMAT_UNKNOWN, 0));
	OK(s->GetDesc(&d));
	CHECK_(d.BufferDesc.Width == 64 && d.BufferDesc.Height == 48 && d.BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM && d.OutputWindow == w && d.Windowed);
	t = backbuffer(s, &v);
	const float green[4] = { 0, 1, 0, 1 };
	ctx->ClearRenderTargetView(v, green);
	OK(s->Present(1, 0));				// stretched over the window
	Target whole = start();
	ctx->ClearRenderTargetView(whole.v, green);
	save("swap_stretched", whole.t);
	CHECK_(shows(w, W, H));
	v->Release();
	t->Release();
	CHECK_(s->Release() == 0);

	// the flip model: two buffers of which the program sees one, and Present takes it off the pipeline
	const HWND w2 = window(W, H);
	const DXGI_SWAP_CHAIN_DESC1 d1 = { W, H, DXGI_FORMAT_B8G8R8A8_UNORM, FALSE, { 1, 0 }, DXGI_USAGE_RENDER_TARGET_OUTPUT, 2, DXGI_SCALING_STRETCH, DXGI_SWAP_EFFECT_FLIP_DISCARD, DXGI_ALPHA_MODE_UNSPECIFIED, 0 };
	IDXGISwapChain1 *s1 = NULL;
	OK(f->CreateSwapChainForHwnd(dev, w2, &d1, NULL, NULL, &s1));
	if (s1) {
		ID3D11RenderTargetView *bound = NULL;
		t = backbuffer(s1, &v);
		ctx->OMSetRenderTargets(1, &v, NULL);
		ctx->ClearRenderTargetView(v, grey);
		OK(s1->Present(1, 0));
		ctx->OMGetRenderTargets(1, &bound, NULL);
		CHECK_(!bound);
		// a view that turns colours into sRGB, though the buffer has no such format
		const D3D11_RENDER_TARGET_VIEW_DESC e = { DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, D3D11_RTV_DIMENSION_TEXTURE2D, {} };
		ID3D11RenderTargetView *linear = NULL;
		OK(dev->CreateRenderTargetView(t, &e, &linear));
		const float quarter[4] = { 0.25f, 0.5f, 0.75f, 1 };
		if (linear) {
			ctx->ClearRenderTargetView(linear, quarter);
			save("swap_srgb", t);
			AT(9, 9, 225, 188, 137, 255);		// blue first
			linear->Release();
		}
		OK(s1->Present(0, 0));
		v->Release();
		t->Release();
		CHECK_(s1->Release() == 0);
	}
	f->Release();
}

// what a program may ask the graphics card
static void Card()
{
	IDXGIFactory2 *f = factory();
	IDXGIAdapter *a = NULL, *none = NULL;
	IDXGIOutput *o = NULL;
	DXGI_ADAPTER_DESC d = {};
	OK(f->EnumAdapters(0, &a));
	OK(a->GetDesc(&d));
	CHECK_(d.Description[0] && d.VendorId && d.DedicatedVideoMemory + d.SharedSystemMemory >= 256u << 20);
	CHECK_(f->EnumAdapters(99, &none) == DXGI_ERROR_NOT_FOUND && !none);
	if (a->EnumOutputs(0, &o) == S_OK) {
		DXGI_OUTPUT_DESC od = {};
		UINT n = 0;
		OK(o->GetDesc(&od));
		CHECK_(od.DeviceName[0] && od.AttachedToDesktop && od.DesktopCoordinates.right > od.DesktopCoordinates.left);
		OK(o->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, NULL));
		CHECK_(n > 0);
		DXGI_MODE_DESC *all = (DXGI_MODE_DESC *)calloc(n, sizeof *all);
		OK(o->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, all));
		CHECK_(all[0].Width >= 320 && all[0].RefreshRate.Numerator && all[0].RefreshRate.Denominator && all[n - 1].Width >= all[0].Width);
		free(all);
		o->Release();
	}
	a->Release();
	CHECK_(f->Release() <= 1);
	D3D11_FEATURE_DATA_THREADING t = {};
	OK(dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &t, sizeof t));
}

// objects live as long as somebody holds them: the program, or the context they are bound to
static void Lives()
{
	ctx->ClearState();
	ID3D11Texture2D *c = Checker();
	ID3D11ShaderResourceView *v = view(c), *back = NULL;
	CHECK_(c->Release() == 0);				// the view keeps the texture
	ID3D11Resource *r = NULL;
	v->GetResource(&r);
	CHECK_(r != NULL);
	D3D11_TEXTURE2D_DESC d = {};
	((ID3D11Texture2D *)r)->GetDesc(&d);
	CHECK_(d.Width == 16 && d.Height == 16);
	r->Release();
	ctx->PSSetShaderResources(3, 1, &v);
	CHECK_(v->Release() == 0);				// and the context the view
	ctx->PSGetShaderResources(3, 1, &back);
	CHECK_(back == v);
	Target t = start();
	full("ps_full_tex", back, sampler(D3D11_FILTER_MIN_MAG_MIP_POINT));
	save("lives", t.t);
	const UINT p = checker[3 * 16 + 5];
	AT(5 * 8 + 3, 3 * 8 + 3, p & 255, p >> 8 & 255, p >> 16 & 255, 255);
	if (back)
		back->Release();
	// equal states are one object
	ID3D11SamplerState *a = sampler(D3D11_FILTER_MIN_MAG_MIP_POINT), *b = sampler(D3D11_FILTER_MIN_MAG_MIP_POINT);
	CHECK_(a == b);
	// data hung on an object
	static const GUID id = { 1, 2, 3, { 4, 5, 6, 7, 8, 9, 10, 11 } };
	char got[8] = {};
	UINT n = sizeof got;
	OK(a->SetPrivateData(id, 6, "Hello"));
	OK(a->GetPrivateData(id, &n, got));
	CHECK_(n == 6 && !strcmp(got, "Hello"));
	// ten thousand buffers made and thrown away
	for (int i = 0; i < 10000; i++) {
		ID3D11Buffer *x = buffer(D3D11_BIND_VERTEX_BUFFER, &d, sizeof d);
		if (x)
			x->Release();
	}
}

// ---- threads: each makes objects and records commands while the main one draws

struct Worker { int n; ID3D11CommandList *list; ID3D11VertexShader *v; ID3D11PixelShader *p; ID3D11InputLayout *l; ID3D11RenderTargetView *t; ID3D11SamplerState *s; int failed; };
static void work(Worker *w)
{
	ID3D11DeviceContext *d = NULL;
	const float x = w->n & 1 ? 0.f : -1.f, y = w->n & 2 ? -1.f : 0.f;
	const V quad[] = { { { x, y + 1, 0 }, { 1, 1, 1, 1 }, { 0, 0 } }, { { x + 1, y + 1, 0 }, { 1, 1, 1, 1 }, { 1, 0 } }, { { x, y, 0 }, { 1, 1, 1, 1 }, { 0, 1 } }, { { x + 1, y, 0 }, { 1, 1, 1, 1 }, { 1, 1 } } };
	const D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
	const UINT stride = sizeof(V), offset = 0;
	w->failed += dev->CreateDeferredContext(0, &d) != S_OK;
	for (int i = 0; i < 200; i++) {
		// the last round's texture and buffer are the ones drawn with
		UINT texels[16];
		for (UINT &c : texels)
			c = 0xff000000u | (UINT)(w->n * 60 + 20) | (UINT)i << 8;
		const D3D11_TEXTURE2D_DESC td = { 4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		const D3D11_SUBRESOURCE_DATA ts = { texels, 16, 0 }, bs = { quad, 0, 0 };
		const D3D11_BUFFER_DESC bd = { sizeof quad, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
		ID3D11Texture2D *t = NULL;
		ID3D11ShaderResourceView *v = NULL;
		ID3D11Buffer *b = NULL;
		w->failed += dev->CreateTexture2D(&td, &ts, &t) != S_OK || dev->CreateShaderResourceView(t, NULL, &v) != S_OK || dev->CreateBuffer(&bd, &bs, &b) != S_OK;
		d->OMSetRenderTargets(1, &w->t, NULL);
		d->RSSetViewports(1, &vp);
		d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		d->IASetInputLayout(w->l);
		d->IASetVertexBuffers(0, 1, &b, &stride, &offset);
		d->VSSetShader(w->v, NULL, 0);
		d->PSSetShader(w->p, NULL, 0);
		d->PSSetShaderResources(0, 1, &v);
		d->PSSetSamplers(0, 1, &w->s);
		d->Draw(4, 0);
		ID3D11CommandList *l = NULL;
		w->failed += d->FinishCommandList(FALSE, &l) != S_OK;
		if (w->list)
			w->list->Release();		// recorded and never run
		w->list = l;
		b->Release();
		v->Release();
		t->Release();
	}
	d->Release();
}
#ifdef _WIN32
static DWORD WINAPI thread(void *w) { work((Worker *)w); return 0; }
#else
static void *thread(void *w) { work((Worker *)w); return NULL; }
#endif

static void Threads()
{
	Target t = start(), other = target();
	Worker w[4] = {};
	ID3D11VertexShader *v = vs("vs_bare");
	ID3D11PixelShader *p = ps("ps_tex");
	ID3D11InputLayout *l = layout("vs_bare");
	ID3D11SamplerState *s = sampler(D3D11_FILTER_MIN_MAG_MIP_POINT);
#ifdef _WIN32
	HANDLE h[4];
#else
	pthread_t h[4];
#endif
	for (int i = 0; i < 4; i++) {
		w[i] = { i, NULL, v, p, l, t.v, s, 0 };
#ifdef _WIN32
		h[i] = CreateThread(NULL, 0, thread, &w[i], 0, NULL);
#else
		pthread_create(&h[i], NULL, thread, &w[i]);
#endif
	}
	for (int i = 0; i < 300; i++) {
		const float c[4] = { (float)i / 299, 0, 0, 1 };
		ctx->ClearRenderTargetView(other.v, c);
		if (i % 50 == 0)
			ctx->Flush();
	}
	for (int i = 0; i < 4; i++) {
#ifdef _WIN32
		WaitForSingleObject(h[i], INFINITE);
		CloseHandle(h[i]);
#else
		pthread_join(h[i], NULL);
#endif
	}
	for (int i = 0; i < 4; i++) {
		CHECK_(!w[i].failed && w[i].list);
		ctx->ExecuteCommandList(w[i].list, FALSE);
		CHECK_(w[i].list->Release() == 0);
	}
	save("threads", t.t);
	for (UINT i = 0; i < 4; i++)
		AT((i & 1) * 64 + 32, (i >> 1) * 64 + 32, (int)i * 60 + 20, 199, 0, 255);
	save("beside", other.t);
	AT(1, 1, 255, 0, 0, 255);
}

// what is wrong is refused, and nothing is given back
static void Refused()
{
	ID3D11Buffer *b = (ID3D11Buffer *)1;
	D3D11_BUFFER_DESC d = { 0, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
	CHECK_(dev->CreateBuffer(&d, NULL, &b) == E_INVALIDARG);
	d.ByteWidth = 20;
	d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	CHECK_(dev->CreateBuffer(&d, NULL, &b) == E_INVALIDARG);		// not a multiple of 16
	d.ByteWidth = 64;
	d.Usage = D3D11_USAGE_IMMUTABLE;
	CHECK_(dev->CreateBuffer(&d, NULL, &b) == E_INVALIDARG);		// never any contents
	d.Usage = D3D11_USAGE_DEFAULT;
	OK(dev->CreateBuffer(&d, NULL, &b));
	D3D11_MAPPED_SUBRESOURCE m;
	CHECK_(FAILED(ctx->Map(b, 0, D3D11_MAP_READ, 0, &m)));
	ID3D11VertexShader *v = NULL;
	const Code &c = code("ps_bare");
	CHECK_(dev->CreateVertexShader(c.data, c.size, NULL, &v) == E_INVALIDARG && !v);	// a pixel shader
	CHECK_(dev->CreateVertexShader("nonsense", 8, NULL, &v) == E_INVALIDARG && !v);
	D3D11_TEXTURE2D_DESC t = { 20000, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
	ID3D11Texture2D *x = NULL;
	CHECK_(dev->CreateTexture2D(&t, NULL, &x) == E_INVALIDARG && !x);
	t.Width = 16;
	t.Format = DXGI_FORMAT_UNKNOWN;
	CHECK_(dev->CreateTexture2D(&t, NULL, &x) == E_INVALIDARG && !x);
	if (b)
		b->Release();
}

// ---- what the formats can do -----------------------------------------------------------------------

#include "formats11.h"

// what this device leaves out of it: OpenGL has no buffers of the first kinds and no volumes of BC1 to BC5
static const struct { DXGI_FORMAT f; UINT bits, bits2; } gaps[] = {
#define F(f, a, b) { DXGI_FORMAT_##f, a, b }
#define BUFFER_ D3D11_FORMAT_SUPPORT_BUFFER
	F(R16G16B16A16_SNORM, BUFFER_, 0), F(R10G10B10A2_UNORM, BUFFER_, 0), F(R10G10B10A2_UINT, BUFFER_ | D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER, 0), F(R11G11B10_FLOAT, BUFFER_, 0), F(R8G8B8A8_SNORM, BUFFER_, 0),
	F(R16G16_SNORM, BUFFER_, 0), F(R8G8_SNORM, BUFFER_, 0), F(R16_SNORM, BUFFER_, 0), F(R8_SNORM, BUFFER_, 0), F(B8G8R8A8_UNORM, BUFFER_, 0), F(B8G8R8X8_UNORM, BUFFER_ | D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER, 0),
#undef BUFFER_
#define VOLUME D3D11_FORMAT_SUPPORT_TEXTURE3D
	F(BC1_TYPELESS, VOLUME, 0), F(BC1_UNORM, VOLUME, 0), F(BC1_UNORM_SRGB, VOLUME, 0), F(BC2_TYPELESS, VOLUME, 0), F(BC2_UNORM, VOLUME, 0), F(BC2_UNORM_SRGB, VOLUME, 0), F(BC3_TYPELESS, VOLUME, 0),
	F(BC3_UNORM, VOLUME, 0), F(BC3_UNORM_SRGB, VOLUME, 0), F(BC4_TYPELESS, VOLUME, 0), F(BC4_UNORM, VOLUME, 0), F(BC4_SNORM, VOLUME, 0), F(BC5_TYPELESS, VOLUME, 0), F(BC5_UNORM, VOLUME, 0), F(BC5_SNORM, VOLUME, 0),
#undef VOLUME
	F(A8_UNORM, D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW, D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE),
	F(R32G32B32_FLOAT, D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE, 0), F(R32G32B32_UINT, D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD, 0), F(R32G32B32_SINT, D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD, 0),	// asked only of hardware that can draw into them
	F(R10G10B10_XR_BIAS_A2_UNORM, ~0u, ~0u), F(R8G8_B8G8_UNORM, ~0u, ~0u), F(G8R8_G8B8_UNORM, ~0u, ~0u),
#undef F
};

// a small texture, made and thrown away
static HRESULT make(UINT shape, DXGI_FORMAT f, UINT bind, UINT samples = 1, UINT quality = 0)
{
	ID3D11Resource *t = NULL;
	HRESULT hr;
	if (shape == D3D11_FORMAT_SUPPORT_TEXTURE1D) {
		const D3D11_TEXTURE1D_DESC d = { 64, 1, 1, f, D3D11_USAGE_DEFAULT, bind, 0, 0 };
		hr = dev->CreateTexture1D(&d, NULL, (ID3D11Texture1D **)&t);
	} else if (shape == D3D11_FORMAT_SUPPORT_TEXTURE3D) {
		const D3D11_TEXTURE3D_DESC d = { 16, 16, 4, 1, f, D3D11_USAGE_DEFAULT, bind, 0, 0 };
		hr = dev->CreateTexture3D(&d, NULL, (ID3D11Texture3D **)&t);
	} else {
		const bool cube = shape == D3D11_FORMAT_SUPPORT_TEXTURECUBE;
		const D3D11_TEXTURE2D_DESC d = { 16, 16, 1, cube ? 6u : 1u, f, { samples, quality }, D3D11_USAGE_DEFAULT, bind, 0, (UINT)(cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0) };
		hr = dev->CreateTexture2D(&d, NULL, (ID3D11Texture2D **)&t);
	}
	if (t)
		t->Release();
	return hr;
}

static void claim(int line, const char *format, const char *what, UINT bits)		// bits: what is wrong
{
	checks++;
	if (bits) {
		failed++;
		printf("FAIL %s, line %d: %s %s %x\n", scene, line, format, what, bits);
	}
}
#define CLAIM(what, bits) claim(__LINE__, f.name, what, bits)

// the device does with every format what Microsoft asks of its level, claims nothing else, and means it when a texture is made
static void Answers()
{
	static const UINT shapes[] = { D3D11_FORMAT_SUPPORT_TEXTURE1D, D3D11_FORMAT_SUPPORT_TEXTURE2D, D3D11_FORMAT_SUPPORT_TEXTURE3D, D3D11_FORMAT_SUPPORT_TEXTURECUBE };
	static const UINT roles[][2] = { { D3D11_FORMAT_SUPPORT_SHADER_LOAD, D3D11_BIND_SHADER_RESOURCE }, { D3D11_FORMAT_SUPPORT_RENDER_TARGET, D3D11_BIND_RENDER_TARGET },
		{ D3D11_FORMAT_SUPPORT_DEPTH_STENCIL, D3D11_BIND_DEPTH_STENCIL }, { D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW, D3D11_BIND_UNORDERED_ACCESS } };
	const UINT many = D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
	for (const auto &f : formats11) {
		UINT must = f.must, must2 = f.must2, support = 0, levels = 0;
		for (const auto &g : gaps)
			if (g.f == f.f) {
				must &= ~g.bits;
				must2 &= ~g.bits2;
			}
		D3D11_FEATURE_DATA_FORMAT_SUPPORT a = { f.f, 0 };
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 b = { f.f, 0 };
		dev->CheckFormatSupport(f.f, &support);
		dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT, &a, sizeof a);
		dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &b, sizeof b);
		CLAIM("does not do", must & ~support);
		CLAIM("claims to do", f.never & support);
		CLAIM("answers in two ways", support ^ a.OutFormatSupport);
		CLAIM("does not do, second part:", must2 & ~b.OutFormatSupport2);
		CLAIM("claims to do, second part:", f.never2 & b.OutFormatSupport2);
		if (*f.name == 'X' || strstr(f.name, "_X8"))
			continue;			// for views of depth buffers only
		const bool typeless = strstr(f.name, "TYPELESS"), depth = f.must & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL;
		for (UINT s : shapes) {
			const HRESULT hr = make(s, f.f, depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_SHADER_RESOURCE);
			CLAIM("is not made in shape", must & s && hr != S_OK ? s : 0);
			CLAIM("is made in shape", f.never & s && hr != E_INVALIDARG ? s : 0);
		}
		if (typeless)
			continue;
		for (const auto &r : roles) {
			const HRESULT hr = make(D3D11_FORMAT_SUPPORT_TEXTURE2D, f.f, r[1]);
			CLAIM("is not made to be bound as", must & r[0] && hr != S_OK ? r[1] : 0);
			CLAIM("is made to be bound as", f.never & r[0] && hr != E_INVALIDARG ? r[1] : 0);
		}
		OK(dev->CheckMultisampleQualityLevels(f.f, 4, &levels));
		const HRESULT hr = make(D3D11_FORMAT_SUPPORT_TEXTURE2D, f.f, depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET, 4);
		CLAIM("is not made with samples", must & many && (!levels || hr != S_OK) ? 4 : 0);
		CLAIM("is made with samples", f.never & many && (levels || hr != E_INVALIDARG) ? 4 : 0);
	}
	// typeless ones by what their family can do
	static const struct { DXGI_FORMAT f; UINT bind; bool samples, good; } family[] = {
		{ DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, true, true }, { DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, true, true },
		{ DXGI_FORMAT_R32G8X24_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, true, true }, { DXGI_FORMAT_R16_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, true, true },
		{ DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, true, true }, { DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_RENDER_TARGET, true, false },
		{ DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_DEPTH_STENCIL, true, false }, { DXGI_FORMAT_BC7_TYPELESS, D3D11_BIND_RENDER_TARGET, false, false }, { DXGI_FORMAT_BC7_TYPELESS, D3D11_BIND_SHADER_RESOURCE, false, true },
	};
	for (const auto &f : family) {
		UINT levels = 0;
		CHECK_(make(D3D11_FORMAT_SUPPORT_TEXTURE2D, f.f, f.bind) == (f.good ? S_OK : E_INVALIDARG));
		OK(dev->CheckMultisampleQualityLevels(f.f, 4, &levels));
		CHECK_(f.samples == (levels != 0));
		if (f.good && !(f.bind & D3D11_BIND_UNORDERED_ACCESS))
			CHECK_(make(D3D11_FORMAT_SUPPORT_TEXTURE2D, f.f, f.bind, 4) == (f.samples ? S_OK : E_INVALIDARG));
	}
	CHECK_(make(D3D11_FORMAT_SUPPORT_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 3) == E_INVALIDARG);
	CHECK_(make(D3D11_FORMAT_SUPPORT_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 1, 1) == E_INVALIDARG);
	CHECK_(make(D3D11_FORMAT_SUPPORT_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 4, 77) == E_INVALIDARG);
	CHECK_(make(D3D11_FORMAT_SUPPORT_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, 4, D3D11_STANDARD_MULTISAMPLE_PATTERN) == S_OK);
}

static const struct { DXGI_FORMAT all, depth, read; const char *name; } depths[] = {	// the ways to draw depth and to read it in a shader afterwards
	{ DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, "r24g8" }, { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, "r32g8x24" },
	{ DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, "r32" }, { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, "r16" },
};

// a depth buffer with four samples; the edges and the slope differ from sample to sample
static void DeepSamples()
{
	static const V slope[] = { { { -0.8f, -0.8f, 0.1f }, {}, {} }, { { 0, 0.8f, 0.9f }, {}, {} }, { { 0.8f, -0.8f, 0.5f }, {}, {} } };
	for (const auto &f : depths) {
		ctx->ClearState();
		Target o = target();
		ID3D11Texture2D *t = texture(W, H, f.all, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, NULL, 1, 1, 4);
		D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
		D3D11_SHADER_RESOURCE_VIEW_DESC r = {};
		d.Format = f.depth;
		d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
		r.Format = f.read;
		r.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
		ID3D11DepthStencilView *z = NULL;
		OK(dev->CreateDepthStencilView(t, &d, &z));
		ctx->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
		ctx->OMSetRenderTargets(0, NULL, z);
		viewport(0, 0, W, H);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		stream(slope, 3, "vs_bare");
		ctx->VSSetShader(vs("vs_bare"), NULL, 0);
		ctx->Draw(3, 0);
		ctx->OMSetRenderTargets(1, &o.v, NULL);
		for (int i = 0; i < 4; i++) {
			char name[32];
			snprintf(name, sizeof name, "deep_%s_%d", f.name, i);
			full("ps_sample", view(t, &r), NULL, (float)i);
			save(name, o.t);
			AT(2, 2, 255, 0, 0, 255);
			AT(64, 64, 153, 0, 0, 255, 3);		// halfway up: between 0.3 and 0.9
		}
	}
}

// depth buffers in memory: read back, one texel changed, sent back and seen by a shader
static void DepthInMemory()
{
	for (const auto &f : depths) {
		ctx->ClearState();
		ID3D11DepthStencilView *z = NULL;
		ID3D11Texture2D *t = texture(16, 16, f.depth, D3D11_BIND_DEPTH_STENCIL), *s = NULL, *u = texture(16, 16, f.all, D3D11_BIND_SHADER_RESOURCE);
		OK(dev->CreateDepthStencilView(t, NULL, &z));
		ctx->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.25f, 0x5a);
		const D3D11_TEXTURE2D_DESC d = { 16, 16, 1, 1, f.depth, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0 };
		OK(dev->CreateTexture2D(&d, NULL, &s));
		if (!s || !u)
			continue;
		ctx->CopyResource(s, t);
		const bool small = f.depth == DXGI_FORMAT_D16_UNORM, wide = f.depth == DXGI_FORMAT_D32_FLOAT_S8X24_UINT, packed = f.depth == DXGI_FORMAT_D24_UNORM_S8_UINT;
		auto right = [&](const D3D11_MAPPED_SUBRESOURCE &m) {		// how many texels hold 0.25 and 0x5a
			UINT n = 0;
			for (UINT y = 0; m.pData && y < 16; y++)
				for (UINT x = 0; x < 16; x++) {
					const BYTE *p = (const BYTE *)m.pData + y * m.RowPitch + x * (small ? 2 : wide ? 8 : 4);
					UINT w[2] = {};
					memcpy(w, p, small ? 2 : wide ? 8 : 4);
					n += small ? abs((int)w[0] - 0x4000) <= 1 : packed ? w[0] >> 24 == 0x5a && abs((int)(w[0] & 0xffffff) - 0x400000) <= 1 : w[0] == 0x3e800000 && (!wide || (w[1] & 255) == 0x5a);
				}
			return n;
		};
		D3D11_MAPPED_SUBRESOURCE m = {};
		OK(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m));
		CHECK_(right(m) == 256);
		ctx->Unmap(s, 0);
		OK(ctx->Map(s, 0, D3D11_MAP_WRITE, 0, &m));
		if (m.pData) {				// the texel at 3,2: depth 1, stencil 0x11; all others are left alone
			const UINT one[2] = { small ? 0xffffu : packed ? 0x11ffffffu : 0x3f800000u, 0x11 };
			memcpy((BYTE *)m.pData + 2 * m.RowPitch + 3 * (small ? 2 : wide ? 8 : 4), one, small ? 2 : wide ? 8 : 4);
		}
		ctx->Unmap(s, 0);
		OK(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m));
		CHECK_(right(m) == 255);
		ctx->Unmap(s, 0);
		ctx->CopyResource(u, s);
		D3D11_SHADER_RESOURCE_VIEW_DESC r = {};
		r.Format = f.read;
		r.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		r.Texture2D.MipLevels = 1;
		Target o = target(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 16, 16);
		ctx->OMSetRenderTargets(1, &o.v, NULL);
		viewport(0, 0, 16, 16);
		full("ps_load", view(u, &r));
		char name[32];
		snprintf(name, sizeof name, "memory_%s", f.name);
		save(name, o.t);
		AT(3, 2, 255, 0, 0, 255);
		AT(2, 2, 64, 0, 0, 255);
		AT(3, 13, 64, 0, 0, 255);
	}
}

// a compute shader changes a picture in place: 32 bits of color, written as one number
static void InPlace()
{
	static const struct { DXGI_FORMAT all, read; } f[] = { { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM }, { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM }, { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UNORM } };
	for (const auto &c : f) {
		ctx->ClearState();
		static UINT texels[W * H];
		for (UINT i = 0; i < W * H; i++)
			texels[i] = c.all == DXGI_FORMAT_R8G8B8A8_TYPELESS ? 0xff400000u | (i % W * 2) | (i / W * 2) << 8 : 0xc0000000u | i * 2654435;
		const D3D11_SUBRESOURCE_DATA data = { texels, W * 4, 0 };
		ID3D11Texture2D *t = texture(W, H, c.all, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, &data);
		D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
		d.Format = DXGI_FORMAT_R32_UINT;
		d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		D3D11_SHADER_RESOURCE_VIEW_DESC r = {};
		r.Format = c.read;
		r.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		r.Texture2D.MipLevels = 1;
		ID3D11UnorderedAccessView *u = NULL, *none = NULL;
		OK(dev->CreateUnorderedAccessView(t, &d, &u));
		ctx->CSSetShader(cs("cs_inplace"), NULL, 0);
		ctx->CSSetUnorderedAccessViews(0, 1, &u, NULL);
		ctx->Dispatch(W / 8, H / 8, 1);
		ctx->CSSetUnorderedAccessViews(0, 1, &none, NULL);
		Target o = target();
		ctx->OMSetRenderTargets(1, &o.v, NULL);
		viewport(0, 0, W, H);
		full("ps_load", view(t, &r));
		char name[32];
		snprintf(name, sizeof name, "inplace_%d", (int)c.read);
		save(name, o.t);
		if (c.all == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
			AT(10, 100, 64, 200, 20, 255);
			AT(127, 0, 64, 0, 254, 255);
		}
	}
	// as one number only by shaders that write, and not where the format is fixed
	D3D11_SHADER_RESOURCE_VIEW_DESC r = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
	ID3D11ShaderResourceView *v = NULL;
	ID3D11UnorderedAccessView *u = NULL;
	r.Format = d.Format = DXGI_FORMAT_R32_UINT;
	r.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	r.Texture2D.MipLevels = 1;
	d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	CHECK_(dev->CreateShaderResourceView(texture(16, 16, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE), &r, &v) == E_INVALIDARG && !v);
	CHECK_(dev->CreateUnorderedAccessView(texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE), &d, &u) == E_INVALIDARG && !u);
}

// a texture without smaller levels, repeated until a pixel covers a million of its texels, through the best filter there is: what it costs must have a limit
static void Anisotropic()
{
	static UINT texels[512 * 512];
	for (UINT i = 0; i < 512 * 512; i++)
		texels[i] = 0xff000000u | (i & 255) | 0x8000;
	const D3D11_SUBRESOURCE_DATA data = { texels, 512 * 4, 0 };
	Target t = start();
	const D3D11_SAMPLER_DESC d = { D3D11_FILTER_ANISOTROPIC, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP, 0, 16, D3D11_COMPARISON_NEVER, {}, 0, D3D11_FLOAT32_MAX };
	ID3D11SamplerState *s = NULL;
	OK(dev->CreateSamplerState(&d, &s));
	ID3D11ShaderResourceView *v = view(texture(512, 512, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, &data));
	const float n = 256;
	const V q[] = { { { -1, 1, 0 }, { 0, 1, 0, 1 }, { 0, 0 } }, { { 1, 1, 0 }, { 0, 1, 0, 1 }, { n, 0 } }, { { -1, -1, 0 }, { 0, 1, 0, 1 }, { 0, n } }, { { 1, -1, 0 }, { 0, 1, 0, 1 }, { n, n } } };
	const float one[24] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1 };
	ID3D11Buffer *b = buffer(D3D11_BIND_CONSTANT_BUFFER, one, sizeof one);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	stream(q, 4, "vs_bare");
	ctx->VSSetShader(vs("vs_bare"), NULL, 0);
	ctx->PSSetShader(ps("ps_tex"), NULL, 0);
	ctx->VSSetConstantBuffers(0, 1, &b);
	ctx->PSSetConstantBuffers(0, 1, &b);
	ctx->PSSetShaderResources(0, 1, &v);
	ctx->PSSetSamplers(0, 1, &s);
	ctx->Draw(4, 0);
	save("anisotropic", t.t);
	AT(64, 64, 0, 128, 0, 255);
}

// ---- the program ------------------------------------------------------------------------------------

static const struct { const char *name; void (*run)(); } scenes[] = {
	{ "Clear", Clear }, { "Triangle", Triangle }, { "Constants", Constants }, { "Textures", Textures }, { "Indexed", Indexed }, { "Instances", Instances }, { "DepthTest", DepthTest }, { "Stencil", Stencil },
	{ "Blend", Blend }, { "Rasterizer", Rasterizer }, { "Ties", Ties }, { "FourTargets", FourTargets }, { "PixelDepth", PixelDepth }, { "Geometry", Geometry }, { "Tessellation", Tessellation }, { "Compute", Compute },
	{ "Shapes", Shapes }, { "Mips", Mips }, { "Formats", Formats }, { "Samples", Samples }, { "Copies", Copies }, { "Queries", Queries }, { "Lists", Lists }, { "StreamOut", StreamOut }, { "Indirect", Indirect },
	{ "Shadow", Shadow }, { "Views", Views }, { "Swap", Swap }, { "Card", Card }, { "Lives", Lives }, { "Threads", Threads }, { "Refused", Refused },
	{ "Answers", Answers }, { "DeepSamples", DeepSamples }, { "DepthInMemory", DepthInMemory }, { "InPlace", InPlace }, { "Anisotropic", Anisotropic },
};

#ifndef _WIN32
extern "C" const RXG_D3D *WINAPI win_d3d_init(const RXG_D3D_HOST *);
#endif

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	shaders = argc > 1 ? argv[1] : ".";
	pictures = argc > 2 && strcmp(argv[2], "-") ? fopen(argv[2], "wb") : NULL;
	only = argc > 3 ? argv[3] : NULL;
#ifdef _WIN32
	HMODULE dll = LoadLibraryA("d3d11.dll");
	CREATE create = dll ? (CREATE)(void *)GetProcAddress(dll, "D3D11CreateDeviceAndSwapChain") : NULL;
#else
	static RXG_D3D_HOST host = {};
	host.size = sizeof host;
	host.version = RXG_VERSION;
	host.Acquire = fake_host()->Acquire;
	host.Query = fake_host()->Query;
	host.Release = fake_host()->Release;
	host.IsWindow = fake_host()->IsWindow;
	const RXG_D3D *d3d = win_d3d_init(&host);
	CREATE create = d3d ? (CREATE)(void *)d3d->D3D11CreateDeviceAndSwapChain : NULL;
#endif
	if (!create) {
		printf("no d3d11\n");
		return 2;
	}
	D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
	const HRESULT hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, NULL, NULL, &dev, &level, &ctx);
	if (hr != S_OK) {
		printf("no device: %08lx\n", (unsigned long)(UINT)hr);
		return 2;
	}
	CHECK_(level == D3D_FEATURE_LEVEL_11_0);
	for (const auto &s : scenes) {
		if (only && (*only == '-' ? !strcmp(only + 1, s.name) : strcmp(only, s.name) != 0))
			continue;
		scene = s.name;
		s.run();
	}
	if (pictures)
		fclose(pictures);
	scene = "end";
	OK(dev->GetDeviceRemovedReason());
	ctx->ClearState();
	ctx->Flush();
	CHECK_(ctx->Release() == 0);
	dev->Release();				// the scenes left objects behind: they keep it
	printf("t_d3d11: %s, %d checks, %d failed; %u pictures, %08lx%08lx\n", failed ? "FAILED" : "OK", checks, failed, saved, (unsigned long)(hash >> 32), (unsigned long)(UINT)hash);
	return failed != 0;
}
