// SPDX-License-Identifier: MIT
// 1.12.2 (item 4): the floating panel's blur in HDR. ReShade's ImGui shader (res/shaders/imgui_ps_4_0.hlsl)
// converts only the vertex colour for an HDR swap chain (gamma 2.2, times the overlay brightness, encoded
// as PQ or scRGB) and multiplies the texture into it unchanged. A white vertex therefore becomes the
// overlay's white, encoded; dividing the 1/8 level (already encoded as the swap chain's) by that value
// here makes the draw put back the frame's own values: as bright as the scene around the window, highlights
// included (the copy is RGBA16F, so it may pass 1).
// mode 1: scRGB (linear, 1.0 = 80 nits). mode 2: HDR10 (PQ; white is white in BT.2020 as in BT.709).
Texture2D<float4> source : register(t0);
RWTexture2D<float4> target : register(u0);
cbuffer Constants : register(b0) {
  uint mode;
  float overlay_white;  // nits: ReShade.ini [STYLE] HdrOverlayBrightness
  float2 unused;
};

// ReShade's pq_inverse_eotf (imgui_hdr.hlsl): linear (1.0 = 10000 nits) to PQ.
float NitsToPq(float nits) {
  const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
  const float y = pow(saturate(nits / 10000.0), m1);
  return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
  uint width, height;
  target.GetDimensions(width, height);
  if (id.x >= width || id.y >= height) return;
  const float white = max(overlay_white, 1.0);
  const float encoded_white = mode == 2 ? NitsToPq(white) : white / 80.0;
  const float3 encoded = source.Load(int3(id.xy, 0)).rgb;
  target[id.xy] = float4(max(encoded, 0.0) / max(encoded_white, 1e-4), 1.0);
}

// ---- HDR, the Direct2D panel: blur and image composed here, as in SDR ----
// ReShade's ImGui multiplies a texture into the encoded white and blends in the swap chain's encoding
// (PQ for HDR10), so the panel's image and its tint come out with other colours and a heavier tint than
// in SDR. Here, per pixel of the image: the blur (under the panel and the notice), brought to the
// overlay's gamma 2.2 scale (1 = its white), with the image blended over it there as SDR does; then
// encoded back and divided by the encoded white, for ImGui to draw as it is.
Texture2D<float4> levels : register(t0);  // the frame's copy, level 3 for the blur
Texture2D<float4> image : register(t1);   // the panel's image, straight alpha
RWTexture2D<float4> composed : register(u0);
cbuffer Compose : register(b0) {
  uint compose_mode;
  float compose_white;
  float2 image_origin;  // the image's corner on screen
  float2 image_size;
  float2 screen;
  float4 panel_rect;    // x0, y0, x1, y1 on screen
  float panel_radius;
  float card_radius;
  float has_panel;
  float has_card;
  float4 card_rect;
};

float3 PqToNits(float3 e) {
  const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
  const float3 p = pow(saturate(e), 1.0 / m2);
  return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float3 NitsToPq3(float3 nits) {
  return float3(NitsToPq(nits.r), NitsToPq(nits.g), NitsToPq(nits.b));
}
float3 Bt2020ToBt709(float3 c) {
  return float3(dot(c, float3(1.6605, -0.5876, -0.0728)), dot(c, float3(-0.1246, 1.1329, -0.0083)),
                dot(c, float3(-0.0182, -0.1006, 1.1187)));
}
float3 Bt709ToBt2020(float3 c) {  // ReShade's matrix (imgui_hdr.hlsl)
  return float3(dot(c, float3(0.6274039, 0.3292830, 0.0433131)), dot(c, float3(0.0690973, 0.9195404, 0.0113623)),
                dot(c, float3(0.0163914, 0.0880133, 0.8955953)));
}
// Encoded (the swap chain's) to the overlay's scale: linear, 1 = its white, BT.709.
float3 ToOverlayLinear(float3 encoded, float white) {
  return compose_mode == 2 ? Bt2020ToBt709(PqToNits(encoded)) / white : encoded * 80.0 / white;
}
// The overlay's gamma 2.2 value back to what ImGui must sample: the encoded value over the encoded white.
float3 ToSample(float3 g, float white) {
  const float3 lin = pow(max(g, 0.0), 2.2);
  if (compose_mode != 2) return lin;  // scRGB: ImGui multiplies by white / 80
  return NitsToPq3(max(Bt709ToBt2020(lin), 0.0) * white) / max(NitsToPq(white), 1e-4);
}
bool InsideRounded(float2 pixel, float4 rect, float radius) {
  const float2 size = rect.zw - rect.xy;
  const float2 q = abs(pixel - (rect.xy + size * 0.5)) - (size * 0.5 - radius);
  return all(pixel >= rect.xy) && all(pixel < rect.zw) && length(max(q, 0.0)) - radius <= 0.0;
}
float3 Blur(float2 pixel) {  // nine bilinear taps of level 3, a texel apart (as SDR's nine draws)
  const int2 last = max(int2(screen / 8.0) - 1, 0);
  const float2 at = pixel / 8.0 - 0.5;
  float3 sum = 0.0;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x) {
      const float2 p = at + float2(x, y);
      const int2 base = int2(floor(p));
      const float2 f = p - floor(p);
      const float3 a = levels.Load(int3(clamp(base, 0, last), 3)).rgb;
      const float3 b = levels.Load(int3(clamp(base + int2(1, 0), 0, last), 3)).rgb;
      const float3 c = levels.Load(int3(clamp(base + int2(0, 1), 0, last), 3)).rgb;
      const float3 d = levels.Load(int3(clamp(base + int2(1, 1), 0, last), 3)).rgb;
      sum += lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
    }
  return sum / 9.0;
}

[numthreads(8, 8, 1)] void compose(uint3 id : SV_DispatchThreadID) {
  if (id.x >= uint(image_size.x) || id.y >= uint(image_size.y)) return;
  const float white = max(compose_white, 1.0);
  const float2 pixel = image_origin + float2(id.xy) + 0.5;
  const float4 over = image.Load(int3(id.xy, 0));
  const bool blurred = (has_panel > 0.5 && InsideRounded(pixel, panel_rect, panel_radius)) ||
                       (has_card > 0.5 && InsideRounded(pixel, card_rect, card_radius));
  if (!blurred) {
    composed[id.xy] = float4(ToSample(over.rgb, white), over.a);
    return;
  }
  const float3 under = pow(max(ToOverlayLinear(Blur(pixel), white), 0.0), 1.0 / 2.2);
  composed[id.xy] = float4(ToSample(lerp(under, over.rgb, over.a), white), 1.0);
}
