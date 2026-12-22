#pragma once
#include <Windows.h>
#include <cstdint>

namespace d3d12_fence
{
// D3D12 reports a removed device as UINT64_MAX. Some owners also park an untracked list at
// this value. Neither case permits another recording or readback.
constexpr bool Reached(uint64_t completed, uint64_t target) noexcept
{
    return completed != UINT64_MAX && completed >= target;
}

// The caller serializes its waits and owns an auto-reset event. A notification left over from a
// timed-out wait may arrive at any point. Register once, keep the original deadline, and confirm
// completion on the fence even if the event woke us or the timeout raced the signal.
template<class Fence>
bool Wait(Fence* fence, uint64_t target, HANDLE event, DWORD milliseconds) noexcept
{
    if (!fence || target == UINT64_MAX) return false;
    uint64_t completed = fence->GetCompletedValue();
    if (Reached(completed, target)) return true;
    if (completed == UINT64_MAX || !event || !milliseconds) return false;
    const ULONGLONG start = GetTickCount64();
    if (FAILED(fence->SetEventOnCompletion(target, event))) return false;
    for (;;) {
        const ULONGLONG elapsed = GetTickCount64() - start;
        if (elapsed >= milliseconds) return Reached(fence->GetCompletedValue(), target);
        const DWORD result = WaitForSingleObject(event, milliseconds - DWORD(elapsed));
        completed = fence->GetCompletedValue();
        if (Reached(completed, target)) return true;
        if (completed == UINT64_MAX || result != WAIT_OBJECT_0) return false;
    }
}
}
