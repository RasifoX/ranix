// geometry shaders: all inputs, instances, several streams
struct V { float4 p : SV_Position; float3 n : NORMAL; uint id : ID; };
struct G { float4 p : SV_Position; float4 c : COLOR; uint rt : SV_RenderTargetArrayIndex; uint prim : SV_PrimitiveID; float2 clip : SV_ClipDistance; };
struct P0 { float4 a : A; uint b : B; }; struct P1 { float2 c : C; };
cbuffer C { float4 off[4]; uint n; }
[maxvertexcount(12)] void triangles(triangle V v[3], uint pid : SV_PrimitiveID, inout TriangleStream<G> s)
{
	[loop] for (uint k = 0; k < n; k++) { for (uint i = 0; i < 3; i++) { G g; g.p = v[i].p + off[k & 3]; g.c = float4(v[(i + k) % 3].n, v[i].id); g.rt = k; g.prim = pid; g.clip = v[i].n.xy; s.Append(g); } s.RestartStrip(); }
}
[instance(5)] [maxvertexcount(4)] void instances(point V v[1], uint i : SV_GSInstanceID, inout LineStream<G> s) { G g = (G)0; g.p = v[0].p * i; s.Append(g); g.p.x++; s.Append(g); }
[maxvertexcount(6)] void streams(point V v[1], inout PointStream<P0> a, inout PointStream<P1> b) { P0 x; x.a = v[0].p; x.b = v[0].id; a.Append(x); P1 y; y.c = v[0].n.xy; b.Append(y); if (x.b > 3) { b.Append(y); a.RestartStrip(); } }
[maxvertexcount(3)] void line_adj(lineadj V v[4], inout LineStream<V> s) { s.Append(v[1]); s.Append(v[2]); }
[maxvertexcount(3)] void tri_adj(triangleadj V v[6], inout TriangleStream<V> s) { s.Append(v[0]); s.Append(v[2]); s.Append(v[4]); }
[maxvertexcount(2)] void lines(line V v[2], inout LineStream<V> s) { s.Append(v[0]); s.Append(v[1]); }
