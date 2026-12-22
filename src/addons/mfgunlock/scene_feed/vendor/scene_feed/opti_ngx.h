#pragma once
#include <atomic>
#include <cstdint>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct OptiUpscale;

namespace scene_feed::opti_ngx
{
// Only the public NGX exports on the plugin's identified OptiScaler image.
// Never start a second Streamline or call the game's NGX runtime directly.
inline thread_local bool inside = false;
inline std::atomic<bool> gameUpscaling{false};
inline void NoteGameUpscale() noexcept
{
    if (!inside) gameUpscaling.store(true, std::memory_order_release);
}
bool Available() noexcept;

// All state below is owned by the single feed under its mutex. The allocator's
// fence also protects the matching descriptor pair. Release only after drain.
constexpr uint32_t kSlots = 8;
struct Session;
Session* Open(ID3D12Device* device) noexcept;
bool Changing(const Session& session, const OptiUpscale& input) noexcept;
const char* Evaluate(Session& session, const OptiUpscale& input, uint32_t slot, uint32_t colorFormat) noexcept;
bool Release(Session& session) noexcept;
void Close(Session*& session) noexcept;
}
