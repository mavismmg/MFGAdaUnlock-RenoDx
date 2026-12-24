// SPDX-License-Identifier: MIT
// 32-bit games: the keyboard and the mouse for the panel (input32.h). What is kept from the game while the panel is open
// is what ReShade (BSD-3-Clause, crosire) keeps from a game in its own process: messages, key states, the cursor, raw
// input and DirectInput 8.
#include "input32.h"
#include "scene_feed/bridge_back.h"
#include "single_module.h"

#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <windowsx.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace scene_feed::game32::input
{
namespace
{
std::mutex gMutex;                      // the queue and the window
std::vector<Input> gQueue;
HWND gWindow = nullptr;
HHOOK gHook = nullptr;
DWORD gThread = 0;
std::atomic<uint32_t> gBlocked{0};
std::atomic<LONG> gCursor[2]{};         // where the game believes the cursor to be
std::mutex gClipMutex;
RECT gClip{};                           // the game's, given back when the panel closes
bool Blocks(uint32_t bit) noexcept { return (gBlocked.load(std::memory_order_acquire) & bit) != 0; }
bool KeyBlocked(int key) noexcept { return Blocks((key & 0xF8) != 0 ? eKeyboard : eMouse); }
bool Set(const RECT& rect) noexcept { return rect.right > rect.left && rect.bottom > rect.top; }

decltype(&GetAsyncKeyState) realGetAsyncKeyState = &GetAsyncKeyState;
decltype(&GetKeyState) realGetKeyState = &GetKeyState;
decltype(&GetKeyboardState) realGetKeyboardState = &GetKeyboardState;
decltype(&GetCursorPos) realGetCursorPos = &GetCursorPos;
decltype(&SetCursorPos) realSetCursorPos = &SetCursorPos;
decltype(&GetPhysicalCursorPos) realGetPhysicalCursorPos = &GetPhysicalCursorPos;
decltype(&SetPhysicalCursorPos) realSetPhysicalCursorPos = &SetPhysicalCursorPos;
decltype(&ClipCursor) realClipCursor = &ClipCursor;
decltype(&GetRawInputBuffer) realGetRawInputBuffer = &GetRawInputBuffer;

SHORT WINAPI HookGetAsyncKeyState(int key) { return KeyBlocked(key) ? SHORT(0) : realGetAsyncKeyState(key); }
SHORT WINAPI HookGetKeyState(int key) { return KeyBlocked(key) ? SHORT(0) : realGetKeyState(key); }
BOOL WINAPI HookGetKeyboardState(PBYTE state)
{
    const BOOL result = realGetKeyboardState(state);
    if (result && state) {
        if (Blocks(eMouse)) std::fill_n(state, 7, BYTE(0));
        if (Blocks(eKeyboard)) std::fill_n(state + 7, 256 - 7, BYTE(0));
    }
    return result;
}
BOOL WINAPI HookGetCursorPos(LPPOINT point)
{
    if (point && Blocks(eMouse)) { *point = {gCursor[0].load(), gCursor[1].load()}; return TRUE; }
    const BOOL result = realGetCursorPos(point);
    if (result && point) { gCursor[0] = point->x; gCursor[1] = point->y; }
    return result;
}
BOOL WINAPI HookSetCursorPos(int x, int y)
{
    gCursor[0] = x;
    gCursor[1] = y;
    return Blocks(eWarp) ? TRUE : realSetCursorPos(x, y);
}
BOOL WINAPI HookGetPhysicalCursorPos(LPPOINT point)
{
    if (point && Blocks(eMouse)) { *point = {gCursor[0].load(), gCursor[1].load()}; return TRUE; }
    return realGetPhysicalCursorPos(point);
}
BOOL WINAPI HookSetPhysicalCursorPos(int x, int y)
{
    if (!Blocks(eWarp)) return realSetPhysicalCursorPos(x, y);
    gCursor[0] = x;
    gCursor[1] = y;
    return TRUE;
}
BOOL WINAPI HookClipCursor(const RECT* rect)
{
    std::lock_guard lock(gClipMutex);
    gClip = rect ? *rect : RECT{};
    return realClipCursor(Blocks(eMouse | eWarp) ? nullptr : rect);
}
UINT WINAPI HookGetRawInputBuffer(PRAWINPUT data, PUINT bytes, UINT header)
{
    const UINT count = realGetRawInputBuffer(data, bytes, header);
    if (count == UINT(-1) || !data || !Blocks(eMouse | eKeyboard)) return count;
    // A 32-bit process in 64-bit Windows gets the blocks aligned to 8 bytes.
    auto* at = reinterpret_cast<BYTE*>(data);
    for (UINT i = 0; i < count; ++i) {
        auto* const one = reinterpret_cast<RAWINPUT*>(at);
        const DWORD size = one->header.dwSize;
        if (size < sizeof(RAWINPUTHEADER)) break;
        if ((one->header.dwType == RIM_TYPEMOUSE && Blocks(eMouse)) || (one->header.dwType == RIM_TYPEKEYBOARD && Blocks(eKeyboard))) {
            one->header.hDevice = nullptr;
            one->header.wParam = RIM_INPUTSINK;
            std::fill(at + sizeof(RAWINPUTHEADER), at + size, BYTE(0));
        }
        at += (size + 7) & ~DWORD(7);
    }
    return count;
}

// ---------------------------------------------------------------- DirectInput 8
// The ANSI and the Unicode device may have their functions apart.
using StateFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPVOID);
using PlainFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*);
using DataFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
StateFn realState[2]{};
DataFn realData[2]{};
PlainFn realAcquire[2]{}, realPoll[2]{};
bool IsMouse(IDirectInputDevice8W* device) noexcept
{
    DIDEVCAPS caps{sizeof(caps)};
    return SUCCEEDED(device->GetCapabilities(&caps)) && LOBYTE(caps.dwDevType) == DI8DEVTYPE_MOUSE;
}
// A game may hold the mouse for itself (DISCL_EXCLUSIVE: Grand Theft Auto IV). Windows then moves no cursor and sends no
// mouse messages, so the panel would have neither: the device is let go of while the panel is open. Called where the
// game reads it, on the game's own thread.
std::mutex gLooseMutex;
std::vector<IDirectInputDevice8W*> gLoose;
std::atomic<uint32_t> gLooseCount{0};
bool Loosen(IDirectInputDevice8W* device) noexcept
{
    if (!Blocks(eMouse) || !IsMouse(device)) return false;
    {
        std::lock_guard lock(gLooseMutex);
        if (std::find(gLoose.begin(), gLoose.end(), device) != gLoose.end()) return true;
        try { gLoose.push_back(device); } catch (...) { return true; }
        gLooseCount = uint32_t(gLoose.size());
    }
    const HRESULT hr = device->Unacquire();     // not under the lock: DirectInput calls its own functions, these hooks included
    static std::atomic<uint32_t> said{0};
    if (said++ < 8) bridge::Log(L"the panel is open: the game's mouse device is let go of (0x%08X)", unsigned(hr));
    return true;
}
template<int N> HRESULT TakeBack(IDirectInputDevice8W* device) noexcept
{
    if (!gLooseCount.load(std::memory_order_acquire)) return DI_OK;
    {
        std::lock_guard lock(gLooseMutex);
        const auto at = std::find(gLoose.begin(), gLoose.end(), device);
        if (at == gLoose.end()) return DI_OK;
        gLoose.erase(at);
        gLooseCount = uint32_t(gLoose.size());
    }
    return realAcquire[N](device);  // fails where the game is not in front: it asks again, as after Alt+Tab
}
template<int N> HRESULT STDMETHODCALLTYPE HookAcquire(IDirectInputDevice8W* device)
{
    if (Loosen(device)) return DI_OK;
    const HRESULT hr = TakeBack<N>(device);
    return FAILED(hr) ? hr : realAcquire[N](device);
}
template<int N> HRESULT STDMETHODCALLTYPE HookPoll(IDirectInputDevice8W* device)
{
    if (Loosen(device)) return DI_OK;
    const HRESULT hr = TakeBack<N>(device);
    return FAILED(hr) ? hr : realPoll[N](device);
}
bool DeviceBlocked(IDirectInputDevice8W* device) noexcept
{
    if (!Blocks(eMouse | eKeyboard)) return false;
    DIDEVCAPS caps{sizeof(caps)};
    if (FAILED(device->GetCapabilities(&caps))) return false;
    const BYTE type = LOBYTE(caps.dwDevType);
    return type == DI8DEVTYPE_MOUSE ? Blocks(eMouse) : type == DI8DEVTYPE_KEYBOARD && Blocks(eKeyboard);
}
template<int N> HRESULT STDMETHODCALLTYPE HookState(IDirectInputDevice8W* device, DWORD size, LPVOID data)
{
    if (Loosen(device)) {
        if (data) std::fill_n(static_cast<BYTE*>(data), size, BYTE(0));
        return DI_OK;
    }
    if (const HRESULT back = TakeBack<N>(device); FAILED(back)) return back;
    const HRESULT hr = realState[N](device, size, data);
    if (SUCCEEDED(hr) && data && DeviceBlocked(device)) std::fill_n(static_cast<BYTE*>(data), size, BYTE(0));
    return hr;
}
template<int N> HRESULT STDMETHODCALLTYPE HookData(IDirectInputDevice8W* device, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD count, DWORD flags)
{
    if (Loosen(device)) {
        if (count) *count = 0;
        return DI_OK;
    }
    if (const HRESULT back = TakeBack<N>(device); FAILED(back)) return back;
    const HRESULT hr = realData[N](device, size, data, count, flags);
    if (SUCCEEDED(hr) && count && DeviceBlocked(device)) *count = 0;
    return hr;
}
bool Hook(void* target, void* detour, void** original) noexcept
{
    return MH_CreateHook(target, detour, original) == MH_OK && MH_EnableHook(target) == MH_OK;
}
void HookDirectInput() noexcept
{
    static bool done = false;
    const HMODULE module = done ? nullptr : GetModuleHandleW(L"dinput8.dll");
    const auto create = module ? reinterpret_cast<decltype(&DirectInput8Create)>(GetProcAddress(module, "DirectInput8Create")) : nullptr;
    if (!create) return;
    done = true;
    static constexpr GUID kKeyboard{0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};   // GUID_SysKeyboard
    static constexpr IID kInterface[] = {{0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}},  // IDirectInput8W
        {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}}};                                  // IDirectInput8A
    static void* const states[] = {reinterpret_cast<void*>(&HookState<0>), reinterpret_cast<void*>(&HookState<1>)};
    static void* const datas[] = {reinterpret_cast<void*>(&HookData<0>), reinterpret_cast<void*>(&HookData<1>)};
    static void* const acquires[] = {reinterpret_cast<void*>(&HookAcquire<0>), reinterpret_cast<void*>(&HookAcquire<1>)};
    static void* const polls[] = {reinterpret_cast<void*>(&HookPoll<0>), reinterpret_cast<void*>(&HookPoll<1>)};
    int hooked = 0;
    for (int i = 0; i < 2; ++i) {
        IDirectInput8W* input = nullptr;        // the two interfaces have the same layout
        IDirectInputDevice8W* device = nullptr;
        if (SUCCEEDED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, kInterface[i], reinterpret_cast<void**>(&input), nullptr)) && input) {
            if (SUCCEEDED(input->CreateDevice(kKeyboard, &device, nullptr)) && device) {
                void** const table = *reinterpret_cast<void***>(device);
                // Acquire first: the others give a device back with it.
                if (Hook(table[7], acquires[i], reinterpret_cast<void**>(&realAcquire[i]))) ++hooked;
                else realAcquire[i] = realAcquire[0];
                hooked += Hook(table[25], polls[i], reinterpret_cast<void**>(&realPoll[i]));
                hooked += Hook(table[9], states[i], reinterpret_cast<void**>(&realState[i]));
                hooked += Hook(table[10], datas[i], reinterpret_cast<void**>(&realData[i]));
                device->Release();
            }
            input->Release();
        }
    }
    bridge::Log(L"DirectInput 8 is kept from the game while the panel is open: %d functions", hooked);
}

// ---------------------------------------------------------------- messages
// With gMutex held.
void Push(UINT message, WPARAM first, const POINT& at, DWORD time) noexcept
{
    RECT client{};
    POINT point = at;
    if (!GetClientRect(gWindow, &client) || client.right <= 0 || client.bottom <= 0 || !ScreenToClient(gWindow, &point)) return;
    Input event{};
    event.message = message;
    event.first = uint32_t(first);
    // In parts of the window: the two processes may see it in different units.
    event.x = int32_t(int64_t(point.x) * kInputScale / client.right);
    event.y = int32_t(int64_t(point.y) * kInputScale / client.bottom);
    event.time = time;
    try {
        if (message == WM_MOUSEMOVE && !gQueue.empty() && gQueue.back().message == WM_MOUSEMOVE) { gQueue.back() = event; return; }
        if (gQueue.size() < 512) gQueue.push_back(event);
    } catch (...) {}
}
// Whether the game turned the ordinary messages of its mouse (2) or keyboard (6) off.
bool WithoutMessages(USHORT usage) noexcept
{
    RAWINPUTDEVICE devices[16];
    UINT count = UINT(std::size(devices));
    const UINT got = GetRegisteredRawInputDevices(devices, &count, sizeof(devices[0]));
    if (got == UINT(-1)) return false;
    for (UINT i = 0; i < got; ++i)
        if (devices[i].usUsagePage == 1 && devices[i].usUsage == usage) return (devices[i].dwFlags & RIDEV_NOLEGACY) != 0;
    return false;
}
bool gHeld[256]{};      // keys whose press the game was not shown
// With gMutex held. True: the game may not have it.
bool OnRaw(const MSG& message) noexcept
{
    RAWINPUT raw{};
    UINT size = sizeof(raw);
    if (GET_RAWINPUT_CODE_WPARAM(message.wParam) != RIM_INPUT
        || GetRawInputData(reinterpret_cast<HRAWINPUT>(message.lParam), RID_INPUT, &raw, &size, sizeof(raw.header)) == UINT(-1)) return false;
    if (raw.header.dwType == RIM_TYPEMOUSE) {
        if (WithoutMessages(2)) {
            const USHORT flags = raw.data.mouse.usButtonFlags;
            const auto push = [&](USHORT flag, UINT kind, WPARAM first) { if (flags & flag) Push(kind, first, message.pt, message.time); };
            Push(WM_MOUSEMOVE, 0, message.pt, message.time);
            push(RI_MOUSE_LEFT_BUTTON_DOWN, WM_LBUTTONDOWN, 0);
            push(RI_MOUSE_LEFT_BUTTON_UP, WM_LBUTTONUP, 0);
            push(RI_MOUSE_RIGHT_BUTTON_DOWN, WM_RBUTTONDOWN, 0);
            push(RI_MOUSE_RIGHT_BUTTON_UP, WM_RBUTTONUP, 0);
            push(RI_MOUSE_MIDDLE_BUTTON_DOWN, WM_MBUTTONDOWN, 0);
            push(RI_MOUSE_MIDDLE_BUTTON_UP, WM_MBUTTONUP, 0);
            push(RI_MOUSE_WHEEL, WM_MOUSEWHEEL, MAKEWPARAM(0, raw.data.mouse.usButtonData));
        }
        return Blocks(eMouse);
    }
    if (raw.header.dwType != RIM_TYPEKEYBOARD) return false;
    const USHORT key = raw.data.keyboard.VKey;
    if (!key || key >= 255) return Blocks(eKeyboard);
    const bool up = (raw.data.keyboard.Flags & RI_KEY_BREAK) != 0;
    if (WithoutMessages(6)) {
        Push(up ? WM_KEYUP : WM_KEYDOWN, key, message.pt, message.time);
        BYTE keys[256]{};
        WCHAR text[3]{};
        for (const int one : {VK_SHIFT, VK_CONTROL, VK_MENU}) keys[one] = BYTE((realGetAsyncKeyState(one) >> 8) & 0x80);
        keys[VK_CAPITAL] = BYTE(realGetKeyState(VK_CAPITAL) & 1);
        const int count = up ? 0 : ToUnicode(key, raw.data.keyboard.MakeCode, keys, text, 2, 4);    // 4: the keyboard's state stays
        for (int i = 0; i < count; ++i) Push(WM_CHAR, text[i], message.pt, message.time);
        const bool hidden = Blocks(eKeyboard) && (!up || gHeld[key]);
        gHeld[key] = !up && hidden;
        return hidden;
    }
    // The ordinary message comes too, and keeps gHeld: a release is hidden where its press was.
    return Blocks(eKeyboard) && (!up || gHeld[key]);
}
LRESULT CALLBACK OnMessage(int code, WPARAM removed, LPARAM pointer)
{
    auto* const message = reinterpret_cast<MSG*>(pointer);
    if (code == HC_ACTION && removed == PM_REMOVE && message && message->hwnd) {
        const UINT kind = message->message;
        const bool mouse = kind >= WM_MOUSEFIRST && kind <= WM_MOUSELAST, keyboard = kind >= WM_KEYFIRST && kind <= WM_KEYLAST;
        bool hide = false;
        if (mouse || keyboard || kind == WM_INPUT) {
            std::lock_guard lock(gMutex);
            if (kind == WM_INPUT) hide = OnRaw(*message);
            else if (GetAncestor(message->hwnd, GA_ROOT) == GetAncestor(gWindow, GA_ROOT)) {
                Push(kind, message->wParam, message->pt, message->time);
                hide = Blocks(mouse ? eMouse : eKeyboard);
                if ((kind == WM_KEYUP || kind == WM_SYSKEYUP) && message->wParam < 256) {
                    hide = hide && gHeld[message->wParam];
                    gHeld[message->wParam] = false;
                } else if ((kind == WM_KEYDOWN || kind == WM_SYSKEYDOWN) && message->wParam < 256) gHeld[message->wParam] = hide;
            }
        }
        if (hide) {
            if (keyboard) TranslateMessage(message);     // the panel's text fields want the characters
            message->message = WM_NULL;
        }
    }
    return CallNextHookEx(nullptr, code, removed, pointer);
}
}

void Watch(HWND window) noexcept
{
    static std::mutex mutex;
    std::lock_guard one(mutex);
    static const int hooked = [] {
        if (RECT now{}; GetClipCursor(&now)) {
            const RECT all{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
            if (!EqualRect(&now, &all)) gClip = now;
        }
        int done = 0;
#define MFG_HOOK(name) done += Hook(reinterpret_cast<void*>(&name), reinterpret_cast<void*>(&Hook##name), reinterpret_cast<void**>(&real##name));
        MFG_HOOK(GetAsyncKeyState)
        MFG_HOOK(GetKeyState)
        MFG_HOOK(GetKeyboardState)
        MFG_HOOK(GetCursorPos)
        MFG_HOOK(SetCursorPos)
        MFG_HOOK(GetPhysicalCursorPos)
        MFG_HOOK(SetPhysicalCursorPos)
        MFG_HOOK(ClipCursor)
        MFG_HOOK(GetRawInputBuffer)
#undef MFG_HOOK
        return done;
    }();
    HookDirectInput();
    const DWORD thread = GetWindowThreadProcessId(window, nullptr);
    {
        std::lock_guard lock(gMutex);
        gWindow = window;
    }
    if (thread == gThread && gHook) return;
    if (gHook) UnhookWindowsHookEx(gHook);
    gThread = thread;
    gHook = SetWindowsHookExW(WH_GETMESSAGE, &OnMessage, nullptr, thread);
    bridge::Log(L"the panel's keyboard and mouse: window %p, messages %ls, %d of 9 functions", static_cast<void*>(window), gHook ? L"read" : L"not read", hooked);
}

uint32_t Take(Input (&events)[kInputs]) noexcept
{
    std::lock_guard lock(gMutex);
    const uint32_t count = uint32_t((std::min)(gQueue.size(), size_t(kInputs)));
    std::copy_n(gQueue.begin(), count, events);
    gQueue.erase(gQueue.begin(), gQueue.begin() + count);
    return count;
}

void Block(uint32_t bits) noexcept
{
    const uint32_t before = gBlocked.load(std::memory_order_acquire);
    if (before == bits) return;
    if (!(before & eMouse) && (bits & eMouse)) {
        POINT at{};
        if (realGetCursorPos(&at)) { gCursor[0] = at.x; gCursor[1] = at.y; }
    }
    gBlocked.store(bits, std::memory_order_release);
    std::lock_guard lock(gClipMutex);
    const bool free = (bits & (eMouse | eWarp)) != 0, was = (before & (eMouse | eWarp)) != 0;
    if (free && !was) realClipCursor(nullptr);
    else if (!free && was && Set(gClip) && GetForegroundWindow() == GetAncestor(gWindow, GA_ROOT)) realClipCursor(&gClip);
}
}
