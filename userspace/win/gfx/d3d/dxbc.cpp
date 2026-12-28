// SPDX-License-Identifier: EUPL-1.2
/*
 * dxbc.cpp: reader of compiled Direct3D 10 and 11 shaders.
 *
 * Encoding: d3d12TokenizedProgramFormat.hpp and DxilContainer.h, both from
 * Microsoft under the MIT license. The bytes come from the program, so every
 * length is checked before it is used.
 */
#include "dxbc.h"

#include <string.h>

namespace rxd3d {

static OpInfo optable[OP_COUNT];
__attribute__((constructor)) static void InitOps()
{
#define OP(n, id, text, sig, glsl) optable[n] = { text, sig, glsl, 0, 0 };
	D3D_OPS(OP)
#undef OP
	for (OpInfo &o : optable)
		if (o.sig && *o.sig) {
			const char *e = strchr(o.sig, '=');
			o.results = (uint8_t)(e - o.sig);
			o.sources = (uint8_t)strlen(e + 1);
		}
}

const OpInfo &Info(unsigned op)
{
	static const OpInfo none = {};
	return op < OP_COUNT ? optable[op] : none;
}

// ---- the container ---------------------------------------------------------------

static uint32_t W(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }

size_t ContainerSize(const void *data, size_t max)
{
	const uint8_t *p = (const uint8_t *)data;
	if (max < 32 || memcmp(p, "DXBC", 4))
		return 0;
	uint32_t size = W(p + 24), parts = W(p + 28);
	return size >= 32 && size <= max && parts <= (size - 32) / 4 ? size : 0;
}

const uint8_t *FindPart(const void *data, size_t size, const char *name, size_t *partsize)
{
	const uint8_t *p = (const uint8_t *)data;
	size = ContainerSize(p, size);
	for (uint32_t i = 0, n = size ? W(p + 28) : 0; i < n; i++) {
		uint32_t at = W(p + 32 + 4 * i);
		if (at > size - 8)
			return nullptr;
		uint32_t len = W(p + at + 4);
		if (len > size - 8 - at)
			return nullptr;
		if (!memcmp(p + at, name, 4)) {
			*partsize = len;
			return p + at + 8;
		}
	}
	return nullptr;
}

// MD5 with an ending of its own: the bit count stands first in the last block, and twice it plus one stands last
void ContainerHash(const uint8_t *data, size_t size, uint8_t hash[16])
{
	static const uint8_t rot[4][4] = { { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 } };
	static const uint32_t K[64] = {	// floor(2^32 |sin(i + 1)|)
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
		0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
		0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
		0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
		0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
		0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
	};
	uint32_t s[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
	auto block = [&](const uint8_t *p) {
		uint32_t m[16], a = s[0], b = s[1], c = s[2], d = s[3];
		memcpy(m, p, 64);
		for (int i = 0; i < 64; i++) {
			uint32_t f, g;
			switch (i / 16) {
			case 0: f = (b & c) | (~b & d); g = i; break;
			case 1: f = (d & b) | (~d & c); g = (5 * i + 1) % 16; break;
			case 2: f = b ^ c ^ d; g = (3 * i + 5) % 16; break;
			default: f = c ^ (b | ~d); g = (7 * i) % 16; break;
			}
			uint32_t t = a + f + K[i] + m[g], r = rot[i / 16][i % 4];
			a = d; d = c; c = b;
			b += t << r | t >> (32 - r);
		}
		s[0] += a; s[1] += b; s[2] += c; s[3] += d;
	};
	const uint8_t *p = data + 20;
	size_t n = size - 20, whole = n & ~(size_t)63, rest = n - whole;
	uint32_t bits = (uint32_t)(n * 8);
	for (size_t i = 0; i < whole; i += 64)
		block(p + i);
	uint8_t end[128] = {};
	if (rest >= 56) {
		memcpy(end, p + whole, rest);
		end[rest] = 0x80;
		block(end);
		memset(end, 0, sizeof end);
	} else {
		memcpy(end + 4, p + whole, rest);
		end[4 + rest] = 0x80;
	}
	uint32_t last = bits >> 2 | 1;
	memcpy(end, &bits, 4);
	memcpy(end + 60, &last, 4);
	block(end);
	memcpy(hash, s, 16);
}

static bool ReadSignature(const uint8_t *p, size_t size, int kind, std::vector<SigElement> *out)	// kind 0: ISGN, OSGN, PCSG; 1: OSG5; 2: ISG1, OSG1, PSG1
{
	if (size < 8)
		return false;
	uint32_t n = W(p), at = W(p + 4), step = kind == 2 ? 32 : kind == 1 ? 28 : 24;
	if (at > size || n > (size - at) / step)
		return false;
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *e = p + at + i * step;
		SigElement s = {};
		if (kind) {
			s.stream = W(e);
			e += 4;
		}
		uint32_t name = W(e);
		if (name >= size)
			return false;
		s.name.assign((const char *)p + name, strnlen((const char *)p + name, size - name));
		s.index = W(e + 4);
		s.sysval = W(e + 8);
		s.type = W(e + 12);
		s.reg = W(e + 16);
		s.mask = e[20];
		s.rwmask = e[21];
		if (kind == 2)
			s.minprec = W(e + 24);
		out->push_back(s);
	}
	return true;
}

bool ParseSignature(const void *data, size_t size, const char *part, std::vector<SigElement> *out)
{
	static const char *const names[3][3] = { { "ISGN", "", "ISG1" }, { "OSGN", "OSG5", "OSG1" }, { "PCSG", "", "PSG1" } };
	for (auto &row : names)
		if (!strcmp(row[0], part))
			for (int kind = 0; kind < 3; kind++) {
				size_t len;
				const uint8_t *p = *row[kind] ? FindPart(data, size, row[kind], &len) : nullptr;
				if (p)
					return ReadSignature(p, len, kind, out);
			}
	return false;
}

// ---- the code --------------------------------------------------------------------

namespace {

struct Reader {
	const uint32_t *p, *end;
	Shader &s;
	std::string *why;

	bool Fail(const char *text)
	{
		if (why && why->empty())
			*why = text;
		return false;
	}

	bool ReadOperand(const uint32_t *&w, const uint32_t *e, Operand *o, int depth);
	bool ReadInstr(const uint32_t *w, const uint32_t *e);
	bool ReadDecl(Instr &i, const uint32_t *w, const uint32_t *e);
	bool Run();
	IoDecl *AddIo(const Operand &o, Sys sys, Interp interp);
};

bool Reader::ReadOperand(const uint32_t *&w, const uint32_t *e, Operand *o, int depth)
{
	*o = {};
	if (w >= e)
		return Fail("operand is missing");
	uint32_t t = *w++;
	uint32_t file = t >> 12 & 0xff, comps = t & 3;
	if (file > (uint32_t)File::InnerCoverage || comps == 3)
		return Fail("unknown operand");
	o->file = (File)file;
	o->comps = comps == 2 ? 4 : comps;
	o->dims = t >> 20 & 3;
	if (comps == 2) {
		o->mode = t >> 2 & 3;
		switch (o->mode) {
		case 0:
			o->mask = t >> 4 & 15;
			for (int i = 0; i < 4; i++)
				o->swz[i] = (uint8_t)i;
			break;
		case 1:
			for (int i = 0; i < 4; i++)
				o->swz[i] = t >> (4 + 2 * i) & 3;
			break;
		case 2:
			memset(o->swz, t >> 4 & 3, 4);
			break;
		default:
			return Fail("unknown component selection");
		}
	} else if (comps == 1) {
		o->mask = 1;
	}
	for (uint32_t x = t; x >> 31;) {
		if (w >= e)
			return Fail("operand is cut off");
		x = *w++;
		if ((x & 0x3f) == 1) {
			o->neg = x >> 6 & 1;
			o->abs = x >> 7 & 1;
			o->minprec = x >> 14 & 7;
			o->nonuniform = x >> 17 & 1;
		}
	}
	if (o->file == File::Imm32 || o->file == File::Imm64) {
		uint32_t n = (comps == 2 ? 4 : 1) * (o->file == File::Imm64 && comps == 1 ? 2 : 1);
		if ((uint32_t)(e - w) < n)
			return Fail("constant is cut off");
		if (o->file == File::Imm64) {	// low word first, whatever the comments of the header say
			for (uint32_t i = 0; i < n; i++)
				o->imm[i] = w[i];
		} else {
			for (uint32_t i = 0; i < 4; i++)
				o->imm[i] = w[n == 1 ? 0 : i];
		}
		w += n;
	}
	for (int d = 0; d < 3; d++) {
		o->idx[d] = { 0, -1 };
		if (d >= o->dims)
			continue;
		uint32_t rep = t >> (22 + 3 * d) & 7;
		if (rep == 0 || rep == 3) {
			if (w >= e)
				return Fail("index is cut off");
			o->idx[d].imm = *w++;
		} else if (rep == 1 || rep == 4) {
			if (e - w < 2)
				return Fail("index is cut off");
			o->idx[d].imm = w[1];
			w += 2;
		} else if (rep != 2) {
			return Fail("unknown index");
		}
		if (rep >= 2) {
			Operand r;
			if (depth > 2 || !ReadOperand(w, e, &r, depth + 1))
				return Fail("index is too deep");
			o->idx[d].rel = (int32_t)s.operands.size();
			s.operands.push_back(r);
		}
	}
	return true;
}

IoDecl *Reader::AddIo(const Operand &o, Sys sys, Interp interp)
{
	IoDecl d = {};
	d.file = o.file;
	d.reg = o.dims ? o.idx[o.dims - 1].imm : ~0u;
	d.vertices = o.dims == 2 ? o.idx[0].imm : 0;
	d.mask = o.mask ? o.mask : 1;
	d.sys = sys;
	d.interp = interp;
	for (int i = 0; i < 4; i++)
		if (s.streams >> i & 1)
			d.stream = (uint8_t)i;	// the last dcl_stream counts
	std::vector<IoDecl> &v = s.phases.empty() ? s.io : s.phases.back().io;
	v.push_back(d);
	return &v.back();
}

bool Reader::ReadDecl(Instr &i, const uint32_t *w, const uint32_t *e)
{
	Operand o;
	auto operand = [&]() {
		if (!ReadOperand(w, e, &o, 0))
			return false;
		i.count++;
		return true;
	};
	auto word = [&](uint32_t *v) {
		if (w >= e)
			return Fail("declaration is cut off");
		*v = *w++;
		return true;
	};
	auto slot = [&](uint32_t *slot, uint32_t *count) {	// t3, or in model 5.1 t3[lower:upper]
		*slot = o.idx[0].imm;
		*count = 1;
		if (o.dims == 3) {
			*slot = o.idx[1].imm;
			*count = o.idx[2].imm == ~0u ? ~0u : o.idx[2].imm - o.idx[1].imm + 1;
		}
	};
	const bool sm51 = s.major * 16 + s.minor >= 0x51;
	Phase *ph = s.phases.empty() ? nullptr : &s.phases.back();
	i.arg = (uint32_t)s.words.size();
	const uint32_t *raw = w;
	uint32_t v;
	auto keep = [&] {	// for the listing
		s.words.insert(s.words.end(), raw, e);
		i.args = (uint32_t)(e - raw);
	};
	std::vector<Operand> own;

	switch (i.op) {
	case OP_DCL_GLOBAL_FLAGS:
		s.flags = i.ctl & 0xfff800;
		break;
	case OP_DCL_TEMPS:
		if (!word(&v))
			return false;
		if (v > 4096)
			return Fail("too many temporary registers");
		(ph ? ph->temps : s.temps) = v;
		break;
	case OP_DCL_INDEXABLE_TEMP: {
		IndexableTemp x;
		if (!word(&x.reg) || !word(&x.size) || !word(&x.comps))
			return false;
		if (x.size > 4096 || x.reg > 4096)
			return Fail("array of temporary registers is too large");
		(ph ? ph->xtemps : s.xtemps).push_back(x);
		break;
	}
	case OP_DCL_CONSTANT_BUFFER: {
		if (!operand())
			return false;
		ConstantBuffer c = {};
		slot(&c.slot, &c.count);
		if (sm51) {
			if (!word(&c.size) || !word(&c.space))
				return false;
		} else {
			c.size = o.idx[1].imm;
		}
		c.dynamic = i.ctl >> 11 & 1;
		s.cbs.push_back(c);
		break;
	}
	case OP_DCL_SAMPLER: {
		if (!operand())
			return false;
		SamplerDecl d = {};
		slot(&d.slot, &d.count);
		if (sm51 && !word(&d.space))
			return false;
		d.mode = i.ctl >> 11 & 15;
		s.samplers.push_back(d);
		break;
	}
	case OP_DCL_RESOURCE: case OP_DCL_UAV_TYPED: case OP_DCL_RESOURCE_RAW: case OP_DCL_UAV_RAW: case OP_DCL_RESOURCE_STRUCTURED: case OP_DCL_UAV_STRUCTURED: {
		if (!operand())
			return false;
		ResourceDecl r = {};
		slot(&r.slot, &r.count);
		const bool uav = i.op == OP_DCL_UAV_TYPED || i.op == OP_DCL_UAV_RAW || i.op == OP_DCL_UAV_STRUCTURED;
		if (i.op == OP_DCL_RESOURCE || i.op == OP_DCL_UAV_TYPED) {
			if ((i.ctl >> 11 & 31) > (uint32_t)Dim::CubeArray)
				return Fail("unknown kind of resource");
			r.dim = (Dim)(i.ctl >> 11 & 31);
			if (!word(&v))
				return false;
			for (int c = 0; c < 4; c++)
				r.ret[c] = (Ret)(v >> 4 * c & 15);
			if (i.op == OP_DCL_RESOURCE)
				r.samples = i.ctl >> 16 & 127;
		} else if (i.op == OP_DCL_RESOURCE_RAW || i.op == OP_DCL_UAV_RAW) {
			r.dim = Dim::Raw;
			r.stride = 4;
		} else {
			r.dim = Dim::Structured;
			if (!word(&r.stride))
				return false;
			if (!r.stride || r.stride > 2048 || r.stride % 4)
				return Fail("bad stride of a structured buffer");
		}
		if (uav)
			r.flags = i.ctl & (UAV_COHERENT | UAV_ROV | UAV_COUNTER);
		if (sm51 && !word(&r.space))
			return false;
		(uav ? s.uavs : s.srvs).push_back(r);
		break;
	}
	case OP_DCL_TGSM_RAW: case OP_DCL_TGSM_STRUCTURED: {
		if (!operand())
			return false;
		SharedMemory g = { o.idx[0].imm, 0, 4, 0 };
		if (i.op == OP_DCL_TGSM_RAW) {
			if (!word(&g.bytes))
				return false;
			g.count = g.bytes / 4;
		} else {
			if (!word(&g.stride) || !word(&g.count))
				return false;
			g.bytes = g.stride * g.count;
		}
		if (!g.count || g.count > 32768 || g.bytes > 32768 || g.stride % 4)
			return Fail("bad size of shared memory");
		s.shared.push_back(g);
		break;
	}
	case OP_DCL_INPUT: case OP_DCL_OUTPUT: case OP_DCL_INPUT_SGV: case OP_DCL_INPUT_SIV: case OP_DCL_OUTPUT_SGV: case OP_DCL_OUTPUT_SIV:
	case OP_DCL_INPUT_PS: case OP_DCL_INPUT_PS_SGV: case OP_DCL_INPUT_PS_SIV: {
		if (!operand())
			return false;
		v = 0;
		if (i.op != OP_DCL_INPUT && i.op != OP_DCL_OUTPUT && i.op != OP_DCL_INPUT_PS && !word(&v))
			return false;
		if ((v & 0xffff) > (uint32_t)Sys::CullPrimitive)
			return Fail("unknown system value");
		const bool ps = i.op == OP_DCL_INPUT_PS || i.op == OP_DCL_INPUT_PS_SGV || i.op == OP_DCL_INPUT_PS_SIV;
		if (o.dims && o.idx[o.dims - 1].imm > 4095)
			return Fail("no such register");
		AddIo(o, (Sys)(v & 0xffff), ps ? (Interp)(i.ctl >> 11 & 7) : Interp::Undefined);
		break;
	}
	case OP_DCL_INDEX_RANGE: {
		if (!operand() || !word(&v))
			return false;
		IndexRange r = { o.file, o.dims ? o.idx[o.dims - 1].imm : 0, v, o.mask };
		if (r.reg > 4096 || r.count > 4096)
			return Fail("no such range of registers");
		(ph ? ph->ranges : s.ranges).push_back(r);
		break;
	}
	case OP_DCL_GS_INPUT_PRIMITIVE:
		s.gsinput = i.ctl >> 11 & 63;
		break;
	case OP_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY:
		s.gsoutput = i.ctl >> 11 & 63;
		break;
	case OP_DCL_MAX_OUTPUT_VERTEX_COUNT:
		if (!word(&s.gsvertices))
			return false;
		break;
	case OP_DCL_GS_INSTANCE_COUNT:
		if (!word(&s.gsinstances))
			return false;
		break;
	case OP_DCL_STREAM:
		if (!operand())
			return false;
		s.streams = (uint8_t)((s.streams | 1 << (o.idx[0].imm & 3)) & ((2 << (o.idx[0].imm & 3)) - 1));
		break;
	case OP_DCL_INPUT_CONTROL_POINT_COUNT:
		s.cpin = i.ctl >> 11 & 63;
		break;
	case OP_DCL_OUTPUT_CONTROL_POINT_COUNT:
		s.cpout = i.ctl >> 11 & 63;
		break;
	case OP_DCL_TESS_DOMAIN:
		s.domain = i.ctl >> 11 & 3;
		break;
	case OP_DCL_TESS_PARTITIONING:
		s.partitioning = i.ctl >> 11 & 7;
		break;
	case OP_DCL_TESS_OUTPUT_PRIMITIVE:
		s.tessprim = i.ctl >> 11 & 7;
		break;
	case OP_DCL_HS_MAX_TESSFACTOR:
		if (!word(&v))
			return false;
		memcpy(&s.maxtess, &v, 4);
		break;
	case OP_DCL_HS_FORK_PHASE_INSTANCE_COUNT: case OP_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
		if (!word(&v))
			return false;
		if (!ph)
			return Fail("instance count outside a phase");
		ph->instances = v;
		break;
	case OP_DCL_THREAD_GROUP:
		for (uint32_t &g : s.group)
			if (!word(&g))
				return false;
		break;
	case OP_DCL_FUNCTION_BODY:
		if (w >= e)
			return Fail("declaration is cut off");
		break;
	case OP_DCL_FUNCTION_TABLE: case OP_DCL_INTERFACE: {	// a list, with its length somewhere before it
		const uint32_t *q = w + (i.ctl >> 31), before = i.op == OP_DCL_INTERFACE ? 3 : 2;
		if (q > e || (uint32_t)(e - q) < before || (q[before - 1] & (i.op == OP_DCL_INTERFACE ? 0xffff : ~0u)) > (uint32_t)(e - q) - before)
			return Fail("declaration is cut off");
		break;
	}
	default:
		return Fail("unknown declaration");
	}
	keep();
	if (i.count) {	// index operands of a declaration are none; the operand itself goes where the instruction says
		i.first = (uint32_t)s.operands.size();
		s.operands.push_back(o);
	}
	return true;
}

bool Reader::ReadInstr(const uint32_t *w, const uint32_t *e)
{
	Instr i = {};
	uint32_t t = *w++;
	i.op = t & 0x7ff;
	i.ctl = t;
	const OpInfo &info = Info(i.op);
	if (!info.text)
		return Fail("unknown instruction");
	for (uint32_t x = t; x >> 31;) {
		if (w >= e)
			return Fail("instruction is cut off");
		if (i.op == OP_DCL_FUNCTION_BODY || i.op == OP_DCL_FUNCTION_TABLE || i.op == OP_DCL_INTERFACE)
			break;	// that word is a length, see ReadDecl
		x = *w++;
		if (i.op == OP_INTERFACE_CALL)
			break;
		switch (x & 0x3f) {
		case 1:	// texel offsets, 4 bits each
			for (int c = 0; c < 3; c++)
				i.offset[c] = (int8_t)((int32_t)(x << (19 - 4 * c)) >> 28);
			i.hasoffset = true;
			break;
		case 2:
			i.dim = (x >> 6 & 31) <= (uint32_t)Dim::Structured ? (Dim)(x >> 6 & 31) : Dim::None;
			i.stride = x >> 11 & 0xfff;
			i.hasdim = true;
			break;
		case 3:
			for (int c = 0; c < 4; c++)
				i.ret[c] = (Ret)(x >> (6 + 4 * c) & 15);
			i.hasret = true;
			break;
		}
	}
	if (!*info.sig) {
		if (!ReadDecl(i, w, e))
			return false;
		s.code.push_back(i);
		return true;
	}
	i.sat = t >> 13 & 1;
	i.nz = t >> 18 & 1;
	i.precise = t >> 19 & 15;
	if (i.op == OP_SYNC)
		i.sat = false;
	switch (i.op) {
	case OP_HS_CONTROL_POINT_PHASE: case OP_HS_FORK_PHASE: case OP_HS_JOIN_PHASE:
		if (!s.phases.empty())
			s.phases.back().end = (uint32_t)s.code.size();
		s.phases.push_back({ (Op)i.op, (uint32_t)s.code.size() + 1, 0, 1, 0, {}, {}, {} });
		break;
	case OP_CALL: case OP_CALLC: case OP_LABEL:
		s.subroutines = true;
		break;
	}
	Operand ops[10];
	unsigned n = info.results + info.sources;
	if (i.op == OP_INTERFACE_CALL)
		i.arg = w < e ? *w++ : 0;
	for (unsigned k = 0; k < n; k++)
		if (!ReadOperand(w, e, &ops[k], 0))
			return false;
	i.first = (uint32_t)s.operands.size();
	i.count = (uint8_t)n;
	s.operands.insert(s.operands.end(), ops, ops + n);
	s.code.push_back(i);
	return true;
}

bool Reader::Run()
{
	if (end - p < 2)
		return Fail("no code");
	uint32_t version = p[0], length = p[1];
	if (version >> 16 > 5)
		return Fail("not a shader of a known stage");
	if (length < 2 || length > (size_t)(end - p))
		return Fail("code is cut off");
	s.stage = (Stage)(version >> 16);
	s.major = version >> 4 & 15;
	s.minor = version & 15;
	if (s.major < 4 || s.major > 5)
		return Fail("not shader model 4 or 5");
	s.gsinstances = 1;
	end = p + length;
	p += 2;
	while (p < end) {
		uint32_t t = *p, len = t >> 24 & 0x7f;
		if ((t & 0x7ff) == OP_CUSTOMDATA) {
			if (end - p < 2 || p[1] < 2 || p[1] > (size_t)(end - p))
				return Fail("data block is cut off");
			len = p[1];
			if (t >> 11 == 3) {	// immediate constant buffer
				if ((len - 2) % 4 || len - 2 > 4 * 4096)
					return Fail("bad immediate constant buffer");
				s.icb.assign(p + 2, p + len);
				Instr i = {};
				i.op = OP_CUSTOMDATA;
				i.ctl = t;
				s.code.push_back(i);
			}
			p += len;
			continue;
		}
		uint32_t op = t & 0x7ff;
		if ((op == OP_DCL_FUNCTION_BODY || op == OP_DCL_FUNCTION_TABLE || op == OP_DCL_INTERFACE || op == OP_INTERFACE_CALL) && t >> 31 && end - p > 1)
			len = p[1];
		if (!len || len > (size_t)(end - p))
			return Fail("instruction is cut off");
		if (!ReadInstr(p, p + len))
			return false;
		p += len;
	}
	if (!s.phases.empty())
		s.phases.back().end = (uint32_t)s.code.size();
	return true;
}

}

bool Parse(const void *data, size_t size, Shader *out, std::string *why)
{
	*out = {};
	size_t len = 0;
	const uint8_t *code = FindPart(data, size, "SHEX", &len);
	if (!code)
		code = FindPart(data, size, "SHDR", &len);
	if (!code) {
		if (why)
			*why = FindPart(data, size, "DXIL", &len) ? "shader model 6" : "no shader code in the container";
		return false;
	}
	ParseSignature(data, size, "ISGN", &out->isgn);
	ParseSignature(data, size, "OSGN", &out->osgn);
	ParseSignature(data, size, "PCSG", &out->pcsg);
	std::vector<uint32_t> words(len / 4);	// the program's bytes need not be aligned
	memcpy(words.data(), code, words.size() * 4);
	Reader r = { words.data(), words.data() + words.size(), *out, why };
	return r.Run();
}

}
