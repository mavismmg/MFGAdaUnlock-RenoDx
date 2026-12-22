#pragma once
// SceneFeed live: a texture that crosses between two devices by NT handle (an observer's, on the device the game draws
// with, opened by the bridge's DirectX 12 device).
#include <Windows.h>
#include <dxgiformat.h>
#include <cstdint>

namespace scene_feed
{
// The handle stays its maker's; `generation` changes whenever the texture behind it was created again (the bridge then
// opens it again).
struct SharedTexture
{
    HANDLE handle = nullptr;
    uint64_t generation = 0;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
}
