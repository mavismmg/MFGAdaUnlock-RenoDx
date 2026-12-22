// The pass (see layer_view.h for what each view shows). The frame's values are as the chain stores them: sRGB-encoded
// for an SDR chain, linear scRGB for FP16, PQ codes for HDR10; the view's own colours are worked out as sRGB-encoded
// values and written in the chain's encoding (Encode), at 160 nits on an HDR chain.

Texture2D<float> feedDepth : register(t0);
Texture2D<float2> feedMotion : register(t1);
Texture2D<float4> pictureNow : register(t2);
Texture2D<float4> picturePrev : register(t3);
SamplerState linearClamp : register(s0);

cbuffer ViewConstants : register(b0)
{
    float2 outSize;     // the back buffer, pixels
    float2 feedSize;    // the depth and motion vectors, texels
    uint viewMode;      // live_policy::LayerView: 1 depth, 2 motion, 3 check, 4 grid
    uint viewFlags;
    uint encoding;      // live_policy::ViewEncoding: 0 SDR, 1 scRGB, 2 HDR10
    float opacity;      // single views
};

#define HAS_DEPTH 1u
#define SCENE_DEPTH 2u
#define REVERSED_KNOWN 4u
#define REVERSED 8u
#define HAS_MOTION 16u
#define HISTORY 32u

float4 ViewVS(uint index : SV_VertexID) : SV_Position
{
    return float4(index == 1 ? 3.0 : -1.0, index == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

float3 SrgbToLinear(float3 colour)
{
    colour = saturate(colour);
    float3 low = colour / 12.92;
    float3 high = pow((colour + 0.055) / 1.055, 2.4);
    return float3(colour.x <= 0.04045 ? low.x : high.x, colour.y <= 0.04045 ? low.y : high.y,
        colour.z <= 0.04045 ? low.z : high.z);
}

// SMPTE ST 2084 of linear light in units of 10000 nits.
float3 Pq(float3 light)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 p = pow(max(light, 0.0), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

// A colour of the view (sRGB-encoded, 0..1) in the chain's encoding: on an HDR chain at 160 nits for white.
float3 Encode(float3 colour)
{
    if (encoding == 1u)
        return SrgbToLinear(colour) * 2.0;
    if (encoding == 2u)
    {
        float3 lit = SrgbToLinear(colour);
        float3 wide = float3(dot(lit, float3(0.6274, 0.3293, 0.0433)), dot(lit, float3(0.0691, 0.9195, 0.0114)),
            dot(lit, float3(0.0164, 0.0880, 0.8956)));
        return Pq(wide * 0.016);
    }
    return saturate(colour);
}

// How bright a value of the frame looks, 0..1: sRGB-encoded values and PQ codes follow the eye already, scRGB is
// linear and unbounded.
float Luma(float3 stored)
{
    float y = dot(stored, float3(0.2126, 0.7152, 0.0722));
    if (encoding == 1u)
    {
        y = max(y, 0.0);
        return sqrt(y / (y + 1.0));
    }
    return saturate(y);
}

int2 FeedTexel(float2 uv)
{
    return int2(clamp(uv * feedSize, float2(0.0, 0.0), feedSize - 1.0));
}

// The generator's vector at uv: texels of the feed, from this frame to the frame before, +Y down.
float2 MotionAt(float2 uv)
{
    if ((viewFlags & HAS_MOTION) == 0u)
        return float2(0.0, 0.0);
    float2 shift = feedMotion.Load(int3(FeedTexel(uv), 0));
    // A value that is not a number, or infinite, fails the comparison: zero.
    return abs(shift) <= 65504.0 ? shift : float2(0.0, 0.0);
}

// Far (0) to near (1): violet, blue, cyan, green, yellow, orange, red.
static const float3 kRamp[7] = {
    float3(0.35, 0.10, 0.55), float3(0.15, 0.30, 0.95), float3(0.10, 0.75, 0.90), float3(0.20, 0.80, 0.25),
    float3(0.95, 0.90, 0.15), float3(1.00, 0.55, 0.05), float3(0.95, 0.12, 0.08) };

float3 Ramp(float x)
{
    float f = saturate(x) * 6.0;
    uint i = min(uint(f), 5u);
    return lerp(kRamp[i], kRamp[i + 1u], f - float(i));
}

// No scene depth: grey stripes.
float3 Stripes(float2 p, float scale)
{
    float shade = frac((p.x + p.y) / (24.0 * scale)) < 0.5 ? 0.10 : 0.20;
    return float3(shade, shade, shade);
}

float3 DepthColour(float2 p, float2 uv, float scale)
{
    if ((viewFlags & HAS_DEPTH) == 0u || (viewFlags & SCENE_DEPTH) == 0u)
        return Stripes(p, scale);
    float stored = feedDepth.Load(int3(FeedTexel(uv), 0));
    // Not a number, or infinite (it fails the comparison): magenta.
    bool finite = abs(stored) <= 3.0e38;
    if (!finite)
        return float3(1.0, 0.0, 1.0);
    // Which way it runs is not known: as stored, 1 white.
    if ((viewFlags & REVERSED_KNOWN) == 0u)
        return saturate(float3(stored, stored, stored));
    // How near: about the near plane's distance over the distance, whichever way the depth runs.
    float nearness = (viewFlags & REVERSED) != 0u ? stored : 1.0 - stored;
    if (nearness <= 0.0)
        return float3(0.0, 0.0, 0.0);
    return Ramp(1.0 + log10(nearness) * 0.25);
}

float3 Hue(float h)
{
    return saturate(abs(frac(h + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
}

// p: pixels of the panel, panelSize its size, scale 1 full screen or 0.5 in the grid.
float3 MotionColour(float2 p, float2 panelSize, float scale)
{
    float2 toPanel = panelSize / feedSize;
    float2 shift = MotionAt(p / panelSize) * toPanel;
    float amount = length(shift);
    // The way it moves (the frame before to this one), the angle with +Y up: right is red, up yellow-green.
    float3 colour = float3(0.0, 0.0, 0.0);
    if (amount > 0.0)
        colour = Hue(frac(atan2(shift.y, -shift.x) / 6.2831853 + 1.0)) * (1.0 - exp(-amount / (8.0 * scale)));
    // Needles: from a grid point (the dot) to where it was, up to one and a half cells long, over the cells around.
    float cellSize = max(16.0, floor(panelSize.y / 36.0));
    float width = max(1.0, panelSize.y / 1080.0);
    float2 cell = floor(p / cellSize);
    float ink = 0.0;
    [unroll] for (int row = -1; row <= 1; ++row)
    {
        [unroll] for (int column = -1; column <= 1; ++column)
        {
            float2 centre = (cell + float2(column, row) + 0.5) * cellSize;
            if (any(centre < 0.0) || any(centre >= panelSize))
                continue;
            float2 tail = MotionAt(centre / panelSize) * toPanel;
            float span = length(tail);
            float most = cellSize * 1.5;
            if (span > most)
                tail *= most / span;
            float2 along = p - centre;
            float reach = dot(tail, tail);
            float t = reach > 0.0001 ? saturate(dot(along, tail) / reach) : 0.0;
            ink = max(ink, 1.0 - smoothstep(0.5 * width, 1.25 * width, length(along - tail * t)));
            ink = max(ink, 1.0 - smoothstep(1.5 * width, 2.5 * width, length(along)));
        }
    }
    return lerp(colour, float3(1.0, 1.0, 1.0), ink);
}

// uv over the whole frame. Each pixel's neighbourhood (3 x 3 points, two pixels apart) against the frame before
// where it stood ("still") and where the vector says it was ("moved").
float3 CheckColour(float2 uv)
{
    float base = Luma(pictureNow.SampleLevel(linearClamp, uv, 0.0).rgb) * 0.35;
    float3 grey = float3(base, base, base);
    if ((viewFlags & HISTORY) == 0u)
        return grey;
    float2 back = MotionAt(uv) / feedSize;
    // It came from outside the frame: nothing to compare.
    if (any(uv + back < 0.0) || any(uv + back > 1.0))
        return grey;
    float2 pace = 2.0 / outSize;
    float still = 0.0;
    float moved = 0.0;
    [unroll] for (int row = -1; row <= 1; ++row)
    {
        [unroll] for (int column = -1; column <= 1; ++column)
        {
            float2 at = uv + float2(column, row) * pace;
            float now = Luma(pictureNow.SampleLevel(linearClamp, at, 0.0).rgb);
            still += abs(now - Luma(picturePrev.SampleLevel(linearClamp, at, 0.0).rgb));
            moved += abs(now - Luma(picturePrev.SampleLevel(linearClamp, at + back, 0.0).rgb));
        }
    }
    still /= 9.0;
    moved /= 9.0;
    // How much changed (nothing: grey), and how much of it the vectors leave unexplained.
    float weight = saturate((max(still, moved) - 0.01) * 12.0);
    float ratio = moved / max(still, 0.0001);
    float3 good = float3(0.10, 0.90, 0.20);
    float3 middle = float3(1.00, 0.85, 0.10);
    float3 bad = float3(1.00, 0.15, 0.10);
    float3 verdict = ratio < 0.5 ? good
        : ratio < 1.0 ? lerp(good, middle, (ratio - 0.5) * 2.0)
        : lerp(middle, bad, saturate((ratio - 1.0) * 4.0));
    return lerp(grey, verdict, weight);
}

float4 ViewPS(float4 position : SV_Position) : SV_Target
{
    float2 p = position.xy;
    uint panel = viewMode;
    float2 panelSize = outSize;
    float scale = 1.0;
    float alpha = opacity;
    if (viewMode == 4u)
    {
        // The grid: picture, depth / motion, check, with a dark line between.
        float2 split = floor(outSize * 0.5);
        if (abs(p.x - split.x) < 1.0 || abs(p.y - split.y) < 1.0)
            return float4(Encode(float3(0.0, 0.0, 0.0)), 1.0);
        uint2 quarter = uint2(p.x >= split.x ? 1u : 0u, p.y >= split.y ? 1u : 0u);
        panel = quarter.y * 2u + quarter.x;
        p -= float2(quarter) * split;
        panelSize = split;
        scale = 0.5;
        alpha = 1.0;
    }
    float2 uv = p / panelSize;
    if (panel == 0u)
        return float4(pictureNow.SampleLevel(linearClamp, uv, 0.0).rgb, 1.0);
    float3 colour;
    if (panel == 1u)
        colour = DepthColour(p, uv, scale);
    else if (panel == 2u)
        colour = MotionColour(p, panelSize, scale);
    else
        colour = CheckColour(uv);
    return float4(Encode(colour), alpha);
}
