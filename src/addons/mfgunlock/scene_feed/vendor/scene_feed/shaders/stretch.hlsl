// For Request::outputAtWindow one triangle covers the target with the image origin at the top left.
// The root table supplies the shared colour at t0 and a clamped linear sampler at s0.
// StretchPS filters in the original encoding. EncodePS converts linear scRGB to HDR10.

Texture2D<float4> image : register(t0);
SamplerState linearClamp : register(s0);

struct Corner
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Corner StretchVS(uint index : SV_VertexID)
{
    Corner corner;
    corner.uv = float2(float((index << 1) & 2u), float(index & 2u));
    corner.position = float4(corner.uv.x * 2.0 - 1.0, 1.0 - corner.uv.y * 2.0, 0.0, 1.0);
    return corner;
}

float4 StretchPS(Corner corner) : SV_Target
{
    return image.SampleLevel(linearClamp, corner.uv, 0.0);
}

// Request::hdr10: the game's scRGB (linear, BT.709 primaries, 1.0 = 80 nits) as HDR10 (BT.2020 primaries, the SMPTE
// ST.2084 curve over 0 to 10,000 nits), for an R10G10B10A2 target in DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020.
float4 EncodePS(Corner corner) : SV_Target
{
    const float3 linear709 = image.SampleLevel(linearClamp, corner.uv, 0.0).rgb;
    const float3x3 toBt2020 = {
        0.6274040, 0.3292820, 0.0433136,
        0.0690970, 0.9195400, 0.0113612,
        0.0163916, 0.0880132, 0.8955950};
    const float3 nits = max(mul(toBt2020, linear709) * 80.0, 0.0);
    const float m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
    const float3 power = pow(saturate(nits / 10000.0), m1);
    return float4(pow((c1 + c2 * power) / (1.0 + c3 * power), m2), 1.0);
}
