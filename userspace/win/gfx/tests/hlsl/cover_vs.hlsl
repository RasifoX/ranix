// vertex shaders: ids, instances, integer inputs, clip and cull distances, outputs chosen at run time
struct I { float3 p : POSITION; uint4 bone : BLENDINDICES; int2 s : SHORTS; float4 w : BLENDWEIGHT; uint vid : SV_VertexID; uint iid : SV_InstanceID; };
struct O { float4 p : SV_Position; float4 c[3] : COLOR; float3 clip : SV_ClipDistance; float2 cull : SV_CullDistance; nointerpolation uint3 u : U; };
cbuffer Bones { float4x3 bones[64]; } cbuffer C { float4x4 mvp; uint sel; }
O skin(I i) { O o; float3 p = 0; for (int k = 0; k < 4; k++) p += mul(float4(i.p, 1), bones[i.bone[k]]) * i.w[k]; o.p = mul(float4(p, 1), mvp); float4 c[3] = { (float4)i.vid, (float4)i.iid, (float4)0 }; c[sel % 3] = i.s.xyxy; o.c = c; o.clip = p; o.cull = p.xy; o.u = uint3(i.vid, i.iid, i.s.x); return o; }
