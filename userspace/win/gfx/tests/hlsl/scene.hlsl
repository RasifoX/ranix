// the shaders of t_d3d11: small ones whose picture is known
cbuffer Place : register(b0) { row_major float4x4 place; float4 tint; float4 more; };
struct In { float3 p : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; };
struct Flat { float4 at : SV_Position; float4 color : COLOR; float2 uv : TEXCOORD; };
Flat vs_flat(In i) { Flat o; o.at = mul(float4(i.p, 1), place); o.color = i.color; o.uv = i.uv; return o; }
float4 ps_color(Flat i) : SV_Target { return i.color * tint; }
Flat vs_bare(In i) { Flat o; o.at = float4(i.p, 1); o.color = i.color; o.uv = i.uv; return o; }
float4 ps_bare(Flat i) : SV_Target { return i.color; }

// a triangle that covers the target, from the vertex id alone
struct Full { float4 at : SV_Position; float2 uv : TEXCOORD; };
Full vs_full(uint id : SV_VertexID) { Full o; o.uv = float2(id & 1, id >> 1) * 2; o.at = float4(o.uv * float2(2, -2) + float2(-1, 1), 0.5, 1); return o; }

Texture2D<float4> tex : register(t0);
SamplerState how : register(s0);
float4 ps_tex(Flat i) : SV_Target { return tex.Sample(how, i.uv) * i.color; }
float4 ps_full_tex(Full i) : SV_Target { return tex.Sample(how, i.uv); }
float4 ps_level(Full i) : SV_Target { return tex.SampleLevel(how, i.uv, more.x); }
float4 ps_load(float4 at : SV_Position) : SV_Target { return tex.Load(int3(at.xy, 0)); }

// instances: position and colour of each from the second stream, and the ids
struct Many { float3 p : POSITION; float4 color : COLOR; float2 uv : TEXCOORD; float2 shift : SHIFT; float4 paint : PAINT; uint vid : SV_VertexID; uint iid : SV_InstanceID; };
Flat vs_many(Many i) { Flat o; o.at = float4(i.p.xy * 0.2 + i.shift, 0, 1); o.color = i.paint; o.uv = float2(i.vid, i.iid); return o; }
float4 ps_ids(Flat i) : SV_Target { return float4(i.color.rgb, i.uv.y / 8); }

// four targets
struct Four { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; float4 d : SV_Target3; };
Four ps_four(Full i) { Four o; o.a = float4(1, 0, 0, 1); o.b = float4(i.uv, 0, 1); o.c = float4(0, 0, 1, 0.5); o.d = 0.25; return o; }

// depth written by the pixel shader
float4 ps_depth(Full i, out float z : SV_Depth) : SV_Target { z = i.uv.x; return float4(0, 1, 0, 1); }

// geometry: each point becomes a square
struct Dot { float4 at : SV_Position; float4 color : COLOR; };
Dot vs_dot(In i) { Dot o; o.at = float4(i.p, 1); o.color = i.color; return o; }
[maxvertexcount(4)] void gs_square(point Dot i[1], inout TriangleStream<Dot> s)
{
	for (uint k = 0; k < 4; k++) { Dot o; o.at = i[0].at + float4(k & 1 ? 0.2 : -0.2, k & 2 ? -0.2 : 0.2, 0, 0); o.color = i[0].color; s.Append(o); }
}
float4 ps_dot(Dot i) : SV_Target { return i.color; }

// tessellation: a quad patch of four corners
struct Corner { float3 p : POSITION; float4 color : COLOR; };
Corner vs_corner(In i) { Corner o; o.p = i.p; o.color = i.color; return o; }
struct Factors { float edge[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
Factors hs_factors(InputPatch<Corner, 4> p) { Factors f; f.edge[0] = f.edge[1] = f.edge[2] = f.edge[3] = more.x; f.inside[0] = f.inside[1] = more.y; return f; }
[domain("quad")][partitioning("integer")][outputtopology("triangle_cw")][outputcontrolpoints(4)][patchconstantfunc("hs_factors")]
Corner hs_quad(InputPatch<Corner, 4> p, uint i : SV_OutputControlPointID) { return p[i]; }
[domain("quad")] Dot ds_quad(Factors f, float2 at : SV_DomainLocation, const OutputPatch<Corner, 4> p)
{
	Dot o;
	float3 v = lerp(lerp(p[0].p, p[1].p, at.x), lerp(p[2].p, p[3].p, at.x), at.y);
	v.xy *= 1 + 0.3 * sin(at.x * 3.14159265) * sin(at.y * 3.14159265);
	o.at = float4(v, 1);
	o.color = lerp(lerp(p[0].color, p[1].color, at.x), lerp(p[2].color, p[3].color, at.x), at.y);
	return o;
}

// compute
RWTexture2D<float4> picture : register(u0);
[numthreads(8, 8, 1)] void cs_picture(uint3 id : SV_DispatchThreadID) { picture[id.xy] = float4(id.xy / 128.0, (id.x ^ id.y) & 16 ? 1 : 0, 1); }
struct Item { uint n; float v; };
StructuredBuffer<Item> items : register(t0);
RWStructuredBuffer<Item> made : register(u0);
RWByteAddressBuffer raw : register(u1);
[numthreads(64, 1, 1)] void cs_items(uint3 id : SV_DispatchThreadID)
{
	Item i = items[id.x];
	i.n = i.n * 3 + 1;
	i.v = sqrt(i.v);
	made[id.x] = i;
	raw.InterlockedAdd(0, i.n);
}
AppendStructuredBuffer<uint> list : register(u0);
[numthreads(64, 1, 1)] void cs_append(uint3 id : SV_DispatchThreadID) { if (id.x % 3 == 0) list.Append(id.x); }

// samples of a multisampled target
Texture2DMS<float4> samples : register(t0);
float4 ps_sample(float4 at : SV_Position) : SV_Target { return samples.Load(int2(at.xy), (int)more.x); }

// other shapes of textures
Texture3D<float4> solid : register(t0);
float4 ps_solid(Full i) : SV_Target { return solid.Sample(how, float3(i.uv, more.x)); }
TextureCube<float4> cube : register(t0);
float4 ps_cube(Full i) : SV_Target { float2 p = i.uv * 2 - 1; return cube.Sample(how, more.x ? float3(p.x, 0.4, p.y) : float3(1, -p.y, -p.x)); }
Texture2DArray<float4> sheets : register(t0);
float4 ps_sheet(Full i) : SV_Target { return sheets.Sample(how, float3(i.uv, floor(i.uv.x * 4))); }
SamplerComparisonState against : register(s0);
Texture2D<float> depths : register(t0);
float4 ps_shadow(Full i) : SV_Target { return depths.SampleCmpLevelZero(against, i.uv, 0.5).xxxx; }

// what the rasterizer tells
float4 ps_front(Full i, bool front : SV_IsFrontFace) : SV_Target { return front ? float4(0, 1, 0, 1) : float4(1, 0, 0, 1); }

// whole numbers, buffers with a format, views written by a pixel shader
Texture2D<uint4> whole : register(t0);
uint4 ps_uint(float4 at : SV_Position) : SV_Target { return whole.Load(int3(at.xy, 0)); }
Texture2D<int4> signs : register(t0);
int4 ps_sint(float4 at : SV_Position) : SV_Target { return signs.Load(int3(at.xy, 0)); }
Buffer<float4> words : register(t0);
float4 ps_words(float4 at : SV_Position) : SV_Target { return words[(uint)at.x / 8 + 16 * ((uint)at.y / 8)]; }
RWTexture2D<uint> touched : register(u1);
float4 ps_touch(Flat i) : SV_Target { uint n; InterlockedAdd(touched[uint2(i.at.xy) / 8], 1, n); return i.color; }

// a picture changed in place: its texels as one number each, red and blue exchanged
RWTexture2D<uint> number : register(u0);
[numthreads(8, 8, 1)] void cs_inplace(uint3 id : SV_DispatchThreadID) { uint c = number[id.xy]; number[id.xy] = (c & 0xff00ff00) | (c & 0xff) << 16 | (c >> 16 & 0xff); }
