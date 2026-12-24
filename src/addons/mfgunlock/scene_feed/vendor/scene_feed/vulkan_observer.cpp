// SceneFeed live: the Vulkan observer (vulkan_observer.h).
#include "scene_feed/vulkan_observer.h"
#include "scene_feed/vulkan_observer_policy.h"
#include "scene_feed/bridge_back.h"
#include "scene_feed/vulkan_front.h"
#include "scene_feed/vulkan_input_ring.h"
#include <psapi.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

namespace scene_feed::vulkan_observer
{
namespace detail { std::atomic<bool> counting{false}; }
namespace
{
using bridge::Log;

struct Image
{
    VkImage handle = VK_NULL_HANDLE;
    uint64_t key = 0;                   // no handle: those come back as other images
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
    bool motion = false;
    bool back = false;                  // the window's: a frame ends with it
    // Under gMutex.
    CopyPlan plan;
    JitterUse jitter;                   // the draws of the run
    void Clear() noexcept { plan.Clear(); jitter = {}; }
    uint32_t frameDraws = 0;            // since the last present
    live_policy::DepthDirection direction;
};
using ImageRef = std::shared_ptr<Image>;

struct PassInfo                         // a VkRenderPass: what matters of it
{
    uint32_t depth = VK_ATTACHMENT_UNUSED;
    std::vector<uint32_t> colours;
    std::vector<VkAttachmentLoadOp> loads;
    std::vector<VkImageLayout> ends;    // the layout each attachment is in after the pass
};

struct Attachment
{
    ImageRef image;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;   // after the pass
};
struct Recording                        // one command buffer's, touched by the thread that records it
{
    bool inside = false, suspended = false;
    Attachment depth, motion;
    uint32_t draws = 0;
    // The jitter: this pass's offset (JitterOf), and its draws that were moved by it and those that could not be.
    uint32_t offset = 0, moved = 0, still = 0;
    // What the game set, and the offset the viewports are on the command buffer with.
    static constexpr uint32_t kViewports = 16, kPartly = UINT32_MAX;
    VkViewport viewports[kViewports]{};
    uint32_t viewportCount = 0, applied = 0;
    PFN_vkCmdSetViewport set = nullptr;
    PFN_vkCmdSetViewportWithCountEXT setWithCount = nullptr;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint8_t pipelineBits = 0;
    bool pipelineRead = false, depthTest = true, anyDepth = false;
    enum class Draw : uint8_t { eOther, eMoved, eStill } draw = Draw::eOther;

    void LeavePass() noexcept
    {
        inside = suspended = false;
        depth = motion = Attachment{};
        draws = offset = moved = still = 0;
    }
};

std::atomic<VkDevice> gDevice{VK_NULL_HANDLE};
// The game's objects: written as they are made and destroyed, read at every pass.
std::shared_mutex gObjects;
std::unordered_map<VkImage, ImageRef> gImages;
std::unordered_map<VkImageView, ImageRef> gViews;
std::unordered_map<VkRenderPass, std::shared_ptr<const PassInfo>> gPasses;
std::unordered_map<VkFramebuffer, std::vector<VkImageView>> gFramebuffers;
std::unordered_map<VkPipeline, uint8_t> gPipelines;
uint64_t gNextKey = 1;
// Recordings are made once a command buffer and stay until the device goes, so a pointer to one never dangles.
std::shared_mutex gRecordingsMutex;
std::unordered_map<VkCommandBuffer, std::unique_ptr<Recording>> gRecordings;
std::atomic<uint64_t> gEpoch{1};
// What is chosen, and the fields of Image named above.
std::mutex gMutex;
live_policy::DepthPicker gPicker;
TargetsInTurn gTurns;
bool gTurnsLogged = false;
uint64_t gDepthKey = 0, gMotionKey = 0;
std::unordered_set<uint64_t> gNoVectors;
uint32_t gSinceFed = UINT32_MAX / 2;
uint32_t gScenes = 0, gVectorTargets = 0, gLastDraws = 0;
std::atomic<uint32_t> gMultisampled{0};
std::atomic<bool> gJitterAsked{false}, gJitterOn{false};
FrameStep gFrameStep;
uint32_t gOffset = 0, gOffsets = 0;
JitterUse gLastUse;

constexpr uint32_t kFedFrames = 120;    // an upscaler that hands nothing over for this long is off

Recording* RecordingOf(VkCommandBuffer command) noexcept
{
    thread_local VkCommandBuffer last = VK_NULL_HANDLE;
    thread_local Recording* found = nullptr;
    thread_local uint64_t epoch = 0;
    const uint64_t now = gEpoch.load(std::memory_order_acquire);
    if (command == last && epoch == now) return found;
    Recording* recording = nullptr;
    try {
        {
            std::shared_lock lock(gRecordingsMutex);
            if (const auto at = gRecordings.find(command); at != gRecordings.end()) recording = at->second.get();
        }
        if (!recording) {
            std::unique_lock lock(gRecordingsMutex);
            auto& made = gRecordings[command];
            if (!made) made = std::make_unique<Recording>();
            recording = made.get();
        }
    } catch (...) { return nullptr; }
    last = command;
    found = recording;
    epoch = now;
    return recording;
}

ImageRef ImageOfView(VkImageView view)
{
    if (!view) return nullptr;
    std::shared_lock lock(gObjects);
    const auto found = gViews.find(view);
    return found == gViews.end() ? nullptr : found->second;
}

bool Vector(const Image& image) noexcept { return image.motion; }

template<typename Info> std::shared_ptr<PassInfo> ReadPass(const Info& info)
{
    auto pass = std::make_shared<PassInfo>();
    for (uint32_t i = 0; i < info.attachmentCount; ++i) {
        pass->loads.push_back(info.pAttachments[i].loadOp);
        pass->ends.push_back(info.pAttachments[i].finalLayout);
    }
    for (uint32_t s = 0; s < info.subpassCount; ++s) {
        const auto& subpass = info.pSubpasses[s];
        if (pass->depth == VK_ATTACHMENT_UNUSED && subpass.pDepthStencilAttachment) pass->depth = subpass.pDepthStencilAttachment->attachment;
        for (uint32_t c = 0; c < subpass.colorAttachmentCount; ++c)
            if (subpass.pColorAttachments[c].attachment != VK_ATTACHMENT_UNUSED) pass->colours.push_back(subpass.pColorAttachments[c].attachment);
    }
    return pass;
}

template<typename Description> bool KeepDepth(uint32_t count, const Description* attachments, std::vector<Description>& storage)
{
    bool changed = false;
    for (uint32_t i = 0; i < count && attachments; ++i)
        changed |= DepthFormat(int32_t(attachments[i].format)) && attachments[i].samples == VK_SAMPLE_COUNT_1_BIT
            && attachments[i].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE;
    if (!changed) return false;
    storage.assign(attachments, attachments + count);
    for (Description& attachment : storage)
        if (DepthFormat(int32_t(attachment.format)) && attachment.samples == VK_SAMPLE_COUNT_1_BIT
            && attachment.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE) attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    return true;
}

void Start(Recording& recording, Attachment&& depth, Attachment&& motion, bool cleared, float value, bool suspended, bool back) noexcept
{
    recording.LeavePass();
    recording.inside = true;
    recording.suspended = suspended;
    recording.depth = std::move(depth);
    recording.motion = std::move(motion);
    Image* const own = recording.depth.image.get();
    if (!own && !back) return;
    std::lock_guard lock(gMutex);
    if (own && cleared) {
        own->Clear();
        own->direction.Cleared(value);
    }
    if (own && (own->key == gDepthKey || gTurns.Has(own->key))) {
        if (gFrameStep.Take()) {
            gOffset = gJitterOn.load(std::memory_order_acquire) ? gOffsets++ % kJitterSteps + 1 : 0;
            own->jitter = {};
        }
        recording.offset = gOffset;
    } else if (back) gFrameStep.Back();
}

// With gMutex held.
void Copy(VkCommandBuffer command, const Attachment& attachment) noexcept
{
    const Image& image = *attachment.image;
    vulkan_front::InputRing::Found found;
    found.image = image.handle;
    found.format = image.format;
    found.layout = attachment.layout;
    found.width = image.width;
    found.height = image.height;
    found.motion = image.motion;
    found.key = !image.motion && gTurns.Has(image.key) ? gTurns.Name() : image.key;
    found.draws = image.plan.Draws();
    found.jitter = image.jitter.step;
    found.jitterMixed = image.jitter.Mixed();
    if (!image.motion) gLastUse = image.jitter;
    found.reversedKnown = image.direction.known;
    found.reversed = image.direction.reversed;
    found.aspects = image.motion ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    if (!image.motion && StencilToo(int32_t(image.format)) && !DepthHalfLayout(int32_t(attachment.layout))) found.aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    vulkan_front::RecordFound(command, found);
}
}

// ---------------------------------------------------------------- the device
void Open(VkDevice device) noexcept
{
    VkDevice none = VK_NULL_HANDLE;
    if (device && gDevice.compare_exchange_strong(none, device, std::memory_order_acq_rel)) gEpoch.fetch_add(1, std::memory_order_acq_rel);
}
void Close(VkDevice device) noexcept
{
    if (!device || gDevice.load(std::memory_order_acquire) != device) return;
    detail::counting.store(false, std::memory_order_release);
    try {
        gEpoch.fetch_add(1, std::memory_order_acq_rel);
        {
            std::unique_lock lock(gObjects);
            gImages.clear();
            gViews.clear();
            gPasses.clear();
            gFramebuffers.clear();
            gPipelines.clear();
        }
        {
            std::unique_lock lock(gRecordingsMutex);
            gRecordings.clear();
        }
        std::lock_guard lock(gMutex);
        gPicker = {};
        gTurns = {};
        gDepthKey = gMotionKey = 0;
        gNoVectors.clear();
        gFrameStep = {};
        gOffset = 0;
        gLastUse = {};
    } catch (...) {}
    gDevice.store(VK_NULL_HANDLE, std::memory_order_release);
}
bool Follows(VkDevice device) noexcept { return device && gDevice.load(std::memory_order_acquire) == device; }

// ---------------------------------------------------------------- objects
namespace
{
// An image whose content the front could use: a plain two-dimensional attachment.
bool Useful(const VkImageCreateInfo& info, bool& motion) noexcept
{
    const bool depth = DepthFormat(int32_t(info.format)) && (info.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    motion = !depth && VelocityRank(int32_t(info.format)) && (info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    return (depth || motion) && info.imageType == VK_IMAGE_TYPE_2D && info.arrayLayers == 1 && info.extent.width >= 64 && info.extent.height >= 64
        && !(info.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) && !(info.flags & VK_IMAGE_CREATE_PROTECTED_BIT);
}
}
const VkImageCreateInfo* EditImage(VkDevice device, const VkImageCreateInfo* info, VkImageCreateInfo& storage) noexcept
{
    bool motion = false;
    if (!info || !Follows(device) || !Useful(*info, motion) || info->samples != VK_SAMPLE_COUNT_1_BIT
        || (info->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return info;
    storage = *info;
    storage.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return &storage;
}
void ImageCreated(VkDevice device, const VkImageCreateInfo& info, VkImage image) noexcept
{
    bool motion = false;
    if (!image || !Follows(device)) return;
    if (!Useful(info, motion)) {
        // Its handle may have been a window's image, which nobody destroys where it would be seen.
        try {
            {
                std::shared_lock lock(gObjects);
                if (!gImages.contains(image)) return;
            }
            std::unique_lock lock(gObjects);
            gImages.erase(image);
        } catch (...) {}
        return;
    }
    if (info.samples != VK_SAMPLE_COUNT_1_BIT) { if (!motion) gMultisampled.fetch_add(1, std::memory_order_relaxed); return; }
    if (!(info.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return;
    try {
        auto made = std::make_shared<Image>();
        made->handle = image;
        made->format = info.format;
        made->width = info.extent.width;
        made->height = info.extent.height;
        made->motion = motion;
        if (motion) made->plan = CopyPlan(1);
        std::unique_lock lock(gObjects);
        made->key = gNextKey++;
        gImages[image] = std::move(made);
    } catch (...) {}
}
void ImageDestroyed(VkImage image) noexcept
{
    if (!image) return;
    ImageRef gone;
    try {
        std::unique_lock lock(gObjects);
        const auto found = gImages.find(image);
        if (found == gImages.end()) return;
        gone = std::move(found->second);
        gImages.erase(found);
    } catch (...) { return; }
    std::lock_guard lock(gMutex);
    gPicker.Forget(gone->key);
    gTurns.Forget(gone->key);
    gNoVectors.erase(gone->key);
    if (gDepthKey == gone->key) gDepthKey = 0;
    if (gMotionKey == gone->key) gMotionKey = 0;
}
void ViewCreated(const VkImageViewCreateInfo& info, VkImageView view) noexcept
{
    if (!view || info.subresourceRange.baseMipLevel || info.subresourceRange.baseArrayLayer) return;
    try {
        std::unique_lock lock(gObjects);
        if (const auto found = gImages.find(info.image); found != gImages.end()) gViews[view] = found->second;
        else gViews.erase(view);
    } catch (...) {}
}
void ViewDestroyed(VkImageView view) noexcept
{
    if (!view) return;
    try {
        std::unique_lock lock(gObjects);
        gViews.erase(view);
    } catch (...) {}
}
const VkRenderPassCreateInfo* EditPass(VkDevice device, const VkRenderPassCreateInfo* info, VkRenderPassCreateInfo& edited,
    std::vector<VkAttachmentDescription>& storage) noexcept
{
    try {
        if (!info || !Follows(device) || !KeepDepth(info->attachmentCount, info->pAttachments, storage)) return info;
    } catch (...) { return info; }
    edited = *info;
    edited.pAttachments = storage.data();
    return &edited;
}
const VkRenderPassCreateInfo2* EditPass(VkDevice device, const VkRenderPassCreateInfo2* info, VkRenderPassCreateInfo2& edited,
    std::vector<VkAttachmentDescription2>& storage) noexcept
{
    try {
        if (!info || !Follows(device) || !KeepDepth(info->attachmentCount, info->pAttachments, storage)) return info;
    } catch (...) { return info; }
    edited = *info;
    edited.pAttachments = storage.data();
    return &edited;
}
namespace
{
void Keep(VkRenderPass pass, std::shared_ptr<PassInfo> read)
{
    std::unique_lock lock(gObjects);
    gPasses[pass] = std::move(read);
}
}
void PassCreated(VkDevice device, const VkRenderPassCreateInfo& info, VkRenderPass pass) noexcept
{
    if (!pass || !Follows(device)) return;
    try { Keep(pass, ReadPass(info)); } catch (...) {}
}
void PassCreated(VkDevice device, const VkRenderPassCreateInfo2& info, VkRenderPass pass) noexcept
{
    if (!pass || !Follows(device)) return;
    try { Keep(pass, ReadPass(info)); } catch (...) {}
}
void PassDestroyed(VkRenderPass pass) noexcept
{
    if (!pass) return;
    try {
        std::unique_lock lock(gObjects);
        gPasses.erase(pass);
    } catch (...) {}
}
void FramebufferCreated(VkDevice device, const VkFramebufferCreateInfo& info, VkFramebuffer framebuffer) noexcept
{
    if (!framebuffer || !Follows(device)) return;
    try {
        std::vector<VkImageView> views;
        if (!(info.flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && info.pAttachments) views.assign(info.pAttachments, info.pAttachments + info.attachmentCount);
        std::unique_lock lock(gObjects);
        gFramebuffers[framebuffer] = std::move(views);
    } catch (...) {}
}
void FramebufferDestroyed(VkFramebuffer framebuffer) noexcept
{
    if (!framebuffer) return;
    try {
        std::unique_lock lock(gObjects);
        gFramebuffers.erase(framebuffer);
    } catch (...) {}
}

// ---------------------------------------------------------------- recording
void Begun(VkCommandBuffer command) noexcept
{
    if (Recording* const recording = RecordingOf(command)) *recording = Recording{};
    vulkan_front::CommandBegun(command);
}

void PassBegins(VkCommandBuffer command, const VkRenderPassBeginInfo& info) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording) return;
    try {
        std::shared_ptr<const PassInfo> pass;
        Attachment depth, motion;
        bool cleared = false, back = false;
        float value = 0.0f;
        {
            std::shared_lock lock(gObjects);
            const auto known = gPasses.find(info.renderPass);
            const auto frame = gFramebuffers.find(info.framebuffer);
            if (known == gPasses.end() || frame == gFramebuffers.end()) { recording->LeavePass(); return; }
            pass = known->second;
            const VkImageView* views = frame->second.data();
            size_t count = frame->second.size();
            for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next && !count; next = next->pNext)
                if (next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
                    const auto* named = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(next);
                    views = named->pAttachments;
                    count = named->attachmentCount;
                }
            const auto at = [&](uint32_t index) {
                Attachment out;
                if (index >= count || index >= pass->ends.size()) return out;
                if (const auto found = gViews.find(views[index]); found != gViews.end()) out = {found->second, pass->ends[index]};
                return out;
            };
            depth = at(pass->depth);
            if (depth.image && Vector(*depth.image)) depth = {};
            if (depth.image && pass->loads[pass->depth] == VK_ATTACHMENT_LOAD_OP_CLEAR && pass->depth < info.clearValueCount && info.pClearValues) {
                cleared = true;
                value = info.pClearValues[pass->depth].depthStencil.depth;
            }
            for (const uint32_t colour : pass->colours) {
                Attachment one = at(colour);
                back |= one.image && one.image->back;
                if (one.image && Vector(*one.image) && !motion.image) motion = std::move(one);
            }
        }
        Start(*recording, std::move(depth), std::move(motion), cleared, value, false, back);
    } catch (...) { recording->LeavePass(); }
}

const VkRenderingInfo* EditRendering(const VkRenderingInfo* info, VkRenderingInfo& edited, VkRenderingAttachmentInfo& depth) noexcept
{
    if (!info || !info->pDepthAttachment || !info->pDepthAttachment->imageView || info->pDepthAttachment->storeOp != VK_ATTACHMENT_STORE_OP_DONT_CARE) return info;
    try {
        if (!ImageOfView(info->pDepthAttachment->imageView)) return info;
    } catch (...) { return info; }
    edited = *info;
    depth = *info->pDepthAttachment;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    edited.pDepthAttachment = &depth;
    return &edited;
}

void RenderingBegins(VkCommandBuffer command, const VkRenderingInfo& info) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording) return;
    try {
        Attachment depth, motion;
        bool cleared = false, back = false;
        float value = 0.0f;
        if (const VkRenderingAttachmentInfo* const own = info.pDepthAttachment; own && own->imageView) {
            depth = {ImageOfView(own->imageView), own->imageLayout};
            if (depth.image && Vector(*depth.image)) depth = {};
            // The second half of a suspended pass goes on where the first stopped.
            cleared = depth.image && own->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && !(info.flags & VK_RENDERING_RESUMING_BIT);
            value = own->clearValue.depthStencil.depth;
        }
        for (uint32_t i = 0; i < info.colorAttachmentCount && info.pColorAttachments && !motion.image; ++i) {
            const VkRenderingAttachmentInfo& colour = info.pColorAttachments[i];
            if (!colour.imageView) continue;
            Attachment one{ImageOfView(colour.imageView), colour.imageLayout};
            back |= one.image && one.image->back;
            if (one.image && Vector(*one.image)) motion = std::move(one);
        }
        Start(*recording, std::move(depth), std::move(motion), cleared, value, (info.flags & VK_RENDERING_SUSPENDING_BIT) != 0, back);
    } catch (...) { recording->LeavePass(); }
}

void Drawn(VkCommandBuffer command, uint32_t draws) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording) return;
    recording->draws += draws;
    if (!recording->offset) return;
    if (recording->draw == Recording::Draw::eMoved) recording->moved += draws;
    else if (recording->draw == Recording::Draw::eStill) recording->still += draws;
}

// ---------------------------------------------------------------- the jitter
namespace
{
// DXVK says its name in the version resource of its DLLs, whatever they are called.
bool SaysDxvk(HMODULE module) noexcept
{
    const HRSRC found = FindResourceW(module, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));     // RT_VERSION
    const HGLOBAL loaded = found ? LoadResource(module, found) : nullptr;
    const auto* const text = loaded ? static_cast<const wchar_t*>(LockResource(loaded)) : nullptr;
    const size_t length = text ? SizeofResource(module, found) / sizeof(wchar_t) : 0;
    for (size_t i = 0; i + 4 <= length; ++i) if (!wmemcmp(text + i, L"DXVK", 4)) return true;
    return false;
}
bool OnDxvk() noexcept
{
    static const bool found = [] {
        HMODULE modules[1024];
        DWORD bytes = 0;
        if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return false;
        for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < std::size(modules); ++i) if (SaysDxvk(modules[i])) return true;
        return false;
    }();
    return found;
}

uint8_t ReadPipeline(const VkGraphicsPipelineCreateInfo& info)      // with gObjects held
{
    uint8_t bits = 0;
    // Its parts, where it is put together from libraries.
    for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
            const auto* const parts = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(next);
            for (uint32_t i = 0; i < parts->libraryCount; ++i)
                if (const auto part = gPipelines.find(parts->pLibraries[i]); part != gPipelines.end()) bits |= part->second;
        }
    if (info.pDynamicState)
        for (uint32_t i = 0; i < info.pDynamicState->dynamicStateCount; ++i) switch (int32_t(info.pDynamicState->pDynamicStates[i])) {
            case VK_DYNAMIC_STATE_VIEWPORT: bits |= eDynamicViewport; break;
            case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT_EXT: bits |= eDynamicViewportCount; break;
            case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT: bits |= eDynamicTest; break;
            case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT: bits |= eDynamicCompare; break;
            default: break;
        }
    // Without rasterization the pointer is not read, and may be anything.
    const bool drawn = !info.pRasterizationState || !info.pRasterizationState->rasterizerDiscardEnable;
    if (drawn && info.pDepthStencilState) {
        if (info.pDepthStencilState->depthTestEnable) bits |= eDepthTest;
        if (AnyDepth(int32_t(info.pDepthStencilState->depthCompareOp))) bits |= eAnyDepth;
    }
    return bits;
}

bool Covers(const Recording& recording, const VkViewport& viewport) noexcept
{
    const Image& image = *recording.depth.image;
    return CoversTarget(viewport.x, viewport.y, viewport.width, viewport.height, image.width, image.height);
}
// The game's viewports on the command buffer, those over the scene's whole target moved by `step`'s offset.
void PutViewports(VkCommandBuffer command, Recording& recording, uint32_t step) noexcept
{
    VkViewport put[Recording::kViewports];
    const live_policy::JitterOffset offset = JitterOf(step);
    for (uint32_t i = 0; i < recording.viewportCount; ++i) {
        put[i] = recording.viewports[i];
        if (!step || !Covers(recording, put[i])) continue;
        put[i].x += offset.x;
        put[i].y += offset.y;
    }
    if (recording.setWithCount) recording.setWithCount(command, recording.viewportCount, put);
    else recording.set(command, 0, recording.viewportCount, put);
    recording.applied = step;
}
}

void Drawing(VkCommandBuffer command) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording || (!recording->offset && !recording->applied)) return;
    Recording& r = *recording;
    uint32_t step = 0;
    r.draw = Recording::Draw::eOther;
    if (r.offset && r.inside && r.depth.image) {
        if (!r.pipelineRead) {
            r.pipelineRead = true;
            r.pipelineBits = eDepthTest | eDynamicViewport | eDynamicViewportCount;      // one that was not seen made
            try {
                std::shared_lock lock(gObjects);
                if (const auto found = gPipelines.find(r.pipeline); found != gPipelines.end()) r.pipelineBits = found->second;
            } catch (...) {}
        }
        if (ComparesDepth(r.pipelineBits, r.depthTest, r.anyDepth)) {
            const bool settable = r.viewportCount && (r.pipelineBits & (r.setWithCount ? eDynamicViewportCount : eDynamicViewport));
            bool covers = false;
            for (uint32_t i = 0; settable && i < r.viewportCount; ++i) covers |= Covers(r, r.viewports[i]);
            if (covers) { step = r.offset; r.draw = Recording::Draw::eMoved; }
            else if (!settable) r.draw = Recording::Draw::eStill;
        }
    }
    if (step != r.applied && r.viewportCount) PutViewports(command, r, step);
}

void SetJitter(bool on) noexcept
{
    gJitterAsked.store(on, std::memory_order_release);
    gJitterOn.store(on && gDevice.load(std::memory_order_acquire) && OnDxvk(), std::memory_order_release);
}
bool JitterAsked() noexcept { return gJitterAsked.load(std::memory_order_acquire); }

void BackImages(const VkImage* images, uint32_t count) noexcept
{
    if (!images || !gDevice.load(std::memory_order_acquire)) return;
    try {
        std::unique_lock lock(gObjects);
        for (uint32_t i = 0; i < count; ++i) {
            auto made = std::make_shared<Image>();
            made->handle = images[i];
            made->back = true;
            made->key = gNextKey++;
            gImages[images[i]] = std::move(made);
        }
    } catch (...) {}
}
void PipelinesCreated(VkDevice device, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkPipeline* pipelines) noexcept
{
    if (!infos || !pipelines || !Follows(device)) return;
    try {
        std::unique_lock lock(gObjects);
        for (uint32_t i = 0; i < count; ++i) if (pipelines[i]) gPipelines[pipelines[i]] = ReadPipeline(infos[i]);
    } catch (...) {}
}
void PipelineDestroyed(VkPipeline pipeline) noexcept
{
    if (!pipeline) return;
    try {
        std::unique_lock lock(gObjects);
        gPipelines.erase(pipeline);
    } catch (...) {}
}
void PipelineBound(VkCommandBuffer command, VkPipeline pipeline) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording || recording->pipeline == pipeline) return;
    recording->pipeline = pipeline;
    recording->pipelineRead = false;
}
void ViewportsSet(VkCommandBuffer command, uint32_t first, uint32_t count, const VkViewport* viewports, PFN_vkCmdSetViewport set,
    PFN_vkCmdSetViewportWithCountEXT setWithCount) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording) return;
    Recording& r = *recording;
    // Of what is not whole or not known nothing is moved.
    if (!viewports || !count || first > r.viewportCount || count > Recording::kViewports || first + count > Recording::kViewports) {
        r.viewportCount = r.applied = 0;
        return;
    }
    const bool all = setWithCount || (!first && count >= r.viewportCount);
    std::copy_n(viewports, count, r.viewports + first);
    r.viewportCount = all ? count : std::max(r.viewportCount, first + count);
    if (all) r.applied = 0;
    else if (r.applied) r.applied = Recording::kPartly;     // the next draw sets them all
    r.set = set;
    r.setWithCount = setWithCount;
}
void DepthTestSet(VkCommandBuffer command, bool on) noexcept
{
    if (Recording* const recording = RecordingOf(command)) recording->depthTest = on;
}
void DepthCompareSet(VkCommandBuffer command, VkCompareOp compare) noexcept
{
    if (Recording* const recording = RecordingOf(command)) recording->anyDepth = AnyDepth(int32_t(compare));
}

void ClearedInside(VkCommandBuffer command, uint32_t count, const VkClearAttachment* attachments) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording || !recording->depth.image || !attachments) return;
    for (uint32_t i = 0; i < count; ++i)
        if (attachments[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) {
            std::lock_guard lock(gMutex);
            Image& image = *recording->depth.image;
            // What this pass drew before belongs to the run that ends here; nothing can be copied inside a pass.
            image.plan.Add(recording->draws);
            image.frameDraws += recording->draws;
            recording->draws = recording->moved = recording->still = 0;
            image.Clear();
            image.direction.Cleared(attachments[i].clearValue.depthStencil.depth);
            return;
        }
}
void ClearedDepth(VkImage image, float value) noexcept
{
    try {
        ImageRef found;
        {
            std::shared_lock lock(gObjects);
            if (const auto at = gImages.find(image); at != gImages.end()) found = at->second;
        }
        if (!found) return;
        std::lock_guard lock(gMutex);
        found->Clear();
        found->direction.Cleared(value);
    } catch (...) {}
}
void Executed(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept
{
    uint32_t draws = 0;
    for (uint32_t i = 0; i < count && secondaries; ++i)
        if (const Recording* const recording = RecordingOf(secondaries[i])) draws += recording->draws;
    Recording* const recording = draws ? RecordingOf(primary) : nullptr;
    if (!recording) return;
    recording->draws += draws;
    if (recording->offset) recording->still += draws;       // a secondary's viewports are its own, and are left alone
}

void Ended(VkCommandBuffer command) noexcept
{
    Recording* const recording = RecordingOf(command);
    if (!recording || !recording->inside) return;
    const uint32_t draws = recording->draws;
    if (draws && (recording->depth.image || recording->motion.image)) {
        std::lock_guard lock(gMutex);
        for (Attachment* const attachment : {&recording->depth, &recording->motion}) {
            if (!attachment->image) continue;
            Image& image = *attachment->image;
            image.frameDraws += draws;
            if (!image.motion) image.jitter.Add(recording->moved, recording->still, recording->offset);
            if (recording->suspended) { image.plan.Add(draws); continue; }
            const bool chosen = image.motion ? image.key == gMotionKey : image.key == gDepthKey || gTurns.Has(image.key);
            if (image.plan.End(draws) && chosen && attachment->layout != VK_IMAGE_LAYOUT_UNDEFINED) Copy(command, *attachment);
        }
    }
    recording->LeavePass();
}

// ---------------------------------------------------------------- the present
void Present(uint32_t width, uint32_t height, bool fed) noexcept
{
    if (!gDevice.load(std::memory_order_acquire)) return;
    try {
        std::vector<ImageRef> images;
        {
            std::shared_lock lock(gObjects);
            images.reserve(gImages.size());
            for (const auto& [handle, image] : gImages) images.push_back(image);
        }
        std::lock_guard lock(gMutex);
        gSinceFed = fed ? 0u : std::min(gSinceFed + 1u, UINT32_MAX / 2);
        detail::counting.store(gSinceFed >= kFedFrames, std::memory_order_release);
        gFrameStep.Present();
        std::vector<live_policy::DepthUse> uses;
        uint64_t motion = 0;
        uint32_t rank = 0, motionDraws = 0;
        gVectorTargets = 0;
        for (const ImageRef& image : images) {
            if (image->back) continue;
            const uint32_t draws = image->frameDraws;
            image->frameDraws = 0;
            image->plan.Present();
            if (!draws || !live_policy::SceneSized(image->width, image->height, width, height)) continue;
            if (!image->motion) { uses.push_back({image->key, draws}); continue; }
            ++gVectorTargets;
            const uint32_t own = VelocityRank(int32_t(image->format));
            if (gNoVectors.contains(image->key)) continue;
            // The one in use stays while it is drawn to.
            if (image->key == gMotionKey) { motion = image->key; rank = UINT32_MAX; }
            else if (own > rank || (own == rank && draws > motionDraws)) { motion = image->key; rank = own; motionDraws = draws; }
        }
        gScenes = uint32_t(uses.size());
        gLastDraws = 0;
        const uint64_t before = gDepthKey;
        gDepthKey = gPicker.Update(uses.data(), uses.size());
        for (const auto& use : uses) if (use.key == gDepthKey) gLastDraws = use.draws;
        // Turns are taken by targets of the chosen one's size and format.
        const auto main = std::find_if(images.begin(), images.end(), [](const ImageRef& image) { return image->key == gDepthKey; });
        std::erase_if(uses, [&](const live_policy::DepthUse& use) {
            const auto own = std::find_if(images.begin(), images.end(), [&](const ImageRef& image) { return image->key == use.key; });
            return main == images.end() || own == images.end() || (*own)->width != (*main)->width || (*own)->height != (*main)->height
                || (*own)->format != (*main)->format;
        });
        if (gTurns.Update(uses.data(), uses.size(), gDepthKey) && gTurns.Count() && !gTurnsLogged) {
            gTurnsLogged = true;
            Log(L"observer: %u depth images are drawn in turns: each frame's own is the scene's", gTurns.Count());
        }
        if (motion || !images.empty()) gMotionKey = motion ? motion : gMotionKey;
        if (gDepthKey && gDepthKey != before)
            for (const ImageRef& image : images)
                if (image->key == gDepthKey)
                    Log(L"observer: the scene's depth is a %ux%u image of format %d, %u draws in the frame, reversed=%d/%d (%u scene-sized)", image->width,
                        image->height, int(image->format), gLastDraws, image->direction.known, image->direction.reversed, gScenes);
    } catch (...) {}
}
void MotionJudged(uint64_t key, bool accepted) noexcept
{
    try {
        std::lock_guard lock(gMutex);
        if (accepted || !key) return;
        gNoVectors.insert(key);
        if (gMotionKey == key) gMotionKey = 0;
    } catch (...) {}
}
void Describe(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    std::lock_guard lock(gMutex);
    if (!gDevice.load(std::memory_order_acquire)) snprintf(text, count, "observer=none");
    else snprintf(text, count, "observer=%s depth=#%llu draws=%u scenes=%u switches=%u turns=%u vectors=#%llu of %u ruled_out=%zu msaa_depths=%u jitter=%d/%d step=%u moved=%u still=%u", Counting() ? "on" : "idle",
        static_cast<unsigned long long>(gDepthKey), gLastDraws, gScenes, gPicker.Switches(), gTurns.Count(), static_cast<unsigned long long>(gMotionKey), gVectorTargets,
        gNoVectors.size(), gMultisampled.load(std::memory_order_relaxed),
        gJitterAsked.load(std::memory_order_relaxed), gJitterOn.load(std::memory_order_relaxed), gLastUse.step, gLastUse.moved, gLastUse.still);
}
}
