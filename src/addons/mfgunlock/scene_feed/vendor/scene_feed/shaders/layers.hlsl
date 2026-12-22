
Texture2D<float4> beforeUi : register(t0);
Texture2D<float4> finalImage : register(t1);
Texture2D<float4> resolved : register(t2);
ByteAddressBuffer verdict : register(t3);
RWByteAddressBuffer grid : register(u0);
cbuffer Parameters : register(b0) { uint previousKnown; };
groupshared uint4 votes[256];

bool Different(float3 a, float3 b)
{
    return any(abs(a-b) > 0.00024 * max(1.0, max(abs(a),abs(b))));
}
[numthreads(32,8,1)]
void Compare(uint3 tid : SV_GroupThreadID, uint i : SV_GroupIndex)
{
    uint w,h;
    beforeUi.GetDimensions(w,h);
    uint4 sum = 0;
    for (uint y=tid.y;y<72;y+=8) {
        for (uint x=tid.x;x<128;x+=32) {
            uint address = 32 + 4*(128*y + x);
            uint old = previousKnown ? grid.Load(address) : 0;
            uint2 p = (uint2(x*2+1,y*2+1)*uint2(w,h)) / uint2(256,144);
            float3 a = beforeUi.Load(int3(p,0)).rgb;
            float3 b = finalImage.Load(int3(p,0)).rgb;
            uint prev = old >> 31;
            uint diff = Different(a,b) ? 1u : 0u;
            float luma = max(0.0,dot(a,float3(0.2126,0.7152,0.0722)));
            uint level = (uint)round(255.0*luma/(0.7+luma));
            uint moving = ((prev | diff) == 0 && abs((int)level - (int)(old & 255)) >= 8) ? 1u : 0u;
            sum += uint4(diff,diff & prev,prev,moving);
            grid.Store(address, (diff<<31) | level);
        }
    }
    votes[i] = sum;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint size=128;size>0;size>>=1) {
        if (i < size) votes[i] += votes[i+size];
        GroupMemoryBarrierWithGroupSync();
    }
    if (!i) {
        uint4 v = votes[0];
        grid.Store4(0,v);
        grid.Store(16,(previousKnown && v.x >= 3 && v.x*4 < 9216 && 3*v.y >= v.x+v.z) ? 1u : 0u);
    }
}
float4 ScreenVS(uint i : SV_VertexID) : SV_Position
{
    return float4(float2((i<<1)&2,i&2)*float2(2,-2)+float2(-1,1),0,1);
}
// On loss of coverage this frame, feed the exact final picture. No guessed UI.
float4 CleanPS(float4 pos : SV_Position) : SV_Target
{
    int3 p = int3(pos.xy,0);
    return verdict.Load(16) ? beforeUi.Load(p) : finalImage.Load(p);
}
// For display-sized, late DLAA, the upscaler has run on the clean image.
// Keep the actual game-composited pixels, including anti-aliased edges.
// Two colour images alone cannot recover a unique premultiplied alpha.
float4 RestorePS(float4 pos : SV_Position) : SV_Target
{
    int3 p = int3(pos.xy,0);
    float4 shown = finalImage.Load(p);
    if (verdict.Load(16) && Different(beforeUi.Load(p).rgb,shown.rgb)) return shown;
    return resolved.Load(p);
}
