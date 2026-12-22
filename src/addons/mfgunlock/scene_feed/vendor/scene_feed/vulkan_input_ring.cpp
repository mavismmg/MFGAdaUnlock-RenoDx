// SceneFeed live, the Vulkan front: the game's upscaler inputs copied for the generator (vulkan_input_ring.h).
#include "scene_feed/vulkan_input_ring.h"
#include "scene_feed/bridge_back.h"
#include "vk_input_copy_spv.h"
#include <algorithm>
#include <cstdio>
#include <iterator>

namespace scene_feed::vulkan_front
{
using bridge::Log;

InputRing::InputRing(DeviceState& device, ID3D12Device* d3d12, ID3D12Fence* released) noexcept
    : device_(device), d3d12_(d3d12), released_(released) {}

InputRing::~InputRing()
{
    for (Slot& slot : slots_) {
        Destroy(slot.depth);
        Destroy(slot.motion);
    }
    for (FoundSlot& slot : found_) {
        Destroy(slot.raw);
        Destroy(slot.shared);
    }
    for (const OwnView& own : views_) device_.DestroyImageView(device_.handle, own.view, nullptr);
    for (const VkPipeline pipeline : pipelines_)
        if (pipeline) device_.DestroyPipeline(device_.handle, pipeline, nullptr);
    if (layout_) device_.DestroyPipelineLayout(device_.handle, layout_, nullptr);
    if (setLayout_) device_.DestroyDescriptorSetLayout(device_.handle, setLayout_, nullptr);
    if (sampler_) device_.DestroySampler(device_.handle, sampler_, nullptr);
}

void InputRing::Destroy(Texture& texture) noexcept
{
    if (texture.view) device_.DestroyImageView(device_.handle, texture.view, nullptr);
    if (texture.image) device_.DestroyImage(device_.handle, texture.image, nullptr);
    if (texture.memory) device_.FreeMemory(device_.handle, texture.memory, nullptr);
    texture = Texture{};
}

void InputRing::Destroy(Raw& raw) noexcept
{
    if (raw.view) device_.DestroyImageView(device_.handle, raw.view, nullptr);
    if (raw.image) device_.DestroyImage(device_.handle, raw.image, nullptr);
    if (raw.memory) device_.FreeMemory(device_.handle, raw.memory, nullptr);
    raw = Raw{};
}

// Nothing uses `raw` (its slot is free). Any of the game's queues may convert what another drew.
bool InputRing::EnsureRaw(Raw& raw, const Found& found) noexcept
{
    if (raw.image && raw.format == found.format && raw.width == found.width && raw.height == found.height) return true;
    Destroy(raw);
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = found.format;
    image.extent = {found.width, found.height, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool several = device_.families.size() > 1;
    image.sharingMode = several ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    image.queueFamilyIndexCount = several ? uint32_t(device_.families.size()) : 0u;
    image.pQueueFamilyIndices = several ? device_.families.data() : nullptr;
    VkResult result = device_.CreateImage(device_.handle, &image, nullptr, &raw.image);
    if (result == VK_SUCCESS) {
        VkMemoryRequirements needs{};
        device_.GetImageMemoryRequirements(device_.handle, raw.image, &needs);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < device_.memory.memoryTypeCount && type == UINT32_MAX; ++i)
            if ((needs.memoryTypeBits >> i & 1u) && (device_.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = needs.size;
        allocation.memoryTypeIndex = type;
        result = type == UINT32_MAX ? VK_ERROR_OUT_OF_DEVICE_MEMORY : device_.AllocateMemory(device_.handle, &allocation, nullptr, &raw.memory);
        if (result != VK_SUCCESS) raw.memory = VK_NULL_HANDLE;
        else result = device_.BindImageMemory(device_.handle, raw.image, raw.memory, 0);
    } else raw.image = VK_NULL_HANDLE;
    if (result == VK_SUCCESS) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = raw.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = found.format;
        view.subresourceRange = {VkImageAspectFlags(found.motion ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT), 0, 1, 0, 1};
        result = device_.CreateImageView(device_.handle, &view, nullptr, &raw.view);
        if (result != VK_SUCCESS) raw.view = VK_NULL_HANDLE;
    }
    if (result != VK_SUCCESS) { Destroy(raw); return false; }
    raw.format = found.format;
    raw.width = found.width;
    raw.height = found.height;
    return true;
}

// As AMD's Vulkan back end makes its own of the same image (game_inputs_vk.h).
VkImageView InputRing::GameView(VkImage image, VkFormat format) noexcept
{
    if (!image || format == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
    const bool depth = format >= VK_FORMAT_D16_UNORM && format <= VK_FORMAT_D32_SFLOAT_S8_UINT;
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange = {VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (device_.CreateImageView(device_.handle, &info, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    try {
        views_.push_back({view, serial_});
    } catch (...) {
        device_.DestroyImageView(device_.handle, view, nullptr);
        return VK_NULL_HANDLE;
    }
    return view;
}

void InputRing::GiveUp(const char* why) noexcept
{
    if (!stopped_.exchange(true, std::memory_order_acq_rel))
        Log(L"the game's upscaler inputs are not read any more: %hs; frame generation works from the picture", why);
}

// The copy the XeMFG Vulkan host makes too (xess/vulkan/vk_input_copy.comp): a sampled read, so any depth format and any
// float, normalized or packed vector format arrives as its values.
bool InputRing::EnsurePipelines() noexcept
{
    if (pipelinesTried_) return pipelines_[2] != VK_NULL_HANDLE;
    pipelinesTried_ = true;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (device_.CreateSampler(device_.handle, &sampler, nullptr, &sampler_) != VK_SUCCESS) { sampler_ = VK_NULL_HANDLE; return false; }
    const VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount = 2;
    set.pBindings = bindings;
    if (device_.CreateDescriptorSetLayout(device_.handle, &set, nullptr, &setLayout_) != VK_SUCCESS) { setLayout_ = VK_NULL_HANDLE; return false; }
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = layout.pushConstantRangeCount = 1;
    layout.pSetLayouts = &setLayout_;
    layout.pPushConstantRanges = &range;
    if (device_.CreatePipelineLayout(device_.handle, &layout, nullptr, &layout_) != VK_SUCCESS) { layout_ = VK_NULL_HANDLE; return false; }
    namespace code = xess_vulkan::input_copy;
    const std::pair<const uint32_t*, size_t> shaders[3] = {
        {code::shader0, sizeof(code::shader0)}, {code::shader1, sizeof(code::shader1)}, {code::shader2, sizeof(code::shader2)}};
    for (size_t i = 0; i < std::size(shaders); ++i) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = shaders[i].second;
        info.pCode = shaders[i].first;
        VkShaderModule shader = VK_NULL_HANDLE;
        if (device_.CreateShaderModule(device_.handle, &info, nullptr, &shader) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline.stage.module = shader;
        pipeline.stage.pName = "main";
        pipeline.layout = layout_;
        const VkResult made = device_.CreateComputePipelines(device_.handle, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipelines_[i]);
        device_.DestroyShaderModule(device_.handle, shader, nullptr);
        if (made != VK_SUCCESS) { pipelines_[i] = VK_NULL_HANDLE; return false; }
    }
    return true;
}

// A slot's texture, at least of that size: a dynamic resolution works in the top-left part of one that fits its largest.
// Only for a free slot, so neither device still uses the one it replaces.
bool InputRing::EnsureTexture(Texture& texture, uint32_t width, uint32_t height, DXGI_FORMAT format, VkFormat vulkan) noexcept
{
    if (texture.view && texture.format == format && texture.width >= width && texture.height >= height) return true;
    const bool grows = texture.format == format;
    const uint32_t newWidth = grows ? std::max(width, texture.width) : width, newHeight = grows ? std::max(height, texture.height) : height;
    Destroy(texture);
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = vulkan;
    image.extent = {newWidth, newHeight, 1};
    image.mipLevels = image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!Importable(device_, image)) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = newWidth;
    desc.Height = newHeight;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    HANDLE handle = nullptr;
    if (FAILED(d3d12_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(&texture.resource)))
        || FAILED(d3d12_->CreateSharedHandle(texture.resource.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) {
        Destroy(texture);
        return false;
    }
    VkResult result = OpenShared(device_, image, handle, texture.image, texture.memory);
    CloseHandle(handle);
    if (result == VK_SUCCESS) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = texture.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = vulkan;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        result = device_.CreateImageView(device_.handle, &view, nullptr, &texture.view);
        if (result != VK_SUCCESS) texture.view = VK_NULL_HANDLE;
    }
    if (result != VK_SUCCESS) {
        Destroy(texture);
        return false;
    }
    texture.width = newWidth;
    texture.height = newHeight;
    texture.format = format;
    return true;
}

void InputRing::Copy(VkCommandBuffer command, VkPipeline pipeline, VkImageView source, VkImageLayout layout, const Texture& target,
    uint32_t width, uint32_t height) noexcept
{
    device_.CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    const VkDescriptorImageInfo from{sampler_, source, layout}, to{VK_NULL_HANDLE, target.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &from;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = &to;
    device_.CmdPushDescriptorSetKHR(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 2, writes);
    const uint32_t size[4] = {width, height, width, height};   // texel for texel: the vectors keep their own size
    device_.CmdPushConstants(command, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), size);
    device_.CmdDispatch(command, (width + 7) / 8, (height + 7) / 8, 1);
}

bool InputRing::Record(VkCommandBuffer command, const xess_vulkan::DlssInputs& in, uint32_t runtime) noexcept
{
    if (!Recording() || !command || (!in.depthView && !in.depth) || (!in.motionView && !in.motion) || !in.renderWidth || !in.renderHeight || !in.motionWidth
        || !in.motionHeight || in.renderWidth > 16384 || in.renderHeight > 16384 || in.motionWidth > 16384 || in.motionHeight > 16384)
        return false;
    std::lock_guard lock(mutex_);
    ++calls_;
    if (!EnsurePipelines()) { GiveUp("the copy's pipelines could not be made"); return false; }
    const uint64_t completed = released_->GetCompletedValue();
    if (completed == UINT64_MAX) return false;   // the device is gone
    Slot* slot = nullptr;
    for (Slot& candidate : slots_)
        if (candidate.state == State::eFree && candidate.release <= completed) { slot = &candidate; break; }
    if (!slot) { ++full_; return false; }
    const bool wide = in.motionFormat == VK_FORMAT_R32G32_SFLOAT || in.motionFormat == VK_FORMAT_R32G32B32_SFLOAT
        || in.motionFormat == VK_FORMAT_R32G32B32A32_SFLOAT;
    if (!EnsureTexture(slot->depth, in.renderWidth, in.renderHeight, DXGI_FORMAT_R32_FLOAT, VK_FORMAT_R32_SFLOAT)
        || !EnsureTexture(slot->motion, in.motionWidth, in.motionHeight, wide ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R16G16_FLOAT,
            wide ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_R16G16_SFLOAT)) {
        GiveUp("a shared texture could not be made");
        return false;
    }
    std::erase_if(views_, [&](const OwnView& own) {
        if (own.serial + kViewLife > serial_) return false;
        for (const Slot& held : slots_)     // recorded and not seen submitted: the game may still run that command buffer
            if (held.state == State::eRecorded && held.serial == own.serial + 1) return false;
        device_.DestroyImageView(device_.handle, own.view, nullptr);
        return true;
    });
    const VkImageView depthView = in.depthView ? in.depthView : GameView(in.depth, in.depthFormat);
    const VkImageView motionView = in.motionView ? in.motionView : GameView(in.motion, in.motionFormat);
    if (!depthView || !motionView) { GiveUp("the game's images could not be opened"); return false; }
    // What the textures held is not kept, and nothing uses them: the slot is free.
    VkImageMemoryBarrier barriers[2]{};
    const VkImage images[2] = {slot->depth.image, slot->motion.image};
    for (uint32_t i = 0; i < 2; ++i) {
        barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barriers[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image = images[i];
        barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    // An input still in GENERAL may have been written by the game's compute work just before, with no barrier for a reader
    // yet: the upscaler would place it.
    const bool general = in.depthLayout == VK_IMAGE_LAYOUT_GENERAL || in.motionLayout == VK_IMAGE_LAYOUT_GENERAL;
    VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    written.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    device_.CmdPipelineBarrier(command, general ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, general ? 1 : 0, &written, 0, nullptr, 2, barriers);
    Copy(command, pipelines_[0], depthView, in.depthLayout, slot->depth, in.renderWidth, in.renderHeight);
    Copy(command, pipelines_[wide ? 2 : 1], motionView, in.motionLayout, slot->motion, in.motionWidth, in.motionHeight);
    for (VkImageMemoryBarrier& barrier : barriers) {
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    device_.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2,
        barriers);
    slot->state = State::eRecorded;
    slot->serial = ++serial_;
    slot->batch = 0;
    slot->waited = 0;
    slot->command = command;
    slot->inputs = in;
    slot->runtime = runtime;
    if (!recorded_++)
        Log(L"the game's upscaler hands over depth %ux%u (format %d, reversed=%d/%d) and vectors %ux%u (format %d, scale %.4f/%.4f%ls%ls), "
            L"output %ux%u: copied for the generator", in.renderWidth, in.renderHeight, int(in.depthFormat), in.flagsKnown, in.depthInverted,
            in.motionWidth, in.motionHeight, int(in.motionFormat), double(in.motionScaleX), double(in.motionScaleY),
            in.motionLowRes ? L"" : L", display size", in.motionJittered ? L", jittered" : L"", in.outputWidth, in.outputHeight);
    return true;
}

bool InputRing::RecordFound(VkCommandBuffer command, const Found& found) noexcept
{
    if (!Recording() || !command || !found.image || !found.width || !found.height || found.width > 16384 || found.height > 16384) return false;
    std::lock_guard lock(mutex_);
    const uint64_t completed = released_->GetCompletedValue();
    if (completed == UINT64_MAX) return false;
    // A later copy on the same command buffer takes the earlier one's place: they run in that order.
    FoundSlot* slot = nullptr;
    for (FoundSlot& candidate : found_)
        if (candidate.state == State::eRecorded && candidate.command == command && candidate.found.motion == found.motion
            && candidate.raw.format == found.format && candidate.raw.width == found.width && candidate.raw.height == found.height) slot = &candidate;
    if (!slot)
        for (FoundSlot& candidate : found_)
            if (candidate.state == State::eFree && candidate.release <= completed) { slot = &candidate; break; }
    if (!slot) { ++foundFull_; return false; }
    const bool wide = found.format == VK_FORMAT_R32G32_SFLOAT;
    if (!EnsureRaw(slot->raw, found) || !EnsureTexture(slot->shared, found.width, found.height,
            !found.motion ? DXGI_FORMAT_R32_FLOAT : wide ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R16G16_FLOAT,
            !found.motion ? VK_FORMAT_R32_SFLOAT : wide ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_R16G16_SFLOAT)) {
        GiveUp("a copy of the scene's depth could not be made");
        return false;
    }
    const VkImageAspectFlags aspect = found.motion ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    VkImageMemoryBarrier barriers[2]{};
    for (VkImageMemoryBarrier& barrier : barriers) {
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.subresourceRange = {aspect, 0, 1, 0, 1};
    }
    barriers[0].image = found.image;
    barriers[0].subresourceRange.aspectMask = found.aspects;
    barriers[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].oldLayout = found.layout;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[1].image = slot->raw.image;
    // The raw image of a combined format has its stencil half too, which a barrier names with the depth.
    if (!found.motion && found.format >= VK_FORMAT_D16_UNORM_S8_UINT) barriers[1].subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    device_.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = {aspect, 0, 0, 1};
    region.extent = {found.width, found.height, 1};
    device_.CmdCopyImage(command, found.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot->raw.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].newLayout = found.layout;
    barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    device_.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, barriers);
    slot->state = State::eRecorded;
    slot->serial = ++serial_;
    slot->batch = 0;
    slot->waited = 0;
    slot->command = command;
    slot->found = found;
    ++foundCopies_;
    return true;
}

bool InputRing::Convert(VkCommandBuffer command) noexcept
{
    std::lock_guard lock(mutex_);
    if (!command || !EnsurePipelines()) { GiveUp("the copy's pipelines could not be made"); return false; }
    VkImageMemoryBarrier barriers[2]{};
    uint32_t count = 0;
    for (const FoundSlot& slot : found_) {
        if (!slot.converting || count == 2) continue;
        VkImageMemoryBarrier& barrier = barriers[count++];
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = slot.shared.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    if (!count) return false;
    device_.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, count,
        barriers);
    for (FoundSlot& slot : found_) {
        if (!slot.converting) continue;
        const VkPipeline pipeline = pipelines_[!slot.found.motion ? 0 : slot.found.format == VK_FORMAT_R32G32_SFLOAT ? 2 : 1];
        Copy(command, pipeline, slot.raw.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, slot.shared, slot.found.width, slot.found.height);
        slot.converting = false;
    }
    for (VkImageMemoryBarrier& barrier : barriers) {
        barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    device_.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, count,
        barriers);
    return true;
}

void InputRing::Begun(VkCommandBuffer command) noexcept
{
    std::lock_guard lock(mutex_);
    for (FoundSlot& slot : found_)
        if (slot.state == State::eRecorded && slot.command == command) {
            slot.state = State::eFree;      // its last release stands: nothing ran since
            slot.command = VK_NULL_HANDLE;
        }
}

void InputRing::Executing(VkCommandBuffer primary, const VkCommandBuffer* secondaries, uint32_t count) noexcept
{
    if (!secondaries) return;
    std::lock_guard lock(mutex_);
    for (FoundSlot& slot : found_)
        if (slot.state == State::eRecorded && std::find(secondaries, secondaries + count, slot.command) != secondaries + count)
            slot.command = primary;
    for (Slot& slot : slots_)
        if (slot.state == State::eRecorded && std::find(secondaries, secondaries + count, slot.command) != secondaries + count)
            slot.command = primary;
}

void InputRing::Submitting(const VkCommandBuffer* commands, uint32_t count, const VkSemaphore* signals, uint32_t signalCount) noexcept
{
    std::lock_guard lock(mutex_);
    ++batch_;
    if (commands)
        for (FoundSlot& slot : found_)
            if (slot.state == State::eRecorded && std::find(commands, commands + count, slot.command) != commands + count) {
                slot.state = State::eSubmitted;
                slot.batch = batch_;
            }
    if (commands)
        for (Slot& slot : slots_)
            if (slot.state == State::eRecorded && std::find(commands, commands + count, slot.command) != commands + count) {
                slot.state = State::eSubmitted;
                slot.batch = batch_;
            }
    try {
        // A game has a few semaphores and uses them again and again.
        if (signalled_.size() > 4096) signalled_.clear();
        for (uint32_t i = 0; signals && i < signalCount; ++i) signalled_[signals[i]] = batch_;
    } catch (...) { signalled_.clear(); }
}

bool InputRing::Take(const VkSemaphore* waits, uint32_t count, Taken& out) noexcept
{
    std::lock_guard lock(mutex_);
    // The last submission that is this present's. With none of its semaphores known, everything submitted so far.
    uint64_t last = 0;
    for (uint32_t i = 0; waits && i < count; ++i)
        if (const auto found = signalled_.find(waits[i]); found != signalled_.end()) last = std::max(last, found->second);
    if (!last) last = batch_;
    Slot* best = nullptr;
    const auto area = [](const Slot& slot) { return uint64_t(slot.inputs.renderWidth) * slot.inputs.renderHeight; };
    for (Slot& slot : slots_) {
        if (slot.state == State::eRecorded) {
            // Recorded and never submitted: the game may still hold the command buffer, so the slot is not used again.
            if (++slot.waited == kWaitedLimit) {
                uint32_t held = 0;
                for (const Slot& other : slots_) held += other.state == State::eRecorded && other.waited >= kWaitedLimit;
                if (held > kSlots / 2) GiveUp("their command buffers are not seen being submitted");
            }
            continue;
        }
        if (slot.state != State::eSubmitted || slot.batch > last) continue;
        slot.state = State::eTaken;
        if (slot.batch <= takenBatch_) continue;   // an earlier present's: that one was made without it
        if (best) ++extra_;
        if (!best || area(slot) > area(*best) || (area(slot) == area(*best) && slot.serial > best->serial)) best = &slot;
    }
    // The observer's, where the game handed nothing over: the depth and the vectors with the most behind them.
    FoundSlot* depth = nullptr;
    FoundSlot* motion = nullptr;
    for (FoundSlot& slot : found_) {
        slot.converting = false;
        if (slot.state == State::eRecorded && ++slot.waited >= kWaitedLimit) {
            // Recorded into a command buffer the game threw away, or not seen submitted: it stays out of use.
            continue;
        }
        if (slot.state != State::eSubmitted || slot.batch > last) continue;
        slot.state = State::eTaken;
        if (slot.batch <= takenBatch_ || best) continue;
        FoundSlot*& chosen = slot.found.motion ? motion : depth;
        if (!chosen || slot.found.draws > chosen->found.draws || (slot.found.draws == chosen->found.draws && slot.serial > chosen->serial))
            chosen = &slot;
    }
    takenBatch_ = std::max(takenBatch_, last);
    if (!best && depth) {
        out = Taken{};
        depth->converting = true;
        out.depth = depth->shared.resource.Get();
        out.foundDepth = depth->found;
        if (motion) {
            motion->converting = true;
            out.motion = motion->shared.resource.Get();
            out.motionFormat = motion->shared.format;
            out.foundMotion = motion->found;
        }
        ++foundTaken_;
        return true;
    }
    if (!best) { ++empty_; return false; }
    ++taken_;
    out.depth = best->depth.resource.Get();
    out.motion = best->motion.resource.Get();
    out.motionFormat = best->motion.format;
    out.inputs = best->inputs;
    out.runtime = best->runtime;
    return true;
}

void InputRing::Release(uint64_t value) noexcept
{
    std::lock_guard lock(mutex_);
    for (Slot& slot : slots_)
        if (slot.state == State::eTaken) {
            slot.state = State::eFree;
            slot.release = value;
            slot.command = VK_NULL_HANDLE;
        }
    for (FoundSlot& slot : found_)
        if (slot.state == State::eTaken) {
            slot.state = State::eFree;
            slot.converting = false;
            slot.release = value;
            slot.command = VK_NULL_HANDLE;
        }
}

void InputRing::Describe(char* text, size_t count) noexcept
{
    std::lock_guard lock(mutex_);
    snprintf(text, count, "inputs calls=%llu copied=%llu used=%llu extra=%llu none=%llu full=%llu%s found copies=%llu used=%llu full=%llu", static_cast<unsigned long long>(calls_),
        static_cast<unsigned long long>(recorded_), static_cast<unsigned long long>(taken_), static_cast<unsigned long long>(extra_),
        static_cast<unsigned long long>(empty_), static_cast<unsigned long long>(full_), Recording() ? "" : " stopped",
        static_cast<unsigned long long>(foundCopies_), static_cast<unsigned long long>(foundTaken_), static_cast<unsigned long long>(foundFull_));
}
}
