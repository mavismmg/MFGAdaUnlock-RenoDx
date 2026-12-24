// SPDX-License-Identifier: MIT
// A 32-bit DirectX 9 game for tests: a textured floor and boxes, a camera that moves. With DXVK's d3d9.dll beside it.
//   dx9_app.exe [--seconds 15] [--fps 60] [--size 1280x720] [--resize | --resizes N] [--off] [--kill-helper N]
//              [--hud] [--still] [--at 80,60]     an interface over the scene's own depth; a camera that stands; the window's place
#include <windows.h>
#include <d3d9.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <vector>
namespace {
struct Vertex { float x, y, z, u, v; };
bool gQuit = false;
LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM p, LPARAM l) { if (m == WM_CLOSE) { gQuit = true; return 0; } return DefWindowProcW(w, m, p, l); }
double Now() { static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }(); LARGE_INTEGER v; QueryPerformanceCounter(&v); return double(v.QuadPart) / double(f.QuadPart); }
D3DMATRIX Look(float x, float z, float yaw) {
  const float c = std::cos(yaw), s = std::sin(yaw), y = 1.6f;
  D3DMATRIX m{}; m._11 = c; m._31 = -s; m._22 = 1; m._13 = s; m._33 = c; m._44 = 1;
  m._41 = -(x * c - z * s); m._42 = -y; m._43 = -(x * s + z * c); return m;
}
D3DMATRIX Lens(float aspect) {
  const float n = 0.1f, f = 200.0f, h = 1.0f / std::tan(0.5f); D3DMATRIX m{};
  m._11 = h / aspect; m._22 = h; m._33 = f / (f - n); m._34 = 1; m._43 = -n * f / (f - n); return m;
}
void Box(std::vector<Vertex>& out, float x, float z, float size, float height) {
  const float a = x - size, b = x + size, c = z - size, d = z + size;
  const auto quad = [&](Vertex p, Vertex q, Vertex r, Vertex s) { for (const Vertex& v : {p, q, r, p, r, s}) out.push_back(v); };
  quad({a, 0, c, 0, 1}, {a, height, c, 0, 0}, {b, height, c, 1, 0}, {b, 0, c, 1, 1});
  quad({b, 0, d, 0, 1}, {b, height, d, 0, 0}, {a, height, d, 1, 0}, {a, 0, d, 1, 1});
  quad({a, 0, d, 0, 1}, {a, height, d, 0, 0}, {a, height, c, 1, 0}, {a, 0, c, 1, 1});
  quad({b, 0, c, 0, 1}, {b, height, c, 0, 0}, {b, height, d, 1, 0}, {b, 0, d, 1, 1});
}
DWORD FreeMegabytes() { MEMORYSTATUSEX m{sizeof(m)}; GlobalMemoryStatusEx(&m); return DWORD(m.ullAvailVirtual >> 20); }
void KillHelper() {
  const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32W one{sizeof(one)};
  for (BOOL more = Process32FirstW(all, &one); more; more = Process32NextW(all, &one))
    if (one.th32ParentProcessID == GetCurrentProcessId() && !_wcsicmp(one.szExeFile, L"MFGUnlockHelper64.exe")) {
      const HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, one.th32ProcessID); TerminateProcess(p, 9); CloseHandle(p); puts("dx9_app: helper killed");
    }
  CloseHandle(all);
}
}
int main(int argc, char** argv) {
  int left = 80, top = 60; bool hud = false, still = false;
  double seconds = 15, fps = 60, kill = 0; bool resize = false, off = false; int many = 0; int width = 1280, height = 720;
  for (int i = 1; i < argc; ++i) {
    const auto is = [&](const char* name) { return !strcmp(argv[i], name); };
    if (is("--seconds")) seconds = atof(argv[++i]); else if (is("--fps")) fps = atof(argv[++i]); else if (is("--size")) sscanf_s(argv[++i], "%dx%d", &width, &height);
    else if (is("--resize")) resize = true; else if (is("--resizes")) many = atoi(argv[++i]); else if (is("--off")) off = true; else if (is("--hud")) hud = true; else if (is("--still")) still = true; else if (is("--at")) sscanf_s(argv[++i], "%d,%d", &left, &top); else if (is("--kill-helper")) kill = atof(argv[++i]);
  }
  setvbuf(stdout, nullptr, _IONBF, 0);
  SetProcessDPIAware();
  if (!off) {
    const HMODULE mod = LoadLibraryW(L"MFGUnlock32.dll");
    const auto start = mod ? reinterpret_cast<int(WINAPI*)()>(GetProcAddress(mod, "MFGUnlock32Start")) : nullptr;
    const auto plain = mod && !start ? reinterpret_cast<int(WINAPI*)()>(GetProcAddress(mod, "_MFGUnlock32Start@0")) : start;
    printf("dx9_app: MFG Unlock %s\n", plain && plain() ? "started" : "not started");
  }
  WNDCLASSW c{}; c.lpfnWndProc = Proc; c.hInstance = GetModuleHandleW(nullptr); c.lpszClassName = L"dx9_app"; c.hCursor = LoadCursor(nullptr, IDC_ARROW); RegisterClassW(&c);
  RECT r{0, 0, width, height}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  const HWND window = CreateWindowW(c.lpszClassName, L"dx9_app", WS_OVERLAPPEDWINDOW | WS_VISIBLE, left, top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, c.hInstance, nullptr);
  SetForegroundWindow(window);
  const HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
  const auto make = reinterpret_cast<IDirect3D9*(WINAPI*)(UINT)>(GetProcAddress(d3d9, "Direct3DCreate9"));
  IDirect3D9* api = make(D3D_SDK_VERSION); IDirect3DDevice9* device = nullptr;
  D3DPRESENT_PARAMETERS p{}; p.Windowed = TRUE; p.SwapEffect = D3DSWAPEFFECT_DISCARD; p.BackBufferFormat = D3DFMT_X8R8G8B8; p.BackBufferWidth = width; p.BackBufferHeight = height;
  p.hDeviceWindow = window; p.EnableAutoDepthStencil = TRUE; p.AutoDepthStencilFormat = D3DFMT_D24S8; p.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  if (!api || FAILED(api->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &p, &device))) { puts("dx9_app: no device"); return 1; }
  IDirect3DTexture9* texture = nullptr; device->CreateTexture(256, 256, 0, D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr);
  D3DLOCKED_RECT lock; texture->LockRect(0, &lock, nullptr, 0); srand(7);
  for (int y = 0; y < 256; ++y) for (int x = 0; x < 256; ++x) {
    const int tile = ((x >> 5) ^ (y >> 5)) & 1, grain = rand() % 60;
    static_cast<DWORD*>(lock.pBits)[y * (lock.Pitch / 4) + x] = D3DCOLOR_XRGB((tile ? 150 : 60) + grain, 70 + grain + (x >> 2), 60 + grain + (y >> 2));
  }
  texture->UnlockRect(0);
  std::vector<Vertex> scene;
  for (const Vertex& v : {Vertex{-90, 0, -20, 0, 0}, Vertex{-90, 0, 160, 0, 90}, Vertex{90, 0, 160, 90, 90}, Vertex{-90, 0, -20, 0, 0}, Vertex{90, 0, 160, 90, 90}, Vertex{90, 0, -20, 90, 0}}) scene.push_back(v);
  for (int i = 0; i < 60; ++i) Box(scene, float(i % 10) * 9 - 40, float(i / 10) * 11 + 6, 1.2f + float(i % 3) * 0.5f, 2.0f + float(i % 4));
  const double begin = Now(); double next = begin, second = begin, worst = 0, last = begin; unsigned frames = 0, total = 0; int step = 0; const DWORD memory = FreeMegabytes(); bool killed = false;
  while (!gQuit && Now() - begin < seconds) {
    for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) { TranslateMessage(&m); DispatchMessageW(&m); }
    const double t = Now() - begin, where = still ? 2 : t;
    if (many ? t > 6 + step * 1.4 && step < many : resize && t > seconds * 0.6 + step * 1.5 && step < 3) {
      static constexpr int sizes[3][2] = {{1600, 900}, {960, 540}, {1280, 720}};
      p.BackBufferWidth = width = sizes[step % 3][0]; p.BackBufferHeight = height = sizes[step % 3][1]; ++step;
      RECT s{0, 0, width, height}; AdjustWindowRect(&s, WS_OVERLAPPEDWINDOW, FALSE); SetWindowPos(window, nullptr, 0, 0, s.right - s.left, s.bottom - s.top, SWP_NOMOVE | SWP_NOZORDER);
      const HRESULT hr = device->Reset(&p); printf("dx9_app: resized to %dx%d 0x%08lX\n", width, height, hr); if (FAILED(hr)) return 1;
    }
    if (kill && !killed && t > kill) { killed = true; KillHelper(); }
    const D3DMATRIX view = Look(float(std::sin(where * 0.7) * 6), float(20 - 20 * std::cos(where * 0.075)), float(std::sin(where * 0.5) * 0.3)), lens = Lens(float(width) / float(height));
    device->SetTransform(D3DTS_VIEW, &view); device->SetTransform(D3DTS_PROJECTION, &lens);
    device->SetRenderState(D3DRS_LIGHTING, FALSE); device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE); device->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    device->SetTexture(0, texture); device->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1); device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(120, 160, 210), 1.0f, 0);
    device->BeginScene();
    for (size_t i = 0; i < scene.size(); i += 24) device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT((std::min)(scene.size() - i, size_t(24)) / 3), &scene[i], sizeof(Vertex));
    if (hud) {  // as most games of the time: the depth stays bound and is not tested. Bars of one pixel, and thin ones.
      struct Flat { float x, y, z, w; DWORD colour; };
      std::vector<Flat> bars;
      const auto bar = [&](float x, float y, float w, float h, DWORD colour) {
        const float a = x - 0.5f, b = y - 0.5f, c = a + w, d = b + h;
        for (const Flat& v : {Flat{a, b, 0, 1, colour}, Flat{c, b, 0, 1, colour}, Flat{c, d, 0, 1, colour}, Flat{a, b, 0, 1, colour}, Flat{c, d, 0, 1, colour}, Flat{a, d, 0, 1, colour}}) bars.push_back(v);
      };
      bar(20, 20, 200, 80, 0xFF101010);
      for (int i = 0; i < 40; ++i) bar(float(30 + i * 2), 30, 1, 60, 0xFFFFFFFF);
      for (int i = 0; i < 20; ++i) bar(120, float(30 + i * 3), 90, 1, 0xFFFFD040);
      device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE); device->SetTexture(0, nullptr); device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT(bars.size() / 3), bars.data(), sizeof(Flat));
    }
    device->EndScene();
    const HRESULT shown = device->Present(nullptr, nullptr, nullptr, nullptr);
    if (FAILED(shown)) { printf("dx9_app: present 0x%08lX\n", shown); return 1; }
    ++frames; ++total;
    const double now = Now(); worst = (std::max)(worst, now - last); last = now;
    if (now - second >= 1) { printf("dx9_app: %.2f fps=%.1f gap=%.1f free=%luMB\n", now - begin, frames / (now - second), worst * 1000, FreeMegabytes()); frames = 0; worst = 0; second = now; }
    next += 1 / fps; if (next < now - 0.1) next = now;
    while (Now() < next) Sleep(Now() + 0.002 < next ? 1 : 0);
  }
  printf("dx9_app: frames %u, address space %lu -> %lu MB\n", total, memory, FreeMegabytes());
  texture->Release(); device->Release(); api->Release(); DestroyWindow(window);
  puts("dx9_app: end");
  return 0;
}
