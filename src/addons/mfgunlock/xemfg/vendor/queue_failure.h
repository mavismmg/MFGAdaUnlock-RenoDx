#pragma once
#include <cstdint>

namespace sdk_pacing
{
// Written under the queue's existing mutex. Each queue belongs to a single
// immutable generation. Fence removal and the watchdog do not return HRESULTs.
enum class QueueOperation
{
    eNone, eReadyRemoved, eReadyEvent, eGateSignal, eWatchdog, eReadySignal, eGateWait, eRelease
};
constexpr const char* OperationName(QueueOperation where) noexcept
{
    switch (where)
    {
    case QueueOperation::eReadyRemoved: return "ready_fence_removed";
    case QueueOperation::eReadyEvent: return "ready_event";
    case QueueOperation::eGateSignal: return "gate_signal";
    case QueueOperation::eWatchdog: return "watchdog";
    case QueueOperation::eReadySignal: return "producer_ready_signal";
    case QueueOperation::eGateWait: return "producer_gate_wait";
    case QueueOperation::eRelease: return "release_signal";
    default: return "none";
    }
}
struct QueueFailure
{
    QueueOperation operation{};
    uint64_t fence{};
    int32_t result{};
    bool HasResult() const noexcept
    {
        return operation != QueueOperation::eNone && operation != QueueOperation::eReadyRemoved
            && operation != QueueOperation::eWatchdog;
    }
    bool Record(QueueFailure event) noexcept
    {
        if (operation != QueueOperation::eNone || event.operation == QueueOperation::eNone) return false;
        *this = event;
        return true;
    }
};

// The signal and wait enqueue distinct operations. A failed ready signal
// must never be followed by a gate Wait, even on a cancellation path.
template<class Signal, class Wait>
QueueFailure SubmitGate(uint64_t value, Signal signal, Wait wait) noexcept
{
    const int32_t ready = signal();
    if (ready < 0) return {QueueOperation::eReadySignal, value, ready};
    const int32_t gate = wait();
    if (gate < 0) return {QueueOperation::eGateWait, value, gate};
    return {};
}
}
