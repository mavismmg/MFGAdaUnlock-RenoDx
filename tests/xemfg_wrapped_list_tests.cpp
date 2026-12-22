// Vendored from dashdogy/MFG-Unlocker tests/xemfg_standalone/wrapped_list_tests.cpp at cf1e9ab (MIT, see
// src/addons/mfgunlock/xemfg/vendor/LICENSE.dashdogy.txt); only the include path is ours.
// CPU-only COM fixtures. No D3D device, graphics runtime or wrapper DLL is loaded.
#include "../src/addons/mfgunlock/xemfg/vendor/cuda/wrapped_list.h"
#include <cstdio>
#include <memory>
#include <initializer_list>

namespace
{
using Microsoft::WRL::ComPtr;
using namespace xefg_cuda::wrapped;
int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %d: %s\n", __LINE__, #x); ++failures; } } while (false)
constexpr GUID kReShadeBase = {0x7f2c9a11,0x3b4e,0x4d6a,{0x81,0x2f,0x5e,0x9c,0xd3,0x7a,0x1b,0x42}};

// Same COM ABI as a reset list with its own private table. Only IUnknown is called.
struct LocalList
{
    void** table = slots;
    ULONG refs = 1;
    bool typed = true;
    void* slots[36]{};

    static HRESULT STDMETHODCALLTYPE Query(LocalList* self, REFIID iid, void** result)
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && !(self->typed && iid == __uuidof(ID3D12GraphicsCommandList)))
            return E_NOINTERFACE;
        ++self->refs;
        *result = self;
        return S_OK;
    }
    static ULONG STDMETHODCALLTYPE Add(LocalList* self) { return ++self->refs; }
    static ULONG STDMETHODCALLTYPE Drop(LocalList* self) { return --self->refs; }
    LocalList()
    {
        slots[0] = reinterpret_cast<void*>(&Query);
        slots[1] = reinterpret_cast<void*>(&Add);
        slots[2] = reinterpret_cast<void*>(&Drop);
        slots[7] = slots[8] = slots[0];
    }
    IUnknown* Object() { return reinterpret_cast<IUnknown*>(this); }
};

struct Wrapper final : IUnknown
{
    IUnknown* inner{};
    GUID iid = kReShadeBase;
    ULONG refs = 1;
    HRESULT result = S_OK;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID query, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (query == __uuidof(IUnknown)) { *out = this; AddRef(); return S_OK; }
        if (query != iid) return E_NOINTERFACE;
        if (inner) inner->AddRef();
        *out = inner;
        return result;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    ID3D12GraphicsCommandList* List() { return reinterpret_cast<ID3D12GraphicsCommandList*>(this); }
};

void PublicBases()
{
    auto list = std::make_unique<LocalList>();
    const auto runtime = GetModuleHandleW(nullptr);
    const auto other = GetModuleHandleW(L"kernel32.dll");
    Wrapper outer, inner;
    outer.iid = single_overlay::native::kStreamlineBase;
    outer.inner = &inner;
    inner.inner = list->Object();
    ComPtr<ID3D12GraphicsCommandList> value;
    CHECK(!single_overlay::native::Unwrap(outer.List(), value) && !value);
    CHECK(!UnwrapList(reinterpret_cast<ID3D12GraphicsCommandList*>(list.get()), runtime, value));
    CHECK(!UnwrapList(outer.List(), nullptr, value) && !value);
    CHECK(!UnwrapList(outer.List(), other, value) && !value);
    CHECK(UnwrapList(outer.List(), runtime, value));
    CHECK(value.Get() == list->Object() && list->refs == 2);
    value.Reset();
    CHECK(list->refs == 1 && inner.refs == 1 && outer.refs == 1);
    // Neither a foreign GetDevice nor a data address in a callable slot is accepted.
    list->slots[7] = reinterpret_cast<void*>(GetProcAddress(other, "GetCurrentThreadId"));
    CHECK(!UnwrapList(inner.List(), runtime, value) && !value);
    list->slots[7] = list->slots[0];
    list->slots[8] = list.get();
    CHECK(!UnwrapList(inner.List(), runtime, value) && !value);
    list->slots[8] = list->slots[0];
    list->typed = false;
    CHECK(!UnwrapList(inner.List(), runtime, value) && !value);
    list->typed = true;
    inner.result = E_NOINTERFACE; // inconsistent non-null public base
    CHECK(!UnwrapList(inner.List(), runtime, value) && !value);
    inner.result = S_OK;
    inner.inner = nullptr;
    CHECK(!UnwrapList(outer.List(), runtime, value) && !value);
    inner.inner = &outer;
    CHECK(!UnwrapList(outer.List(), runtime, value) && !value);
    CHECK(list->refs == 1 && inner.refs == 1 && outer.refs == 1);
}

void CallerChain()
{
    DeviceWrappers chain;
    int first{}, second{}, unrelated{}, provider{};
    const auto range = [](int* p) {
        return DeviceWrappers::Range{reinterpret_cast<uintptr_t>(p), reinterpret_cast<uintptr_t>(p) + sizeof(*p)};
    };
    chain.images[chain.count++] = range(&first);
    chain.images[chain.count++] = range(&second);
    const auto accepts = [&](void* caller, std::initializer_list<void*> stack) {
        return chain.ProviderCaller(caller, std::span<void* const>(stack.begin(), stack.size()),
                                    [&](const void* frame) { return frame == &provider; });
    };
    CHECK(accepts(&first, {&unrelated, &first, &provider}));
    CHECK(accepts(&second, {&second, &second, &first, &provider}));
    CHECK(!accepts(&second, {&second, &unrelated, &first, &provider}));
    CHECK(!accepts(&first, {&first, &second, &provider}));
    CHECK(!accepts(&first, {&second, &provider}));
    CHECK(!accepts(&second, {&second, &first}));
    CHECK(!accepts(&unrelated, {&unrelated, &provider}));
}
}

int main()
{
    PublicBases();
    CallerChain();
    std::printf("XeMFG wrapped lists: %d failures\n", failures);
    return failures ? 1 : 0;
}
