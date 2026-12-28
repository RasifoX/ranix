// every pixel shader instruction the compiler can be made to emit; checked against the compiler's own listing and compiled by the driver
Texture1D<float4> t1d; Texture1DArray<float4> t1da; Texture2D<float4> t2d; Texture2DArray<float4> t2da; Texture3D<float4> t3d;
TextureCube<float4> tcube; TextureCubeArray<float4> tcubea; Texture2DMS<float4> tms; Texture2DMSArray<float2> tmsa;
Texture2D<uint4> tu; Texture2D<int> ti; Buffer<float4> buf; Buffer<uint> bufu; StructuredBuffer<float3> sb; ByteAddressBuffer raw;
SamplerState smp; SamplerComparisonState cmp;
cbuffer A : register(b0) { float4 a[8]; int4 ia; uint4 ua; float2 mm; }
cbuffer B : register(b3) { float4x4 m; row_major float3x4 rm; }
RWTexture2D<float4> uav2 : register(u2); RWStructuredBuffer<uint> uav3 : register(u3);
struct PI {
	float4 pos : SV_Position; linear float4 c : COLOR0; centroid float2 uv : TEXCOORD0; noperspective float2 np : TEXCOORD1;
	nointerpolation uint4 f : FLAT; float3 n : NORMAL; float clip : SV_ClipDistance0;
};
struct PO { float4 c : SV_Target0; float4 d : SV_Target2; };
PO sampling(PI i, uint prim : SV_PrimitiveID, bool face : SV_IsFrontFace)
{
	PO o; float4 r = 0;
	r += t1d.Sample(smp, i.uv.x) + t1da.Sample(smp, i.uv) + t2d.Sample(smp, i.uv) + t2da.Sample(smp, i.n) + t3d.Sample(smp, i.n) + tcube.Sample(smp, i.n) + tcubea.Sample(smp, i.c);
	r += t2d.Sample(smp, i.uv, int2(3, -4)) + t3d.Sample(smp, i.n, int3(1, -2, 7)) + t2da.Sample(smp, i.n, int2(-8, 7));
	r += t2d.SampleBias(smp, i.uv, 0.5) + t2d.SampleLevel(smp, i.uv, i.c.x) + t2d.SampleGrad(smp, i.uv, i.n.xy, i.c.zw) + tcube.SampleGrad(smp, i.n, i.n.yzx, i.c.xyz) + tcubea.SampleLevel(smp, i.c, 1);
	r += t2d.SampleCmp(cmp, i.uv, i.n.z) + t2d.SampleCmpLevelZero(cmp, i.uv, i.n.z, int2(1, 1)) + tcube.SampleCmp(cmp, i.n, 0.5) + t2da.SampleCmpLevelZero(cmp, i.n, i.c.x) + t1d.SampleCmp(cmp, i.uv.x, 0.25);
	r += t2d.GatherRed(smp, i.uv) + t2d.GatherGreen(smp, i.uv, int2(2, 2)) + tcube.Gather(smp, i.n) + t2da.GatherBlue(smp, i.n) + tcubea.GatherAlpha(smp, i.c);
	r += t2d.GatherCmp(cmp, i.uv, 0.5) + t2d.Gather(smp, i.uv, ia.xy) + t2d.GatherCmp(cmp, i.uv, 0.5, ia.zw) + tcube.GatherCmp(cmp, i.n, 0.1) + tu.GatherRed(smp, i.uv);
	r += t2d.CalculateLevelOfDetail(smp, i.uv) + t2d.CalculateLevelOfDetailUnclamped(smp, i.uv);
	r += face ? i.np.xyxy : prim * 0.5;
	o.c = r; o.d = r.wzyx * i.clip; return o;
}
float4 loading(PI i, uint samp : SV_SampleIndex) : SV_Target
{
	float4 r = 0; uint3 p = i.f.xyz;
	r += t1d.Load(int2(p.xy)) + t1da.Load(int3(p)) + t2d.Load(int3(p)) + t2da.Load(int4(i.f)) + t3d.Load(int4(i.f)) + t2d.Load(int3(p), int2(-1, 1)) + t2d[p.xy];
	r += tms.Load(p.xy, 2) + tms.Load(p.xy, samp, int2(1, 1)) + tmsa.Load(p, samp).xyxy + buf.Load(p.x) + buf[p.y] + bufu[p.x] + tu.Load(int3(p)) + ti.Load(int3(p));
	r.xyz += sb[p.x] + sb.Load(p.y); r += asfloat(raw.Load4(p.x * 4)) + raw.Load(p.y & ~3) + float4(raw.Load2(p.z & ~3), 0, 1);
	uint w, h, e, l; t2d.GetDimensions(w, h); r.xy += float2(w, h); t2d.GetDimensions(p.x, w, h, l); r += float4(w, h, l, 1); t2da.GetDimensions(0, w, h, e, l); r += uint4(w, h, e, l);
	t3d.GetDimensions(1, w, h, e, l); r += uint4(w, h, e, l); tcube.GetDimensions(w, h); r.x += w; tms.GetDimensions(w, h, l); r += l; buf.GetDimensions(w); r += w; sb.GetDimensions(w, h); r += w + h; raw.GetDimensions(w); r += w;
	float fw, fh; t2d.GetDimensions(fw, fh); r.xy += float2(fw, fh); tcubea.GetDimensions(0, w, h, e, l); r += uint4(w, h, e, l);
	r.xy += tms.GetSamplePosition(samp) + GetRenderTargetSamplePosition(samp) + GetRenderTargetSampleCount();
	return r;
}
float4 math(PI i) : SV_Target
{
	float4 r = i.c, q = i.n.xyzx; int4 s = asint(i.f); uint4 u = i.f;
	r = r * q + a[0]; r = r / (q + 1); r += frac(q) + floor(r) + ceil(q) + trunc(r) + round(q); r = sqrt(abs(r)) + rsqrt(q) + rcp(r) + exp2(q) + log2(r) + pow(r, q);
	r += sin(q) + cos(r); float4 sn, cs; sincos(q, sn, cs); r += sn * cs; r += dot(r, q) + dot(r.xyz, q.xyz) + dot(r.xy, q.xy); r = saturate(r) - max(r, q) * min(q, -r); r = -abs(r);
	r += ddx(q) + ddy(q) + ddx_fine(r) + ddy_coarse(q) + ddx_coarse(q) + ddy_fine(r);
	s = s * ia + s; s = s / ia; s = s % ia; s = -s; s = (s << ia) | (s >> 3) ^ (s & ia); s = max(s, ia) + min(s, 5) + abs(s); s = ~s;
	u = u * ua; u = u / ua; u = u % ua; u = (u >> ua) + max(u, ua) + min(u, 7u); u += countbits(u) + firstbithigh(u) + firstbitlow(u) + reversebits(u) + firstbithigh(s);
	r += s + u + f16tof32(u) + f32tof16(q); r = r < q ? r : q; r += (r == q) * 2 + (r != q) + (r >= q) + (s < ia) + (s == ia) + (s != ia) + (s >= ia) + (u < ua) + (u >= ua);
	r += int4(q) + uint4(r) + asfloat(s) + asuint(q); r += isnan(q) + isinf(r) + isfinite(q); r += step(q, r) + smoothstep(q, r, 0.5) + lerp(r, q, 0.3) + fmod(r, q) + sign(q);
	r += mul(r, m) + mul(m, r) + float4(mul(rm, r), 1); r += a[u.x & 7] + a[u.y % 6 + 1]; r += length(q) * normalize(r) + float4(cross(r.xyz, q.xyz), 0) + reflect(r, q);
	r += msad4(u.x, u.xy, u) + mad(q, r, q) + dst(q, r) + lit(q.x, q.y, q.z);
	return r;
}
float4 flow(PI i, uint cov : SV_Coverage, out float depth : SV_Depth, out uint ocov : SV_Coverage) : SV_Target
{
	static const float4 tab[4] = { float4(1, 2, 3, 4), float4(0.1, 1e10, -3.5e-7, 0), float4(1e38, 16777216, 0.333333343, 65504), float4(-0.0, 5, 6, 7) };
	float4 r = tab[i.f.x & 3], x[6]; x[0] = r; x[1] = i.c; x[2] = 1; x[3] = r.wzyx; x[4] = 0; x[5] = i.uv.xyxy; x[i.f.y % 6] = i.c; r += x[i.f.z % 6];
	[loop] for (int k = 0; k < ia.x; k++) { if (k == ia.y) continue; r += k * i.c; [branch] if (r.x > 5) break; }
	[call] switch (i.f.w) { case 0: r += 1; break; case 1: r *= 2; break; case 2: case 7: r -= 3; break; default: r.x = 9; break; }
	[branch] if (r.y < 0) { if (r.z > 1) discard; r.y = 0.25; } else { r.z = 3; } clip(r.w);
	while (r.x < 100) { r.x *= 1.5; r.x += 1; }
	if (r.w == 77) return r.wwww;
	depth = r.z; ocov = cov & 5; return r;
}
float4 depthge(PI i, out float depth : SV_DepthGreaterEqual) : SV_Target { depth = i.uv.x; return i.c; }
float4 depthle(PI i, out float depth : SV_DepthLessEqual) : SV_Target { depth = i.uv.x; return i.c; }
[earlydepthstencil] float4 uavs(PI i) : SV_Target
{
	uint o; uav2[i.pos.xy] = i.c; InterlockedAdd(uav3[i.f.x], 3, o); uav3[1] = o; uint c = uav3.IncrementCounter();
	return o + c + float4(EvaluateAttributeCentroid(i.c).xy, EvaluateAttributeAtSample(i.uv, 1)) + EvaluateAttributeSnapped(i.c, int2(-8, 7));
}
