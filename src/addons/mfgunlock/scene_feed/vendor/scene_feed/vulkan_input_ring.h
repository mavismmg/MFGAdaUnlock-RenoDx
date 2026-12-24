#pragma once
// SceneFeed live, the Vulkan front: the depth and motion vectors a Vulkan game hands its own upscaler, copied for the
// frame generator (V1.8.1).
//
// At the call the copies are recorded on the game's command buffer, before the upscaler's own work, into textures shared
// with the DirectX 12 half. Which present they belong to is read from the game's own submissions: a copy counts once the
// command buffer that carries it was submitted, and it is a present's when that submission is no later than the one that
// signals the semaphore the present waits for. So a game that already works on its next frame while it presents this one
// gets this one's inputs. Of several calls in one frame (a portrait, a second view) the largest is the scene.
//
// An observer's find (vulkan_observer.h) goes the same way in two steps. On the game's command buffer an attachment is only
// copied, image to image: that leaves everything the game has bound as it was, which a game that caches its bindings
// (DXVK) relies on. The present then turns the copy into the shared texture on a command buffer of ours (Convert).
//
// The bridge queue reads a copy after the present's shared fence, which the game's queue raises after everything it was
// given before. A slot is written again only once the released fence says the queue is done with it.
#include "scene_feed/vulkan_front_device.h"
#include "xess/vulkan/vk_host.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace scene_feed::vulkan_front
{
class InputRing
{
public:
    // `released`: the fence the bridge queue raises when it is done with a present's textures.
    InputRing(DeviceState& device, ID3D12Device* d3d12, ID3D12Fence* released) noexcept;
    ~InputRing();                   // only while the game's device exists and is idle
    InputRing(const InputRing&) = delete;
    InputRing& operator=(const InputRing&) = delete;

    // The game's render thread, on its open command buffer outside a render pass. An input without a view (FSR names the
    // image alone) gets one of ours, by its format. False: nothing was recorded.
    bool Record(VkCommandBuffer command, const xess_vulkan::DlssInputs& inputs, uint32_t runtime) noexcept;
    // An attachment the observer found, after the pass that drew it: the scene's depth or its vectors.
    struct Found
    {
        VkImage image = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;   // it is in now, and is left in
        VkImageAspectFlags aspects = 0;                     // a barrier on it has to name
        uint32_t width = 0, height = 0;
        bool motion = false;
        uint64_t key = 0;
        uint32_t draws = 0;                                 // behind it: of several copies in a frame the most is taken
        bool reversedKnown = false, reversed = false;
        uint32_t jitter = 0;                                // what the scene's draws were moved by (JitterOf)
        bool jitterMixed = false;
    };
    bool RecordFound(VkCommandBuffer command, const Found& found) noexcept;
    // The game records this command buffer anew: what was copied on it and never submitted will not be.
    void Begun(VkCommandBuffer command) noexcept;
    // The game runs secondary command buffers from a primary one, and submits one batch.
    void Executing(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept;
    void Submitting(const VkCommandBuffer* commands, uint32_t count, const VkSemaphore* signals, uint32_t signalCount) noexcept;

    struct Taken
    {
        ID3D12Resource* depth = nullptr;    // R32_FLOAT, the call's rendered part from the origin
        ID3D12Resource* motion = nullptr;   // as stored, the vectors' part from the origin
        DXGI_FORMAT motionFormat = DXGI_FORMAT_UNKNOWN;
        xess_vulkan::DlssInputs inputs;
        uint32_t runtime = 0;               // game_inputs::Runtime; 0: the observer's
        // The observer's: what each was copied from. The textures hold them once Convert's commands ran.
        Found foundDepth, foundMotion;
    };
    // Records the conversion of what Take gave out as the observer's.
    bool Convert(VkCommandBuffer command) noexcept;
    // The presenting thread: this present's inputs, by the semaphores it waits for. False: the frame has none. Either way
    // Release follows, with the released fence's value for this present.
    bool Take(const VkSemaphore* waits, uint32_t count, Taken& out) noexcept;
    void Release(uint64_t value) noexcept;
    // The front let go: nothing is recorded any more, and what was stays until the device goes.
    void Stop() noexcept { stopped_.store(true, std::memory_order_release); }
    bool Recording() const noexcept { return !stopped_.load(std::memory_order_acquire); }
    void Describe(char* text, size_t count) noexcept;

private:
    enum class State : uint32_t { eFree, eRecorded, eSubmitted, eTaken };
    struct Texture
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    struct Slot
    {
        State state = State::eFree;
        Texture depth, motion;
        uint64_t release = 0;           // free again once the released fence reaches it
        uint64_t serial = 0;            // the order of recording
        uint64_t batch = 0;             // the submission that carried it
        uint32_t waited = 0;            // presents since it was recorded without being submitted
        VkCommandBuffer command = VK_NULL_HANDLE;
        xess_vulkan::DlssInputs inputs;
        uint32_t runtime = 0;
    };
    struct Raw                          // a copy of the game's attachment, in its own format
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0, height = 0;
    };
    struct FoundSlot
    {
        State state = State::eFree;
        bool converting = false;        // taken for the present being made
        Raw raw;
        Texture shared;
        Found found;
        uint64_t release = 0, serial = 0, batch = 0;
        uint32_t waited = 0;
        VkCommandBuffer command = VK_NULL_HANDLE;
    };
    static constexpr uint32_t kFoundSlots = 10;     // depth and vectors, for the frames a game has under way
    bool EnsureRaw(Raw& raw, const Found& found) noexcept;
    void Destroy(Raw& raw) noexcept;
    static constexpr uint32_t kSlots = 6;
    static constexpr uint32_t kWaitedLimit = 16;
    // Views of the game's images live this many records, far past the frames a game has under way. One is made for each
    // call: an image's handle may come back as another image.
    static constexpr uint64_t kViewLife = 64;
    struct OwnView { VkImageView view = VK_NULL_HANDLE; uint64_t serial = 0; };

    bool EnsurePipelines() noexcept;
    bool EnsureTexture(Texture& texture, uint32_t width, uint32_t height, DXGI_FORMAT format, VkFormat vulkan) noexcept;
    void Destroy(Texture& texture) noexcept;
    VkImageView GameView(VkImage image, VkFormat format) noexcept;
    void Copy(VkCommandBuffer command, VkPipeline pipeline, VkImageView source, VkImageLayout layout, const Texture& target,
        uint32_t width, uint32_t height) noexcept;
    void GiveUp(const char* why) noexcept;

    DeviceState& device_;
    Microsoft::WRL::ComPtr<ID3D12Device> d3d12_;
    Microsoft::WRL::ComPtr<ID3D12Fence> released_;
    std::atomic<bool> stopped_{false};
    std::mutex mutex_;                  // everything below
    std::array<Slot, kSlots> slots_{};
    std::array<FoundSlot, kFoundSlots> found_{};
    uint64_t serial_ = 0, batch_ = 0;
    uint64_t takenBatch_ = 0;           // submissions up to this one belong to presents already made
    std::unordered_map<VkSemaphore, uint64_t> signalled_;
    std::vector<OwnView> views_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::array<VkPipeline, 3> pipelines_{};
    bool pipelinesTried_ = false;
    uint64_t foundCopies_ = 0, foundTaken_ = 0, foundFull_ = 0;
    uint64_t calls_ = 0, recorded_ = 0, full_ = 0, taken_ = 0, extra_ = 0, empty_ = 0;
};
// The front's ring, for the observer (vulkan_front.cpp).
bool RecordFound(VkCommandBuffer command, const InputRing::Found& found) noexcept;
}
