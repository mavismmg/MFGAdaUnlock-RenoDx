#pragma once

#include <d3d12.h>
#include <wrl/client.h>

namespace scene_feed::snapshot
{
using Microsoft::WRL::ComPtr;

// The copy belongs to the application texture. A command list can be reset
// immediately after submission or executed repeatedly. Neither operation
// releases the destination, and it holds no reference back to the swap chain.
// Distinct storage for the display layer and a transient scene attachment.
inline constexpr GUID kDisplay{0x17879749,0x6032,0x4225,{0x8f,0x1a,0x3d,0xb1,0x6a,0x1e,0xe7,0x2b}};
inline constexpr GUID kAttachment{0xa8d10c31,0x54e3,0x47ef,{0xad,0x6b,0x5d,0x16,0x30,0x73,0xa5,0x04}};

inline HRESULT Existing(ID3D12Resource* source, REFGUID key, ComPtr<ID3D12Resource>& saved) noexcept
{
    ComPtr<IUnknown> object;
    UINT size = sizeof(IUnknown*);
    const HRESULT result = source->GetPrivateData(key, &size, object.GetAddressOf());
    if (FAILED(result)) return result;
    return size == sizeof(IUnknown*) && object ? object.As(&saved) : E_UNEXPECTED;
}

inline bool Get(ID3D12Device* device, ID3D12Resource* source, const D3D12_RESOURCE_DESC& src,
    DXGI_FORMAT format, bool depth, bool display, ComPtr<ID3D12Resource>& saved) noexcept
{
    if (!device || !source || format == DXGI_FORMAT_UNKNOWN || src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
        || !src.Width || !src.Height || src.Width > 16384 || src.Height > 16384 || src.Width * src.Height > 33554432
        || src.DepthOrArraySize != 1 || src.SampleDesc.Count != 1 || src.SampleDesc.Quality
        || (src.Flags & (D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER))) return false;
    const auto flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
    const auto& key = display ? kDisplay : kAttachment;
    const HRESULT result = Existing(source,key,saved);
    if (SUCCEEDED(result) && saved) {
        const auto desc = saved->GetDesc();
        return desc.Width == src.Width && desc.Height == src.Height && desc.Format == format && desc.Flags == flags
            && desc.DepthOrArraySize == 1 && desc.MipLevels == 1 && desc.SampleDesc.Count == 1;
    }
    if (result != DXGI_ERROR_NOT_FOUND) return false;

    // On concurrent recording, skip this optional observation instead of
    // replacing an image already referenced by another command list.
    static SRWLOCK creation = SRWLOCK_INIT;
    if (!TryAcquireSRWLockExclusive(&creation)) return false;
    struct Unlock { ~Unlock() { ReleaseSRWLockExclusive(&creation); } } unlock;
    if (Existing(source,key,saved) != DXGI_ERROR_NOT_FOUND) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = src.Width;
    desc.Height = src.Height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    return SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&saved))) && saved
        && SUCCEEDED(source->SetPrivateDataInterface(key,saved.Get()));
}

// Use only the exact subresource whose state is known. The texture may
// have other mips, or a separately transitioned stencil plane.
inline void Record(ID3D12GraphicsCommandList* list, ID3D12Resource* src, ID3D12Resource* dst,
    D3D12_RESOURCE_STATES found) noexcept
{
    D3D12_RESOURCE_BARRIER pair[2]{};
    pair[0].Transition = {src,0,found,D3D12_RESOURCE_STATE_COPY_SOURCE};
    pair[1].Transition = {dst,0,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(2,pair);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = dst;
    from.pResource = src;
    to.Type = from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
    pair[0].Transition = {src,0,D3D12_RESOURCE_STATE_COPY_SOURCE,found};
    pair[1].Transition = {dst,0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(2,pair);
}
}
