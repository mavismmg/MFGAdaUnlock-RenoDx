// SPDX-License-Identifier: MIT
// 1.13.1: asks the D3D12 device it gets for ID3D12Device14 to ID3D12Device17 and for the device behind
// ReShade's wrapper, and prints what each answered. standalone_device_tests.py runs it with the standalone
// beside it as dxgi.dll and judges the lines. No window, no presents.
// Windows' own D3D12 may end at ID3D12Device14: the newer ones come from the Agility SDK in .\D3D12.
#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>
#include <cstdio>

using Microsoft::WRL::ComPtr;

// Read by d3d12.dll: the Agility SDK package 1.621.0 (Microsoft.Direct3D.D3D12).
extern "C" __declspec(dllexport) extern const UINT D3D12SDKVersion = 621;
extern "C" __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";

namespace {
// ReShade's IID_UnwrappedObject (source/com_utils.hpp): the original object behind a wrapper.
constexpr IID kUnwrapped = {0x7f2c9a11, 0x3b4e, 0x4d6a, {0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42}};
// ID3D12Device15 to 17 are newer than the Windows SDK of the build; the IDs are from the Agility SDK's d3d12.h.
struct Interface { const char* name; IID id; };
const Interface kInterfaces[] = {
    {"14", __uuidof(ID3D12Device14)},
    {"15", {0x76cff76f, 0x1e9b, 0x4450, {0x8c, 0xdc, 0x34, 0xf1, 0xaf, 0x78, 0x8e, 0x5b}}},
    {"16", {0xb34a50dd, 0xe102, 0x428f, {0x82, 0xa0, 0x82, 0x29, 0x4a, 0x27, 0xbb, 0xe6}}},
    {"17", {0x42f64b44, 0x6264, 0x4a04, {0xb6, 0x44, 0x34, 0xff, 0x8d, 0x28, 0x0c, 0x1a}}},
};
}  // namespace

int main() {
  // A DXGI call first: the app must import dxgi.dll, the name the standalone is installed under.
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 77;
  ComPtr<ID3D12Device> device;
  if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
    std::puts("no D3D12 device");
    return 77;
  }
  ComPtr<IUnknown> raw;
  const bool wrapped = SUCCEEDED(device->QueryInterface(kUnwrapped, &raw)) && raw != nullptr;
  std::printf("wrapped %d\n", wrapped);
  for (const auto& [name, id] : kInterfaces) {
    ComPtr<IUnknown> from_raw;
    const HRESULT raw_result = wrapped ? raw->QueryInterface(id, &from_raw) : E_FAIL;
    IUnknown* given = reinterpret_cast<IUnknown*>(1);  // a refusal must clear it
    const HRESULT result = device->QueryInterface(id, reinterpret_cast<void**>(&given));
    std::printf("device%s raw 0x%08lx wrapper 0x%08lx %s\n", name, static_cast<unsigned long>(raw_result),
                static_cast<unsigned long>(result),
                given == nullptr ? "null" : given == static_cast<IUnknown*>(device.Get()) ? "same" : "other");
    if (SUCCEEDED(result) && given != nullptr) given->Release();
  }
  std::puts("done");
  return 0;
}
