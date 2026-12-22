// The public NGX facade can succeed without writing during a backend change.
// Seed the scratch UAV from THIS scene so that a skipped dispatch can never
// expose the previous scene or uninitialized memory. Clamp to the render rect.

Texture2D<float4> scene : register(t0);
RWTexture2D<float4> outputImage : register(u0);
cbuffer Extent : register(b0) { uint2 render; uint2 target; };
[numthreads(8,8,1)]
void Seed(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= target)) return;
    float2 p = clamp((float2(tid.xy) + 0.5) * float2(render) / float2(target) - 0.5, 0.0, float2(render) - 1.0);
    int2 a = int2(floor(p)), b = min(a + 1, int2(render) - 1);
    float2 t = frac(p);
    outputImage[tid.xy] = lerp(lerp(scene[a], scene[int2(b.x,a.y)], t.x),
                               lerp(scene[int2(a.x,b.y)], scene[b], t.x), t.y);
}
