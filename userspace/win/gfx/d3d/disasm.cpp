// SPDX-License-Identifier: EUPL-1.2
/*
 * disasm.cpp: a shader as text, in the form D3DDisassemble gives.
 *
 * Programs parse that listing, and it is how the reader is checked: the tests
 * compare it line by line with what Microsoft's own compiler prints for the
 * same shaders.
 */
#include "dxbc.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace rxd3d {
namespace {

const char *const dims[] = { "unknown", "buffer", "texture1d", "texture2d", "texture2dms", "texture3d", "texturecube", "texture1darray", "texture2darray",
	"texture2dmsarray", "texturecubearray", "raw_buffer", "structured_buffer" };
const char *const rets[] = { "unknown", "unorm", "snorm", "sint", "uint", "float", "mixed", "double", "<continued>", "<unused>" };
const char *const sys[] = { "undefined", "position", "clip_distance", "cull_distance", "rendertarget_array_index", "viewport_array_index", "vertex_id",
	"primitive_id", "instance_id", "is_front_face", "sampleIndex", "finalQuadUeq0EdgeTessFactor", "finalQuadVeq0EdgeTessFactor",
	"finalQuadUeq1EdgeTessFactor", "finalQuadVeq1EdgeTessFactor", "finalQuadUInsideTessFactor", "finalQuadVInsideTessFactor",
	"finalTriUeq0EdgeTessFactor", "finalTriVeq0EdgeTessFactor", "finalTriWeq0EdgeTessFactor", "finalTriInsideTessFactor", "finalLineDetailTessFactor",
	"finalLineDensityTessFactor", "barycentrics", "shadingrate", "cullprimitive" };
const char *const interps[] = { "", " constant", " linear", " linear centroid", " linear noperspective", " linear noperspective centroid", " linear sample",
	" linear noperspective sample" };
const char *const stages[] = { "ps", "vs", "gs", "hs", "ds", "cs" };
const char *const topologies[] = { "undefined", "pointlist", "linelist", "linestrip", "trianglelist", "trianglestrip", "undefined", "undefined", "undefined",
	"undefined", "linelist_adj", "linestrip_adj", "trianglelist_adj", "trianglestrip_adj" };

struct Lister {
	const Shader &s;
	std::string out;
	int depth = 0;

	__attribute__((format(printf, 2, 3))) void P(const char *f, ...)
	{
		char b[512];
		va_list ap;
		va_start(ap, f);
		int n = vsnprintf(b, sizeof b, f, ap);
		va_end(ap);
		out.append(b, n < (int)sizeof b ? n : (int)sizeof b - 1);
	}

	void Value(uint32_t v, char type)
	{
		float f;
		memcpy(&f, &v, 4);
		int32_t i = (int32_t)v;
		uint32_t exponent = v >> 23 & 255;
		if (type == 'f') {
			P("%f", f);
		} else if (type == 'b') {	// nothing says what it is: small integers and denormals are taken for integers
			if (v != 0x80000000 && (!exponent || exponent == 255))
				i > -10000 && i < 10000 ? P("%d", i) : P("0x%08x", v);
			else
				P("%f", f);
		} else {
			i > -10000 && i < 10000 ? P("%d", i) : P("0x%08x", v);
		}
	}

	void Swizzle(const Operand &o, bool result)
	{
		if (o.comps != 4)
			return;
		if (o.mode == 0) {
			if (!o.mask)
				return;
			out += '.';
			for (int c = 0; c < 4; c++)
				if (o.mask >> c & 1)
					out += "xyzw"[c];
		} else if (o.mode == 1) {
			out += '.';
			for (int c = 0; c < 4; c++)
				out += "xyzw"[o.swz[c]];
		} else {
			out += '.';
			out += "xyzw"[o.swz[0]];
		}
		(void)result;
	}

	void Bracket(const Index &x)
	{
		out += '[';
		if (x.rel >= 0) {
			Print(s.operands[x.rel], 'i', false);
			P(" + %u", x.imm);
		} else {
			P("%u", x.imm);
		}
		out += ']';
	}

	void Print(const Operand &o, char type, bool result)
	{
		if (o.file == File::Imm32) {
			out += "l(";
			for (int i = 0; i < (o.comps == 4 ? 4 : 1); i++) {
				if (i)
					out += type == 'b' ? "," : ", ";
				Value(o.imm[i], type);
			}
			out += ')';
			return;
		}
		if (o.file == File::Imm64) {
			out += "d(";
			for (int i = 0; i < (o.comps == 4 ? 2 : 1); i++) {
				double d;
				memcpy(&d, &o.imm[2 * i], 8);
				P("%s%fl", i ? ", " : "", d);
			}
			out += ')';
			return;
		}
		if (o.neg)
			out += '-';
		if (o.abs)
			out += '|';
		static const char *const names[] = { "r", "v", "o", "x", "", "", "s", "t", "cb", "icb", "label", "vPrim", "oDepth", "null", "rasterizer", "oMask", "m",
			"fb", "ft", "fp", "vinput", "voutput", "vOutputControlPointID", "vForkInstanceID", "vJoinInstanceID", "vicp", "vocp", "vpc", "vDomain", "this",
			"u", "g", "vThreadID", "vThreadGroupID", "vThreadIDInGroup", "vCoverage", "vThreadIDInGroupFlattened", "vGSInstanceID", "oDepthGE", "oDepthLE",
			"vCycleCounter", "oStencilRef", "vInnerCoverage" };
		out += names[(int)o.file];
		int first = 0;
		// a register file with several axes puts them all in brackets; one with a single axis has its number in the name
		if (o.dims && o.idx[0].rel < 0 && o.file != File::ImmConstantBuffer && o.file != File::ThisPointer &&
		    !(o.dims == 2 && (o.file == File::Input || o.file == File::InputControlPoint || o.file == File::OutputControlPoint))) {
			P("%u", o.idx[0].imm);
			first = 1;
		}
		for (int d = first; d < o.dims; d++)
			Bracket(o.idx[d]);
		if (o.abs && o.file != File::Null) {
			Swizzle(o, result);
			out += '|';
		} else {
			Swizzle(o, result);
		}
		if (o.minprec)
			P(" {%s}", o.minprec == 1 ? "min16f" : o.minprec == 2 ? "min2_8f" : o.minprec == 4 ? "min16i" : o.minprec == 5 ? "min16u" : "?");
	}

	void Rets(const Ret *r) { P("(%s,%s,%s,%s)", rets[(int)r[0] % 10], rets[(int)r[1] % 10], rets[(int)r[2] % 10], rets[(int)r[3] % 10]); }
	void Indent() { out.append(2 * depth, ' '); }

	void Decl(const Instr &i)
	{
		const uint32_t *w = s.words.data() + i.arg;	// the words of the declaration, operand first
		const uint32_t last = i.args ? w[i.args - 1] : 0;
		const Operand *o = i.count ? &s.operands[i.first] : nullptr;
		switch (i.op) {
		case OP_DCL_GLOBAL_FLAGS: {
			static const char *const names[] = { "refactoringAllowed", "enableDoublePrecisionFloatOps", "forceEarlyDepthStencil", "enableRawAndStructuredBuffers",
				"skipOptimization", "enableMinimumPrecision", "enable11_1DoubleExtensions", "enable11_1ShaderExtensions" };
			out += "dcl_globalFlags ";
			bool any = false;
			for (int b = 0; b < 8; b++)
				if (i.ctl >> (11 + b) & 1) {
					P("%s%s", any ? " | " : "", names[b]);
					any = true;
				}
			break;
		}
		case OP_DCL_TEMPS:
			P("dcl_temps %u", w[0]);
			break;
		case OP_DCL_INDEXABLE_TEMP:
			P("dcl_indexableTemp x%u[%u], %u", w[0], w[1], w[2]);
			break;
		case OP_DCL_CONSTANT_BUFFER:
			P("dcl_constantbuffer CB%u[%u], %s", o->idx[0].imm, o->idx[1].imm, i.ctl >> 11 & 1 ? "dynamicIndexed" : "immediateIndexed");
			break;
		case OP_DCL_SAMPLER:
			P("dcl_sampler s%u, mode_%s", o->idx[0].imm, (i.ctl >> 11 & 15) == 1 ? "comparison" : (i.ctl >> 11 & 15) == 2 ? "mono" : "default");
			break;
		case OP_DCL_RESOURCE: case OP_DCL_UAV_TYPED: {
			uint32_t d = i.ctl >> 11 & 31;
			P("%s_%s", i.op == OP_DCL_RESOURCE ? "dcl_resource" : "dcl_uav_typed", dims[d]);
			if (d == (uint32_t)Dim::Tex2DMS || d == (uint32_t)Dim::Tex2DMSArray)
				P("(%u)", i.ctl >> 16 & 127);
			if (i.op == OP_DCL_UAV_TYPED && i.ctl & UAV_COHERENT)
				out += "_glc";
			Ret r[4] = { (Ret)(last & 15), (Ret)(last >> 4 & 15), (Ret)(last >> 8 & 15), (Ret)(last >> 12 & 15) };
			out += ' ';
			Rets(r);
			P(" %s%u", i.op == OP_DCL_RESOURCE ? "t" : "u", o->idx[0].imm);
			break;
		}
		case OP_DCL_RESOURCE_RAW:
			P("dcl_resource_raw t%u", o->idx[0].imm);
			break;
		case OP_DCL_RESOURCE_STRUCTURED:
			P("dcl_resource_structured t%u, %u", o->idx[0].imm, last);
			break;
		case OP_DCL_UAV_RAW:
			P("dcl_uav_raw%s u%u", i.ctl & UAV_COHERENT ? "_glc" : "", o->idx[0].imm);
			break;
		case OP_DCL_UAV_STRUCTURED:
			P("dcl_uav_structured%s%s u%u, %u", i.ctl & UAV_COHERENT ? "_glc" : "", i.ctl & UAV_COUNTER ? "_opc" : "", o->idx[0].imm, last);
			break;
		case OP_DCL_TGSM_RAW:
			P("dcl_tgsm_raw g%u, %u", o->idx[0].imm, last);
			break;
		case OP_DCL_TGSM_STRUCTURED:
			P("dcl_tgsm_structured g%u, %u, %u", o->idx[0].imm, w[i.args - 2], last);
			break;
		case OP_DCL_INDEX_RANGE:
			out += "dcl_indexrange ";
			Print(*o, 'b', true);
			P(" %u", last);
			break;
		case OP_DCL_GS_INPUT_PRIMITIVE: {
			uint32_t p = i.ctl >> 11 & 63;
			static const char *const names[] = { "undefined", "point", "line", "triangle", "undefined", "undefined", "lineadj", "triangleadj" };
			p < 8 ? P("dcl_inputprimitive %s ", names[p]) : P("dcl_inputprimitive %u_control_point_patch ", p - 7);
			break;
		}
		case OP_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY:
			P("dcl_outputtopology %s ", topologies[(i.ctl >> 11 & 63) % 14]);
			break;
		case OP_DCL_MAX_OUTPUT_VERTEX_COUNT: case OP_DCL_GS_INSTANCE_COUNT: case OP_DCL_HS_FORK_PHASE_INSTANCE_COUNT: case OP_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
			P("%s %u", Info(i.op).text, w[0]);
			break;
		case OP_DCL_STREAM:
			P("dcl_stream m%u", o->idx[0].imm);
			break;
		case OP_DCL_INPUT_CONTROL_POINT_COUNT: case OP_DCL_OUTPUT_CONTROL_POINT_COUNT:
			P("%s %u", Info(i.op).text, i.ctl >> 11 & 63);
			break;
		case OP_DCL_TESS_DOMAIN: {
			static const char *const names[] = { "undefined", "domain_isoline", "domain_tri", "domain_quad" };
			P("dcl_tessellator_domain %s", names[i.ctl >> 11 & 3]);
			break;
		}
		case OP_DCL_TESS_PARTITIONING: {
			static const char *const names[] = { "undefined", "partitioning_integer", "partitioning_pow2", "partitioning_fractional_odd", "partitioning_fractional_even" };
			P("dcl_tessellator_partitioning %s", names[(i.ctl >> 11 & 7) % 5]);
			break;
		}
		case OP_DCL_TESS_OUTPUT_PRIMITIVE: {
			static const char *const names[] = { "undefined", "output_point", "output_line", "output_triangle_cw", "output_triangle_ccw" };
			P("dcl_tessellator_output_primitive %s", names[(i.ctl >> 11 & 7) % 5]);
			break;
		}
		case OP_DCL_HS_MAX_TESSFACTOR:
			out += "dcl_hs_max_tessfactor l(";
			Value(w[0], 'f');
			out += ')';
			break;
		case OP_DCL_THREAD_GROUP:
			P("dcl_thread_group %u, %u, %u", w[0], w[1], w[2]);
			break;
		case OP_DCL_FUNCTION_BODY:
			P("dcl_function_body fb%u", last);
			break;
		case OP_DCL_FUNCTION_TABLE: {	// [length,] table, count, bodies
			w += i.ctl >> 31;
			P("dcl_function_table ft%u = {", w[0]);
			for (uint32_t k = 0; k < w[1]; k++)
				P("%sfb%u", k ? ", " : "", w[2 + k]);
			out += '}';
			break;
		}
		case OP_DCL_INTERFACE: {	// [length,] interface, functions in a table, tables | array size << 16, tables
			w += i.ctl >> 31;
			P("dcl_interface%s fp%u[%u][%u] = {", i.ctl >> 11 & 1 ? "_dynamicindexed" : "", w[0], w[2] >> 16, w[1]);
			for (uint32_t k = 0; k < (w[2] & 0xffff); k++)
				P("%sft%u", k ? ", " : "", w[3 + k]);
			out += '}';
			break;
		}
		default:	// inputs, outputs, interfaces
			out += Info(i.op).text;
			if (!o)
				break;
			if (i.op == OP_DCL_INPUT_PS || i.op == OP_DCL_INPUT_PS_SIV || i.op == OP_DCL_INPUT_PS_SGV)
				out += interps[i.ctl >> 11 & 7];
			out += ' ';
			Print(*o, 'b', true);
			if (i.op != OP_DCL_INPUT && i.op != OP_DCL_OUTPUT && i.op != OP_DCL_INPUT_PS)
				P(", %s", sys[last % 26]);
			break;
		}
	}

	void Line(const Instr &i)
	{
		const OpInfo &info = Info(i.op);
		if (i.op == OP_ENDIF || i.op == OP_ENDLOOP || i.op == OP_ENDSWITCH || i.op == OP_ELSE)
			depth -= depth > 0;
		Indent();
		out += info.text;
		if (i.op == OP_RESINFO || i.op == OP_SAMPLE_INFO) {
			// the type of the result follows the resource
		} else if (i.op == OP_SYNC) {
			out += i.ctl & 0x4000 ? "_uglobal" : "";
			out += i.ctl & 0x2000 ? "_ugroup" : "";
			out += i.ctl & 0x1000 ? "_g" : "";
			out += i.ctl & 0x800 ? "_t" : "";
		} else if (i.op == OP_BREAKC || i.op == OP_CONTINUEC || i.op == OP_CALLC || i.op == OP_DISCARD || i.op == OP_IF || i.op == OP_RETC) {
			out += i.nz ? "_nz" : "_z";
		}
		if (i.sat)
			out += "_sat";
		if (i.hasoffset)
			out += "_aoffimmi";
		if (i.hasdim)
			out += "_indexable";
		if (i.hasoffset)
			P("(%d,%d,%d)", i.offset[0], i.offset[1], i.offset[2]);
		if (i.hasdim) {
			P("(%s", dims[(int)i.dim]);
			if (i.dim == Dim::Structured)
				P(", stride=%u", i.stride);
			out += ')';
		}
		if (i.hasret)
			Rets(i.ret);
		if (i.op == OP_RESINFO)
			out += (i.ctl >> 11 & 3) == 1 ? "_rcpFloat" : (i.ctl >> 11 & 3) == 2 ? "_uint" : "";
		if (i.op == OP_SAMPLE_INFO)
			out += i.ctl >> 11 & 1 ? "_uint" : "";
		if (i.precise) {
			out += " [precise";
			if (i.precise != 15) {
				out += '(';
				for (int c = 0; c < 4; c++)
					if (i.precise >> c & 1)
						out += "xyzw"[c];
				out += ')';
			}
			out += ']';
		}
		out += ' ';
		const char *t = info.sig;
		for (int k = 0; k < i.count; k++) {
			while (*t == '=')
				t++;
			char type = *t++;
			if (type == 'x' || type == '.' || (i.op == OP_STORE_UAV_TYPED && k == 1))
				type = 'b';
			if (i.op == OP_GATHER4_PO_C && k == 5)	// the original prints this number as an integer
				type = 'i';
			if (k)
				out += ", ";
			Print(s.operands[i.first + k], type, k < info.results);
		}
		if (i.op == OP_INTERFACE_CALL)
			P("[%u]", i.arg);
		if (i.op == OP_IF || i.op == OP_LOOP || i.op == OP_SWITCH || i.op == OP_ELSE)
			depth++;
	}

	void Run()
	{
		P("%s_%u_%u\n", stages[(int)s.stage], s.major, s.minor);
		for (const Instr &i : s.code) {
			if (i.op == OP_CUSTOMDATA) {
				out += "dcl_immediateConstantBuffer { ";
				for (size_t v = 0; v + 4 <= s.icb.size(); v += 4) {
					out += v ? ",\n                              { " : "{ ";
					for (int c = 0; c < 4; c++) {
						out += c ? ", " : "";
						Value(s.icb[v + c], 'b');
					}
					out += '}';
				}
				out += " }";
			} else if (!*Info(i.op).sig) {
				Decl(i);
			} else {
				Line(i);
			}
			out += '\n';
		}
	}
};

}

std::string Disassemble(const Shader &s)
{
	Lister l{ s, {} };
	l.Run();
	return l.out;
}

}
