// hull and domain shaders of the three domains
struct V { float4 p : POSITION; float2 uv : TEXCOORD; };
struct H { float3 p : POSITION; float2 uv : TEXCOORD; };
struct D { float4 p : SV_Position; float2 uv : TEXCOORD; };
struct CT { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; float3 mid : MID; };
struct CQ { float e[4] : SV_TessFactor; float i[2] : SV_InsideTessFactor; };
struct CL { float e[2] : SV_TessFactor; };
cbuffer C { float4x4 mvp; float t; }
CT ct(InputPatch<V, 3> v, OutputPatch<H, 3> o, uint id : SV_PrimitiveID) { CT c; c.e[0] = t; c.e[1] = t + id; c.e[2] = distance(v[0].p, v[1].p); c.i = t; c.mid = o[0].p + o[1].p + o[2].p; return c; }
[domain("tri")] [partitioning("fractional_odd")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)] [patchconstantfunc("ct")] [maxtessfactor(16.0)]
H tri_h(InputPatch<V, 3> v, uint i : SV_OutputControlPointID, uint id : SV_PrimitiveID) { H h; h.p = v[i].p.xyz * (id + 1); h.uv = v[(i + 1) % 3].uv; return h; }
[domain("tri")] D tri_d(CT c, float3 b : SV_DomainLocation, const OutputPatch<H, 3> h) { D d; d.p = mul(float4(h[0].p * b.x + h[1].p * b.y + h[2].p * b.z + c.mid, 1), mvp); d.uv = h[0].uv * c.i + c.e[1]; return d; }
CQ cq(InputPatch<V, 4> v) { CQ c; [unroll] for (int k = 0; k < 4; k++) c.e[k] = v[k].uv.x * t; c.i[0] = 2; c.i[1] = 3; return c; }
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_ccw")] [outputcontrolpoints(4)] [patchconstantfunc("cq")]
V quad_h(InputPatch<V, 4> v, uint i : SV_OutputControlPointID) { return v[i]; }
[domain("quad")] D quad_d(CQ c, float2 b : SV_DomainLocation, const OutputPatch<V, 4> h, uint id : SV_PrimitiveID) { D d; d.p = lerp(lerp(h[0].p, h[1].p, b.x), lerp(h[2].p, h[3].p, b.x), b.y) + id; d.uv = b; return d; }
CL cl(InputPatch<V, 2> v) { CL c; c.e[0] = 1; c.e[1] = 8; return c; }
[domain("isoline")] [partitioning("fractional_even")] [outputtopology("line")] [outputcontrolpoints(2)] [patchconstantfunc("cl")]
V line_h(InputPatch<V, 2> v, uint i : SV_OutputControlPointID) { V o = v[i]; o.uv.x += i; return o; }
[domain("isoline")] D line_d(CL c, float2 b : SV_DomainLocation, const OutputPatch<V, 2> h) { D d; d.p = lerp(h[0].p, h[1].p, b.x); d.uv = b; return d; }
