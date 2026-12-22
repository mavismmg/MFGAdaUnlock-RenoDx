// A constant buffer's first registers copied into a buffer of the observer's. `count` 16-byte registers, to register
// `first` of the output. A root constant buffer has no size: the shader reads only the registers it is told to.

cbuffer Source : register(b0) { uint4 source[256]; };
cbuffer Copy : register(b1) { uint count; uint first; };
RWByteAddressBuffer output : register(u0);
[numthreads(64, 1, 1)]
void CopyCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x < count) output.Store4((first + id.x) * 16, source[id.x]);
}
