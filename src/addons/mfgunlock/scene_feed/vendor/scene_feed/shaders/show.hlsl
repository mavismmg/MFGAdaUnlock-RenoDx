// One triangle over the whole target that reads the output texel under each pixel.

Texture2D<float4> image : register(t0);
float4 ShowVS(uint index : SV_VertexID) : SV_Position
{
    return float4(index == 1 ? 3.0 : -1.0, index == 2 ? -3.0 : 1.0, 0.0, 1.0);
}
float4 ShowPS(float4 position : SV_Position) : SV_Target
{
    return image.Load(int3(position.xy, 0));
}
