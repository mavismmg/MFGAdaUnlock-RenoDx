// SPDX-License-Identifier: MIT
// 32-bit prototype, stage 0: counts, on the screen itself, the different images the prototype's window shows (desktop
// duplication, that window's client area alone), so frames are not only what Streamline says.
//   watch64.exe <seconds>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <vector>
using Microsoft::WRL::ComPtr;
int main(int argc, char** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const double seconds = argc > 1 ? atof(argv[1]) : 4;
  const HWND window = FindWindowW(L"mfgunlock-proto32-game", nullptr); if (!window) { puts("no window"); return 1; }
  if (argc > 2) SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); Sleep(200);   // nothing else in what is counted
  RECT r{}; POINT p{}; GetClientRect(window, &r); ClientToScreen(window, &p);
  ComPtr<IDXGIFactory1> factory; CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  ComPtr<IDXGIAdapter1> adapter; ComPtr<IDXGIOutput> output; DXGI_OUTPUT_DESC desc{};
  const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  for (UINT a = 0; !output && factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; ++a)
    for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == S_OK; ++o) { output->GetDesc(&desc); if (desc.Monitor == monitor) break; output.Reset(); }
  if (!output) { puts("no output"); return 1; }
  MONITORINFOEXW info{}; info.cbSize = sizeof(info); GetMonitorInfoW(monitor, &info); DEVMODEW mode{}; mode.dmSize = sizeof(mode); EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
  ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
  if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context))) return 1;
  ComPtr<IDXGIOutput1> one; output.As(&one); ComPtr<IDXGIOutputDuplication> duplicate;
  if (const HRESULT hr = one->DuplicateOutput(device.Get(), &duplicate); FAILED(hr)) { printf("DuplicateOutput 0x%08X\n", unsigned(hr)); return 1; }
  // One row, through the middle of the first (red) box's path: its left edge gives the box's place.
  const LONG y0 = p.y - desc.DesktopCoordinates.top, x0 = p.x - desc.DesktopCoordinates.left;
  ComPtr<ID3D11Texture2D> stage; DXGI_FORMAT format{};
  uint64_t last = 0; int updates = 0, different = 0, compositions = 0; std::vector<double> times, placed; std::vector<int> places; LARGE_INTEGER f, start, now; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&start);
  for (;;) {
    QueryPerformanceCounter(&now); if (double(now.QuadPart - start.QuadPart) / double(f.QuadPart) >= seconds) break;
    DXGI_OUTDUPL_FRAME_INFO frame{}; ComPtr<IDXGIResource> resource;
    const HRESULT hr = duplicate->AcquireNextFrame(100, &frame, &resource); if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue; if (FAILED(hr)) { printf("lost 0x%08X\n", unsigned(hr)); break; }
    if (frame.LastPresentTime.QuadPart) {
      ++updates; compositions += frame.AccumulatedFrames;
      ComPtr<ID3D11Texture2D> t; resource.As(&t); D3D11_TEXTURE2D_DESC d; t->GetDesc(&d);
      if (!stage) { format = d.Format; d.Width = UINT(r.right); d.Height = UINT(r.bottom); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = d.MiscFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MipLevels = 1; if (FAILED(device->CreateTexture2D(&d, nullptr, &stage))) return 1; }
      const D3D11_BOX box{UINT(x0), UINT(y0), 0, UINT(x0 + r.right), UINT(y0 + r.bottom), 1}; context->CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, t.Get(), 0, &box);
      D3D11_MAPPED_SUBRESOURCE m{}; context->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m); uint64_t hash = 1469598103934665603ull; const size_t texel = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
      for (LONG y = 0; y < r.bottom; y += 4) { auto* row = reinterpret_cast<const uint64_t*>(static_cast<const char*>(m.pData) + size_t(y) * m.RowPitch); for (size_t i = 0; i < size_t(r.right) * texel / 8; ++i) hash = (hash ^ row[i]) * 1099511628211ull; }
      int place = -1;
      if (texel == 4) for (LONG y = 0; y < r.bottom / 3 && place < 0; y += 8) { auto* row = reinterpret_cast<const uint8_t*>(static_cast<const char*>(m.pData) + size_t(y) * m.RowPitch);
        for (LONG x = 0; x < r.right; ++x) if (row[x * 4 + 2] > 200 && row[x * 4 + 1] < 110 && row[x * 4] < 110) { place = int(x); break; } }
      if (place >= 0) { places.push_back(place); placed.push_back(double(frame.LastPresentTime.QuadPart) * 1000 / double(f.QuadPart)); }
      context->Unmap(stage.Get(), 0); if (hash != last) { ++different; last = hash; times.push_back(double(frame.LastPresentTime.QuadPart) * 1000 / double(f.QuadPart)); }
    }
    duplicate->ReleaseFrame();
  }
  SetWindowPos(window, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  int moves = 0; for (size_t i = 1; i < places.size(); ++i) moves += places[i] != places[i - 1];
  printf("format %d, the red box seen in %zu updates, moved %.1f times a second:", int(format), places.size(), moves / seconds);
  for (size_t i = places.size() / 2, n = 0; i < places.size() && n < 24; ++i, ++n) printf(" %d@%.0f", places[i], placed[i] - placed[places.size() / 2]);
  puts("");
  std::vector<double> gaps; for (size_t i = 1; i < times.size(); ++i) gaps.push_back(times[i] - times[i - 1]); std::sort(gaps.begin(), gaps.end());
  const auto at = [&](double q) { return gaps.empty() ? 0 : gaps[size_t(double(gaps.size() - 1) * q)]; };
  printf("screen %lu Hz: %.1f different images a second (%.1f updates); between two: p50 %.2f ms, p95 %.2f, p99 %.2f\n", mode.dmDisplayFrequency, different / seconds, updates / seconds, at(0.5), at(0.95), at(0.99));
}
