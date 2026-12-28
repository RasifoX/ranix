// compute shader instructions: typed, raw and structured views, atomics, shared memory, counters, barriers
struct S { float4 p; uint2 q; int r; float s[3]; };
RWStructuredBuffer<S> rs : register(u0); StructuredBuffer<S> ss : register(t0); RWByteAddressBuffer rraw : register(u1); ByteAddressBuffer sraw : register(t1);
RWTexture2D<float> uf : register(u2); RWTexture2D<uint> uu : register(u3); RWBuffer<int> ub : register(u4); AppendStructuredBuffer<uint4> app : register(u5); ConsumeStructuredBuffer<uint4> con : register(u6);
RWTexture3D<unorm float4> u3 : register(u7); globallycoherent RWTexture2DArray<float2> ua : register(u2); RWTexture1D<uint> u1 : register(u1);
groupshared uint g[64]; groupshared S gs[4]; groupshared int gi;
cbuffer C { uint4 k; }
[numthreads(4, 2, 3)] void structured(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gx : SV_GroupIndex)
{
	S v = ss[id.x]; v.p += rs[id.y].p.wzyx; v.q = v.q.yx + gid.xy; v.r -= (int)tid.z; { float t[3] = v.s; t[k.x % 3] = gx; v.s = t; } rs[id.z] = v; { S t = rs[k.y]; float w[3] = t.s; w[k.z % 3] = 1.5; t.s = w; if (gx == 0) rs[k.y] = t; } if (gx == 1) rs[k.y].q.y = 7;
	g[gx] = id.x; gs[gx & 3] = v; GroupMemoryBarrierWithGroupSync(); if (gx == 2) rs[0].p.xz = float2(g[k.x & 63], gs[k.y & 3].p.y);
	uint c = rs.IncrementCounter(); rs[c].r = 3;
}
[numthreads(1, 1, 1)] void raw(uint3 id : SV_DispatchThreadID)
{
	uint o; int io; g[0] = g[1] = g[2] = g[3] = 0; gi = 1; g[id.y & 63] = id.x; rraw.Store(id.x * 4, sraw.Load(id.y * 4)); rraw.Store2(8, rraw.Load2(16)); rraw.Store3(id.z, sraw.Load3(4)); rraw.Store4(32, uint4(id, 1));
	rraw.InterlockedAdd(0, 1); rraw.InterlockedAnd(4, id.x, o); rraw.InterlockedOr(4, o, o); rraw.InterlockedXor(8, o, o); rraw.InterlockedMax(8, o, o); rraw.InterlockedMin(8, o); rraw.InterlockedMax(12, (int)o, io); rraw.InterlockedMin(12, -5, io);
	rraw.InterlockedExchange(16, o, o); rraw.InterlockedCompareExchange(20, o, id.x, o); rraw.InterlockedCompareStore(24, o, 9); rraw.Store(0, o + io);
	GroupMemoryBarrierWithGroupSync(); InterlockedAdd(g[1], 5); InterlockedMax(gi, -3, io); InterlockedCompareStore(g[1], 2, 3); InterlockedExchange(g[2], io, o); DeviceMemoryBarrier(); GroupMemoryBarrier(); AllMemoryBarrierWithGroupSync(); rraw.Store(4, o + g[3] + gi);
}
[numthreads(8, 8, 1)] void typed(uint3 id : SV_DispatchThreadID)
{
	uf[id.xy] = uf[id.yx] + 1; uint o; uu[id.xy] += 3; InterlockedAdd(uu[id.xy], 1, o); InterlockedOr(uu[id.yx], o); ub[id.x] = ub[o] - 1; int i; InterlockedMin(ub[2], -4, i); InterlockedCompareExchange(ub[3], i, 4, i);
	app.Append(uint4(id, i)); uint4 c = con.Consume(); u3[id] = c * 0.25; uint w, h; uf.GetDimensions(w, h); ub.GetDimensions(o); u3[uint3(w, h, o)] = 1;
}
[numthreads(1, 1, 1)] void arrays(uint3 id : SV_DispatchThreadID) { ua[id] = float2(id.xy); u1[id.x] = id.y; uint w, h, e; ua.GetDimensions(w, h, e); u1[0] = w * h + e; }
RWStructuredBuffer<double2> dbl : register(u0);
[numthreads(1, 1, 1)] void doubles(uint3 id : SV_DispatchThreadID)
{
	double a = dbl[id.x].x, b = dbl[id.y].y; double c = a * b + 3.25L; c = max(c, a) - min(a, b); c = a < b ? c : -b; if (c >= a) c += (float)b; if (a == b || a != c) c = abs(c) * 2; dbl[0] = double2(c, (float)a + 1e-300L); dbl[1] = (double2)float2(id.xy);
}
[numthreads(1, 1, 1)] void doubles11(uint3 id : SV_DispatchThreadID)
{
	double a = dbl[id.x].x, b = dbl[id.y].y; double c = a / b + rcp(a); c = fma(a, b, c); dbl[0] = double2(c, (int)a) + (uint)b; dbl[1] = double2((double)(int)id.x, (double)id.y);
}
