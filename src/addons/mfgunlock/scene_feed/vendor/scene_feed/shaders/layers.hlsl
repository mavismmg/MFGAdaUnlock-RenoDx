
Texture2D<float4> beforeUi : register(t0);
Texture2D<float4> finalImage : register(t1);
Texture2D<float4> resolved : register(t2);
ByteAddressBuffer verdict : register(t3);
RWByteAddressBuffer grid : register(u0);
// Bit 0: the frame before was compared too. Bit 1: only what stood still counts as the interface (flat2d.1).
cbuffer Parameters : register(b0) { uint known; };
static const uint previousKnown = known & 1u;
static const uint standing = known & 2u;
// flat2d.1. The words of the grid: 4 counts, the verdict, then from byte 32 a word a place (128 x 72) of what it showed
// (bit 31: the overlay is there; bits 0 to 7 and 8 to 15: the brightness before the overlay and after it; bits 16 to 22:
// for how many frames the overlay has stood there), then a word a place of whether it is the interface.
// Everything drawn over the scene differs from the picture before it, a 2D game's characters too, where the game draws
// them over an opaque background. Taken for the interface they are held still in every generated frame. The interface
// stays where it is on the screen: a place counts once the overlay has stood there for STOOD frames in a row, and so do
// the places around it, for the gaps between letters. An overlay standing still keeps its colour, or where it is
// see-through follows part of what moves behind it; one whose colour changes otherwise is moving, and starts again.
#define PLACES 32
#define INTERFACE (PLACES + 4 * 128 * 72)
#define STOOD 32u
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
            float lumaAfter = max(0.0,dot(b,float3(0.2126,0.7152,0.0722)));
            uint after = (uint)round(255.0*lumaAfter/(0.7+lumaAfter));
            int behind = (int)level - (int)(old & 255), front = (int)after - (int)((old >> 8) & 255);
            bool stood = abs(front) <= 2 || (front * behind > 0 && abs(front) <= abs(behind) + 2);
            uint age = !diff ? 0u : prev != 0u && stood ? min(((old >> 16) & 127u) + 1u, 127u) : 1u;
            uint moving = ((prev | diff) == 0 && abs((int)level - (int)(old & 255)) >= 8) ? 1u : 0u;
            sum += uint4(diff,diff & prev,prev,moving);
            grid.Store(address, (diff<<31) | (age<<16) | (after<<8) | level);
        }
    }
    votes[i] = sum;
    AllMemoryBarrierWithGroupSync();   // every place's word is written before the places around it are read
    if (standing != 0u) {
        for (uint py=tid.y;py<72;py+=8) {
            for (uint px=tid.x;px<128;px+=32) {
                uint held = 0;
                [unroll] for (int dy=-1;dy<=1;++dy) {
                    [unroll] for (int dx=-1;dx<=1;++dx) {
                        int2 q = clamp(int2(px,py) + int2(dx,dy),int2(0,0),int2(127,71));
                        if (((grid.Load(PLACES + 4*(128*q.y + q.x)) >> 16) & 127u) >= STOOD) held = 1;
                    }
                }
                grid.Store(INTERFACE + 4*(128*py + px),held);
            }
        }
    }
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
// Whether what was drawn over the scene at pixel `p` is the interface.
bool Interface(int2 p)
{
    if (!verdict.Load(16)) return false;
    if (!standing) return true;
    uint w,h;
    beforeUi.GetDimensions(w,h);
    uint2 place = min(uint2(p)*uint2(128,72)/uint2(w,h),uint2(127,71));
    return verdict.Load(INTERFACE + 4*(128*place.y + place.x)) != 0;
}
// On loss of coverage this frame, feed the exact final picture. No guessed UI.
float4 CleanPS(float4 pos : SV_Position) : SV_Target
{
    int3 p = int3(pos.xy,0);
    return Interface(p.xy) ? beforeUi.Load(p) : finalImage.Load(p);
}
// For display-sized, late DLAA, the upscaler has run on the clean image.
// Keep the actual game-composited pixels, including anti-aliased edges.
// Two colour images alone cannot recover a unique premultiplied alpha.
float4 RestorePS(float4 pos : SV_Position) : SV_Target
{
    int3 p = int3(pos.xy,0);
    float4 shown = finalImage.Load(p);
    if (Interface(p.xy) && Different(beforeUi.Load(p).rgb,shown.rgb)) return shown;
    return resolved.Load(p);
}
