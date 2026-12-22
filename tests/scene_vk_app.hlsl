// SPDX-License-Identifier: MIT
// scene_app.cpp's scene for Vulkan. scene_vk_app_spv.h holds it compiled, by DirectXShaderCompiler v1.10.2611:
//   python tests/scene_vk_app_shaders.py --dxc <dxc.exe>
[[vk::binding(0)]] cbuffer Frame { row_major float4x4 vp; row_major float4x4 prev; float4 size; };
[[vk::binding(1)]] Texture2D<float4> scene;
struct V { float4 p : SV_Position; float4 now : TEXCOORD0; float4 old : TEXCOORD1; float3 c : COLOR; float3 w : TEXCOORD2; };
V SceneVs(uint v : SV_VertexID, uint n : SV_InstanceID) {
  static const float3 q[8] = { float3(-1,-1,-1), float3(1,-1,-1), float3(1,1,-1), float3(-1,1,-1),
                               float3(-1,-1,1), float3(1,-1,1), float3(1,1,1), float3(-1,1,1) };
  static const uint i[36] = { 0,2,1,0,3,2, 4,5,6,4,6,7, 0,1,5,0,5,4, 3,7,6,3,6,2, 0,4,7,0,7,3, 1,2,6,1,6,5 };
  float3 at = float3((float(n % 24) - 12) * 4, -2 + 1.5 * sin(n * 1.7), (n / 24) * 4 + 3);
  float3 w = n == 0 ? q[i[v]] * float3(400, 0.1, 400) + float3(0, -5, 0) : q[i[v]] * (0.6 + 0.4 * sin(float(n))) + at;
  V o; o.p = mul(float4(w, 1), vp); o.now = o.p; o.old = mul(float4(w, 1), prev);
  o.w = w;
  o.c = (0.35 + 0.1 * (v / 6)) * (0.6 + 0.4 * sin(float3(1.3, 2.1, 3.7) * n));
  if (n == 0) o.c = float3(0.2, 0.25, 0.2);
  return o;
}
struct O { float4 c : SV_Target0; float2 m : SV_Target1; };
O ScenePs(V i) {
  O o; float2 a = i.now.xy / i.now.w, b = i.old.xy / i.old.w;
  int3 cell = int3(floor(i.w * 1.5 + 0.01));
  float grid = 0.55 + 0.45 * frac(sin(dot(cell, int3(12, 78, 37)) * 0.71) * 43.5);  // fixed to the surfaces
  o.c = float4(i.c * grid, 1); o.m = (a - b) * float2(0.5, -0.5); return o;
}
float4 FullVs(uint v : SV_VertexID) : SV_Position { return float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1); }
float4 PostPs(float4 p : SV_Position) : SV_Target {
  float3 c = scene.Load(int3(p.xy, 0)).rgb; c = c / (c + 0.6);
  if (p.y > size.y - 40 && p.x < 300) c = frac(p.x / 20) < 0.5 ? 0.9 : 0.1;
  return float4(c, 1);
}
