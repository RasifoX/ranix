// SPDX-License-Identifier: EUPL-1.2
/*
 * glsl.cpp: from Direct3D's instructions to GLSL.
 *
 * Registers have no type, so they are vec4 variables that hold bits, and every
 * instruction casts what it reads. Moves between them change no bit. Each
 * input is copied to its variable first and each output from its variable
 * last, so that the instructions in between see plain registers.
 *
 * Between two stages a register is a vec4 at the location of its number.
 *
 * Meaning of the instructions: Direct3D 11.3 functional specification, 22.
 */
#include "glsl.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace rxd3d {
namespace {

using std::string;

__attribute__((format(printf, 1, 2))) string F(const char *f, ...)
{
	char b[1024];
	va_list ap;
	va_start(ap, f);
	int n = vsnprintf(b, sizeof b, f, ap);
	va_end(ap);
	return string(b, n < (int)sizeof b ? n : (int)sizeof b - 1);
}

int Count(unsigned mask) { return __builtin_popcount(mask); }
unsigned Low(int n) { return (1u << n) - 1; }

string Vec(char t, int n)	// name of a vector type; b is float
{
	if (n == 1)
		return t == 'i' ? "int" : t == 'u' ? "uint" : t == 'd' ? "double" : "float";
	return F("%svec%d", t == 'i' ? "i" : t == 'u' ? "u" : t == 'd' ? "d" : "", n);
}

// to and from the bits that a register holds
string FromBits(char t, const string &e) { return t == 'i' ? "floatBitsToInt(" + e + ")" : t == 'u' ? "floatBitsToUint(" + e + ")" : e; }
string ToBits(char t, const string &e) { return t == 'i' ? "intBitsToFloat(" + e + ")" : t == 'u' ? "uintBitsToFloat(" + e + ")" : e; }

string FloatText(uint32_t v)
{
	float f;
	memcpy(&f, &v, 4);
	uint32_t e = v >> 23 & 255;
	if (e == 255 || (!e && v << 1))
		return F("uintBitsToFloat(0x%xu)", v);
	string s = F("%.9g", f);
	if (s.find_first_of(".e") == string::npos)
		s += ".0";
	return s;
}

string Text(char t, uint32_t v)
{
	if (t == 'i')
		return v == 0x80000000 ? "(-2147483647 - 1)" : F("%d", (int32_t)v);
	if (t == 'u')
		return v < 100000 ? F("%uu", v) : F("0x%xu", v);
	return FloatText(v);
}

const char *const samplername[] = { "", "Buffer", "1D", "2D", "2DMS", "3D", "Cube", "1DArray", "2DArray", "2DMSArray", "CubeArray" };
const int coords[] = { 0, 1, 1, 2, 2, 3, 3, 2, 3, 3, 4 };	// components of a texture coordinate, with the layer
const int offsets[] = { 0, 0, 1, 2, 2, 3, 0, 1, 2, 2, 0 };	// components of a texel offset

char RetType(Ret r) { return r == Ret::Sint ? 'i' : r == Ret::Uint ? 'u' : 'f'; }
const char *TypePrefix(char t) { return t == 'i' ? "i" : t == 'u' ? "u" : ""; }

enum Helper { H_FTOI = 1, H_FTOU = 2, H_BFE = 4, H_BFI = 8, H_HIBIT = 16, H_MSAD = 32, H_SAMPLEPOS = 64, H_DIV = 128 };

struct Emitter {
	const Shader &s;
	const Variant &v;
	const StreamOut *so;
	const Dialect &d;
	Program &p;
	string body, error;
	int depth = 1;
	unsigned helpers = 0;
	const Phase *phase = nullptr;	// of a hull shader, while its code is written
	uint32_t vin = 0;		// registers read as an array: bit of File::Input
	bool inarray = false, outarray = false, precise = false;

	bool Fail(const string &e)
	{
		if (error.empty())
			error = e;
		return false;
	}
	void L(const string &t)
	{
		body.append(depth, '\t');
		body += t;
		body += '\n';
	}

	// ---- operands ----------------------------------------------------------

	string IndexText(const Index &x)
	{
		if (x.rel < 0)
			return F("%u", x.imm);
		string r = Src(s.operands[x.rel], 'i', 1);
		return x.imm ? r + F(" + %d", (int32_t)x.imm) : r;
	}

	// the variable, without swizzle
	string Var(const Operand &o)
	{
		const Index *i = o.idx;
		switch (o.file) {
		case File::Temp: return F("r%u", i[0].imm);
		case File::IndexableTemp: return F("x%u[", i[0].imm) + IndexText(i[1]) + "]";
		case File::ConstantBuffer:
			if (o.dims == 3)	// model 5.1: number, range, vector
				return F("cb%u[", i[0].imm) + IndexText(i[2]) + "]";
			return F("cb%u[", i[0].imm) + IndexText(i[1]) + "]";
		case File::ImmConstantBuffer: return "icb[" + IndexText(i[0]) + "]";
		case File::Input: case File::InputControlPoint:
			if (o.dims == 2) {	// v[vertex][register]
				if (i[1].rel >= 0 || inarray)
					return "va[" + IndexText(i[0]) + "][" + IndexText(i[1]) + "]";
				return F("in_%u[", i[1].imm) + IndexText(i[0]) + "]";
			}
			if (i[0].rel >= 0)
				return "va[" + IndexText(i[0]) + "]";
			return F("v%u", i[0].imm);
		case File::OutputControlPoint:
			return i[1].rel >= 0 ? (Fail("control points of a hull shader indexed by register"), "r0") : F("out_%u[", i[1].imm) + IndexText(i[0]) + "]";
		case File::InputPatchConstant: return "pc[" + IndexText(i[0]) + "]";
		case File::Output:
			if (phase && phase->kind != OP_HS_CONTROL_POINT_PHASE)
				return "pc[" + IndexText(i[0]) + "]";
			return i[0].rel >= 0 || outarray ? "oa[" + IndexText(i[0]) + "]" : F("o%u", i[0].imm);
		case File::InputPrimitiveId: return "vPrim";
		case File::OutputDepth: case File::OutputDepthGe: case File::OutputDepthLe: return "oDepth";
		case File::OutputCoverage: return "oMask";
		case File::OutputStencilRef: return "oStencil";
		case File::OutputControlPointId: return "vCpId";
		case File::ForkInstanceId: case File::JoinInstanceId: return "vInstance";
		case File::DomainPoint: return "vDomain";
		case File::ThreadId: return "vThreadID";
		case File::ThreadGroupId: return "vGroupID";
		case File::ThreadIdInGroup: return "vLocalID";
		case File::ThreadIdInGroupFlat: return "vLocalIndex";
		case File::InputCoverage: return "vCoverage";
		case File::GsInstanceId: return "vGsInstance";
		case File::CycleCounter: return "vec4(0.0)";
		default:
			Fail(F("operand of kind %d", (int)o.file));
			return "r0";
		}
	}

	// value of the components at the places in mask, as a vector of type t
	string Src(const Operand &o, char t, unsigned mask)
	{
		const int n = Count(mask);
		string e;
		if (t == 'd')
			return Double(o, mask);
		if (o.file == File::Imm32) {
			const char as = t == 'b' ? 'f' : t;
			bool same = true;
			uint32_t first = o.imm[__builtin_ctz(mask)];
			for (int c = 0; c < 4; c++)
				same &= !(mask >> c & 1) || o.imm[c] == first;
			if (n == 1 || same)
				return n == 1 ? Text(as, first) : Vec(as, n) + "(" + Text(as, first) + ")";
			for (int c = 0; c < 4; c++)
				if (mask >> c & 1)
					e += (e.empty() ? "" : ", ") + Text(as, o.imm[c]);
			return Vec(as, n) + "(" + e + ")";
		}
		e = Var(o);
		char z[6] = ".";
		int k = 1;
		for (int c = 0; c < 4; c++)
			if (mask >> c & 1)
				z[k++] = "xyzw"[o.comps == 4 ? o.swz[c] : 0];
		z[k] = 0;
		if (strcmp(z, ".xyzw"))
			e += z;
		if (o.abs || o.neg) {
			if (t == 'b')
				t = 'f';
			e = FromBits(t, e);
			if (o.abs)
				e = "abs(" + e + ")";
			if (o.neg)
				e = t == 'u' ? "(0u - " + e + ")" : "-" + e;
			return e;
		}
		return FromBits(t, e);
	}
	string Src(const Instr &i, int k, char t, unsigned mask) { return Src(s.operand(i, k), t, mask); }
	string Scalar(const Instr &i, int k, char t) { return Src(s.operand(i, k), t, 1); }

	// doubles lie in pairs of components: xy and zw
	string Double(const Operand &o, unsigned mask)
	{
		string e;
		int n = 0;
		for (int k = 0; k < 2; k++) {
			if (!(mask >> 2 * k & 3))
				continue;
			string one;
			if (o.file == File::Imm64) {
				double x;
				memcpy(&x, &o.imm[o.comps == 4 ? 2 * k : 0], 8);
				uint64_t bits;
				memcpy(&bits, &x, 8);
				one = F("packDouble2x32(uvec2(0x%xu, 0x%xu))", (uint32_t)bits, (uint32_t)(bits >> 32));
			} else {
				Operand q = o;
				q.neg = q.abs = false;
				one = "packDouble2x32(" + Src(q, 'u', 3u << 2 * k) + ")";
				if (o.abs)
					one = "abs(" + one + ")";
				if (o.neg)
					one = "-" + one;
			}
			e += (n++ ? ", " : "") + one;
		}
		return n == 2 ? "dvec2(" + e + ")" : e;
	}

	// a result: e is a vector of type t with a component for each written one
	void Store(const Operand &o, char t, string e, bool sat = false)
	{
		if (o.file == File::Null)
			return;
		const unsigned m = o.mask ? o.mask : 1;
		if (t == 'd') {
			if (sat)
				e = "clamp(" + e + ", 0.0lf, 1.0lf)";
			string var = Var(o);
			if (Count(m) == 4) {
				L("{ dvec2 d = " + e + "; " + var + " = uintBitsToFloat(uvec4(unpackDouble2x32(d.x), unpackDouble2x32(d.y))); }");
			} else {
				L(var + (m == 12 ? ".zw" : ".xy") + " = uintBitsToFloat(unpackDouble2x32(" + e + "));");
			}
			return;
		}
		if (sat && t == 'f')
			e = "clamp(" + e + ", 0.0, 1.0)";
		string z;
		if (m != 15) {
			z = ".";
			for (int c = 0; c < 4; c++)
				if (m >> c & 1)
					z += "xyzw"[c];
		}
		L(Var(o) + z + " = " + ToBits(t, e) + ";");
	}

	unsigned Mask(const Instr &i, int k = 0) { return s.operand(i, k).mask ? s.operand(i, k).mask : 1; }

	// a scalar function applied to each component of the operands
	string PerComponent(const Instr &i, char result, const char *fn, unsigned mask, int first, const char *types)
	{
		string e;
		for (int c = 0; c < 4; c++) {
			if (!(mask >> c & 1))
				continue;
			string call = fn;
			call += '(';
			for (int k = 0; types[k]; k++)
				call += (k ? ", " : "") + Src(i, first + k, types[k], 1u << c);
			e += (e.empty() ? "" : ", ") + call + ")";
		}
		return Count(mask) == 1 ? e : Vec(result, Count(mask)) + "(" + e + ")";
	}

	// ---- resources ---------------------------------------------------------

	const ResourceDecl *Find(const std::vector<ResourceDecl> &list, uint32_t slot)
	{
		for (const ResourceDecl &r : list)
			if (slot >= r.slot && slot - r.slot < r.count)
				return &r;
		return nullptr;
	}
	const ResourceDecl *Srv(const Operand &o) { return Find(s.srvs, o.dims == 2 ? o.idx[1].imm : o.idx[0].imm); }
	const ResourceDecl *Uav(const Operand &o) { return Find(s.uavs, o.dims == 2 ? o.idx[1].imm : o.idx[0].imm); }
	static uint32_t Slot(const Operand &o) { return o.dims == 2 ? o.idx[1].imm : o.idx[0].imm; }

	int Texture(uint32_t t, int smp, bool shadow, const ResourceDecl &r)
	{
		for (size_t i = 0; i < p.textures.size(); i++) {
			TextureUse &u = p.textures[i];
			if (u.texture == t && ((u.sampler == smp && u.shadow == shadow) || (smp < 0 && !u.shadow)))
				return (int)i;
			if (u.texture == t && u.sampler < 0 && !shadow) {	// first only read, now sampled too
				u.sampler = (int8_t)smp;
				return (int)i;
			}
		}
		p.textures.push_back({ (uint8_t)t, (int8_t)smp, shadow, r.dim, r.ret[0] });
		return (int)p.textures.size() - 1;
	}
	int Buffer(BufferUse::Kind kind, uint32_t slot, uint32_t stride, bool write)
	{
		for (size_t i = 0; i < p.buffers.size(); i++)
			if (p.buffers[i].kind == kind && p.buffers[i].slot == slot) {
				p.buffers[i].written |= write;
				return (int)i;
			}
		p.buffers.push_back({ kind, (uint8_t)slot, (uint16_t)stride, write });
		return (int)p.buffers.size() - 1;
	}
	int Image(uint32_t slot, const ResourceDecl &r, bool read, bool write)
	{
		for (size_t i = 0; i < p.images.size(); i++)
			if (p.images[i].slot == slot) {
				p.images[i].read |= read;
				p.images[i].written |= write;
				return (int)i;
			}
		p.images.push_back({ (uint8_t)slot, r.dim, r.ret[0], read, write, false });
		return (int)p.images.size() - 1;
	}

	static bool Reads(unsigned op) { return op == OP_LD || op == OP_LD_S || op == OP_LD_MS || op == OP_LD_MS_S || op == OP_RESINFO || op == OP_BUFINFO || op == OP_SAMPLE_INFO || op == OP_SAMPLE_POS; }
	static bool Compares(unsigned op) { return op == OP_SAMPLE_C || op == OP_SAMPLE_C_LZ || op == OP_GATHER4_C || op == OP_GATHER4_PO_C || op == OP_SAMPLE_C_CL_S || op == OP_SAMPLE_C_LZ_S || op == OP_GATHER4_C_S || op == OP_GATHER4_PO_C_S; }

	// everything the program will need a binding for, in the order of first use; samplers before plain reads, so that those can share
	bool Collect()
	{
		for (int pass = 0; pass < 2; pass++)
			for (const Instr &i : s.code) {
				const Operand *t = nullptr, *smp = nullptr, *g = nullptr;
				for (int k = 0; k < i.count && *Info(i.op).sig; k++) {
					const Operand &o = s.operand(i, k);
					if (o.file == File::Resource)
						t = &o;
					if (o.file == File::Sampler)
						smp = &o;
					if (o.file == File::Uav)
						g = &o;
					if (o.file == File::ConstantBuffer) {
						uint32_t slot = o.idx[0].imm;
						if (slot >= 14)
							return Fail("constant buffer out of range");
						p.cbs |= 1u << slot;
					}
				}
				if (t) {
					const ResourceDecl *r = Srv(*t);
					if (!r || Slot(*t) > 127)
						return Fail(F("t%u is not declared", Slot(*t)));
					if (r->dim == Dim::Raw || r->dim == Dim::Structured) {
						if (pass)
							Buffer(BufferUse::Srv, Slot(*t), r->stride, false);
					} else if (smp && !pass) {
						Texture(Slot(*t), (int)Slot(*smp), Compares(i.op), *r);
					} else if (!smp && pass) {
						Texture(Slot(*t), -1, false, *r);
					}
				}
				if (g && pass) {
					const ResourceDecl *r = Uav(*g);
					if (!r || Slot(*g) > 63)
						return Fail(F("u%u is not declared", Slot(*g)));
					const bool counter = i.op == OP_IMM_ATOMIC_ALLOC || i.op == OP_IMM_ATOMIC_CONSUME;
					const bool atomic = i.op >= OP_ATOMIC_AND && i.op <= OP_IMM_ATOMIC_UMIN && !counter;
					const bool write = atomic || counter || i.op == OP_STORE_RAW || i.op == OP_STORE_STRUCTURED || i.op == OP_STORE_UAV_TYPED;
					p.uavwrites |= write;
					if (counter)
						Buffer(BufferUse::Counter, Slot(*g), 4, true);
					else if (r->dim == Dim::Raw || r->dim == Dim::Structured)
						Buffer(BufferUse::Uav, Slot(*g), r->stride, write);
					else
						Image(Slot(*g), *r, atomic || i.op == OP_LD_UAV_TYPED || i.op == OP_LD_UAV_TYPED_S, write);
				}
			}
		if (p.textures.size() > (size_t)TEXTURES_PER_STAGE)
			return Fail(F("%zu pairs of texture and sampler", p.textures.size()));
		if (p.buffers.size() > (size_t)BUFFERS_PER_STAGE || p.images.size() > (size_t)IMAGES_PER_STAGE)
			return Fail("too many buffer views");
		return true;
	}

	// result of reading a resource: whole is a vec4 of the resource's type, picked by the operand's swizzle and the result's mask
	void StoreTexel(const Operand &dst, const Operand &res, char t, const string &whole, bool sat)
	{
		if (dst.file == File::Null)
			return;
		const unsigned m = dst.mask ? dst.mask : 1;
		string z = ".";
		for (int c = 0; c < 4; c++)
			if (m >> c & 1)
				z += "xyzw"[res.swz[c]];
		Store(dst, t, z == ".xyzw" ? whole : whole + z, sat);
	}

	string Offset(const Instr &i, Dim dim)
	{
		const int n = offsets[(int)dim];
		if (n == 1)
			return F("%d", i.offset[0]);
		return n == 2 ? F("ivec2(%d, %d)", i.offset[0], i.offset[1]) : F("ivec3(%d, %d, %d)", i.offset[0], i.offset[1], i.offset[2]);
	}
	bool Shifted(const Instr &i, Dim dim) { return i.hasoffset && offsets[(int)dim] && (i.offset[0] || i.offset[1] || i.offset[2]); }

	bool Sample(const Instr &i)
	{
		const OpInfo &info = Info(i.op);
		const int r = info.results;
		const bool po = i.op == OP_GATHER4_PO || i.op == OP_GATHER4_PO_C || i.op == OP_GATHER4_PO_S || i.op == OP_GATHER4_PO_C_S;
		const Operand &dst = s.operand(i, 0), &res = s.operand(i, r + 1 + po), &smp = s.operand(i, r + 2 + po);
		const ResourceDecl *decl = Srv(res);
		if (!decl)
			return Fail("sample from something not declared");
		const Dim dim = decl->dim;
		if (dim == Dim::Buffer || dim == Dim::Tex2DMS || dim == Dim::Tex2DMSArray || dim == Dim::None)
			return Fail("sample from a resource that cannot be filtered");
		const bool shadow = Compares(i.op);
		const int unit = Texture(Slot(res), (int)Slot(smp), shadow, *decl);
		const string tex = F("tex%d", unit);
		const int n = coords[(int)dim];
		string at = Src(i, r, 'f', Low(n));
		const char type = shadow ? 'f' : RetType(decl->ret[0]);
		const bool shift = Shifted(i, dim);
		const string off = shift ? ", " + Offset(i, dim) : "";
		const char *o = shift ? "Offset" : "";
		const int last = r + 3 + po;	// what follows the sampler
		string e;

		switch (i.op) {
		case OP_GATHER4: case OP_GATHER4_S:
			e = F("textureGather%s(", o) + tex + ", " + at + off + F(", %d)", smp.swz[0]);
			break;
		case OP_GATHER4_C: case OP_GATHER4_C_S:
			e = F("textureGather%s(", o) + tex + ", " + at + ", " + Scalar(i, last, 'f') + off + ")";
			break;
		case OP_GATHER4_PO: case OP_GATHER4_PO_S: case OP_GATHER4_PO_C: case OP_GATHER4_PO_C_S: {
			string dyn = "(" + Src(i, r + 1, 'i', 3) + " << 26 >> 26)";	// six bits with sign
			if (shadow)
				e = "textureGatherOffset(" + tex + ", " + at + ", " + Scalar(i, last, 'f') + ", " + dyn + ")";
			else
				e = "textureGatherOffset(" + tex + ", " + at + ", " + dyn + F(", %d)", smp.swz[0]);
			break;
		}
		case OP_LOD:
			// (the level sampled, the level computed, 0, 0)
			e = "vec4(textureQueryLod(" + tex + ", " + Src(i, r, 'f', Low(dim == Dim::Cube || dim == Dim::CubeArray || dim == Dim::Tex3D ? 3 : dim == Dim::Tex1D || dim == Dim::Tex1DArray ? 1 : 2)) + "), 0.0, 0.0)";
			break;
		case OP_SAMPLE: case OP_SAMPLE_CL_S:
			e = F("texture%s(", o) + tex + ", " + at + off + ")";
			break;
		case OP_SAMPLE_B: case OP_SAMPLE_B_CL_S:
			e = F("texture%s(", o) + tex + ", " + at + off + ", " + Scalar(i, last, 'f') + ")";
			break;
		case OP_SAMPLE_L: case OP_SAMPLE_L_S:
			e = F("textureLod%s(", o) + tex + ", " + at + ", " + Scalar(i, last, 'f') + off + ")";
			break;
		case OP_SAMPLE_D: case OP_SAMPLE_D_CL_S: {
			const int g = dim == Dim::Tex1D || dim == Dim::Tex1DArray ? 1 : dim == Dim::Tex2D || dim == Dim::Tex2DArray ? 2 : 3;
			e = F("textureGrad%s(", o) + tex + ", " + at + ", " + Src(i, last, 'f', Low(g)) + ", " + Src(i, last + 1, 'f', Low(g)) + off + ")";
			break;
		}
		default: {	// comparisons
			const string ref = Scalar(i, last, 'f');
			const bool lz = i.op == OP_SAMPLE_C_LZ || i.op == OP_SAMPLE_C_LZ_S;
			if (dim == Dim::Tex1D)
				at = "vec3(" + at + ", 0.0, " + ref + ")";
			else if (dim == Dim::CubeArray)
				at += ", " + ref;
			else
				at = F("vec%d(", n + 1) + at + ", " + ref + ")";
			if (!lz) {
				e = F("texture%s(", o) + tex + ", " + at + off + ")";
			} else if (dim == Dim::Tex1D || dim == Dim::Tex2D || dim == Dim::Tex1DArray || d.shadowlod) {
				e = F("textureLod%s(", o) + tex + ", " + at + ", 0.0" + off + ")";
			} else if (dim == Dim::CubeArray) {
				e = "texture(" + tex + ", " + at + ")";
			} else {	// no gradient: the first level
				const char *zero = dim == Dim::Cube ? "vec3(0.0)" : "vec2(0.0)";
				e = F("textureGrad%s(", o) + tex + ", " + at + ", " + zero + ", " + zero + off + ")";
			}
			e = "vec4(" + e + ")";
			break;
		}
		}
		StoreTexel(dst, res, type, e, i.sat);
		if (r == 2)
			Store(s.operand(i, 1), 'u', "1u");
		return true;
	}

	bool Load(const Instr &i)
	{
		const int r = Info(i.op).results;
		const Operand &res = s.operand(i, r + 1);
		const ResourceDecl *decl = Srv(res);
		if (!decl)
			return Fail("ld from something not declared");
		const int unit = Texture(Slot(res), -1, false, *decl);
		const Dim dim = decl->dim;
		const bool ms = dim == Dim::Tex2DMS || dim == Dim::Tex2DMSArray;
		string at = Src(i, r, 'i', Low(coords[(int)dim]));
		if (dim == Dim::Cube || dim == Dim::CubeArray || dim == Dim::None)
			return Fail("ld from a cube");
		if (dim == Dim::Buffer) {
			if (v.offsets)
				at += F(" + int(viewoffset[%zu])", p.buffers.size() + unit);
			at = F("texelFetch(tex%d, ", unit) + at + ")";
		} else if (ms) {
			if (Shifted(i, dim))
				at += dim == Dim::Tex2DMS ? " + " + Offset(i, dim) : F(" + ivec3(%d, %d, 0)", i.offset[0], i.offset[1]);
			at = F("texelFetch(tex%d, ", unit) + at + ", " + Scalar(i, r + 2, 'i') + ")";
		} else {
			const string level = Src(i, r, 'i', 8);
			if (Shifted(i, dim))
				at = F("texelFetchOffset(tex%d, ", unit) + at + ", " + level + ", " + Offset(i, dim) + ")";
			else
				at = F("texelFetch(tex%d, ", unit) + at + ", " + level + ")";
		}
		StoreTexel(s.operand(i, 0), res, RetType(decl->ret[0]), at, i.sat);
		if (r == 2)
			Store(s.operand(i, 1), 'u', "1u");
		return true;
	}

	// place of a structured or raw access in an array of words: name of the array, and "uint a = ..." before it
	bool Words(const Operand &o, string *name, uint32_t *stride, uint32_t *words, int *view)
	{
		*words = 0;
		*view = -1;
		if (o.file == File::Shared) {
			for (const SharedMemory &g : s.shared)
				if (g.reg == o.idx[0].imm) {
					*name = F("g%u", g.reg);
					*stride = g.stride;
					*words = g.bytes / 4;
					return true;
				}
			return Fail("shared memory is not declared");
		}
		const bool uav = o.file == File::Uav;
		const ResourceDecl *r = uav ? Uav(o) : Srv(o);
		if (!r || (r->dim != Dim::Raw && r->dim != Dim::Structured))
			return Fail("buffer is not declared");
		*view = Buffer(uav ? BufferUse::Uav : BufferUse::Srv, Slot(o), r->stride, false);
		*name = F("buf%d", *view);
		*stride = r->stride;
		return true;
	}
	string WordIndex(const string &index, const string &byte, uint32_t stride, int view)	// index "" for raw buffers
	{
		string e = index.empty() ? "(" + byte + " >> 2)" : index + F(" * %uu + (", stride / 4) + byte + " >> 2)";
		if (view >= 0 && v.offsets)
			e += F(" + viewoffset[%d]", view);
		return e;
	}

	bool BufferAccess(const Instr &i)
	{
		const bool store = i.op == OP_STORE_RAW || i.op == OP_STORE_STRUCTURED;
		const bool structured = i.op == OP_LD_STRUCTURED || i.op == OP_STORE_STRUCTURED || i.op == OP_LD_STRUCTURED_S;
		const int r = Info(i.op).results;
		const int value = r + 1 + structured;
		const Operand &mem = s.operand(i, store ? 0 : value);
		string name;
		uint32_t stride, words;
		int view;
		if (!Words(mem, &name, &stride, &words, &view))
			return false;
		const string at = WordIndex(structured ? Scalar(i, r, 'u') : "", Scalar(i, r + structured, 'u'), stride, view);
		if (store) {
			const unsigned m = mem.mask ? mem.mask : 1;
			L("{");
			depth++;
			L("uint a = " + at + ";");
			for (int c = 0; c < 4; c++)
				if (m >> c & 1)
					L(name + F("[a + %uu] = ", c) + Src(i, value, 'u', 1u << c) + ";");
			depth--;
			L("}");
			return true;
		}
		const Operand &dst = s.operand(i, 0);
		if (dst.file != File::Null) {
			const unsigned m = dst.mask ? dst.mask : 1;
			string e;
			for (int c = 0; c < 4; c++)
				if (m >> c & 1)
					e += (e.empty() ? "" : ", ") + name + F("[a + %uu]", mem.comps == 4 ? mem.swz[c] : 0);
			if (Count(m) > 1)
				e = Vec('u', Count(m)) + "(" + e + ")";
			L("{");
			depth++;
			L("uint a = " + at + ";");
			Store(dst, 'u', e);
			depth--;
			L("}");
		}
		if (r == 2)
			Store(s.operand(i, 1), 'u', "1u");
		return true;
	}

	bool ImageAccess(const Instr &i)
	{
		const bool store = i.op == OP_STORE_UAV_TYPED;
		const int r = Info(i.op).results;
		const Operand &u = s.operand(i, store ? 0 : r + 1);
		const ResourceDecl *decl = Uav(u);
		if (!decl)
			return Fail("view is not declared");
		const int unit = Image(Slot(u), *decl, !store, store);
		const char t = RetType(decl->ret[0]);
		string at = Src(i, r, 'i', Low(coords[(int)decl->dim]));
		if (decl->dim == Dim::Buffer && v.offsets)
			at += F(" + int(viewoffset[%zu])", p.buffers.size() + p.textures.size() + unit);
		if (store) {
			L(F("imageStore(img%d, ", unit) + at + ", " + Src(i, 2, t, 15) + ");");
			return true;
		}
		StoreTexel(s.operand(i, 0), u, t, F("imageLoad(img%d, ", unit) + at + ")", false);
		if (r == 2)
			Store(s.operand(i, 1), 'u', "1u");
		return true;
	}

	bool Atomic(const Instr &i)
	{
		static const struct { uint16_t op; const char *fn; char type; } table[] = {
			{ OP_ATOMIC_AND, "And", 'u' }, { OP_ATOMIC_OR, "Or", 'u' }, { OP_ATOMIC_XOR, "Xor", 'u' }, { OP_ATOMIC_CMP_STORE, "CompSwap", 'u' },
			{ OP_ATOMIC_IADD, "Add", 'u' }, { OP_ATOMIC_IMAX, "Max", 'i' }, { OP_ATOMIC_IMIN, "Min", 'i' }, { OP_ATOMIC_UMAX, "Max", 'u' },
			{ OP_ATOMIC_UMIN, "Min", 'u' }, { OP_IMM_ATOMIC_IADD, "Add", 'u' }, { OP_IMM_ATOMIC_AND, "And", 'u' }, { OP_IMM_ATOMIC_OR, "Or", 'u' },
			{ OP_IMM_ATOMIC_XOR, "Xor", 'u' }, { OP_IMM_ATOMIC_EXCH, "Exchange", 'u' }, { OP_IMM_ATOMIC_CMP_EXCH, "CompSwap", 'u' },
			{ OP_IMM_ATOMIC_IMAX, "Max", 'i' }, { OP_IMM_ATOMIC_IMIN, "Min", 'i' }, { OP_IMM_ATOMIC_UMAX, "Max", 'u' }, { OP_IMM_ATOMIC_UMIN, "Min", 'u' },
		};
		const char *fn = nullptr;
		char op = 'u';
		for (auto &t : table)
			if (t.op == i.op) {
				fn = t.fn;
				op = t.type;
			}
		const bool imm = i.op >= OP_IMM_ATOMIC_ALLOC;
		const Operand &mem = s.operand(i, imm);
		if (!fn) {	// the counter of a structured buffer
			const int c = Buffer(BufferUse::Counter, Slot(mem), 4, true);
			Store(s.operand(i, 0), 'u', i.op == OP_IMM_ATOMIC_ALLOC ? F("atomicAdd(buf%d[0], 1u)", c) : F("atomicAdd(buf%d[0], 0xffffffffu) - 1u", c));
			return true;
		}
		const int addr = imm + 1, args = i.count - addr - 1;
		const ResourceDecl *decl = mem.file == File::Uav ? Uav(mem) : nullptr;
		string call;
		char have = 'u';
		if (decl && decl->dim != Dim::Raw && decl->dim != Dim::Structured) {
			const int unit = Image(Slot(mem), *decl, true, true);
			p.images[unit].atomic = true;
			have = RetType(decl->ret[0]);
			if (have == 'f' && i.op != OP_IMM_ATOMIC_EXCH)
				return Fail("atomic operation on a view of floats");
			string at = Src(i, addr, 'i', Low(coords[(int)decl->dim]));
			if (decl->dim == Dim::Buffer && v.offsets)
				at += F(" + int(viewoffset[%zu])", p.buffers.size() + p.textures.size() + unit);
			call = F("imageAtomic%s(img%d, ", fn, unit) + at;
		} else {
			string name;
			uint32_t stride, words;
			int view;
			if (!Words(mem, &name, &stride, &words, &view))
				return false;
			const bool structured = decl ? decl->dim == Dim::Structured : SharedStructured(mem.idx[0].imm);
			const Operand &a = s.operand(i, addr);
			call = F("atomic%s(", fn) + name + "[" + WordIndex(structured ? Src(a, 'u', 1) : "", structured ? Src(a, 'u', 2) : Src(a, 'u', 1), stride, view) + "]";
		}
		// memory is unsigned words; signed comparisons need a signed view of it
		if (op == 'i' && have == 'u') {
			// max and min of signed numbers: flip the sign bit around an unsigned one is not atomic, so loop on compare and swap
			string place = call.substr(call.find('(') + 1);
			const bool img = decl && decl->dim != Dim::Raw && decl->dim != Dim::Structured;
			string pick = fn[1] == 'a' ? "max" : "min";
			L("{");
			depth++;
			L("int n = " + Src(i, addr + 1, 'i', 1) + "; uint old = " + (img ? "imageLoad(" + place + ").x" : place) + ", seen;");
			L("while ((seen = " + string(img ? "imageAtomicCompSwap(" : "atomicCompSwap(") + place + ", old, uint(" + pick + "(int(old), n)))) != old) old = seen;");
			if (imm)
				Store(s.operand(i, 0), 'u', "old");
			depth--;
			L("}");
			return true;
		}
		for (int k = 0; k < args; k++)
			call += ", " + Src(i, addr + 1 + k, have, 1);
		call += ")";
		if (imm && s.operand(i, 0).file != File::Null)
			Store(s.operand(i, 0), have, call);
		else
			L(call + ";");
		return true;
	}
	bool SharedStructured(uint32_t reg)
	{
		for (const Instr &i : s.code)
			if (i.op == OP_DCL_TGSM_STRUCTURED && s.operand(i, 0).idx[0].imm == reg)
				return true;
		return false;
	}

	bool Query(const Instr &i)
	{
		const Operand &dst = s.operand(i, 0);
		if (i.op == OP_SAMPLE_POS || i.op == OP_SAMPLE_INFO) {
			const Operand &res = s.operand(i, 1);
			string count = "gl_NumSamples";
			if (res.file == File::Resource) {
				const ResourceDecl *decl = Srv(res);
				if (!decl)
					return Fail("query of something not declared");
				count = F("textureSamples(tex%d)", Texture(Slot(res), -1, false, *decl));
			} else if (res.file != File::Rasterizer) {
				return Fail("query of an unknown resource");
			}
			if (i.op == OP_SAMPLE_INFO) {
				const bool u = i.ctl >> 11 & 1;
				StoreTexel(dst, res, u ? 'u' : 'f', u ? "uvec4(" + count + ", 0u, 0u, 0u)" : "vec4(" + count + ", 0.0, 0.0, 0.0)", i.sat);
			} else {
				helpers |= H_SAMPLEPOS;
				StoreTexel(dst, res, 'f', "vec4(samplepos(" + count + ", " + Scalar(i, 2, 'i') + "), 0.0, 0.0)", i.sat);
			}
			return true;
		}
		const Operand &res = s.operand(i, i.op == OP_BUFINFO ? 1 : 2);
		const bool uav = res.file == File::Uav;
		const ResourceDecl *decl = uav ? Uav(res) : Srv(res);
		if (!decl)
			return Fail("query of something not declared");
		if (i.op == OP_BUFINFO) {
			string n;
			if (decl->dim == Dim::Raw || decl->dim == Dim::Structured) {
				const int b = Buffer(uav ? BufferUse::Uav : BufferUse::Srv, Slot(res), decl->stride, false);
				n = F("uint(buf%d.length())", b);
				if (v.offsets)
					n = "(" + n + F(" - viewoffset[%d])", b);
				n = decl->dim == Dim::Raw ? n + " * 4u" : n + F(" / %uu", decl->stride / 4);
			} else if (uav) {
				const int unit = Image(Slot(res), *decl, false, false);
				n = F("uint(imageSize(img%d))", unit);
				if (v.offsets)
					n += F(" - viewoffset[%zu]", p.buffers.size() + p.textures.size() + unit);
			} else {
				const int unit = Texture(Slot(res), -1, false, *decl);
				n = F("uint(textureSize(tex%d))", unit);
				if (v.offsets)
					n += F(" - viewoffset[%zu]", p.buffers.size() + unit);
			}
			const string whole = decl->dim == Dim::Structured ? "uvec4(" + n + F(", %uu, 0u, 0u)", decl->stride) : "uvec4(" + n + ", 0u, 0u, 0u)";
			StoreTexel(dst, res, 'u', whole, false);
			return true;
		}
		// resinfo: width, height, depth or layers, levels
		const int kind = i.ctl >> 11 & 3;	// 0 float, 1 reciprocal, 2 uint
		const Dim dim = decl->dim;
		const bool ms = dim == Dim::Tex2DMS || dim == Dim::Tex2DMSArray;
		static const int dims[] = { 0, 1, 1, 2, 2, 3, 2, 2, 3, 3, 3 }, size[] = { 0, 1, 1, 2, 2, 3, 2, 1, 2, 2, 2 };	// numbers returned, of which lengths
		const int n = dims[(int)dim], len = size[(int)dim];
		L("{");
		depth++;
		string whole;
		if (uav || ms) {
			const string q = uav ? F("imageSize(img%d)", Image(Slot(res), *decl, false, false)) : F("textureSize(tex%d)", Texture(Slot(res), -1, false, *decl));
			L("int levels = 1; " + Vec('i', n) + " size = " + q + ";");
		} else {
			const int unit = Texture(Slot(res), -1, false, *decl);
			const Operand &lod = s.operand(i, 1);
			L(F("int levels = textureQueryLevels(tex%d);", unit));
			if (lod.file == File::Imm32 && !lod.imm[0])
				L(Vec('i', n) + F(" size = textureSize(tex%d, 0);", unit));
			else
				L("uint level = " + Scalar(i, 1, 'u') + "; " + Vec('i', n) + F(" size = level < uint(levels) ? textureSize(tex%d, int(level)) : ", unit) + Vec('i', n) + "(0);");
		}
		if (kind == 2) {
			whole = "uvec4(size" + string(n < 3 ? n == 1 ? ", 0, 0" : ", 0" : "") + ", levels)";
		} else if (kind == 1) {
			whole = "vec4(1.0 / vec" + F("%d(size%s)", len, n == len ? "" : len == 1 ? ".x" : ".xy") + (n > len ? F(", size.%c", "xyzw"[len]) : "") + (n < 3 ? n == 1 ? ", 0.0, 0.0" : ", 0.0" : "") + ", levels)";
			if (len == 1)
				whole.replace(whole.find("vec1"), 4, "float");
		} else {
			whole = "vec4(size" + string(n < 3 ? n == 1 ? ", 0.0, 0.0" : ", 0.0" : "") + ", levels)";
		}
		StoreTexel(dst, res, kind == 2 ? 'u' : 'f', whole, i.sat);
		depth--;
		L("}");
		return true;
	}

	bool Evaluate(const Instr &i)	// an input of a pixel shader somewhere else in the pixel
	{
		const Operand &o = s.operand(i, 1);
		if (o.file != File::Input || o.dims != 1 || o.idx[0].rel >= 0)
			return Fail("evaluation of something that is no plain input");
		string e = F("in_%u", o.idx[0].imm);
		if (InterpOf(o.idx[0].imm) == Interp::Constant)
			e = F("v%u", o.idx[0].imm);
		else if (i.op == OP_EVAL_CENTROID)
			e = "interpolateAtCentroid(" + e + ")";
		else if (i.op == OP_EVAL_SAMPLE_INDEX)
			e = "interpolateAtSample(" + e + ", " + Scalar(i, 2, 'i') + ")";
		else
			e = "interpolateAtOffset(" + e + ", vec2(" + Src(i, 2, 'i', 3) + " << 28 >> 28) / 16.0)";
		if (o.abs)
			e = "abs(" + e + ")";
		if (o.neg)
			e = "-" + e;
		StoreTexel(s.operand(i, 0), o, 'f', e, i.sat);
		return true;
	}

	// ---- instructions --------------------------------------------------------

	string Condition(const Instr &i) { return Scalar(i, 0, 'u') + (i.nz ? " != 0u" : " == 0u"); }

	void Replace(string *t, const char *what, const string &with)
	{
		for (size_t at = 0; (at = t->find(what, at)) != string::npos; at += with.size())
			t->replace(at, strlen(what), with);
	}

	bool Simple(const Instr &i, const OpInfo &info)	// component by component, by the table
	{
		const char *sig = info.sig;
		const Operand &dst = s.operand(i, 0);
		if (dst.file == File::Null)
			return true;
		const unsigned m = Mask(i);
		const int n = Count(m);
		string e = info.glsl;
		char result = sig[0];
		const char *types = sig + 2;
		unsigned from[3] = { m, m, m };
		int width = n;
		bool wide = false;
		for (const char *t = types; *t; t++)
			wide |= *t == 'd';
		if (result == 'd' && !wide) {			// one component makes a pair
			for (unsigned &f : from)
				f = Low(n / 2);
			width = n / 2;
		} else if (result != 'd' && wide) {		// a pair makes one component
			for (unsigned &f : from)
				f = n == 1 ? 3 : 15;
		} else if (result == 'd') {
			width = n / 2;
		}
		if (i.op == OP_FTOI)
			helpers |= H_FTOI;
		if (i.op == OP_FTOU)
			helpers |= H_FTOU;
		if (result == 'm' && width == 1) {		// comparisons of scalars are operators
			static const char *const names[][2] = { { "equal", "==" }, { "greaterThanEqual", ">=" }, { "lessThan", "<" }, { "notEqual", "!=" } };
			for (auto &x : names)
				if (e == string(x[0]) + "($1, $2)")
					e = string("$1 ") + x[1] + " $2";
		}
		Replace(&e, "$F", Vec('f', width));
		Replace(&e, "$I", Vec('i', width));
		Replace(&e, "$U", Vec('u', width));
		Replace(&e, "$D", Vec('d', width));
		for (int k = 0; k < info.sources; k++) {
			string a = Src(i, 1 + k, types[k], from[k]);
			if (a[0] == '-' && (e.find("- $") != string::npos || e.find("-$") != string::npos))
				a = "(" + a + ")";
			Replace(&e, k == 0 ? "$1" : k == 1 ? "$2" : "$3", a);
		}
		if (result == 'm') {
			e = width == 1 ? "(" + e + ") ? 0xffffffffu : 0u" : "-" + Vec('u', width) + "(" + e + ")";
			result = 'u';
		}
		Store(dst, result, e, i.sat);
		return true;
	}

	bool One(const Instr &i)
	{
		const OpInfo &info = Info(i.op);
		if (info.glsl)
			return Simple(i, info);
		const unsigned m = i.count && info.results ? Mask(i) : 0;
		const int n = Count(m);
		switch (i.op) {
		case OP_NOP: case OP_HS_DECLS: case OP_DEBUG_BREAK: case OP_ABORT: case OP_CUSTOMDATA:
			return true;
		case OP_MOV:
			Store(s.operand(i, 0), i.sat ? 'f' : 'b', Src(i, 1, i.sat ? 'f' : 'b', m), i.sat);
			return true;
		case OP_MOVC: {
			const char t = i.sat ? 'f' : 'b';
			const string c = Src(i, 1, 'u', m), a = Src(i, 2, t, m), b = Src(i, 3, t, m);
			Store(s.operand(i, 0), t, n == 1 ? c + " != 0u ? " + a + " : " + b : "mix(" + b + ", " + a + ", notEqual(" + c + ", " + Vec('u', n) + "(0u)))", i.sat);
			return true;
		}
		case OP_SWAPC: {
			const unsigned m0 = Mask(i, 0), m1 = Mask(i, 1);
			L("{");
			depth++;
			L("vec4 a = " + Src(i, 3, 'b', 15) + ", b = " + Src(i, 4, 'b', 15) + "; bvec4 c = notEqual(" + Src(i, 2, 'u', 15) + ", uvec4(0u));");
			L("vec4 x = mix(a, b, c), y = mix(b, a, c);");
			auto part = [](unsigned m) { string z = "."; for (int c = 0; c < 4; c++) if (m >> c & 1) z += "xyzw"[c]; return z; };
			Store(s.operand(i, 0), 'b', "x" + part(m0), i.sat);
			Store(s.operand(i, 1), 'b', "y" + part(m1), i.sat);
			depth--;
			L("}");
			return true;
		}
		case OP_DP2: case OP_DP3: case OP_DP4: {
			const unsigned w = Low(i.op - OP_DP2 + 2);
			const string e = "dot(" + Src(i, 1, 'f', w) + ", " + Src(i, 2, 'f', w) + ")";
			Store(s.operand(i, 0), 'f', n == 1 ? e : Vec('f', n) + "(" + e + ")", i.sat);
			return true;
		}
		case OP_SINCOS: {	// both results may overwrite the source
			const bool a = s.operand(i, 0).file != File::Null, b = s.operand(i, 1).file != File::Null;
			if (a && b) {
				L("{");
				depth++;
				L("vec4 a = " + Src(i, 2, 'f', 15) + ";");
				auto part = [](unsigned m) { string z = "."; for (int c = 0; c < 4; c++) if (m >> c & 1) z += "xyzw"[c]; return z; };
				Store(s.operand(i, 0), 'f', "sin(a" + part(Mask(i, 0)) + ")", i.sat);
				Store(s.operand(i, 1), 'f', "cos(a" + part(Mask(i, 1)) + ")", i.sat);
				depth--;
				L("}");
			} else if (a) {
				Store(s.operand(i, 0), 'f', "sin(" + Src(i, 2, 'f', Mask(i, 0)) + ")", i.sat);
			} else if (b) {
				Store(s.operand(i, 1), 'f', "cos(" + Src(i, 2, 'f', Mask(i, 1)) + ")", i.sat);
			}
			return true;
		}
		case OP_UDIV: case OP_IMUL: case OP_UMUL: case OP_UADDC: case OP_USUBB: {	// two results
			const char t = i.op == OP_IMUL ? 'i' : 'u';
			const bool a = s.operand(i, 0).file != File::Null, b = s.operand(i, 1).file != File::Null;
			if (!a && !b)
				return true;
			const unsigned w = (a ? Mask(i, 0) : 0) | (b ? Mask(i, 1) : 0);
			if ((i.op == OP_IMUL || i.op == OP_UMUL) && !a) {
				Store(s.operand(i, 1), t, Src(i, 2, t, w) + " * " + Src(i, 3, t, w));
				return true;
			}
			const Operand &by = s.operand(i, 3);
			bool sure = by.file == File::Imm32;	// divisor is known not to be zero
			for (int c = 0; c < 4 && sure; c++)
				sure = !(w >> c & 1) || by.imm[c];
			if (i.op == OP_UDIV && a != b && sure) {
				Store(s.operand(i, a ? 0 : 1), 'u', Src(i, 2, 'u', w) + (a ? " / " : " % ") + Src(i, 3, 'u', w));
				return true;
			}
			const int k = Count(w);
			const string T = Vec(t, k);
			// place of each written component in the vectors below
			auto part = [&](unsigned m) {
				if (m == w)
					return string();
				string z = ".";
				for (int c = 0, at = 0; c < 4; c++) {
					if (m >> c & 1)
						z += "xyzw"[at];
					at += w >> c & 1;
				}
				return z;
			};
			L("{");
			depth++;
			L(T + " a = " + Src(i, 2, t, w) + ", b = " + Src(i, 3, t, w) + ", x, y;");
			if (i.op == OP_UDIV) {
				if (sure)
					L("x = a / b; y = a - x * b;");
				else if (k == 1)
					L("if (b == 0u) { x = y = 0xffffffffu; } else { x = a / b; y = a - x * b; }");
				else
					L("{ bvec" + F("%d z = equal(b, %s(0u)); x = a / mix(b, %s(1u), z); y = a - x * b; x = mix(x, %s(0xffffffffu), z); y = mix(y, %s(0xffffffffu), z); }", k, T.c_str(), T.c_str(), T.c_str(), T.c_str()));
			} else if (i.op == OP_IMUL || i.op == OP_UMUL) {
				L(string(t == 'i' ? "i" : "u") + "mulExtended(a, b, x, y);");
			} else if (i.op == OP_UADDC) {
				L("x = uaddCarry(a, b, y);");
			} else {
				L("x = usubBorrow(a, b, y);");
			}
			Store(s.operand(i, 0), t, "x" + (a ? part(Mask(i, 0)) : ""));
			Store(s.operand(i, 1), t, "y" + (b ? part(Mask(i, 1)) : ""));
			depth--;
			L("}");
			return true;
		}
		case OP_F32TOF16:
			Store(s.operand(i, 0), 'u', Half(i, m, true));
			return true;
		case OP_F16TOF32:
			Store(s.operand(i, 0), 'f', Half(i, m, false), i.sat);
			return true;
		case OP_FIRSTBIT_HI:
			helpers |= H_HIBIT;
			Store(s.operand(i, 0), 'i', PerComponent(i, 'i', "hibit", m, 1, "u"));
			return true;
		case OP_FIRSTBIT_SHI:
			helpers |= H_HIBIT;
			Store(s.operand(i, 0), 'i', PerComponent(i, 'i', "hibit", m, 1, "i"));
			return true;
		case OP_UBFE: case OP_IBFE:
			helpers |= H_BFE;
			Store(s.operand(i, 0), i.op == OP_UBFE ? 'u' : 'i', PerComponent(i, i.op == OP_UBFE ? 'u' : 'i', "bfe", m, 1, i.op == OP_UBFE ? "iiu" : "iii"));
			return true;
		case OP_BFI:
			helpers |= H_BFI;
			Store(s.operand(i, 0), 'u', PerComponent(i, 'u', "bfi", m, 1, "uuuu"));
			return true;
		case OP_MSAD:
			helpers |= H_MSAD;
			Store(s.operand(i, 0), 'u', PerComponent(i, 'u', "msad", m, 1, "uuu"));
			return true;
		case OP_DMOVC: {
			string e;
			int k = 0;
			for (int pair = 0; pair < 2; pair++)
				if (m >> 2 * pair & 3)
					e += (k++ ? ", " : "") + Src(i, 1, 'u', 1u << 2 * pair) + " != 0u ? " + Double(s.operand(i, 2), 3u << 2 * pair) + " : " + Double(s.operand(i, 3), 3u << 2 * pair);
			Store(s.operand(i, 0), 'd', k == 2 ? "dvec2(" + e + ")" : e, i.sat);
			return true;
		}
		case OP_CHECK_ACCESS_FULLY_MAPPED:
			Store(s.operand(i, 0), 'u', n == 1 ? "0xffffffffu" : Vec('u', n) + "(0xffffffffu)");
			return true;

		// flow
		case OP_IF:
			L("if (" + Condition(i) + ") {");
			depth++;
			return true;
		case OP_ELSE:
			depth--;
			L("} else {");
			depth++;
			return true;
		case OP_ENDIF: case OP_ENDLOOP:
			depth -= depth > 1;
			L("}");
			return true;
		case OP_LOOP:
			L("while (true) {");
			depth++;
			return true;
		case OP_BREAK: L("break;"); return true;
		case OP_BREAKC: L("if (" + Condition(i) + ") break;"); return true;
		case OP_CONTINUE: L("continue;"); return true;
		case OP_CONTINUEC: L("if (" + Condition(i) + ") continue;"); return true;
		case OP_SWITCH:
			L("switch (" + Scalar(i, 0, 'i') + ") {");
			depth++;
			return true;
		case OP_CASE: L("case " + Scalar(i, 0, 'i') + ":"); return true;
		case OP_DEFAULT: L("default:"); return true;
		case OP_ENDSWITCH:
			L("break;");	// a label needs a statement after it
			depth -= depth > 1;
			L("}");
			return true;
		case OP_RET: L("return;"); return true;
		case OP_RETC: L("if (" + Condition(i) + ") return;"); return true;
		case OP_CALL: L(F("label%u();", s.operand(i, 0).idx[0].imm)); return true;
		case OP_CALLC: L("if (" + Condition(i) + F(") label%u();", s.operand(i, 1).idx[0].imm)); return true;
		case OP_LABEL:
			depth = 1;
			body += F("}\nvoid label%u()\n{\n", s.operand(i, 0).idx[0].imm);
			return true;
		case OP_DISCARD: L("if (" + Condition(i) + (d.demote ? ") demote;" : ") discard;")); return true;

		// geometry shader
		case OP_EMIT: case OP_EMIT_STREAM: Emit(i.op == OP_EMIT ? 0 : s.operand(i, 0).idx[0].imm); return true;
		case OP_CUT: case OP_CUT_STREAM: Cut(i.op == OP_CUT ? 0 : s.operand(i, 0).idx[0].imm); return true;
		case OP_EMITTHENCUT: case OP_EMITTHENCUT_STREAM: {
			const uint32_t st = i.op == OP_EMITTHENCUT ? 0 : s.operand(i, 0).idx[0].imm;
			Emit(st);
			Cut(st);
			return true;
		}

		case OP_SYNC:
			if (i.ctl & 0x6000)
				L("memoryBarrierBuffer(); memoryBarrierImage();");
			if (i.ctl & 0x1000 && s.stage == Stage::Compute)
				L("memoryBarrierShared();");
			if (i.ctl & 0x800)
				L("barrier();");
			return true;

		case OP_LD: case OP_LD_S: case OP_LD_MS: case OP_LD_MS_S:
			return Load(i);
		case OP_LD_RAW: case OP_LD_RAW_S: case OP_STORE_RAW: case OP_LD_STRUCTURED: case OP_LD_STRUCTURED_S: case OP_STORE_STRUCTURED:
			return BufferAccess(i);
		case OP_LD_UAV_TYPED: case OP_LD_UAV_TYPED_S: case OP_STORE_UAV_TYPED:
			return ImageAccess(i);
		case OP_RESINFO: case OP_BUFINFO: case OP_SAMPLE_INFO: case OP_SAMPLE_POS:
			return Query(i);
		case OP_EVAL_CENTROID: case OP_EVAL_SAMPLE_INDEX: case OP_EVAL_SNAPPED:
			return Evaluate(i);
		case OP_INTERFACE_CALL:
			return Fail("interfaces (dynamic linkage)");
		default:
			if (i.op >= OP_ATOMIC_AND && i.op <= OP_IMM_ATOMIC_UMIN)
				return Atomic(i);
			if (strchr(info.sig, 't') && strchr(info.sig, 's'))
				return Sample(i);
			return Fail(string("instruction ") + (info.text ? info.text : "?"));
		}
	}

	string Half(const Instr &i, unsigned m, bool pack)
	{
		string e;
		for (int c = 0; c < 4; c++)
			if (m >> c & 1)
				e += (e.empty() ? "" : ", ") + (pack ? "packHalf2x16(vec2(" + Src(i, 1, 'f', 1u << c) + ", 0.0))" : "unpackHalf2x16(" + Src(i, 1, 'u', 1u << c) + ").x");
		return Count(m) == 1 ? e : Vec(pack ? 'u' : 'f', Count(m)) + "(" + e + ")";
	}

	void Emit(uint32_t stream)
	{
		L(F("finish%u();", stream));
		L(s.streams > 1 ? F("EmitStreamVertex(%u);", stream) : "EmitVertex();");
	}
	void Cut(uint32_t stream) { L(s.streams > 1 ? F("EndStreamPrimitive(%u);", stream) : "EndPrimitive();"); }

	bool Range(size_t begin, size_t end)
	{
		for (size_t k = begin; k < end; k++) {
			const Instr &i = s.code[k];
			if (*Info(i.op).sig && !One(i))
				return false;
		}
		return true;
	}

	// ---- inputs and outputs ----------------------------------------------------

	Interp InterpOf(uint32_t reg)
	{
		for (const IoDecl &x : s.io)
			if (x.file == File::Input && x.reg == reg && x.interp != Interp::Undefined && x.sys != Sys::IsFrontFace && x.sys != Sys::SampleIndex)
				return x.interp;
		return Interp::Undefined;
	}

	// registers of a file that are declared, a bit each
	uint32_t Declared(const std::vector<IoDecl> &io, File f)
	{
		uint32_t m = 0;
		for (const IoDecl &x : io)
			if (x.file == f && x.reg < 32)
				m |= 1u << x.reg;
		return m;
	}

	char SigType(const std::vector<SigElement> &sig, uint32_t reg)
	{
		for (const SigElement &e : sig)
			if (e.reg == reg)
				return e.type == 1 ? 'u' : e.type == 2 ? 'i' : 'f';
		return 'f';
	}

	void Special(string *out)	// inputs that are no registers
	{
		for (const IoDecl &x : phase ? phase->io : s.io) {
			const char *e = nullptr;
			switch (x.file) {
			case File::InputPrimitiveId: e = s.stage == Stage::Geometry ? "vec4 vPrim = vec4(intBitsToFloat(gl_PrimitiveIDIn));" : "vec4 vPrim = vec4(intBitsToFloat(gl_PrimitiveID));"; break;
			case File::OutputControlPointId: e = "vec4 vCpId = vec4(intBitsToFloat(gl_InvocationID));"; break;
			case File::DomainPoint: e = "vec4 vDomain = vec4(gl_TessCoord, 0.0);"; break;
			case File::ThreadId: e = "vec4 vThreadID = uintBitsToFloat(uvec4(gl_GlobalInvocationID, 0u));"; break;
			case File::ThreadGroupId: e = "vec4 vGroupID = uintBitsToFloat(uvec4(gl_WorkGroupID, 0u));"; break;
			case File::ThreadIdInGroup: e = "vec4 vLocalID = uintBitsToFloat(uvec4(gl_LocalInvocationID, 0u));"; break;
			case File::ThreadIdInGroupFlat: e = "vec4 vLocalIndex = vec4(uintBitsToFloat(gl_LocalInvocationIndex));"; break;
			case File::InputCoverage: e = "vec4 vCoverage = vec4(intBitsToFloat(gl_SampleMaskIn[0]));"; break;
			case File::GsInstanceId: e = "vec4 vGsInstance = vec4(intBitsToFloat(gl_InvocationID));"; break;
			default: break;
			}
			if (e && out->find(e) == string::npos)
				*out += string("\t") + e + "\n";
		}
	}

	bool Inputs(string *decl, string *start)
	{
		uint32_t regs = 0, plain = 0;		// plain: come from the stage before or from vertex buffers
		for (const IoDecl &x : s.io) {
			if (x.file != File::Input)
				continue;
			if (x.reg > 31)
				return Fail("input register out of range");
			regs |= 1u << x.reg;
			switch (x.sys) {
			case Sys::None: case Sys::ClipDistance: case Sys::CullDistance: case Sys::RenderTargetArrayIndex: case Sys::ViewportArrayIndex:
				plain |= 1u << x.reg;
				break;
			case Sys::VertexId: case Sys::InstanceId:
				if (s.stage != Stage::Vertex)
					plain |= 1u << x.reg;
				break;
			case Sys::Position:
				if (s.stage != Stage::Pixel)
					plain |= 1u << x.reg;
				break;
			default: break;
			}
		}
		const bool arrays = s.stage == Stage::Geometry || s.stage == Stage::Hull || s.stage == Stage::Domain;
		if (s.stage == Stage::Hull)
			for (const Phase &h : s.phases)
				regs |= Declared(h.io, File::Input) | Declared(h.io, File::InputControlPoint);
		if (s.stage == Stage::Domain)
			regs = Declared(s.io, File::InputControlPoint);
		if (s.stage == Stage::Hull || s.stage == Stage::Domain)
			plain = regs;
		for (uint32_t r = 0; r < 32; r++) {
			if (!(plain >> r & 1))
				continue;
			if (s.stage == Stage::Vertex) {
				char t = v.attribute[r] ? (char)v.attribute[r] : SigType(s.isgn, r);
				p.attributes |= 1u << r;
				p.atype[r] = (uint8_t)t;
				*decl += F("layout(location = %u) in %s in_%u;\n", r, Vec(t, 4).c_str(), r);
			} else if (arrays) {
				*decl += F("layout(location = %u) in vec4 in_%u[];\n", r, r);
			} else {
				static const char *const q[] = { "", "flat ", "", "centroid ", "noperspective ", "noperspective centroid ", "sample ", "noperspective sample " };
				Interp i = InterpOf(r);
				if (i == Interp::Sample || i == Interp::NoPerspSample)
					p.samplerate = true;
				*decl += F("layout(location = %u) %sin vec4 in_%u;\n", r, q[(int)i], r);
			}
		}
		if (arrays) {
			if (inarray) {	// v[vertex][register] with a computed register
				const uint32_t verts = s.stage == Stage::Geometry ? VerticesIn() : s.cpin;
				*decl += F("vec4 va[%u][32];\n", verts ? verts : 1);
				*start += F("\tfor (int i = 0; i < %u; i++) {\n", verts);
				for (uint32_t r = 0; r < 32; r++)
					if (plain >> r & 1)
						*start += F("\t\tva[i][%u] = in_%u[i];\n", r, r);
				*start += "\t}\n";
			}
			return true;
		}
		for (uint32_t r = 0; r < 32; r++) {
			if (!(regs >> r & 1))
				continue;
			if (plain >> r & 1)
				*start += F("\tvec4 v%u = ", r) + ToBits(s.stage == Stage::Vertex ? (char)p.atype[r] : 'f', F("in_%u", r)) + ";\n";
			else
				*start += F("\tvec4 v%u = vec4(0.0);\n", r);
		}
		for (const IoDecl &x : s.io) {	// what the hardware makes
			if (x.file != File::Input)
				continue;
			string e;
			bool vector = false;
			if (x.sys == Sys::VertexId && s.stage == Stage::Vertex) {
				p.firstvertex = true;
				e = "intBitsToFloat(gl_VertexID - firstvertex)";
			} else if (x.sys == Sys::InstanceId && s.stage == Stage::Vertex) {
				e = "intBitsToFloat(gl_InstanceID)";
			} else if (x.sys == Sys::PrimitiveId && s.stage == Stage::Pixel) {
				e = "intBitsToFloat(gl_PrimitiveID)";
			} else if (x.sys == Sys::IsFrontFace) {
				e = "uintBitsToFloat(gl_FrontFacing ? 0xffffffffu : 0u)";
			} else if (x.sys == Sys::SampleIndex) {
				e = "intBitsToFloat(gl_SampleID)";
				p.samplerate = true;
			} else if (x.sys == Sys::Position && s.stage == Stage::Pixel) {
				e = "vec4(gl_FragCoord.xyz, 1.0 / gl_FragCoord.w)";
				vector = true;
			} else {
				continue;
			}
			string z;
			for (int c = 0; c < 4; c++)
				if (x.mask >> c & 1)
					z += "xyzw"[c];
			*start += F("\tv%u.%s = ", x.reg, z.c_str()) + (vector ? e + "." + z : z.size() > 1 ? F("vec%zu(", z.size()) + e + ")" : e) + ";\n";
		}
		bool ranged = false;
		for (const IndexRange &r : s.ranges)
			ranged |= r.file == File::Input;
		if (ranged) {
			*start += "\tvec4 va[32];\n";
			for (uint32_t r = 0; r < 32; r++)
				if (regs >> r & 1)
					*start += F("\tva[%u] = v%u;\n", r, r);
		}
		return true;
	}

	uint32_t VerticesIn()
	{
		static const uint8_t n[] = { 0, 1, 2, 3, 0, 0, 4, 6 };
		return s.gsinput < 8 ? n[s.gsinput] : s.gsinput - 7u;
	}

	// the end of a vertex: registers to where OpenGL wants them. stream 0 is the one that is rasterized
	bool Outputs(string *decl, string *finish, uint32_t stream)
	{
		uint32_t regs = 0, builtin = 0;
		auto name = [&](uint32_t r) { return outarray ? F("oa[%u]", r) : F("o%u", r); };
		int clip = 0, cull = 0;
		bool layer = false, viewport = false;
		string assign;
		for (const IoDecl &x : s.io) {
			if (x.file != File::Output || x.stream != stream)
				continue;
			if (x.reg > 31)
				return Fail("output register out of range");
			regs |= 1u << x.reg;
			if (v.chained || stream)
				continue;
			if (x.sys == Sys::Position) {
				builtin |= 1u << x.reg;
				assign += "\tgl_Position = vec4(1, -1, 1, 1) * " + name(x.reg) + ";\n";	// see gpu.cpp
			}
			for (int c = 0; c < 4; c++) {
				if (!(x.mask >> c & 1))
					continue;
				const string one = name(x.reg) + "." + "xyzw"[c];
				if (x.sys == Sys::ClipDistance)
					assign += F("\tgl_ClipDistance[%d] = ", clip++) + one + ";\n";
				else if (x.sys == Sys::CullDistance)
					assign += F("\tgl_CullDistance[%d] = ", cull++) + one + ";\n";
				else if (x.sys == Sys::RenderTargetArrayIndex && (layer = s.stage == Stage::Geometry || d.viewportlayer))
					assign += "\tgl_Layer = floatBitsToInt(" + one + ");\n";
				else if (x.sys == Sys::ViewportArrayIndex && (viewport = s.stage == Stage::Geometry || d.viewportlayer))
					assign += "\tgl_ViewportIndex = floatBitsToInt(" + one + ");\n";
				else if (x.sys == Sys::PrimitiveId && s.stage == Stage::Geometry)
					assign += "\tgl_PrimitiveID = floatBitsToInt(" + one + ");\n";
			}
		}
		if (clip + cull > 8)
			return Fail("more than 8 clip and cull distances");
		if (!v.chained && !stream) {
			*decl += "out gl_PerVertex {\n\tvec4 gl_Position;\n";
			if (clip)
				*decl += F("\tfloat gl_ClipDistance[%d];\n", clip);
			if (cull)
				*decl += F("\tfloat gl_CullDistance[%d];\n", cull);
			// outside geometry shaders these two belong to the block for Mesa
			if (layer && s.stage != Stage::Geometry)
				*decl += "\tint gl_Layer;\n";
			if (viewport && s.stage != Stage::Geometry)
				*decl += "\tint gl_ViewportIndex;\n";
			*decl += "};\n";
			if (builtin)
				*decl += "invariant gl_Position;\n";
			p.clip = (uint8_t)clip;
			p.cull = (uint8_t)cull;
		}
		const string st = s.stage == Stage::Geometry && s.streams > 1 ? F(", stream = %u", stream) : "";
		uint32_t used = 0;
		if (!stream)
			for (uint32_t r = 0; r < 32; r++)
				if (regs >> r & 1 && !(builtin >> r & 1)) {
					*decl += F("layout(location = %u%s) out vec4 out_%u;\n", r, st.c_str(), r);
					assign += F("\tout_%u = ", r) + name(r) + ";\n";
					used |= 1u << r;
				}
		if (so) {
			for (size_t k = 0; k < so->elements.size(); k++) {
				const StreamOutElement &e = so->elements[k];
				if (e.stream != stream || e.reg == 255)
					continue;
				uint32_t at = 31;	// a free location
				while (at && (used | xfbused) >> at & 1)
					at--;
				xfbused |= 1u << at;
				string z;
				for (int c = 0; c < e.count; c++)
					z += "xyzw"[(e.component + c) & 3];
				*decl += F("layout(location = %u, xfb_buffer = %u, xfb_stride = %u, xfb_offset = %u%s) out %s so_%zu;\n", at, e.slot, so->stride[e.slot], e.offset, st.c_str(), Vec('f', e.count).c_str(), k);
				assign += F("\tso_%zu = ", k) + name(e.reg) + "." + z + ";\n";
			}
		}
		*finish += assign;
		return true;
	}
	uint32_t xfbused = 0;

	void Registers(string *out, const char *lead, uint32_t outs)
	{
		const char *q = precise ? "precise " : "";
		const uint32_t temps = phase ? phase->temps : s.temps;
		for (uint32_t r = 0; r < temps; r++)
			*out += F("%s%svec4 r%u = vec4(0.0);\n", lead, q, r);
		for (const IndexableTemp &x : phase ? phase->xtemps : s.xtemps)
			*out += F("%svec4 x%u[%u];\n", lead, x.reg, x.size);
		if (outarray && outs) {
			*out += F("%s%svec4 oa[32];\n", lead, q);
		} else {
			for (uint32_t r = 0; r < 32; r++)
				if (outs >> r & 1)
					*out += F("%s%svec4 o%u = vec4(0.0);\n", lead, q, r);
		}
	}

	// ---- the whole program -------------------------------------------------------

	bool Run()
	{
		if (!Collect())
			return false;
		precise = !(s.flags & FLAG_REFACTORING);
		for (const Instr &i : s.code)
			precise |= i.precise != 0;
		auto scan = [&](const std::vector<IndexRange> &ranges) {
			for (const IndexRange &r : ranges) {
				inarray |= (r.file == File::Input || r.file == File::InputControlPoint) && s.stage != Stage::Vertex && s.stage != Stage::Pixel;
				outarray |= r.file == File::Output && s.stage != Stage::Hull;
			}
		};
		scan(s.ranges);

		string decl, start, finish, code;
		switch (s.stage) {
		case Stage::Vertex: case Stage::Domain: case Stage::Geometry: {
			if (!Inputs(&decl, &start))
				return false;
			for (uint32_t k = 0; k < 4; k++) {
				if (k && !(s.stage == Stage::Geometry && s.streams >> k & 1))
					continue;
				string f;
				if (!Outputs(&decl, &f, k))
					return false;
				finish += F("void finish%u()\n{\n", k) + f + "}\n";
			}
			Special(&start);
			string regs;
			uint32_t outs = Declared(s.io, File::Output);
			Registers(&regs, "", outs);
			if (s.stage == Stage::Domain) {
				if (!Domain(&decl, &start))
					return false;
			} else if (s.stage == Stage::Geometry && !Geometry(&decl)) {
				return false;
			}
			if (!Range(0, s.code.size()))
				return false;
			code = regs + finish + Labels() + "void shader()\n{\n" + start + body + "}\nvoid main()\n{\n\tshader();\n" + (s.stage == Stage::Geometry ? "" : "\tfinish0();\n") + "}\n";
			break;
		}
		case Stage::Pixel: {
			if (!Inputs(&decl, &start))
				return false;
			Special(&start);
			string regs;
			Registers(&regs, "", Declared(s.io, File::Output));
			if (!Targets(&decl, &regs, &finish) || !Range(0, s.code.size()))
				return false;
			code = regs + Labels() + "void shader()\n{\n" + start + body + "}\nvoid main()\n{\n\tshader();\n" + finish + "}\n";
			break;
		}
		case Stage::Compute: {
			Special(&start);
			string regs;
			Registers(&regs, "", 0);
			decl += F("layout(local_size_x = %u, local_size_y = %u, local_size_z = %u) in;\n", s.group[0], s.group[1], s.group[2]);
			for (const SharedMemory &g : s.shared)
				decl += F("shared uint g%u[%u];\n", g.reg, g.bytes / 4);
			if (!Range(0, s.code.size()))
				return false;
			code = regs + Labels() + "void shader()\n{\n" + start + body + "}\nvoid main()\n{\n\tshader();\n}\n";
			break;
		}
		case Stage::Hull:
			if (!Hull(&decl, &code))
				return false;
			break;
		}
		p.text = Head() + decl + Helpers() + code;
		return true;
	}

	string Labels()	// subroutines are called before they are written
	{
		string t;
		for (const Instr &i : s.code)
			if (i.op == OP_LABEL)
				t += F("void label%u();\n", s.operand(i, 0).idx[0].imm);
		return t;
	}

	bool Geometry(string *decl)
	{
		static const char *const in[] = { "", "points", "lines", "triangles", "", "", "lines_adjacency", "triangles_adjacency" };
		if (s.gsinput >= 8 || !*in[s.gsinput])
			return Fail("geometry shader that reads patches");
		const char *out = s.gsoutput == 1 ? "points" : s.gsoutput == 3 ? "line_strip" : s.gsoutput == 5 ? "triangle_strip" : nullptr;
		if (!out)
			return Fail("unknown output of a geometry shader");
		*decl = F("layout(%s%s) in;\nlayout(%s, max_vertices = %u) out;\n", in[s.gsinput], s.gsinstances > 1 ? F(", invocations = %u", s.gsinstances).c_str() : "", out, s.gsvertices) + *decl;
		return true;
	}

	// constants of a patch share the locations with its control points: those from below, these from above
	static int PatchLocation(uint32_t r) { return 29 - (int)r; }

	bool Domain(string *decl, string *start)
	{
		static const char *const domains[] = { "", "isolines", "triangles", "quads" };
		static const char *const spacing[] = { "equal_spacing", "equal_spacing", "equal_spacing", "fractional_odd_spacing", "fractional_even_spacing" };
		if (!s.domain)
			return Fail("domain shader without a domain");
		// Direct3D draws the domain with V down, OpenGL with V up, so what one calls clockwise the other calls counterclockwise
		const char *order = v.tessprim == 1 ? ", point_mode" : v.tessprim == 3 ? ", ccw" : v.tessprim == 4 ? ", cw" : "";
		*decl = F("layout(%s, %s%s) in;\n", domains[s.domain], spacing[v.partitioning < 5 ? v.partitioning : 0], order) + *decl;
		uint32_t regs = Declared(s.io, File::InputPatchConstant);
		if (regs) {
			*decl += "vec4 pc[32];\n";
			for (uint32_t r = 0; r < 32; r++)
				if (regs >> r & 1) {
					*decl += F("layout(location = %d) patch in vec4 patch_%u;\n", PatchLocation(r), r);
					*start += F("\tpc[%u] = patch_%u;\n", r, r);
				}
		}
		return true;
	}

	bool Hull(string *decl, string *code)
	{
		uint32_t outs = 0, consts = 0;
		bool cp = false;
		for (const Phase &h : s.phases) {
			if (h.kind == OP_HS_CONTROL_POINT_PHASE) {
				outs |= Declared(h.io, File::Output);
				cp = true;
			} else {
				consts |= Declared(h.io, File::Output);
			}
			for (const IndexRange &r : h.ranges)
				inarray |= r.file == File::Input || r.file == File::InputControlPoint;
		}
		string start;
		if (!Inputs(decl, &start))
			return false;
		p.patch = s.cpout;
		if (!s.cpout)
			return Fail("hull shader without control points");
		*decl += F("layout(vertices = %u) out;\n", s.cpout);
		if (!cp)	// control points pass through
			for (const SigElement &e : s.osgn)
				if (e.reg < 32) {
					outs |= 1u << e.reg;
					if (decl->find(F(" in_%u[]", e.reg)) == string::npos)
						*decl += F("layout(location = %u) in vec4 in_%u[];\n", e.reg, e.reg);
				}
		for (uint32_t r = 0; r < 32; r++)
			if (outs >> r & 1)
				*decl += F("layout(location = %u) out vec4 out_%u[];\n", r, r);
		*decl += "vec4 pc[32];\n";
		for (uint32_t r = 0; r < 32; r++)
			if (consts >> r & 1 && (r > 29 || outs >> PatchLocation(r) & 1))
				return Fail("too many control point outputs and patch constants");
		for (uint32_t r = 0; r < 32; r++)
			if (consts >> r & 1)
				*decl += F("layout(location = %d) patch out vec4 patch_%u;\n", PatchLocation(r), r);

		string main = "void main()\n{\n" + start, patch;
		int k = 0;
		for (const Phase &h : s.phases) {
			phase = &h;
			body.clear();
			depth = 1;
			const bool points = h.kind == OP_HS_CONTROL_POINT_PHASE;
			string head = points ? "void points()\n{\n" : F("void phase%d(int instance)\n{\n\tvec4 vInstance = vec4(intBitsToFloat(instance));\n", k);
			string special;
			Special(&special);
			head += special;
			const uint32_t own = points ? Declared(h.io, File::Output) : 0;
			// outputs of the control points must be written after the code, whichever way it ends
			string regs;
			if (points) {
				for (uint32_t r = 0; r < 32; r++)
					if (own >> r & 1)
						*code += F("vec4 o%u = vec4(0.0);\n", r);
			}
			Registers(&regs, "\t", 0);
			if (!Range(h.begin, h.end))
				return false;
			*code += head + regs + body + "}\n";
			if (points) {
				main += "\tpoints();\n";
				for (uint32_t r = 0; r < 32; r++)
					if (own >> r & 1)
						main += F("\tout_%u[gl_InvocationID] = o%u;\n", r, r);
			} else {
				patch += h.instances == 1 ? F("\t\tphase%d(0);\n", k) : F("\t\tfor (int i = 0; i < %u; i++)\n\t\t\tphase%d(i);\n", h.instances, k);
				k++;
			}
		}
		phase = nullptr;
		if (!cp)
			for (uint32_t r = 0; r < 32; r++)
				if (outs >> r & 1)
					main += F("\tout_%u[gl_InvocationID] = in_%u[gl_InvocationID];\n", r, r);
		main += "\tbarrier();\n\tif (gl_InvocationID == 0) {\n" + patch;
		for (const Phase &h : s.phases)
			for (const IoDecl &x : h.io) {
				if (x.file != File::Output || h.kind == OP_HS_CONTROL_POINT_PHASE)
					continue;
				string to;
				if (x.sys >= Sys::QuadU0 && x.sys <= Sys::QuadV1)
					to = F("gl_TessLevelOuter[%d]", (int)x.sys - (int)Sys::QuadU0);
				else if (x.sys == Sys::QuadInsideU || x.sys == Sys::QuadInsideV)
					to = F("gl_TessLevelInner[%d]", (int)x.sys - (int)Sys::QuadInsideU);
				else if (x.sys >= Sys::TriU0 && x.sys <= Sys::TriW0)
					to = F("gl_TessLevelOuter[%d]", (int)x.sys - (int)Sys::TriU0);
				else if (x.sys == Sys::TriInside)
					to = "gl_TessLevelInner[0]";
				else if (x.sys == Sys::LineDensity)
					to = "gl_TessLevelOuter[0]";
				else if (x.sys == Sys::LineDetail)
					to = "gl_TessLevelOuter[1]";
				else
					continue;
				main += "\t\t" + to + F(" = pc[%u].%c;\n", x.reg, "xyzw"[__builtin_ctz(x.mask ? x.mask : 1)]);
			}
		for (uint32_t r = 0; r < 32; r++)
			if (consts >> r & 1)
				main += F("\t\tpatch_%u = pc[%u];\n", r, r);
		main += "\t}\n}\n";
		*code += main;
		return true;
	}

	bool Targets(string *decl, string *regs, string *finish)
	{
		if (s.flags & FLAG_EARLY_Z)
			*decl = "layout(early_fragment_tests) in;\n" + *decl;
		uint32_t outs = Declared(s.io, File::Output);
		for (uint32_t r = 0; r < 8; r++) {
			if (!(outs >> r & 1))
				continue;
			const char t = SigType(s.osgn, r);
			p.targets |= 1u << r;
			p.ttype[r] = (uint8_t)t;
			if (v.dual && r > 1)
				continue;
			const string at = v.dual ? F("location = 0, index = %u", r) : F("location = %u", r);
			*decl += "layout(" + at + ") out " + Vec(t, 4) + F(" target_%u;\n", r);
			*finish += F("\ttarget_%u = ", r) + FromBits(t, F(v.swapped >> r & 1 ? "o%u.wxyz" : "o%u", r)) + ";\n";
		}
		for (const IoDecl &x : s.io) {
			switch (x.file) {
			case File::OutputDepth: case File::OutputDepthGe: case File::OutputDepthLe:
				if (x.file != File::OutputDepth)
					*decl += F("layout(depth_%s) out float gl_FragDepth;\n", x.file == File::OutputDepthGe ? "greater" : "less");
				*regs += "vec4 oDepth = vec4(0.0);\n";
				*finish += "\tgl_FragDepth = oDepth.x;\n";
				p.depth = true;
				break;
			case File::OutputCoverage:
				*regs += "vec4 oMask = vec4(0.0);\n";
				*finish += "\tgl_SampleMask[0] = floatBitsToInt(oMask.x);\n";
				break;
			case File::OutputStencilRef:
				if (!d.stencilexport)
					return Fail("stencil reference from the pixel shader");
				*regs += "vec4 oStencil = vec4(0.0);\n";
				*finish += "\tgl_FragStencilRefARB = floatBitsToInt(oStencil.x);\n";
				break;
			case File::InnerCoverage:
				return Fail("conservative rasterization");
			default: break;
			}
		}
		return true;
	}

	string Head()
	{
		string h = F("#version %d core\n", d.version);
		if (so && d.version < 440)	// for xfb_buffer, xfb_stride and xfb_offset
			h += "#extension GL_ARB_enhanced_layouts : enable\n";
		if (d.shadowlod)
			h += "#extension GL_EXT_texture_shadow_lod : enable\n";
		if (d.demote && s.stage == Stage::Pixel)
			h += "#extension GL_EXT_demote_to_helper_invocation : enable\n";
		if (d.viewportlayer && s.stage != Stage::Geometry)
			h += "#extension GL_ARB_shader_viewport_layer_array : enable\n";
		if (d.stencilexport && s.stage == Stage::Pixel)
			h += "#extension GL_ARB_shader_stencil_export : enable\n";
		if (d.formatless && !p.images.empty())
			h += "#extension GL_EXT_shader_image_load_formatted : enable\n";
		for (const ConstantBuffer &c : s.cbs)
			if (c.slot < 14 && p.cbs >> c.slot & 1) {
				const uint32_t size = c.size && c.size <= 4096 ? c.size : 4096;
				p.cbsize[c.slot] = (uint16_t)size;
				h += F("layout(std140, binding = %d) uniform C%u { vec4 cb%u[%u]; };\n", CbBase(s.stage) + (int)c.slot, c.slot, c.slot, size);
			}
		for (size_t i = 0; i < p.textures.size(); i++) {
			const TextureUse &t = p.textures[i];
			h += F("layout(binding = %d) uniform %ssampler%s%s tex%zu;\n", TextureBase(s.stage) + (int)i, t.shadow ? "" : TypePrefix(RetType(t.ret)), samplername[(int)t.dim],
				t.shadow ? "Shadow" : "", i);
		}
		for (size_t i = 0; i < p.buffers.size(); i++) {
			const BufferUse &b = p.buffers[i];
			const ResourceDecl *r = b.kind == BufferUse::Srv ? nullptr : Find(s.uavs, b.slot);
			h += F("layout(std430, binding = %d) %s%sbuffer B%zu { uint buf%zu[]; };\n", BufferBase(s.stage) + (int)i, b.written ? "" : "readonly ",
				r && r->flags & UAV_COHERENT ? "coherent " : "", i, i);
		}
		for (size_t i = 0; i < p.images.size(); i++) {
			const ImageUse &m = p.images[i];
			const ResourceDecl *r = Find(s.uavs, m.slot);
			const char t = RetType(m.ret);
			const char *format = t == 'i' ? ", r32i" : t == 'u' ? ", r32ui" : ", r32f";
			// an atomic operation needs the format in every version of GLSL; Direct3D has them for these three only
			h += F("layout(binding = %d%s) uniform %s%s%simage%s img%zu;\n", ImageBase(s.stage) + (int)i, m.atomic || (m.read && !d.formatless) ? format : "", m.read ? "" : "writeonly ",
				r && r->flags & UAV_COHERENT ? "coherent " : "", TypePrefix(t), samplername[(int)m.dim], i);
		}
		if (p.firstvertex)
			h += F("layout(location = %d) uniform int firstvertex;\n", UNIFORM_FIRST_VERTEX);
		if (v.offsets && p.buffers.size() + p.textures.size() + p.images.size())
			h += F("layout(location = %d) uniform uint viewoffset[%zu];\n", UNIFORM_VIEW_OFFSET, p.buffers.size() + p.textures.size() + p.images.size());
		if (!s.icb.empty()) {
			h += F("const vec4 icb[%zu] = vec4[%zu](\n", s.icb.size() / 4, s.icb.size() / 4);
			for (size_t i = 0; i + 4 <= s.icb.size(); i += 4)
				h += F("%s\tvec4(%s, %s, %s, %s)", i ? ",\n" : "", FloatText(s.icb[i]).c_str(), FloatText(s.icb[i + 1]).c_str(), FloatText(s.icb[i + 2]).c_str(), FloatText(s.icb[i + 3]).c_str());
			h += ");\n";
		}
		return h;
	}

	string Helpers()
	{
		string h;
		if (helpers & H_FTOI) {	// out of range: the nearest number, not a number: 0
			h += "int ftoi(float x) { return isnan(x) ? 0 : x >= 2147483648.0 ? 2147483647 : int(max(x, -2147483648.0)); }\n"
			     "ivec2 ftoi(vec2 x) { return ivec2(ftoi(x.x), ftoi(x.y)); }\nivec3 ftoi(vec3 x) { return ivec3(ftoi(x.x), ftoi(x.y), ftoi(x.z)); }\n"
			     "ivec4 ftoi(vec4 x) { return ivec4(ftoi(x.x), ftoi(x.y), ftoi(x.z), ftoi(x.w)); }\n";
		}
		if (helpers & H_FTOU) {
			h += "uint ftou(float x) { return !(x > 0.0) ? 0u : x >= 4294967296.0 ? 0xffffffffu : uint(x); }\n"
			     "uvec2 ftou(vec2 x) { return uvec2(ftou(x.x), ftou(x.y)); }\nuvec3 ftou(vec3 x) { return uvec3(ftou(x.x), ftou(x.y), ftou(x.z)); }\n"
			     "uvec4 ftou(vec4 x) { return uvec4(ftou(x.x), ftou(x.y), ftou(x.z), ftou(x.w)); }\n";
		}
		if (helpers & H_BFE)
			h += "uint bfe(int w, int o, uint x) { w &= 31; o &= 31; return w == 0 ? 0u : w + o < 32 ? x << (32 - w - o) >> (32 - w) : x >> o; }\n"
			     "int bfe(int w, int o, int x) { w &= 31; o &= 31; return w == 0 ? 0 : w + o < 32 ? x << (32 - w - o) >> (32 - w) : x >> o; }\n";
		if (helpers & H_BFI)
			h += "uint bfi(uint w, uint o, uint x, uint y) { uint m = ((1u << (w & 31u)) - 1u) << (o & 31u); return x << (o & 31u) & m | y & ~m; }\n";
		if (helpers & H_HIBIT)	// counted from the top
			h += "int hibit(uint x) { int b = findMSB(x); return b < 0 ? -1 : 31 - b; }\nint hibit(int x) { int b = findMSB(x); return b < 0 ? -1 : 31 - b; }\n";
		if (helpers & H_MSAD)
			h += "uint msad(uint r, uint x, uint a) { for (int i = 0; i < 32; i += 8) { int p = int(r >> i & 255u), q = int(x >> i & 255u); if (p != 0) a += uint(abs(p - q)); } return a; }\n";
		if (helpers & H_SAMPLEPOS) {	// Direct3D's standard patterns, in sixteenths of a pixel; functional specification 19.2.4
			h += "vec2 samplepos(int n, int i) {\n"
			     "\tconst ivec2 p[31] = ivec2[31](ivec2(0, 0), ivec2(4, 4), ivec2(-4, -4), ivec2(-2, -6), ivec2(6, -2), ivec2(-6, 2), ivec2(2, 6),\n"
			     "\t\tivec2(1, -3), ivec2(-1, 3), ivec2(5, 1), ivec2(-3, -5), ivec2(-5, 5), ivec2(-7, -1), ivec2(3, 7), ivec2(7, -7),\n"
			     "\t\tivec2(1, 1), ivec2(-1, -3), ivec2(-3, 2), ivec2(4, -1), ivec2(-5, -2), ivec2(2, 5), ivec2(5, 3), ivec2(3, -5),\n"
			     "\t\tivec2(-2, 6), ivec2(0, -7), ivec2(-4, -6), ivec2(-6, 4), ivec2(-8, 0), ivec2(7, -4), ivec2(6, 7), ivec2(-7, -8));\n"
			     "\treturn n < 1 || n > 16 || uint(i) >= uint(n) ? vec2(0.0) : vec2(p[n - 1 + i]) / 16.0;\n}\n";
		}
		return h;
	}
};

}

bool Translate(const Shader &s, const Variant &v, const StreamOut *so, const Dialect &d, Program *out, std::string *why)
{
	*out = {};
	Emitter e{ s, v, so, d, *out, {}, {} };
	if (e.Run() && e.error.empty())
		return true;
	if (why)
		*why = e.error.empty() ? "unknown reason" : e.error;
	return false;
}

}
