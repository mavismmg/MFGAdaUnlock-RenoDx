// Root: b0 constants, t0 depth (plane 0, R32 rows), t1 the game's motion (rows), u0 our motion (R16G16_FLOAT rows),
// u1 the calibration grid (four floats per point).

cbuffer Frame : register(b0)
{
    row_major float4x4 clipToPrevClip;
    float2 encode;
    float2 uvScale;
    uint motionLeft, motionTop, motionWidth, motionHeight;
    uint depthLeft, depthTop, depthWidth, depthHeight;
    uint motionPitch, depthPitch, outputPitch, mode;
    uint motionBytes, motionFloat32, reserved0, reserved1;
};
ByteAddressBuffer depthRows : register(t0);
ByteAddressBuffer motionRows : register(t1);
RWByteAddressBuffer outputRows : register(u0);
RWByteAddressBuffer gridRows : register(u1);

float2 GameVector(uint x, uint y)
{
    const uint offset = (motionTop + y) * motionPitch + (motionLeft + x) * motionBytes;
    if (motionFloat32 != 0)
        return float2(asfloat(motionRows.Load(offset)), asfloat(motionRows.Load(offset + 4)));
    const uint raw = motionRows.Load(offset);
    return float2(f16tof32(raw), f16tof32(raw >> 16));
}

float2 CameraDelta(uint x, uint y)
{
    const uint dx = depthLeft + min(uint((x + 0.5) * depthWidth / motionWidth), depthWidth - 1);
    const uint dy = depthTop + min(uint((y + 0.5) * depthHeight / motionHeight), depthHeight - 1);
    const float depth = asfloat(depthRows.Load(dy * depthPitch + dx * 4));
    const float2 uv = float2((x + 0.5) / motionWidth, (y + 0.5) / motionHeight);
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float4 previous = mul(float4(ndc, depth, 1.0), clipToPrevClip);
    if (previous.w <= 1e-9)
        return float2(0.0, 0.0);
    const float2 p = previous.xy / previous.w;
    const float2 delta = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5) - uv;
    if (!isfinite(delta.x) || !isfinite(delta.y))
        return float2(0.0, 0.0);
    return delta;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (mode == 2)
    {
        if (id.x >= 64 || id.y >= 36)
            return;
        const uint x = min(uint((id.x + 0.5) * motionWidth / 64.0), motionWidth - 1);
        const uint y = min(uint((id.y + 0.5) * motionHeight / 36.0), motionHeight - 1);
        const float2 game = GameVector(x, y) * uvScale;
        const float2 ours = CameraDelta(x, y);
        gridRows.Store4((id.y * 64 + id.x) * 16, uint4(asuint(game.x), asuint(game.y), asuint(ours.x), asuint(ours.y)));
        return;
    }
    if (id.x >= motionWidth || id.y >= motionHeight)
        return;
    const uint target = (motionTop + id.y) * outputPitch + (motionLeft + id.x) * 4;
    const float2 value = mode == 1 ? GameVector(id.x, id.y) : CameraDelta(id.x, id.y) * encode;
    outputRows.Store(target, f32tof16(value.x) | (f32tof16(value.y) << 16));
}
