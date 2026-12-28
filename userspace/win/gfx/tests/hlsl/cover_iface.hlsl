// interfaces, filled in when the shader is bound
interface L { float3 c(float3 n); }; class A : L { float3 k; float3 c(float3 n) { return k; } }; class B : L { float3 d; float3 k; float3 c(float3 n) { return dot(n, d) * k; } };
L l; L many[3]; cbuffer C { A a; B b; uint i; }
float4 main(float3 n : N) : SV_Target { float3 r = l.c(n); for (uint k = 0; k < 3; k++) r += many[k].c(n); return float4(r, 1); }
