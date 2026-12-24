// The depth copy's first channel (its depth plane, read through live_policy::DepthReadFormat) into the R32_FLOAT
// texture the bridge opens. Stencil is dropped.

cbuffer Region : register(b0) { uint2 origin; uint reversed; uint reserved; };
#if COLORS
// MFG Unlock 2.1.0: a velocity target as it is, whatever its channels (live_d3d12.cpp RecordReadLocked).
Texture2D<float4> source : register(t0);
RWTexture2D<float4> target : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) { target[id.xy] = source.Load(int3(id.xy,0)); }
#elif VECTORS
// MFG Unlock 2.0.0: motion vectors of two 32-bit floats, a format DirectX 11 cannot share with DirectX 12, into two
// 16-bit ones.
Texture2D<float2> source : register(t0);
RWTexture2D<float2> target : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) { target[id.xy] = source.Load(int3(id.xy,0)); }
#else
#if READ_MS
Texture2DMS<float> source : register(t0);
#else
Texture2D<float> source : register(t0);
#endif
RWTexture2D<float> target : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    target.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;
    const int2 pixel = int2(id.xy + origin);
#if READ_MS
    uint samples;
    source.GetDimensions(width, height, samples);
    float d = source.Load(pixel, 0);
    [loop] for (uint i = 1; i < samples; ++i) {
        float s = source.Load(pixel,i);
        d = reversed ? max(d,s) : min(d,s);
    }
    target[id.xy] = d;
#else
    target[id.xy] = source.Load(int3(pixel,0));
#endif
}
#endif
