/* Unsupported DX operations cannot touch legacy
 * contexts or treat view IDs as surface IDs. See svga3_dx.h for wire sources. */
#include "svga3_dx.h"
#include "svga3_device.h"
#include "svga3_gb.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
namespace svga3_vlkn {

constexpr size_t maxGuestShaderBytes = 16 * 1024;

static Svga3VlknStatus copyBuffer(::Svga3VlknDevice *dev, const SVGA3dCmdDXBufferCopy &copy)
{
    const auto *src = dev->surfaceMgr->getSurface(copy.srcSid);
    const auto *dst = dev->surfaceMgr->getSurface(copy.dstSid);
    if (!src || !dst) return SVGA3_VLKN_ERROR_NOT_FOUND;
    if (src->svgaFormat() != SVGA3D_BUFFER || dst->svgaFormat() != SVGA3D_BUFFER)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    // Buffer allocation can exceed the guest-defined size.
    if (uint64_t(copy.srcOffset) + copy.width > src->getMipInfo(0)->width ||
        uint64_t(copy.dstOffset) + copy.width > dst->getMipInfo(0)->width)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (!copy.width) return SVGA3_VLKN_SUCCESS;

    SVGA3dCopyBox box{};
    box.srcx = copy.srcOffset;
    box.x = copy.dstOffset;
    box.w = copy.width;
    return dev->surfaceMgr->copy(copy.srcSid, copy.dstSid, &box, 1);
}

static Svga3VlknStatus copyRegion(::Svga3VlknDevice *dev, const SVGA3dCmdDXPredCopyRegion &copy)
{
    auto pending = svga3_gb_finish_upload(dev, copy.srcSid);
    if (pending != SVGA3_VLKN_SUCCESS) return pending;
    const auto *src = dev->surfaceMgr->getSurface(copy.srcSid);
    const auto *dst = dev->surfaceMgr->getSurface(copy.dstSid);
    if (!src || !dst) return SVGA3_VLKN_ERROR_NOT_FOUND;

    const auto &box = copy.box;
    if (src->svgaFormat() == SVGA3D_BUFFER && dst->svgaFormat() == SVGA3D_BUFFER) {
        if (copy.srcSubresource || copy.dstSubresource ||
            box.srcy || box.srcz || box.y || box.z || box.h != 1 || box.d != 1)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        return copyBuffer(dev, {copy.dstSid, copy.srcSid, box.x, box.srcx, box.w});
    }
    if (!src->image() || !dst->image() || !box.w || !box.h || !box.d)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    // A color copy replaces every texel in its box. A depth copy may not:
    // stencil is copied only when both surfaces have it.
    if (dst->isDepthStencil()) {
        pending = svga3_gb_finish_upload(dev, copy.dstSid);
        if (pending != SVGA3_VLKN_SUCCESS) return pending;
    }
    const uint32_t srcLevels = src->mipLevels();
    const uint32_t dstLevels = dst->mipLevels();
    const auto status = dev->surfaceMgr->copy(copy.srcSid, copy.dstSid, &box, 1,
                                 copy.srcSubresource % srcLevels, copy.srcSubresource / srcLevels,
                                 copy.dstSubresource % dstLevels, copy.dstSubresource / dstLevels, true);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    return svga3_gb_finish_upload_outside(dev, copy.dstSid, box.x, box.y, box.w, box.h);
}

static Svga3VlknStatus copyResource(::Svga3VlknDevice *dev, uint32_t dstSid, uint32_t srcSid)
{
    const auto *src = dev->surfaceMgr->getSurface(srcSid);
    const auto *dst = dev->surfaceMgr->getSurface(dstSid);
    if (!src || !dst) return SVGA3_VLKN_ERROR_NOT_FOUND;
    if (src == dst) return SVGA3_VLKN_SUCCESS;
    if (src->mipLevels() != dst->mipLevels() || src->arrayLayers() != dst->arrayLayers() || src->width() != dst->width() ||
        src->height() != dst->height() || src->depth() != dst->depth())
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    if (src->svgaFormat() == SVGA3D_BUFFER && dst->svgaFormat() == SVGA3D_BUFFER)
        return copyBuffer(dev, {dstSid, srcSid, 0, 0, src->width()});
    if (!src->image() || !dst->image() || !src->copyCompatibleFormat(*dst) ||
        src->isVolumeImage() != dst->isVolumeImage())
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    for (uint32_t mip = 0; mip < src->mipLevels(); ++mip) {
        const auto *s = src->getMipInfo(mip);
        const auto *d = dst->getMipInfo(mip);
        if (!s || !d || s->width != d->width || s->height != d->height || s->depth != d->depth)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    for (uint32_t mip = 0; mip < src->mipLevels(); ++mip) {
        const auto *shape = src->getMipInfo(mip);
        const SVGA3dCopyBox box{0, 0, 0, shape->width, shape->height, shape->depth, 0, 0, 0};
        for (uint32_t face = 0; face < src->arrayLayers(); ++face) {
            const auto status = dev->surfaceMgr->copy(srcSid, dstSid, &box, 1, mip, face, mip, face, true);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus transferFromBuffer(::Svga3VlknDevice *dev, const uint8_t *data, size_t size)
{
    struct Transfer {
        uint32_t srcSid, srcOffset, srcPitch, srcSlicePitch, dstSid, subresource;
        Svga3GbBox box;
    } transfer;
    if (size != sizeof(transfer)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&transfer, data, size);
    auto *src = dev->surfaceMgr->getSurface(transfer.srcSid);
    auto *dst = dev->surfaceMgr->getSurface(transfer.dstSid);
    if (!src || !dst) return SVGA3_VLKN_ERROR_NOT_FOUND;
    if (src->svgaFormat() != SVGA3D_BUFFER || !src->buffer() || !dst->image())
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    const uint32_t level = transfer.subresource % dst->mipLevels();
    const uint32_t layer = transfer.subresource / dst->mipLevels();
    const auto *mip = dst->getMipInfo(level);
    const auto &box = transfer.box;
    if (layer >= dst->arrayLayers() || !mip || !box.w || !box.h || !box.d ||
        uint64_t(box.x) + box.w > mip->width || uint64_t(box.y) + box.h > mip->height ||
        uint64_t(box.z) + box.d > mip->depth)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint32_t block = svga3_format_is_compressed(dst->svgaFormat()) ? 4 : 1;
    const uint32_t bytes = svga3_format_bytes_per_pixel(dst->svgaFormat());
    if (!bytes || transfer.srcOffset % bytes || transfer.srcPitch % bytes ||
        box.x % block || box.y % block ||
        (box.w % block && box.x + box.w != mip->width) || (box.h % block && box.y + box.h != mip->height))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint64_t rowBytes = uint64_t((box.w + block - 1) / block) * bytes;
    const uint32_t rows = (box.h + block - 1) / block;
    const uint32_t pitch = transfer.srcPitch;
    const uint32_t slice = transfer.srcSlicePitch;
    if (pitch < rowBytes || (box.d > 1 && (slice % pitch || slice / pitch < rows)))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint64_t readSize = uint64_t(box.d - 1) * slice + uint64_t(rows - 1) * pitch + rowBytes;
    const uint64_t rowLength = uint64_t(pitch / bytes) * block;
    const uint64_t imageHeight = box.d > 1 ? uint64_t(slice / pitch) * block : 0;
    if (uint64_t(transfer.srcOffset) + readSize > src->width() || rowLength > UINT32_MAX || imageHeight > UINT32_MAX)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    dev->contextMgr->endAllRenderPasses();
    if (dst->isDepthStencil()) {
        /* Vulkan copies depth and stencil as separate planes, so the guest's
         * packed texels need the same conversion as an ordinary upload. */
        if (box.d != 1) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        std::vector<uint8_t> texels(readSize);
        const SVGA3dBox range{transfer.srcOffset, 0, 0, uint32_t(readSize), 1, 1};
        const auto status = src->dmaDownload(0, &range, texels.data(), readSize);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        const SVGA3dBox area{box.x, box.y, box.z, box.w, box.h, box.d};
        return dst->dmaUpload(level, &area, texels.data(), pitch, false, layer);
    }
    auto &backend = *dev->backend;
    const auto cb = backend.getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const auto &vk = backend.dispatch();
    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = src->buffer();
    barrier.offset = transfer.srcOffset;
    barrier.size = readSize;
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
    dst->transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.bufferOffset = transfer.srcOffset;
    region.bufferRowLength = uint32_t(rowLength);
    region.bufferImageHeight = uint32_t(imageHeight);
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
    region.imageOffset = {int32_t(box.x), int32_t(box.y), int32_t(box.z)};
    region.imageExtent = {box.w, box.h, box.d};
    vk.vkCmdCopyBufferToImage(cb, src->buffer(), dst->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    src->markBoundForDraw(backend.recordingSerial());
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus transferSubresource(::Svga3VlknDevice *dev, uint32_t cmd,
                                           const uint8_t *data, size_t size)
{
    struct Subresource {
        uint32_t sid, index;
        Svga3GbBox box;
    } wire{};
    const bool update = cmd == SVGA_3D_CMD_DX_UPDATE_SUBRESOURCE;
    const size_t expected = update ? sizeof(wire) : 2 * sizeof(uint32_t);
    if (size != expected) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&wire, data, size);
    const auto surface = dev->gbSurfaces.find(wire.sid);
    if (surface == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const auto &properties = surface->second;
    const uint32_t face = wire.index / properties.mipLevels;
    const uint32_t mip = wire.index % properties.mipLevels;
    if (face >= properties.faces) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    const Svga3GbImageBox region{{wire.sid, face, mip}, wire.box};
    if (cmd == SVGA_3D_CMD_DX_INVALIDATE_SUBRESOURCE) return SVGA3_VLKN_SUCCESS;
    size_t read = 0;
    return svga3_gb_dispatch(dev, update ? SVGA_3D_CMD_UPDATE_GB_IMAGE : SVGA_3D_CMD_READBACK_GB_IMAGE,
                            reinterpret_cast<const uint8_t *>(&region),
                            update ? sizeof(region) : sizeof(region.image), &read);
}

static bool validViewport(const DxViewport &viewport)
{
    return std::isfinite(viewport.x) && std::isfinite(viewport.y) &&
           std::isfinite(viewport.width) && std::isfinite(viewport.height) &&
           viewport.width >= 0 && viewport.height >= 0 &&
           viewport.minDepth >= 0 && viewport.minDepth <= 1 &&
           viewport.maxDepth >= 0 && viewport.maxDepth <= 1;
}

static bool validScissor(const DxScissorRect &rect)
{
    return rect.left <= rect.right && rect.top <= rect.bottom;
}

template <typename T, size_t capacity>
static Svga3VlknStatus setRasterAreas(const uint8_t *payload, size_t size,
                                     std::array<T, capacity> &areas, size_t &count,
                                     bool (*valid)(const T &))
{
    constexpr size_t headerSize = sizeof(uint32_t);
    if (size < headerSize || (size - headerSize) % sizeof(T))
        return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    const size_t newCount = (size - headerSize) / sizeof(T);
    if (newCount > capacity) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    std::array<T, capacity> next{};
    memcpy(next.data(), payload + headerSize, newCount * sizeof(T));
    for (size_t i = 0; i < newCount; ++i) {
        if (!valid(next[i])) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    areas = next;
    count = newCount;
    return SVGA3_VLKN_SUCCESS;
}

void svga3_dx_forget_surface(::Svga3VlknDevice *dev, uint32_t sid)
{
    for (auto &[cid, context] : dev->dxContexts) {
        for (auto &[id, view] : context.renderTargetViews) {
            if (view.sid == sid) view.sid = SVGA3D_INVALID_ID;
        }
        for (auto &[id, view] : context.depthStencilViews) {
            if (view.target.sid == sid) view.target.sid = SVGA3D_INVALID_ID;
        }
        for (auto &target : context.streamTargets) {
            if (target.sid == sid) target = {};
        }
        for (auto &[id, view] : context.shaderResourceViews) {
            if (view.sid == sid) view.sid = SVGA3D_INVALID_ID;
        }
    }
}

static bool isSrgbView(const VlknSurface &surface, SVGA3dSurfaceFormat format)
{
    const bool srgb = format == SVGA3D_R8G8B8A8_UNORM_SRGB ||
                      format == SVGA3D_B8G8R8A8_UNORM_SRGB || format == SVGA3D_B8G8R8X8_UNORM_SRGB ||
                      format == SVGA3D_BC1_UNORM_SRGB || format == SVGA3D_BC2_UNORM_SRGB ||
                      format == SVGA3D_BC3_UNORM_SRGB;
    return srgb && svga3_format_to_vk(format) == surface.viewFormat(true);
}

static bool compatibleColorView(const VlknSurface &surface, SVGA3dSurfaceFormat format)
{
    return format == surface.svgaFormat() || isSrgbView(surface, format) ||
           svga3_format_to_vk(format) == surface.vkFormat();
}

// Guests send integer clears as floats. Mesa converts through a signed integer,
// so a negative unsigned component means its two's complement value.
static void convertIntegerClear(SVGA3dSurfaceFormat format, VkClearColorValue &color)
{
    const auto type = svga3_dx_component_type(format);
    if (type == DxComponentType::Float) return;
    std::array<uint32_t, 4> bits{32, 32, 32, 32};
    switch (format) {
    case SVGA3D_R10G10B10A2_UINT: bits = {10, 10, 10, 2}; break;
    case SVGA3D_R8G8B8A8_UINT: case SVGA3D_R8G8B8A8_SINT: case SVGA3D_R8G8_UINT:
    case SVGA3D_R8G8_SINT: case SVGA3D_R8_UINT: case SVGA3D_R8_SINT: bits.fill(8); break;
    case SVGA3D_R16G16B16A16_UINT: case SVGA3D_R16G16B16A16_SINT: case SVGA3D_R16G16_UINT:
    case SVGA3D_R16G16_SINT: case SVGA3D_R16_UINT: case SVGA3D_R16_SINT: bits.fill(16); break;
    default: break;
    }
    for (size_t i = 0; i < 4; ++i) {
        const auto value = int64_t(std::clamp(color.float32[i], -0x1p31f, 0x1p32f));
        if (type == DxComponentType::Sint) {
            const int64_t limit = int64_t(1) << (bits[i] - 1);
            color.int32[i] = int32_t(std::clamp(value, -limit, limit - 1));
        } else {
            const int64_t wrapped = value < 0 ? value + (int64_t(1) << 32) : value;
            color.uint32[i] = uint32_t(std::min(wrapped, (int64_t(1) << bits[i]) - 1));
        }
    }
}

static Svga3VlknStatus clearVolumeSlice(::Svga3VlknDevice *dev, VlknSurface &surface,
                                          const DxRenderTargetView &target, VkClearColorValue color)
{
    if (target.layerCount != 1) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    const auto view = surface.getRenderTargetView(target.mip, target.firstLayer, target.srgb);
    if (!view) return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
    auto &backend = *dev->backend;
    dev->contextMgr->endAllRenderPasses();
    const auto status = backend.prepareDxDraw();
    if (status != SVGA3_VLKN_SUCCESS) return status;
    const auto cb = backend.getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const auto &vk = backend.dispatch();
    const auto device = backend.device();
    constexpr auto layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkAttachmentDescription attachment{
        0, surface.viewFormat(target.srgb), VK_SAMPLE_COUNT_1_BIT,
        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, layout, layout,
    };
    const VkAttachmentReference reference{0, layout};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    VkRenderPassCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    info.attachmentCount = info.subpassCount = 1;
    info.pAttachments = &attachment;
    info.pSubpasses = &subpass;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (vk.vkCreateRenderPass(device, &info, nullptr, &pass) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_PIPELINE_CREATION;

    const auto *mip = surface.getMipInfo(target.mip);
    VkFramebufferCreateInfo frame{};
    frame.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    frame.renderPass = pass;
    frame.attachmentCount = frame.layers = 1;
    frame.pAttachments = &view;
    frame.width = mip->width;
    frame.height = mip->height;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    if (vk.vkCreateFramebuffer(device, &frame, nullptr, &framebuffer) != VK_SUCCESS) {
        vk.vkDestroyRenderPass(device, pass, nullptr);
        return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
    }

    surface.transitionLayout(cb, layout);
    VkClearValue value{};
    value.color = color;
    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = pass;
    begin.framebuffer = framebuffer;
    begin.renderArea = {{0, 0}, {mip->width, mip->height}};
    begin.clearValueCount = 1;
    begin.pClearValues = &value;
    backend.retireDrawPipeline(VK_NULL_HANDLE, VK_NULL_HANDLE, pass, framebuffer, VK_NULL_HANDLE);
    backend.cmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    backend.cmdEndRenderPass(cb);
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus renderTargetCommand(::Svga3VlknDevice *dev, DxContext &context,
                                           uint32_t cmd, const uint8_t *data, size_t size)
{
    if (size < sizeof(uint32_t)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    uint32_t id;
    memcpy(&id, data, sizeof(id));

    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW: {
        struct DefineView {
            uint32_t id, sid, format, dimension, mip, firstLayer, layerCount;
        } define;
        if (size != sizeof(define)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&define, data, size);
        constexpr uint32_t texture1D = 2, texture3D = 4, textureCube = 5;
        if (define.dimension < texture1D || define.dimension > textureCube)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        const auto *surface = dev->surfaceMgr->getSurface(define.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto *mip = surface->getMipInfo(define.mip);
        const bool volume = surface->isVolumeImage();
        if (define.id == SVGA3D_INVALID_ID || !surface->image() || !mip || volume != (define.dimension == texture3D) ||
            surface->isDepthStencil() || svga3_format_is_compressed(surface->svgaFormat()) ||
            !compatibleColorView(*surface, static_cast<SVGA3dSurfaceFormat>(define.format)) || !define.layerCount ||
            uint64_t(define.firstLayer) + define.layerCount > (volume ? mip->depth : surface->arrayLayers()))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (context.renderTargetViews.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (context.renderTargetViews.size() >= DxContext::maxRenderTargetViews)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        context.renderTargetViews.emplace(id, DxRenderTargetView{
            define.sid, define.mip, define.firstLayer, define.layerCount, define.format, define.dimension,
            isSrgbView(*surface, static_cast<SVGA3dSurfaceFormat>(define.format))
        });
        return SVGA3_VLKN_SUCCESS;
    }

    case SVGA_3D_CMD_DX_DESTROY_RENDER_TARGET_VIEW:
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!context.renderTargetViews.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        for (auto &bound : context.renderTargets) {
            if (bound == id) bound = SVGA3D_INVALID_ID;
        }
        return SVGA3_VLKN_SUCCESS;

    case SVGA_3D_CMD_DX_SET_RENDER_TARGETS: {
        if (size % sizeof(id) || size > (context.renderTargets.size() + 1) * sizeof(id))
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (id != SVGA3D_INVALID_ID) {
            const auto depth = context.depthStencilViews.find(id);
            if (depth == context.depthStencilViews.end() || depth->second.target.sid == SVGA3D_INVALID_ID)
                return SVGA3_VLKN_ERROR_NOT_FOUND;
        }
        auto ids = context.renderTargets;
        ids.fill(SVGA3D_INVALID_ID);
        memcpy(ids.data(), data + sizeof(id), size - sizeof(id));
        for (auto viewId : ids) {
            if (viewId == SVGA3D_INVALID_ID) continue;
            const auto view = context.renderTargetViews.find(viewId);
            if (view == context.renderTargetViews.end() || view->second.sid == SVGA3D_INVALID_ID)
                return SVGA3_VLKN_ERROR_NOT_FOUND;
        }
        context.renderTargets = ids;
        context.depthStencilTarget = id;
        return SVGA3_VLKN_SUCCESS;
    }

    case SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW: {
        VkClearColorValue color{};
        if (size != sizeof(id) + sizeof(color)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        const auto view = context.renderTargetViews.find(id);
        if (view == context.renderTargetViews.end() || view->second.sid == SVGA3D_INVALID_ID)
            return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto &target = view->second;
        auto *surface = dev->surfaceMgr->getSurface(target.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&color, data + sizeof(id), sizeof(color));
        for (float value : color.float32) {
            if (!std::isfinite(value)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        if (surface->svgaFormat() == SVGA3D_ALPHA8 || surface->svgaFormat() == SVGA3D_A8_UNORM) color.float32[0] = color.float32[3];
        convertIntegerClear(surface->svgaFormat(), color);

        if (surface->isVolumeImage()) return clearVolumeSlice(dev, *surface, target, color);
        if (target.srgb && surface->vkFormat() != surface->viewFormat(true)) {
            for (size_t i = 0; i < 3; ++i) {
                const float linear = std::clamp(color.float32[i], 0.0f, 1.0f);
                color.float32[i] = linear <= 0.0031308f ? 12.92f * linear :
                    1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
            }
        }

        dev->contextMgr->endAllRenderPasses();
        const VkCommandBuffer cb = dev->backend->getActiveCommandBuffer();
        if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        constexpr auto layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        surface->transitionLayout(cb, layout);
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, target.mip, 1,
                                            target.firstLayer, target.layerCount};
        dev->backend->dispatch().vkCmdClearColorImage(cb, surface->image(), layout, &color, 1, &range);
        // Only surfaces with a single image have pending uploads.
        return svga3_gb_finish_upload_outside(dev, target.sid, 0, 0, surface->width(), surface->height());
    }

    default:
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}

static Svga3VlknStatus depthViewCommand(::Svga3VlknDevice *dev, DxContext &context,
                                        uint32_t cmd, const uint8_t *data, size_t size)
{
    auto &views = context.depthStencilViews;
    if (cmd == SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_VIEW) {
        struct Define {
            uint32_t id, sid, format, dimension, mip, firstLayer, layerCount, flags;
        } define;
        if (size != sizeof(define)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&define, data, size);
        const auto *surface = dev->surfaceMgr->getSurface(define.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        constexpr uint32_t texture1D = 2, texture2D = 3;
        const bool dimensionOk = define.dimension == (surface->is1DImage() ? texture1D : texture2D);
        const bool compatible = define.format == surface->svgaFormat() ||
            (surface->svgaFormat() == SVGA3D_R24G8_TYPELESS && define.format == SVGA3D_D24_UNORM_S8_UINT);
        if (define.id == SVGA3D_INVALID_ID || !dimensionOk ||
            !surface->image() || !surface->isDepthStencil() || surface->isVolumeImage() ||
            !compatible || define.mip >= surface->mipLevels() ||
            !define.layerCount || uint64_t(define.firstLayer) + define.layerCount > surface->arrayLayers() ||
            (define.flags & ~3u))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (views.count(define.id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (views.size() >= DxContext::maxRenderTargetViews) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        views.emplace(define.id, DxDepthStencilView{
            {define.sid, define.mip, define.firstLayer, define.layerCount, define.format, define.dimension},
            define.flags
        });
        return SVGA3_VLKN_SUCCESS;
    }

    if (cmd == SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_VIEW) {
        uint32_t id;
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&id, data, size);
        if (!views.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (context.depthStencilTarget == id) context.depthStencilTarget = SVGA3D_INVALID_ID;
        return SVGA3_VLKN_SUCCESS;
    }

    struct Clear {
        uint16_t flags, stencil;
        uint32_t id;
        float depth;
    } clear;
    if (size != sizeof(clear)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&clear, data, size);
    const auto view = views.find(clear.id);
    if (view == views.end() || view->second.target.sid == SVGA3D_INVALID_ID)
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    auto *surface = dev->surfaceMgr->getSurface(view->second.target.sid);
    if (!surface || !surface->image() || surface->isVolumeImage())
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    constexpr uint32_t depth = SVGA3D_CLEAR_DEPTH, stencil = SVGA3D_CLEAR_STENCIL;
    if (!(clear.flags & (depth | stencil)) || clear.flags & ~(depth | stencil | SVGA3D_CLEAR_COLOR))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    VkImageAspectFlags aspects = 0;
    if (clear.flags & depth) {
        if (view->second.readOnly & 1 || !std::isfinite(clear.depth) || clear.depth < 0 || clear.depth > 1)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    if (clear.flags & stencil) {
        if (view->second.readOnly & 2 || !(surface->nativeAspectMask() & VK_IMAGE_ASPECT_STENCIL_BIT))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    const uint32_t sid = view->second.target.sid;
    if (aspects != surface->nativeAspectMask()) {   // the clear keeps the other aspect
        const auto status = svga3_gb_finish_upload(dev, sid);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }

    dev->contextMgr->endAllRenderPasses();
    const auto cb = dev->backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    constexpr auto layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    surface->transitionLayout(cb, layout);
    const auto &target = view->second.target;
    const VkImageSubresourceRange range{aspects, target.mip, 1, target.firstLayer, target.layerCount};
    const VkClearDepthStencilValue value{clear.depth, uint32_t(clear.stencil) & 255};
    dev->backend->dispatch().vkCmdClearDepthStencilImage(cb, surface->image(), layout, &value, 1, &range);
    return svga3_gb_finish_upload_outside(dev, sid, 0, 0, surface->width(), surface->height());
}

static Svga3VlknStatus shaderResourceCommand(::Svga3VlknDevice *dev, DxContext &context,
                                             uint32_t cmd, const uint8_t *data, size_t size)
{
    uint32_t id;
    if (size < sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&id, data, sizeof(id));
    auto &views = context.shaderResourceViews;
    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_SHADER_RESOURCE_VIEW: {
        struct Define {
            uint32_t id, sid, format, dimension, firstMip, firstLayer, mipCount, layerCount;
        } define;
        if (size != sizeof(define)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&define, data, size);
        constexpr uint32_t texture1D = 2, textureCube = 5;
        if (define.dimension < texture1D || define.dimension > textureCube)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        const auto *surface = dev->surfaceMgr->getSurface(define.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto format = surface->svgaFormat();
        const bool compatible = (surface->isDepthStencil() ? define.format == format :
            compatibleColorView(*surface, static_cast<SVGA3dSurfaceFormat>(define.format))) ||
            ((format == SVGA3D_D16_UNORM || format == SVGA3D_Z_D16) && define.format == SVGA3D_R16_UNORM) ||
            (format == SVGA3D_D32_FLOAT && define.format == SVGA3D_R32_FLOAT) ||
            (format == SVGA3D_D32_FLOAT_S8X24_UINT &&
             (define.format == SVGA3D_R32_FLOAT_X8X24 || define.format == SVGA3D_X32_G8X24_UINT)) ||
            ((format == SVGA3D_D24_UNORM_S8_UINT || format == SVGA3D_R24G8_TYPELESS) &&
             (define.format == SVGA3D_R24_UNORM_X8 || define.format == SVGA3D_X24_G8_UINT));
        if (id == SVGA3D_INVALID_ID || !surface->image() || !compatible ||
            !define.mipCount || uint64_t(define.firstMip) + define.mipCount > surface->mipLevels() ||
            !define.layerCount || uint64_t(define.firstLayer) + define.layerCount > surface->arrayLayers())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (views.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (views.size() >= 4096) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        views.emplace(id, DxShaderResourceView{
            define.sid, define.firstMip, define.mipCount, define.firstLayer, define.layerCount,
            define.format, define.dimension,
            isSrgbView(*surface, static_cast<SVGA3dSurfaceFormat>(define.format))
        });
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_DESTROY_SHADER_RESOURCE_VIEW:
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!views.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        for (auto &stage : context.shaderResources) {
            for (auto &slot : stage) {
                if (slot == id) slot = SVGA3D_INVALID_ID;
            }
        }
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_SET_SHADER_RESOURCES: {
        if (size < 2 * sizeof(id) || size % sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        uint32_t type;
        memcpy(&type, data + sizeof(id), sizeof(id));
        if (!type || type > context.shaderResources.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto &stage = context.shaderResources[type - 1];
        const size_t count = size / sizeof(id) - 2;
        if (id >= stage.size() || count > stage.size() - id) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto updated = stage;
        memcpy(updated.data() + id, data + 2 * sizeof(id), count * sizeof(id));
        for (size_t i = 0; i < count; ++i) {
            const uint32_t viewId = updated[id + i];
            if (viewId == SVGA3D_INVALID_ID) continue;
            auto view = views.find(viewId);
            if (view == views.end() || view->second.sid == SVGA3D_INVALID_ID)
                return SVGA3_VLKN_ERROR_NOT_FOUND;
        }
        stage = updated;
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_GEN_MIPS: {
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        const auto view = views.find(id);
        if (view == views.end() || view->second.sid == SVGA3D_INVALID_ID)
            return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto &image = view->second;
        return dev->surfaceMgr->generateMipmaps(image.sid, SVGA3D_TEX_FILTER_LINEAR,
                                                image.firstMip, image.mipCount,
                                                image.firstLayer, image.layerCount, true);
    }
    default:
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}

static Svga3VlknStatus depthStateCommand(DxContext &context, uint32_t cmd,
                                         const uint8_t *data, size_t size)
{
    uint32_t id;
    if (size < sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&id, data, sizeof(id));
    auto &states = context.depthStencilStates;
    if (cmd == SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_STATE) {
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!states.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (context.depthStencilState == id) context.depthStencilState = SVGA3D_INVALID_ID;
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_DEPTH_STENCIL_STATE) {
        if (size != 2 * sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (id != SVGA3D_INVALID_ID && !states.count(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&context.stencilReference, data + sizeof(id), sizeof(id));
        context.depthStencilState = id;
        return SVGA3_VLKN_SUCCESS;
    }

    struct WireState {
        uint8_t depthEnable, depthWrite, depthCompare, stencilEnable;
        uint8_t frontEnable, backEnable, readMask, writeMask;
        uint8_t front[4], back[4]; // fail, depth fail, pass, compare
    } wire;
    if (size != sizeof(id) + sizeof(wire)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&wire, data + sizeof(id), sizeof(wire));
    if (id == SVGA3D_INVALID_ID || wire.depthEnable > 1 || wire.depthWrite > 1 ||
        wire.stencilEnable > 1 || wire.frontEnable > 1 || wire.backEnable > 1 ||
        (wire.depthEnable && (wire.depthCompare < 1 || wire.depthCompare > 8)))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    VkPipelineDepthStencilStateCreateInfo state{};
    state.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    state.depthTestEnable = wire.depthEnable;
    state.depthWriteEnable = wire.depthEnable && wire.depthWrite;
    state.depthCompareOp = wire.depthEnable ? VkCompareOp(wire.depthCompare - 1) : VK_COMPARE_OP_ALWAYS;
    state.stencilTestEnable = wire.stencilEnable;
    auto setFace = [&](bool enabled, const uint8_t (&ops)[4], VkStencilOpState &face) {
        if (!wire.stencilEnable || !enabled) {
            face.compareOp = VK_COMPARE_OP_ALWAYS;
            return true;
        }
        for (auto op : ops) {
            if (op < 1 || op > 8) return false;
        }
        face.failOp = VkStencilOp(ops[0] - 1);
        face.depthFailOp = VkStencilOp(ops[1] - 1);
        face.passOp = VkStencilOp(ops[2] - 1);
        face.compareOp = VkCompareOp(ops[3] - 1);
        face.compareMask = wire.readMask;
        face.writeMask = wire.writeMask;
        return true;
    };
    if (!setFace(wire.frontEnable, wire.front, state.front) ||
        !setFace(wire.backEnable, wire.back, state.back))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (id >= maxDxTableIds) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (!states.emplace(id, state).second) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
    return SVGA3_VLKN_SUCCESS;
}

static size_t dxAluSourceCount(uint32_t opcode)
{
    switch (opcode) {
    case 25: case 26: case 47: case 54: // exp, frc, log, mov
    case 64: case 65: case 66: case 67: // round
    case 68: case 75: case 129:          // rsq, sqrt, rcp
    case 27: case 28: case 43: case 86:  // float/integer conversion
    case 40: case 59:                    // ineg, not
        return 1;
    case 0: case 14: case 15: case 16: case 17: // add, div, dot products
    case 24: case 29: case 49: case 57:         // float comparisons
    case 51: case 52: case 56:                  // min, max, mul
    case 1: case 60: case 87:                   // and, or, xor
    case 30: case 32: case 33: case 34: case 39: // integer add and comparisons
    case 36: case 37: case 41: case 42: case 85: // signed min/max, shifts
    case 79: case 80: case 83: case 84:          // unsigned comparisons, min/max
        return 2;
    case 35: case 50: case 55: case 82: // signed, float and unsigned multiply-add, movc
        return 3;
    default:
        return 0;
    }
}

// Check instruction framing, register bounds and structured control flow
// before handing the supported DXBC subset to the compiler.
static bool supportedGuestShader(const uint32_t *code, size_t count, uint32_t type,
                                 bool drawParameters, DxGeometryInfo &geometry, size_t &instructionOffset,
                                 uint32_t &clipRegister)
{
    if (count < 2 || code[1] < 3 || code[1] > count || count > maxGuestShaderBytes / sizeof(uint32_t)) return false;
    const size_t codeWords = code[1];
    if (count != codeWords) {
        if (count - codeWords < 4 || code[codeWords] != 0x08a92d12) return false;
        const uint32_t *signature = code + codeWords;
        const uint64_t entries = uint64_t(signature[1]) + signature[2] + signature[3];
        if (signature[3] || entries > 33 || count - codeWords != 4 + entries * 5) return false;
        for (size_t i = 0; i < entries; ++i) {
            const uint32_t *entry = signature + 4 + i * 5;
            const bool input = i < signature[1];
            const bool frontFace = type == 2 && input && entry[1] == 9;
            const bool drawId = type == 1 && input && drawParameters && (entry[1] == 6 || entry[1] == 8);
            const bool scalarSystemValue = frontFace || drawId;
            const bool integerInput = type == 1 && input && !entry[1] && (entry[3] == 1 || entry[3] == 2);
            const bool integerOutput = type == 2 && !input && (entry[3] == 1 || entry[3] == 2);
            const bool unsignedValue = entry[3] == 1 && scalarSystemValue;
            const bool positionValue = entry[1] == 1 && (type == 3 || (type == 2 && input) || (type == 1 && !input));
            if (entry[0] >= 32 || (entry[2] != 15 && !(scalarSystemValue && entry[2] == 1)) ||
                (entry[3] != 3 && !unsignedValue && !integerInput && !integerOutput) || entry[4] ||
                (entry[1] && !positionValue && !scalarSystemValue))
                return false;
        }
    }
    uint32_t inputs = 0, outputs = 0;
    std::array<uint32_t, 16> constants{};
    std::array<uint8_t, 128> resources{};
    std::array<bool, 128> integerResources{};
    uint32_t comparisonSamplers = 0, regularSamplerUses = 0;
    uint32_t samplers = 0, temps = 0, immediateVectors = 0;
    bool position = false, fragmentDepth = false, earlyDepth = false, executable = false;
    uint32_t geometryEmits = 0, stripVertices = 0;
    bool fixedGeometryOutput = true;
    auto finishGeometryStrip = [&] {
        if (stripVertices && stripVertices != geometry.verticesPerPrimitive) fixedGeometryOutput = false;
        if (stripVertices && stripVertices == geometry.verticesPerPrimitive) ++geometry.primitivesPerInvocation;
        stripVertices = 0;
    };
    enum class Flow { If, Else, Loop };
    std::array<Flow, 16> flow{};
    size_t flowDepth = 0, loopDepth = 0;
    auto sourceWords = [&](const uint32_t *src, size_t available) -> size_t {
        if (!available) return 0;
        const uint32_t operand = src[0] & 0x7fffffffu;
        const size_t extra = src[0] >> 31;
        if (extra && (available < 2 || (src[1] & ~0xc0u) != 1)) return 0;
        const auto *indices = src + 1 + extra;
        const uint32_t components = operand & 0xfffu;
        const bool swizzle = (components & 0xfu) == 6;
        const bool single = (components & 0xfu) == 10;
        if (swizzle || single) {
            switch (operand & ~0xfffu) {
            case 0x00100000: // temporary register
                return available >= 2 + extra && indices[0] < temps ? 2 + extra : 0;
            case 0x00101000: // shader input
                return available >= 2 + extra && indices[0] < 32 &&
                       (inputs & (1u << indices[0])) ? 2 + extra : 0;
            case 0x00201000: // geometry input with immediate vertex and register indices
                return available >= 3 + extra && type == 3 && indices[0] < geometry.inputVertices &&
                       indices[1] < 32 && (inputs & (1u << indices[1])) ? 3 + extra : 0;
            case 0x00109000: // immediate constant vector
                return available >= 2 + extra && indices[0] < immediateVectors ? 2 + extra : 0;
            case 0x00208000: // constant buffer with immediate vector index
                return available >= 3 + extra && indices[0] < constants.size() &&
                       indices[1] < constants[indices[0]] ? 3 + extra : 0;
            case 0x06208000: // cb[immediate slot][immediate vector + rN.component]
                // Mesa uses this form for GLSL arrays even with a static CB declaration.
                return available >= 5 + extra && indices[0] < constants.size() &&
                       indices[1] < constants[indices[0]] &&
                       (indices[2] & ~0xff0u) == 0x0010000a && indices[3] < temps ? 5 + extra : 0;
            default:
                return 0;
            }
        }
        if (operand == 0x00004001 && available >= 2 + extra) return 2 + extra;
        if (operand == 0x00004002 && available >= 5 + extra) return 5 + extra;
        return 0;
    };
    auto destinationWords = [&](const uint32_t *operand, size_t available) -> size_t {
        if (!available) return 0;
        if (operand[0] == 0x0000c001 && fragmentDepth) return 1;
        if (available < 2 || !(operand[0] & 0xf0u)) return 0;
        const uint32_t kind = operand[0] & ~0xf0u;
        return ((kind == 0x00100002 && operand[1] < temps) ||
                (kind == 0x00102002 && operand[1] < 32 && (outputs & (1u << operand[1])))) ? 2 : 0;
    };
    for (size_t i = 2; i < code[1];) {
        instructionOffset = i;
        const uint32_t token = code[i];
        if (token == (53 | 3u << 11)) { // immediate constant buffer
            if (executable || immediateVectors || codeWords - i < 2) return false;
            const size_t size = code[i + 1];
            if (size < 6 || size > codeWords - i || (size - 2) % 4) return false;
            immediateVectors = uint32_t((size - 2) / 4);
            i += size;
            continue;
        }
        const size_t instructionWords = (token >> 24) & 0x7f;
        const uint32_t op = token & 0x00FFFFFF;
        if (!instructionWords || instructionWords > code[1] - i) return false;

        const uint32_t opcode = op & 0x7ff;
        const bool sampleOffset = (token >> 31) != 0;
        const uint32_t *ins = code + i;
        size_t length = instructionWords;
        if (sampleOffset) {
            constexpr uint32_t offsetFields = 0xfff << 9;
            if ((opcode != 45 && (opcode < 69 || opcode > 74)) ||
                length < 2 || (ins[1] & ~offsetFields) != 1)
                return false;
            ++ins;
            --length;
        }
        if (opcode >= 88 && opcode <= 106) {
            if (executable) return false;
        } else {
            executable = true;
        }
        const uint32_t resourceDim = op >> 11;
        if (opcode == 88 && (resourceDim == 2 || resourceDim == 3 || (resourceDim >= 5 && resourceDim <= 8)) &&
            type != 3 && length == 4 &&
            ins[1] == 0x00107000 && ins[2] < resources.size() &&
            (ins[3] == 0x1111 || ins[3] == 0x2222 || ins[3] == 0x3333 || ins[3] == 0x4444 || ins[3] == 0x5555) &&
            !resources[ins[2]]) {
            resources[ins[2]] = uint8_t(resourceDim);
            integerResources[ins[2]] = ins[3] == 0x3333 || ins[3] == 0x4444;
        } else if ((op == 90 || op == (90 | 1u << 11)) && type != 3 && length == 3 && ins[1] == 0x00106000 &&
                   ins[2] < 16 && !(samplers & (1u << ins[2]))) {
            samplers |= 1u << ins[2];
            if (op != 90) comparisonSamplers |= 1u << ins[2];
        } else if ((op >= 69 && op <= 72 && type != 3) || ((op == 73 || op == 74) && type == 2)) {
            if (length < 9) return false;
            const bool dest = (ins[1] == 0x001000f2 && ins[2] < temps) ||
                              (ins[1] == 0x001020f2 && ins[2] < 8 && (outputs & (1u << ins[2])));
            const size_t coordWords = sourceWords(ins + 3, length - 7);
            if (!dest || !coordWords) return false;
            const auto *bindings = ins + 3 + coordWords;
            if (bindings[0] != 0x00107e46 || bindings[1] >= resources.size() ||
                !resources[bindings[1]] || bindings[2] != 0x00106000 ||
                bindings[3] >= 16 || !(samplers & (1u << bindings[3]))) return false;
            const bool compare = op == 70 || op == 71;
            const auto dimension = resources[bindings[1]];
            const uint32_t samplerBit = 1u << bindings[3];
            if ((sampleOffset && dimension == 6) ||
                (compare && (dimension == 5 || integerResources[bindings[1]] ||
                             (regularSamplerUses & samplerBit))) ||
                (!compare && (comparisonSamplers & samplerBit)))
                return false;
            // Mesa can emit a plain declaration for a sampler used by SAMPLE_C.
            if (compare) comparisonSamplers |= samplerBit;
            else regularSamplerUses |= samplerBit;
            size_t remaining = length - 7 - coordWords;
            const auto *argument = bindings + 4;
            const size_t argumentCount = op == 69 ? 0 : op == 73 ? 2 : 1;
            for (size_t arg = 0; arg < argumentCount; ++arg) {
                const size_t consumed = sourceWords(argument, remaining);
                if (!consumed) return false;
                argument += consumed;
                remaining -= consumed;
            }
            if (remaining) return false;
        } else if ((op == 45 || (opcode == 61 && (op >> 11) <= 2)) && type != 3) {
            if (length < 7) return false;
            const size_t dest = destinationWords(ins + 1, length - 1);
            if (dest != 2) return false;
            const size_t source = sourceWords(ins + 3, length - 5);
            if (!source || length != 5 + source) return false;
            const auto *resource = ins + 3 + source;
            if ((resource[0] & ~0xff0u) != 0x00107006 || resource[1] >= resources.size() ||
                !resources[resource[1]] || (op == 45 && resources[resource[1]] == 6))
                return false;
        } else if (op == 89 && length == 4 && ins[1] == 0x00208e46 &&
            ins[2] < constants.size() && ins[3] && ins[3] <= 4096 && !constants[ins[2]]) {
            constants[ins[2]] = ins[3];
        } else if (((op == 95 && type == 1) ||
                    (opcode == 98 && type == 2 && (op >> 11) >= 1 && (op >> 11) <= 5)) &&
                   length == 3 && ins[1] == 0x001010f2 && ins[2] < 32) {
            inputs |= 1u << ins[2];
        } else if ((op == (99 | 2u << 11) || op == (100 | 2u << 11)) && type == 2 &&
                   length == 4 && ins[1] == 0x001010f2 && ins[2] < 32 && ins[3] == 1) {
            inputs |= 1u << ins[2];
        } else if ((op == 96 || op == 97) && type == 1 && drawParameters &&
                   length == 4 && (ins[1] == 0x00101012 || ins[1] == 0x001010f2) &&
                   ins[2] < 32 && (ins[3] == 6 || ins[3] == 8)) {
            inputs |= 1u << ins[2];
        } else if ((opcode == 99 || opcode == 100) && (op >> 11) <= 1 && type == 2 &&
                   length == 4 && (ins[1] == 0x00101012 || ins[1] == 0x001010f2) &&
                   ins[2] < 32 && ins[3] == 9) {
            inputs |= 1u << ins[2];
        } else if (type == 3 && opcode == 93 && length == 1) {
            if (geometry.inputVertices) return false;
            switch (op >> 11) {
            case 1: geometry.inputVertices = 1; break;
            case 2: geometry.inputVertices = 2; break;
            case 3: geometry.inputVertices = 3; break;
            case 6: geometry.inputVertices = 4; break;
            case 7: geometry.inputVertices = 6; break;
            default: return false;
            }
        } else if (type == 3 && opcode == 92 && length == 1) {
            if (geometry.verticesPerPrimitive) return false;
            switch (op >> 11) {
            case 3: geometry.verticesPerPrimitive = 2; break;
            case 5: geometry.verticesPerPrimitive = 3; break;
            default: return false;
            }
        } else if (type == 3 && op == 94 && length == 2) {
            if (geometry.maxOutputVertices || !ins[1] || ins[1] > 32) return false;
            geometry.maxOutputVertices = ins[1];
        } else if (type == 3 && (op == 95 || op == 97)) {
            if (length != (op == 95 ? 4u : 5u) || !geometry.inputVertices ||
                ins[1] != 0x002010f2 || ins[2] != geometry.inputVertices || ins[3] >= 32 ||
                (op == 97 && ins[4] != 1)) return false;
            inputs |= 1u << ins[3];
        } else if (op == 103 && (type == 1 || type == 3) && length == 4 && ins[1] == 0x00102012 &&
                   ins[2] < 32 && ins[3] == 2 && count == codeWords) {
            // Mesa emits a scalar SV_ClipDistance without an SVGA signature.
            if (clipRegister != 32 || (outputs & (1u << ins[2]))) return false;
            clipRegister = ins[2];
            outputs |= 1u << clipRegister;
        } else if (op == 103 && type != 2 && length == 4 && ins[1] == 0x001020f2 &&
                   ins[2] < 32 && ins[3] == 1) {
            outputs |= 1u << ins[2];
            if (ins[2] == clipRegister) return false;
            position = true;
        } else if (op == 101 && length == 3 && ins[1] == 0x001020f2 &&
                   ins[2] < (type == 2 ? 8u : 32u) && ins[2] != clipRegister) {
            outputs |= 1u << ins[2];
        } else if (op == 104 && length == 2 && !temps && ins[1] && ins[1] <= 64) {
            temps = ins[1];
        } else if (op == 101 && type == 2 && length == 2 && (ins[1] & ~1u) == 0x0000c000) {
            if (fragmentDepth || earlyDepth) return false;
            fragmentDepth = true;
        } else if (opcode == 106 && length == 1) {
            constexpr uint32_t refactoring = 1u << 11, forceEarlyDepth = 1u << 13;
            if (op & ~(0x7ffu | refactoring | (type == 2 ? forceEarlyDepth : 0))) return false;
            if (op & forceEarlyDepth) {
                if (fragmentDepth) return false;
                earlyDepth = true;
            }
        } else if (op == 77 || op == 38 || op == 78 || op == 81 || op == 107) {
            // sincos, imul, udiv, umul, VMware idiv (sub-opcode 0 of 107, quotient only)
            size_t offset = 1;
            uint32_t mask = 0;
            for (size_t result = 0; result < 2; ++result) {
                if (offset >= length) return false;
                if (op == 107 && (ins[offset] == 0x0000d000) != (result == 1)) return false;
                if (ins[offset] == 0x0000d000) {
                    ++offset;
                    continue;
                }
                const size_t consumed = destinationWords(ins + offset, length - offset);
                if (consumed != 2) return false;
                const uint32_t resultMask = ins[offset] & 0xf0u;
                if (op != 77 && mask && mask != resultMask) return false;
                mask = resultMask;
                offset += consumed;
            }
            const size_t sources = op == 77 ? 1 : 2;
            for (size_t arg = 0; arg < sources; ++arg) {
                const size_t consumed = sourceWords(ins + offset, length - offset);
                if (!consumed) return false;
                offset += consumed;
            }
            if (!mask || offset != length) return false;
        } else if (const size_t operands = dxAluSourceCount(op & ~(1u << 13)) +
                    (type == 2 && (op == 11 || op == 12 || (op >= 122 && op <= 125)))) {
            const size_t destinationSize = destinationWords(ins + 1, length - 1);
            if (!destinationSize) return false;
            size_t offset = 1 + destinationSize;
            for (size_t arg = 0; arg < operands; ++arg) {
                const size_t consumed = sourceWords(ins + offset, length - offset);
                if (!consumed) return false;
                offset += consumed;
            }
            if (offset != length) return false;
        } else if ((op & ~(1u << 18)) == 31) { // if
            if (flowDepth == flow.size() || length < 2 || sourceWords(ins + 1, length - 1) != length - 1)
                return false;
            flow[flowDepth++] = Flow::If;
        } else if (op == 18 && length == 1) { // else
            if (!flowDepth || flow[flowDepth - 1] != Flow::If) return false;
            flow[flowDepth - 1] = Flow::Else;
        } else if (op == 21 && length == 1) { // endif
            if (!flowDepth || flow[flowDepth - 1] == Flow::Loop) return false;
            --flowDepth;
        } else if (op == 48 && length == 1 && type != 3) { // loop
            if (flowDepth == flow.size()) return false;
            flow[flowDepth++] = Flow::Loop;
            ++loopDepth;
        } else if (op == 22 && length == 1) { // endloop
            if (!flowDepth || flow[flowDepth - 1] != Flow::Loop) return false;
            --flowDepth;
            --loopDepth;
        } else if ((op == 2 || op == 7) && length == 1) { // break, continue
            if (!loopDepth) return false;
        } else if (opcode == 3 || opcode == 8) { // conditional break or continue
            if (!loopDepth || (op & ~(0x7ffu | (1u << 18))) || length < 2 ||
                sourceWords(ins + 1, length - 1) != length - 1) return false;
        } else if (op == 58 && length == 1) { // nop
        } else if ((op & ~(1u << 18)) == 13 && type == 2) { // discard
            if (length < 2 || sourceWords(ins + 1, length - 1) != length - 1)
                return false;
        } else if (type == 3 && (op == 9 || op == 19 || op == 20) && length == 1) {
            if (flowDepth) fixedGeometryOutput = false;
            if (op != 9) {
                if (++geometryEmits > geometry.maxOutputVertices) return false;
                ++stripVertices;
            }
            if (op != 19) finishGeometryStrip();
        } else if (op == 62 && length == 1 && i + 1 == code[1]) {
            if (flowDepth) return false;
            if (type == 3) {
                finishGeometryStrip();
                if (!fixedGeometryOutput) geometry.primitivesPerInvocation = 0;
                return position && geometry.inputVertices && geometry.verticesPerPrimitive && geometry.maxOutputVertices &&
                       __builtin_popcount(outputs) <= 31 &&
                       geometry.maxOutputVertices * (4 + 4 * __builtin_popcount(outputs)) <= 1024;
            }
            return type == 2 || position;
        } else {
            return false;
        }
        i += instructionWords;
    }
    return false;
}

static Svga3VlknStatus shaderCommand(::Svga3VlknDevice *dev, DxContext &context,
                                    uint32_t cmd, const uint8_t *data, size_t size)
{
    if (cmd == SVGA_3D_CMD_DX_BIND_SHADER) {
        uint32_t bind[4];
        if (size != sizeof(bind)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(bind, data, size);
        const auto shader = context.shaders.find(bind[1]);
        if (shader == context.shaders.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (bind[2] == SVGA3D_INVALID_ID) {
            dev->dxPipelines.releaseShader(*dev->backend, context, shader->second.generation);
            shader->second.code = {};
            shader->second.words.clear();
            shader->second.geometry = {};
            shader->second.mobid = SVGA3D_INVALID_ID;
            shader->second.offset = 0;
            return SVGA3_VLKN_SUCCESS;
        }
        std::vector<uint32_t> words(shader->second.bytes / sizeof(uint32_t));
        auto status = dev->guestMem->readGuest(GuestMemoryManager::mobPtr(bind[2], bind[3]),
                                               words.data(), shader->second.bytes);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        // The cached shader may include an inferred signature after the
        // fixed-size guest payload. Compare only the bytes supplied by the MOB.
        if (shader->second.words.size() >= words.size() &&
            std::equal(words.begin(), words.end(), shader->second.words.begin())) {
            shader->second.mobid = bind[2];
            shader->second.offset = bind[3];
            return SVGA3_VLKN_SUCCESS;
        }
        DxGeometryInfo geometry;
        size_t instructionOffset = 0;
        uint32_t clipRegister = 32;
        const bool supported = supportedGuestShader(words.data(), words.size(), shader->second.type,
            dev->backend->shaderDrawParameters(), geometry, instructionOffset, clipRegister);
        static const char *trace = std::getenv("SVGA3_VLKN_TRACE_FIFO");
        static const bool traceAllShaders = trace && std::strcmp(trace, "dxbc") == 0;
        static std::atomic<uint32_t> rejectionReports{0};
        if (traceAllShaders || (trace && !supported && rejectionReports.fetch_add(1, std::memory_order_relaxed) < 16)) {
            std::fprintf(stderr, "[DXBC-%s] cid=%u id=%u type=%u words=%zu offset=%zu",
                         supported ? "accepted" : "rejected", bind[0], bind[1], shader->second.type,
                         words.size(), supported ? 0 : instructionOffset);
            const size_t first = !supported && instructionOffset >= 128 ? instructionOffset - 16 : 0;
            for (size_t i = first; i < std::min(words.size(), first + 128); ++i)
                std::fprintf(stderr, " %08x", words[i]);
            std::fputc('\n', stderr);
        }
        if (!supported) return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
        if (clipRegister < 32) {
            if (!dev->backend->features().shaderClipDistance)
                return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
            // DXVK sizes the built-in array from OSGN. Keep the inferred
            // signature with the tokens for subsequent pipeline variants.
            words.insert(words.end(), {0x08a92d12, 0, 1, 0, clipRegister, 2, 1, 3, 0});
        }
        status = compileDxShader(words.data(), words.size(), shader->second.type, shader->second.code);
        if (status == SVGA3_VLKN_SUCCESS) {
            dev->dxPipelines.releaseShader(*dev->backend, context, shader->second.generation);
            shader->second.words = std::move(words);
            shader->second.geometry = geometry;
            shader->second.generation = ++context.shaderGeneration;
            shader->second.mobid = bind[2];
            shader->second.offset = bind[3];
        }
        return status;
    }

    uint32_t fields[3]{};
    const size_t expected = cmd == SVGA_3D_CMD_DX_DEFINE_SHADER ? 12 :
                            cmd == SVGA_3D_CMD_DX_SET_SHADER ? 8 : 4;
    if (size != expected) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(fields, data, size);
    const uint32_t id = fields[0];
    if (cmd == SVGA_3D_CMD_DX_DESTROY_SHADER) {
        const auto shader = context.shaders.find(id);
        if (shader == context.shaders.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        dev->dxPipelines.releaseShader(*dev->backend, context, shader->second.generation);
        context.shaders.erase(shader);
        for (auto &active : context.activeShaders) {
            if (active == id) active = SVGA3D_INVALID_ID;
        }
        return SVGA3_VLKN_SUCCESS;
    }

    const uint32_t type = fields[1];
    if (!type || type > context.activeShaders.size() ||
        (type == 3 && !dev->backend->hasGeometryShaders())) return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
    if (cmd == SVGA_3D_CMD_DX_SET_SHADER) {
        auto shader = context.shaders.find(id);
        if (id != SVGA3D_INVALID_ID && (shader == context.shaders.end() || shader->second.type != type))
            return SVGA3_VLKN_ERROR_NOT_FOUND;
        context.activeShaders[type - 1] = id;
        return SVGA3_VLKN_SUCCESS;
    }

    if (id == SVGA3D_INVALID_ID || fields[2] < 8 || fields[2] > maxGuestShaderBytes || fields[2] % 4)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (context.shaders.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
    if (context.shaders.size() >= maxDxObjects) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    context.shaders.emplace(id, DxShader{type, fields[2], {}, {}, {}});
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus inputCommand(DxContext &context, uint32_t cmd, const uint8_t *data, size_t size)
{
    uint32_t id;
    if (size < sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&id, data, sizeof(id));
    const auto *tail = data + sizeof(id);
    const size_t bytes = size - sizeof(id);
    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_ELEMENT_LAYOUT: {
        const size_t count = bytes / sizeof(DxInputElement);
        if (bytes % sizeof(DxInputElement) || count > 32 || id == SVGA3D_INVALID_ID)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (context.inputLayouts.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (context.inputLayouts.size() >= maxDxObjects) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        std::vector<DxInputElement> elements(count);
        if (bytes) memcpy(elements.data(), tail, bytes);
        uint32_t locations = 0;
        std::array<int64_t, 32> bindingRates{};
        bindingRates.fill(-1);
        for (const auto &element : elements) {
            if (element.slot >= context.vertexBuffers.size() || element.location >= 32 ||
                element.classification > 1 || (element.stepRate && !element.classification) ||
                (locations & (1u << element.location)))
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            const int64_t rate = int64_t(element.classification) + element.stepRate;
            auto &previous = bindingRates[element.slot];
            if (previous >= 0 && previous != rate) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            previous = rate;
            locations |= 1u << element.location;
        }
        context.inputLayouts.emplace(id, std::move(elements));
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_DESTROY_ELEMENT_LAYOUT:
        if (bytes) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!context.inputLayouts.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (context.inputLayout == id) context.inputLayout = SVGA3D_INVALID_ID;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_SET_INPUT_LAYOUT:
        if (bytes) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (id != SVGA3D_INVALID_ID && !context.inputLayouts.count(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        context.inputLayout = id;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_SET_INDEX_BUFFER:
    case SVGA_3D_CMD_DX_SET_INDEX_BUFFER_V2:
    case SVGA_3D_CMD_DX_SET_INDEX_BUFFER_OFFSET_AND_SIZE: {
        const bool updateRange = cmd == SVGA_3D_CMD_DX_SET_INDEX_BUFFER_OFFSET_AND_SIZE;
        const bool legacy = cmd == SVGA_3D_CMD_DX_SET_INDEX_BUFFER;
        const size_t expected = (cmd == SVGA_3D_CMD_DX_SET_INDEX_BUFFER_V2 ? 4 : 3) * sizeof(uint32_t);
        if (size != expected) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        uint32_t fields[4]{};
        memcpy(fields, data, size);
        const size_t base = updateRange ? 0 : 1;
        context.indexBuffer = {updateRange ? context.indexBuffer.sid : fields[0],
                               fields[base], fields[base + 1], legacy ? UINT32_MAX : fields[base + 2]};
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS:
    case SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_V2:
    case SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_OFFSET_AND_SIZE: {
        const bool updateRange = cmd == SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_OFFSET_AND_SIZE;
        const bool legacy = cmd == SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS;
        const size_t entrySize = (cmd == SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_V2 ? 4 : 3) * sizeof(uint32_t);
        const size_t count = bytes / entrySize;
        if (bytes % entrySize || id >= context.vertexBuffers.size() || count > context.vertexBuffers.size() - id)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        for (size_t i = 0; i < count; ++i) {
            uint32_t fields[4]{};
            memcpy(fields, tail + i * entrySize, entrySize);
            const size_t base = updateRange ? 0 : 1;
            auto &binding = context.vertexBuffers[id + i];
            binding = {updateRange ? binding.sid : fields[0], fields[base], fields[base + 1],
                       legacy ? UINT32_MAX : fields[base + 2]};
        }
        return SVGA3_VLKN_SUCCESS;
    }
    default:
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}

static bool isStreamOutputCommand(uint32_t cmd)
{
    return cmd == SVGA_3D_CMD_DX_SET_SOTARGETS || cmd == SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT_WITH_MOB ||
           cmd == SVGA_3D_CMD_DX_BIND_STREAMOUTPUT ||
           (cmd >= SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT && cmd <= SVGA_3D_CMD_DX_SET_STREAMOUTPUT);
}

static Svga3VlknStatus parseStreamOutput(const VkPhysicalDeviceTransformFeedbackPropertiesEXT &limits,
                                         const uint32_t *data, size_t count, DxStreamOutput &output)
{
    std::array<uint32_t, 4> offsets{};
    uint32_t streamBytes = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto *entry = data + i * 4;
        const uint32_t slot = entry[0], reg = entry[1], mask = entry[2], stream = entry[3];
        if (slot >= output.strides.size() || slot >= limits.maxTransformFeedbackBuffers || reg >= 32 ||
            !mask || mask > 15 || stream)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        const uint32_t first = __builtin_ctz(mask), components = __builtin_popcount(mask);
        const uint32_t bytes = components * sizeof(uint32_t);
        if (mask != ((1u << components) - 1) << first || output.strides[slot] % 4 ||
            output.strides[slot] > limits.maxTransformFeedbackBufferDataStride ||
            offsets[slot] + bytes > output.strides[slot] ||
            offsets[slot] + bytes > limits.maxTransformFeedbackBufferDataSize)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        streamBytes += bytes;
        output.entries.push_back({slot, reg, first, components, offsets[slot]});
        offsets[slot] += bytes;
    }
    if (streamBytes > limits.maxTransformFeedbackStreamDataSize) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus streamOutputCommand(::Svga3VlknDevice *dev, DxContext &context,
                                          uint32_t cmd, const uint8_t *payload, size_t size)
{
    constexpr size_t maxEntries = 64, entryWords = 4, maxBuffers = 4;
    constexpr size_t defineWords = 2 + maxEntries * entryWords + maxBuffers + 1;
    if (!dev->backend->hasTransformFeedback()) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;

    if (cmd == SVGA_3D_CMD_DX_SET_SOTARGETS) {
        if (size < 4 || (size - 4) % 12 || (size - 4) / 12 > maxBuffers)
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        std::array<DxStreamTarget, maxBuffers> targets{};
        for (size_t i = 0; i < (size - 4) / 12; ++i) {
            uint32_t fields[3];
            memcpy(fields, payload + 4 + i * sizeof(fields), sizeof(fields));
            auto &target = targets[i];
            target = {fields[0], fields[1], fields[2], fields[1], 0};
            if (target.sid == SVGA3D_INVALID_ID) continue;
            auto *surface = dev->surfaceMgr->getSurface(target.sid);
            if (!surface || !surface->supportsStreamOutput()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            if (target.offset == UINT32_MAX) {
                const auto &range = surface->streamOutputRange();
                const uint32_t written = range.end - range.first;
                if (!range.stride || written > target.size) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                target.start = range.first;
                target.offset = range.end;
                target.size -= written;
                target.stride = range.stride;
            }
            if (target.offset % 4 || target.size % 4 ||
                uint64_t(target.offset) + target.size > surface->width())
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        context.streamTargets = targets;
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT_WITH_MOB) {
        uint32_t fields[8];
        if (size != sizeof(fields)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(fields, payload, size);
        if (fields[0] == SVGA3D_INVALID_ID || !fields[1] || fields[1] > 128 || !fields[2] || fields[2] > maxBuffers)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (fields[7] && fields[7] != UINT32_MAX) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        if (context.streamOutputs.count(fields[0])) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (context.streamOutputs.size() >= maxDxObjects) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        DxStreamOutput output;
        output.rasterize = fields[7] == 0;
        output.mobEntryCount = fields[1];
        std::copy_n(fields + 3, fields[2], output.strides.begin());
        context.streamOutputs.emplace(fields[0], std::move(output));
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_BIND_STREAMOUTPUT) {
        uint32_t bind[4];
        if (size != sizeof(bind)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(bind, payload, size);
        auto entry = context.streamOutputs.find(bind[0]);
        if (entry == context.streamOutputs.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        auto &output = entry->second;
        if (!output.mobEntryCount) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (bind[1] == SVGA3D_INVALID_ID) {
            output.entries.clear();
            return SVGA3_VLKN_SUCCESS;
        }
        const size_t words = size_t(output.mobEntryCount) * entryWords;
        if (bind[2] % 4 || bind[3] < words * sizeof(uint32_t) ||
            uint64_t(bind[2]) + bind[3] > dev->guestMem->mobSize(bind[1]))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        std::vector<uint32_t> declarations(words);
        auto status = dev->guestMem->readGuest(GuestMemoryManager::mobPtr(bind[1], bind[2]),
                                              declarations.data(), words * sizeof(uint32_t));
        if (status != SVGA3_VLKN_SUCCESS) return status;
        DxStreamOutput updated{output.strides, output.mobEntryCount, output.rasterize, {}};
        status = parseStreamOutput(dev->backend->transformFeedbackProperties, declarations.data(),
                                   output.mobEntryCount, updated);
        if (status == SVGA3_VLKN_SUCCESS) output.entries = std::move(updated.entries);
        return status;
    }
    if (cmd != SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT) {
        if (size != 4) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        uint32_t id;
        memcpy(&id, payload, sizeof(id));
        if (cmd == SVGA_3D_CMD_DX_DESTROY_STREAMOUTPUT) {
            if (!context.streamOutputs.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
            if (context.streamOutput == id) context.streamOutput = SVGA3D_INVALID_ID;
        } else {
            if (id != SVGA3D_INVALID_ID && !context.streamOutputs.count(id))
                return SVGA3_VLKN_ERROR_NOT_FOUND;
            context.streamOutput = id;
        }
        return SVGA3_VLKN_SUCCESS;
    }
    if (size != defineWords * sizeof(uint32_t)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    std::array<uint32_t, defineWords> fields{};
    memcpy(fields.data(), payload, size);
    if (fields[0] == SVGA3D_INVALID_ID || !fields[1] || fields[1] > maxEntries)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (fields.back() && fields.back() != UINT32_MAX) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (context.streamOutputs.count(fields[0])) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
    if (context.streamOutputs.size() >= maxDxObjects) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;

    DxStreamOutput output;
    output.rasterize = fields.back() == 0;
    std::copy_n(fields.end() - maxBuffers - 1, maxBuffers, output.strides.begin());
    const auto status = parseStreamOutput(dev->backend->transformFeedbackProperties,
                                          fields.data() + 2, fields[1], output);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    context.streamOutputs.emplace(fields[0], std::move(output));
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus drawCommand(::Svga3VlknDevice *dev, DxContext &context, uint32_t cmd,
                                    const uint8_t *payload, size_t size)
{
    if (cmd == SVGA_3D_CMD_DX_DRAW_AUTO) {
        if (size != 4) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        const auto &binding = context.vertexBuffers[0];
        const auto *buffer = dev->surfaceMgr->getSurface(binding.sid);
        if (!buffer) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto &range = buffer->streamOutputRange();
        if (!range.stride || binding.stride != range.stride || binding.offset != range.first)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        return svga3_dx_draw(dev, context, {(range.end - range.first) / range.stride, 0});
    }
    uint32_t fields[5]{};
    const auto expected = size_t(cmd - SVGA_3D_CMD_DX_DRAW + 2) * sizeof(uint32_t);
    if (size != expected) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(fields, payload, size);
    DxDraw draw{fields[0], fields[1]};
    if (cmd == SVGA_3D_CMD_DX_DRAW_INSTANCED || cmd == SVGA_3D_CMD_DX_DRAW_INDEXED_INSTANCED) {
        draw.instances = fields[1];
        draw.first = fields[2];
        draw.firstInstance = fields[cmd == SVGA_3D_CMD_DX_DRAW_INSTANCED ? 3 : 4];
    }
    if (cmd == SVGA_3D_CMD_DX_DRAW_INDEXED || cmd == SVGA_3D_CMD_DX_DRAW_INDEXED_INSTANCED) {
        draw.indexed = true;
        draw.baseVertex = int32_t(fields[cmd == SVGA_3D_CMD_DX_DRAW_INDEXED ? 2 : 3]);
    }
    return svga3_dx_draw(dev, context, draw);
}

struct CotableElementLayout {
    uint32_t id = SVGA3D_INVALID_ID;
    uint32_t count = 0;
    std::array<DxInputElement, 32> entries{};
    std::array<uint32_t, 62> padding{};
};
static_assert(sizeof(CotableElementLayout) == 1024);
constexpr uint32_t renderTargetCotable = 0, depthStencilCotable = 1, shaderResourceCotable = 2;
constexpr uint32_t elementLayoutCotable = 3, blendCotable = 4, depthStencilStateCotable = 5;
constexpr uint32_t rasterizerCotable = 6, samplerCotable = 7, streamOutputCotable = 8;
constexpr uint32_t queryCotable = 9, shaderCotable = 10;
constexpr uint32_t maxCotableIds = maxDxTableIds;

static Svga3VlknStatus elementLayoutCotableTransfer(::Svga3VlknDevice *dev, DxContext &context,
                                                  uint32_t mob, uint32_t bytes, bool readback)
{
    if (bytes % sizeof(CotableElementLayout) || bytes / sizeof(CotableElementLayout) > maxCotableIds + 4)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::vector<CotableElementLayout> table(bytes / sizeof(CotableElementLayout));
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    if (readback) {
        for (const auto &[id, elements] : context.inputLayouts) {
            if (id >= table.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            table[id].id = id;
            table[id].count = uint32_t(elements.size());
            std::copy(elements.begin(), elements.end(), table[id].entries.begin());
        }
        return dev->guestMem->writeGuest(ptr, table.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, table.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    for (uint32_t id = 0; id < table.size(); ++id) {
        const auto &entry = table[id];
        if (entry.id == SVGA3D_INVALID_ID) continue;
        if (entry.id != id || entry.count > entry.entries.size())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        std::array<uint32_t, 1 + sizeof(entry.entries) / sizeof(uint32_t)> payload{};
        payload[0] = id;
        const size_t descriptors = entry.count * sizeof(DxInputElement);
        memcpy(payload.data() + 1, entry.entries.data(), descriptors);
        const auto status = inputCommand(restored, SVGA_3D_CMD_DX_DEFINE_ELEMENT_LAYOUT,
            reinterpret_cast<const uint8_t *>(payload.data()), sizeof(uint32_t) + descriptors);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    context.inputLayouts.swap(restored.inputLayouts);
    if (!context.inputLayouts.count(context.inputLayout)) context.inputLayout = SVGA3D_INVALID_ID;
    return SVGA3_VLKN_SUCCESS;
}

struct CotableShader {
    uint32_t type = 0, bytes = 0, offset = 0, mobid = SVGA3D_INVALID_ID;
    std::array<uint32_t, 4> padding{};
};
static_assert(sizeof(CotableShader) == 32);

static Svga3VlknStatus shaderCotableTransfer(::Svga3VlknDevice *dev, DxContext &context,
                                           uint32_t mob, uint32_t bytes, bool readback)
{
    if (bytes % sizeof(CotableShader) || bytes / sizeof(CotableShader) > UINT16_MAX + 1u)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::vector<CotableShader> table(bytes / sizeof(CotableShader));
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    if (readback) {
        for (const auto &[id, shader] : context.shaders) {
            if (id >= table.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            table[id] = {shader.type, shader.bytes, shader.offset, shader.mobid, {}};
        }
        return dev->guestMem->writeGuest(ptr, table.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, table.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    restored.shaderGeneration = context.shaderGeneration;
    for (uint32_t id = 0; id < table.size(); ++id) {
        const auto &entry = table[id];
        if (!entry.type && !entry.bytes) continue;
        const uint32_t define[] = {id, entry.type, entry.bytes};
        auto status = shaderCommand(dev, restored, SVGA_3D_CMD_DX_DEFINE_SHADER,
            reinterpret_cast<const uint8_t *>(define), sizeof(define));
        if (status != SVGA3_VLKN_SUCCESS) return status;
        if (entry.mobid != SVGA3D_INVALID_ID) {
            const uint32_t bind[] = {SVGA3D_INVALID_ID, id, entry.mobid, entry.offset};
            status = shaderCommand(dev, restored, SVGA_3D_CMD_DX_BIND_SHADER,
                reinterpret_cast<const uint8_t *>(bind), sizeof(bind));
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }
    dev->dxPipelines.release(*dev->backend, context);
    context.shaders.swap(restored.shaders);
    context.shaderGeneration = restored.shaderGeneration;
    for (auto &shader : context.activeShaders) {
        if (!context.shaders.count(shader)) shader = SVGA3D_INVALID_ID;
    }
    return SVGA3_VLKN_SUCCESS;
}

struct CotableShaderResource {
    uint32_t sid = SVGA3D_INVALID_ID, format = 0, dimension = 0;
    uint32_t firstMip = 0, firstLayer = 0, mipCount = 0, layerCount = 0, padding = 0;
};
static_assert(sizeof(CotableShaderResource) == 32);

static Svga3VlknStatus shaderResourceCotableTransfer(::Svga3VlknDevice *dev, DxContext &context,
                                                   uint32_t mob, uint32_t bytes, bool readback)
{
    if (bytes % sizeof(CotableShaderResource) || bytes / sizeof(CotableShaderResource) > UINT16_MAX + 1u)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::vector<CotableShaderResource> table(bytes / sizeof(CotableShaderResource));
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    if (readback) {
        for (const auto &[id, view] : context.shaderResourceViews) {
            if (id >= table.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            table[id] = {view.sid, view.format, view.dimension, view.firstMip, view.firstLayer,
                         view.mipCount, view.layerCount, 0};
        }
        return dev->guestMem->writeGuest(ptr, table.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, table.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    for (uint32_t id = 0; id < table.size(); ++id) {
        const auto &entry = table[id];
        if (entry.sid == SVGA3D_INVALID_ID || !entry.dimension) continue;
        const uint32_t define[] = {id, entry.sid, entry.format, entry.dimension, entry.firstMip,
                                   entry.firstLayer, entry.mipCount, entry.layerCount};
        const auto status = shaderResourceCommand(dev, restored, SVGA_3D_CMD_DX_DEFINE_SHADER_RESOURCE_VIEW,
            reinterpret_cast<const uint8_t *>(define), sizeof(define));
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    context.shaderResourceViews.swap(restored.shaderResourceViews);
    for (auto &stage : context.shaderResources) {
        for (auto &slot : stage) {
            if (!context.shaderResourceViews.count(slot)) slot = SVGA3D_INVALID_ID;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

struct CotableAttachment {
    uint32_t sid = SVGA3D_INVALID_ID, format = 0, dimension = 0;
    uint32_t mip = 0, firstLayer = 0, layerCount = 0, flags = 0, padding = 0;
};
static_assert(sizeof(CotableAttachment) == 32);

static Svga3VlknStatus attachmentCotableTransfer(::Svga3VlknDevice *dev, DxContext &context,
                                                uint32_t mob, uint32_t bytes, bool depth, bool readback)
{
    if (bytes % sizeof(CotableAttachment) || bytes / sizeof(CotableAttachment) > UINT16_MAX + 1u)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::vector<CotableAttachment> table(bytes / sizeof(CotableAttachment));
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    if (readback) {
        const auto writeEntry = [&](uint32_t id, const DxRenderTargetView &view, uint32_t flags) {
            if (id >= table.size()) return false;
            table[id] = {view.sid, view.format, view.dimension, view.mip, view.firstLayer,
                         view.layerCount, flags, 0};
            return true;
        };
        if (depth) {
            for (const auto &[id, view] : context.depthStencilViews) {
                if (!writeEntry(id, view.target, view.readOnly)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
        } else {
            for (const auto &[id, view] : context.renderTargetViews) {
                if (!writeEntry(id, view, 0)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
        }
        return dev->guestMem->writeGuest(ptr, table.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, table.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    for (uint32_t id = 0; id < table.size(); ++id) {
        const auto &entry = table[id];
        if (entry.sid == SVGA3D_INVALID_ID || !entry.dimension) continue;
        const uint32_t define[] = {id, entry.sid, entry.format, entry.dimension, entry.mip,
                                   entry.firstLayer, entry.layerCount, entry.flags};
        const auto *payload = reinterpret_cast<const uint8_t *>(define);
        const auto status = depth
            ? depthViewCommand(dev, restored, SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_VIEW, payload, sizeof(define))
            : renderTargetCommand(dev, restored, SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW, payload,
                                  sizeof(define) - sizeof(entry.flags));
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    if (depth) {
        context.depthStencilViews.swap(restored.depthStencilViews);
        if (!context.depthStencilViews.count(context.depthStencilTarget))
            context.depthStencilTarget = SVGA3D_INVALID_ID;
    } else {
        context.renderTargetViews.swap(restored.renderTargetViews);
        for (auto &slot : context.renderTargets) {
            if (!context.renderTargetViews.count(slot)) slot = SVGA3D_INVALID_ID;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

/* SVGACOTableDXStreamOutputEntry. The first part matches the define command. */
struct CotableStreamOutput {
    uint32_t entryCount;
    std::array<uint32_t, 64 * 4> entries;
    std::array<uint32_t, 4> strides;
    uint32_t rasterizedStream, strideCount, mobid, offset, usesMob;
    std::array<uint32_t, 246> padding;
};
static_assert(sizeof(CotableStreamOutput) == 2048);

static size_t definitionEntrySize(uint32_t type)
{
    switch (type) {
    case blendCotable: return 128;
    case depthStencilStateCotable: return 16;
    case rasterizerCotable: return 32;
    default: return sizeof(CotableStreamOutput);
    }
}

/* Keep the table form of every state object so its table can be written back. */
static void recordDefinition(DxContext &context, uint32_t cmd, const uint8_t *payload, size_t size)
{
    uint32_t id;
    memcpy(&id, payload, sizeof(id));
    const auto define = [&](uint32_t type) -> std::vector<uint8_t> & {
        auto &entry = context.definitions[type][id];
        entry.assign(definitionEntrySize(type), 0);
        return entry;
    };
    const auto copy = [&](uint32_t type) -> std::vector<uint8_t> & {
        auto &entry = define(type);
        memcpy(entry.data(), payload + sizeof(id), size - sizeof(id));
        return entry;
    };
    const auto empty = [](const std::vector<uint8_t> &entry) {
        return std::all_of(entry.begin(), entry.end(), [](uint8_t byte) { return !byte; });
    };
    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_BLEND_STATE: {
        // An empty entry means unused, so give a disabled state a harmless equation.
        auto &entry = copy(blendCotable);
        if (empty(entry)) entry[4 + 3] = SVGA3D_BLENDEQ_ADD;
        return;
    }
    case SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_STATE: {
        auto &entry = copy(depthStencilStateCotable);
        if (empty(entry)) entry[2] = SVGA3D_CMP_ALWAYS;
        return;
    }
    case SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE:
    case SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE_V2:
        copy(rasterizerCotable);
        return;
    case SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT:
        copy(streamOutputCotable);
        return;
    case SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT_WITH_MOB: {
        uint32_t fields[8];
        memcpy(fields, payload, sizeof(fields));
        CotableStreamOutput entry{};
        entry.entryCount = fields[1];
        entry.strideCount = fields[2];
        std::copy_n(fields + 3, entry.strides.size(), entry.strides.begin());
        entry.rasterizedStream = fields[7];
        entry.mobid = SVGA3D_INVALID_ID;
        entry.usesMob = 1;
        memcpy(define(streamOutputCotable).data(), &entry, sizeof(entry));
        return;
    }
    case SVGA_3D_CMD_DX_BIND_STREAMOUTPUT:
        memcpy(context.definitions[streamOutputCotable].at(id).data() + offsetof(CotableStreamOutput, mobid),
               payload + sizeof(id), 2 * sizeof(uint32_t));
        return;
    case SVGA_3D_CMD_DX_DESTROY_BLEND_STATE: context.definitions[blendCotable].erase(id); return;
    case SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_STATE: context.definitions[depthStencilStateCotable].erase(id); return;
    case SVGA_3D_CMD_DX_DESTROY_RASTERIZER_STATE: context.definitions[rasterizerCotable].erase(id); return;
    case SVGA_3D_CMD_DX_DESTROY_STREAMOUTPUT: context.definitions[streamOutputCotable].erase(id); return;
    default: return;
    }
}

static Svga3VlknStatus restoreStreamOutput(::Svga3VlknDevice *dev, DxContext &context, uint32_t id,
                                          const uint8_t *data)
{
    CotableStreamOutput entry;
    memcpy(&entry, data, sizeof(entry));
    if (!entry.usesMob) {
        std::array<uint32_t, 2 + 64 * 4 + 4 + 1> define;
        define[0] = id;
        memcpy(define.data() + 1, data, (define.size() - 1) * sizeof(uint32_t));
        return streamOutputCommand(dev, context, SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT,
                                  reinterpret_cast<const uint8_t *>(define.data()), sizeof(define));
    }
    const uint32_t define[8] = {id, entry.entryCount, entry.strideCount, entry.strides[0], entry.strides[1],
                                entry.strides[2], entry.strides[3], entry.rasterizedStream};
    const auto status = streamOutputCommand(dev, context, SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT_WITH_MOB,
                                           reinterpret_cast<const uint8_t *>(define), sizeof(define));
    if (status != SVGA3_VLKN_SUCCESS || !dev->guestMem->hasMob(entry.mobid)) return status;
    const uint32_t bind[4] = {id, entry.mobid, entry.offset, uint32_t(entry.entryCount * 4 * sizeof(uint32_t))};
    return streamOutputCommand(dev, context, SVGA_3D_CMD_DX_BIND_STREAMOUTPUT,
                              reinterpret_cast<const uint8_t *>(bind), sizeof(bind));
}

static Svga3VlknStatus definitionCotableTransfer(::Svga3VlknDevice *dev, DxContext &context, uint32_t type,
                                                 uint32_t mob, uint32_t bytes, bool readback)
{
    const size_t entrySize = definitionEntrySize(type);
    if (bytes % entrySize || bytes / entrySize > UINT16_MAX + 1u) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint32_t count = uint32_t(bytes / entrySize);
    std::vector<uint8_t> table(bytes);
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    auto &definitions = context.definitions[type];
    if (readback) {
        for (const auto &[id, entry] : definitions) {
            if (id >= count) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            memcpy(table.data() + id * entrySize, entry.data(), entrySize);
        }
        return dev->guestMem->writeGuest(ptr, table.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, table.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    for (uint32_t id = 0; id < count; ++id) {
        const uint8_t *entry = table.data() + id * entrySize;
        if (std::all_of(entry, entry + entrySize, [](uint8_t byte) { return !byte; })) continue;
        std::array<uint8_t, sizeof(id) + 100> command{};
        memcpy(command.data(), &id, sizeof(id));
        memcpy(command.data() + sizeof(id), entry, std::min(entrySize, command.size() - sizeof(id)));
        Svga3VlknStatus status;
        if (type == blendCotable)
            status = svga3_dx_render_state(dev, restored, SVGA_3D_CMD_DX_DEFINE_BLEND_STATE,
                                           command.data(), command.size());
        else if (type == rasterizerCotable)
            status = svga3_dx_render_state(dev, restored, SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE_V2,
                                           command.data(), sizeof(id) + entrySize);
        else if (type == depthStencilStateCotable)
            status = depthStateCommand(restored, SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_STATE,
                                       command.data(), sizeof(id) + entrySize);
        else
            status = restoreStreamOutput(dev, restored, id, entry);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        restored.definitions[type][id].assign(entry, entry + entrySize);
    }
    definitions.swap(restored.definitions[type]);
    const auto unbind = [&](uint32_t &active) {
        if (!definitions.count(active)) active = SVGA3D_INVALID_ID;
    };
    if (type == blendCotable) {
        context.blendStates.swap(restored.blendStates);
        unbind(context.blendState);
    } else if (type == rasterizerCotable) {
        context.rasterizerStates.swap(restored.rasterizerStates);
        unbind(context.rasterizerState);
    } else if (type == depthStencilStateCotable) {
        context.depthStencilStates.swap(restored.depthStencilStates);
        unbind(context.depthStencilState);
    } else {
        context.streamOutputs.swap(restored.streamOutputs);
        unbind(context.streamOutput);
    }
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus transferCotable(::Svga3VlknDevice *dev, DxContext &context, uint32_t type,
                                       uint32_t mob, uint32_t bytes, bool readback)
{
    if (type == renderTargetCotable || type == depthStencilCotable)
        return attachmentCotableTransfer(dev, context, mob, bytes, type == depthStencilCotable, readback);
    if (type == shaderResourceCotable) return shaderResourceCotableTransfer(dev, context, mob, bytes, readback);
    if (type == elementLayoutCotable) return elementLayoutCotableTransfer(dev, context, mob, bytes, readback);
    if (type == samplerCotable) return svga3_dx_sampler_cotable_transfer(dev, context, mob, bytes, readback);
    if (type == shaderCotable) return shaderCotableTransfer(dev, context, mob, bytes, readback);
    if (type == queryCotable) return svga3_dx_query_cotable_transfer(dev, context, mob, bytes, readback);
    return definitionCotableTransfer(dev, context, type, mob, bytes, readback);
}

static Svga3VlknStatus readbackCotable(::Svga3VlknDevice *dev, const uint8_t *data, size_t size)
{
    uint32_t fields[2];
    if (size != sizeof(fields)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(fields, data, size);
    const auto found = dev->dxContexts.find(fields[0]);
    if (found == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const auto type = fields[1];
    auto &context = found->second;
    if (type >= context.cotableMobs.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint32_t mob = context.cotableMobs[type];
    const auto bytes = dev->guestMem->mobSize(mob);
    if (!bytes || bytes > UINT32_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    return transferCotable(dev, context, type, mob, uint32_t(bytes), true);
}

static Svga3VlknStatus bindCotable(::Svga3VlknDevice *dev, uint32_t cmd, const uint8_t *data, size_t size)
{
    struct Binding {
        uint32_t cid, mobid, type, validBytes;
    } bind;
    if (size != sizeof(bind)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&bind, data, size);
    auto entry = dev->dxContexts.find(bind.cid);
    if (entry == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    auto &context = entry->second;
    if (bind.type >= context.cotableMobs.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    auto &mob = context.cotableMobs[bind.type];
    const uint64_t capacity = dev->guestMem->mobSize(bind.mobid);
    if (bind.mobid != SVGA3D_INVALID_ID && !capacity) return SVGA3_VLKN_ERROR_NOT_FOUND;
    if (bind.validBytes > capacity) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    if (cmd == SVGA_3D_CMD_DX_GROW_COTABLE) {
        const uint64_t oldSize = dev->guestMem->mobSize(mob);
        if (!oldSize || capacity < oldSize || bind.validBytes > oldSize)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        // The populated entries remain resident in the context as its backing grows.
        mob = bind.mobid;
        return SVGA3_VLKN_SUCCESS;
    }
    if (bind.validBytes) {
        const auto status = transferCotable(dev, context, bind.type, bind.mobid, bind.validBytes, false);
        if (status == SVGA3_VLKN_SUCCESS) mob = bind.mobid;
        return status;
    }
    context.definitions[bind.type].clear();
    switch (bind.type) {
    case 0:
        context.renderTargetViews.clear();
        context.renderTargets.fill(SVGA3D_INVALID_ID);
        break;
    case 1:
        context.depthStencilViews.clear();
        context.depthStencilTarget = SVGA3D_INVALID_ID;
        break;
    case 2:
        context.shaderResourceViews.clear();
        for (auto &stage : context.shaderResources) stage.fill(SVGA3D_INVALID_ID);
        break;
    case 3:
        context.inputLayouts.clear();
        context.inputLayout = SVGA3D_INVALID_ID;
        break;
    case 4:
        context.blendStates.clear();
        context.blendState = SVGA3D_INVALID_ID;
        break;
    case 5:
        context.depthStencilStates.clear();
        context.depthStencilState = SVGA3D_INVALID_ID;
        break;
    case 6:
        context.rasterizerStates.clear();
        context.rasterizerState = SVGA3D_INVALID_ID;
        break;
    case 7:
        svga3_dx_release_samplers(dev, context);
        for (auto &stage : context.activeSamplers) stage.fill(SVGA3D_INVALID_ID);
        break;
    case 8:
        context.streamOutputs.clear();
        context.streamOutput = SVGA3D_INVALID_ID;
        break;
    case 9: {
        auto status = svga3_dx_drain_queries(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        if (context.statisticsSlots) {
            status = dev->backend->flushCommandBuffer();
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        svga3_dx_release_queries(dev, context);
        context.queries.clear();
        context.statisticsSlots = 0;
        context.queryMob = context.predicate = SVGA3D_INVALID_ID;
        break;
    }
    case 10:
        dev->dxPipelines.release(*dev->backend, context);
        context.shaders.clear();
        context.activeShaders.fill(SVGA3D_INVALID_ID);
        break;
    }
    mob = bind.mobid;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_dx_dispatch(::Svga3VlknDevice *dev, uint32_t cmd,
                                const uint8_t *payload, size_t payloadSize,
                                size_t *bytesRead, uint32_t dxContext) {
    if (!dev || !bytesRead || (!payload && payloadSize))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    *bytesRead = 0;
    if (!dev->guestBacked) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (cmd == SVGA_3D_CMD_DX_READBACK_COTABLE) {
        const auto status = readbackCotable(dev, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_COTABLE || cmd == SVGA_3D_CMD_DX_GROW_COTABLE) {
        const auto status = bindCotable(dev, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_BUFFER_COPY) {
        SVGA3dCmdDXBufferCopy copy;
        if (payloadSize != sizeof(copy))
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&copy, payload, sizeof(copy));
        auto status = copyBuffer(dev, copy);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = sizeof(copy);
        return status;
    }
    if (cmd == SVGA_3D_CMD_INTRA_SURFACE_COPY) {
        struct IntraSurfaceCopy {
            SVGA3dSurfaceImageId image;
            SVGA3dCopyBox box;
        } copy;
        static_assert(sizeof(copy) == 48);
        if (payloadSize != sizeof(copy)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&copy, payload, sizeof(copy));
        const auto *surface = dev->surfaceMgr->getSurface(copy.image.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (!surface->image() || !copy.box.w || !copy.box.h || !copy.box.d)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const auto status = dev->surfaceMgr->copy(copy.image.sid, copy.image.sid, &copy.box, 1,
            copy.image.mipmap, copy.image.face, copy.image.mipmap, copy.image.face);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_PRED_COPY_REGION) {
        SVGA3dCmdDXPredCopyRegion copy;
        if (payloadSize != sizeof(copy)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        const auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&copy, payload, sizeof(copy));
        const auto status = svga3_dx_should_render(context->second) ?
            copyRegion(dev, copy) : SVGA3_VLKN_SUCCESS;
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = sizeof(copy);
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_PRED_COPY) {
        uint32_t ids[2];
        if (payloadSize != sizeof(ids)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        const auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(ids, payload, sizeof(ids));
        const auto status = svga3_dx_should_render(context->second) ?
            copyResource(dev, ids[0], ids[1]) : SVGA3_VLKN_SUCCESS;
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = sizeof(ids);
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_TRANSFER_FROM_BUFFER || cmd == SVGA_3D_CMD_DX_PRED_TRANSFER_FROM_BUFFER) {
        if (payloadSize != 12 * sizeof(uint32_t)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (cmd == SVGA_3D_CMD_DX_PRED_TRANSFER_FROM_BUFFER) {
            const auto context = dev->dxContexts.find(dxContext);
            if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
            if (!svga3_dx_should_render(context->second)) {
                *bytesRead = payloadSize;
                return SVGA3_VLKN_SUCCESS;
            }
        }
        const auto status = transferFromBuffer(dev, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_BUFFER_UPDATE) {
        uint32_t update[3];
        if (payloadSize != sizeof(update)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(update, payload, payloadSize);
        const auto *surface = dev->surfaceMgr->getSurface(update[0]);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (surface->svgaFormat() != SVGA3D_BUFFER || uint64_t(update[1]) + update[2] > surface->width())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const Svga3GbImageBox region{{update[0], 0, 0}, {update[1], 0, 0, update[2], 1, 1}};
        size_t read = 0;
        const auto status = svga3_gb_dispatch(dev, SVGA_3D_CMD_UPDATE_GB_IMAGE,
            reinterpret_cast<const uint8_t *>(&region), sizeof(region), &read);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd >= SVGA_3D_CMD_DX_UPDATE_SUBRESOURCE && cmd <= SVGA_3D_CMD_DX_INVALIDATE_SUBRESOURCE) {
        const auto status = transferSubresource(dev, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    const bool explicitQueryContext = cmd == SVGA_3D_CMD_DX_BIND_ALL_QUERY ||
                                      cmd == SVGA_3D_CMD_DX_READBACK_ALL_QUERY;
    if ((cmd >= SVGA_3D_CMD_DX_DEFINE_QUERY && cmd <= SVGA_3D_CMD_DX_SET_PREDICATION) || explicitQueryContext) {
        if (explicitQueryContext) {
            if (payloadSize < sizeof(dxContext)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            memcpy(&dxContext, payload, sizeof(dxContext));
        }
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = svga3_dx_query_command(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_TOPOLOGY) {
        uint32_t topology;
        if (payloadSize != sizeof(topology)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&topology, payload, sizeof(topology));
        if (topology < SVGA3D_PRIMITIVE_TRIANGLELIST || topology > SVGA3D_PRIMITIVE_TRIANGLESTRIP_ADJ)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        context->second.topology = topology;
        *bytesRead = sizeof(topology);
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_VIEWPORTS || cmd == SVGA_3D_CMD_DX_SET_SCISSOR_RECTS) {
        auto it = dev->dxContexts.find(dxContext);
        if (it == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        auto &context = it->second;
        const auto status = cmd == SVGA_3D_CMD_DX_SET_VIEWPORTS ?
            setRasterAreas(payload, payloadSize, context.viewports, context.viewportCount, validViewport) :
            setRasterAreas(payload, payloadSize, context.scissors, context.scissorCount, validScissor);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd >= SVGA_3D_CMD_DX_SET_VS_CONSTANT_BUFFER_OFFSET && cmd <= SVGA_3D_CMD_DX_SET_CS_CONSTANT_BUFFER_OFFSET) {
        uint32_t fields[2];
        if (payloadSize != sizeof(fields)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(fields, payload, payloadSize);
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (fields[0] >= context->second.constantBuffers.front().size() || fields[1] % 16)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto &binding = context->second.constantBuffers[cmd - SVGA_3D_CMD_DX_SET_VS_CONSTANT_BUFFER_OFFSET][fields[0]];
        const auto *surface = dev->surfaceMgr->getSurface(binding.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (uint64_t(fields[1]) + binding.size > surface->width()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        binding.offset = fields[1];
        *bytesRead = payloadSize;
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_CONSTANT_BUFFER) {
        struct Binding { uint32_t slot, type; DxConstantBuffer buffer; } binding;
        if (payloadSize != sizeof(binding)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&binding, payload, payloadSize);
        auto &stages = context->second.constantBuffers;
        if (!binding.type || binding.type > stages.size() || binding.slot >= stages.front().size())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (binding.buffer.sid != SVGA3D_INVALID_ID) {
            auto *surface = dev->surfaceMgr->getSurface(binding.buffer.sid);
            if (!surface || !surface->buffer() || surface->svgaFormat() != SVGA3D_BUFFER)
                return SVGA3_VLKN_ERROR_NOT_FOUND;
            if (!binding.buffer.size || binding.buffer.size > 65536 || binding.buffer.offset % 16 ||
                binding.buffer.size % 16 ||
                uint64_t(binding.buffer.offset) + binding.buffer.size > surface->width())
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        stages[binding.type - 1][binding.slot] = binding.buffer;
        *bytesRead = payloadSize;
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_DEFINE_SAMPLER || cmd == SVGA_3D_CMD_DX_DESTROY_SAMPLER ||
        cmd == SVGA_3D_CMD_DX_SET_SAMPLERS) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = svga3_dx_render_state(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_BLEND_STATE || cmd == SVGA_3D_CMD_DX_DEFINE_BLEND_STATE ||
        cmd == SVGA_3D_CMD_DX_DESTROY_BLEND_STATE || cmd == SVGA_3D_CMD_DX_SET_RASTERIZER_STATE ||
        cmd == SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE || cmd == SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE_V2 ||
        cmd == SVGA_3D_CMD_DX_DESTROY_RASTERIZER_STATE) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = svga3_dx_render_state(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) {
            recordDefinition(context->second, cmd, payload, payloadSize);
            *bytesRead = payloadSize;
        }
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_DEFINE_SHADER_RESOURCE_VIEW || cmd == SVGA_3D_CMD_DX_DESTROY_SHADER_RESOURCE_VIEW ||
        cmd == SVGA_3D_CMD_DX_SET_SHADER_RESOURCES || cmd == SVGA_3D_CMD_DX_GEN_MIPS) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = shaderResourceCommand(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_STATE || cmd == SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_STATE ||
        cmd == SVGA_3D_CMD_DX_SET_DEPTH_STENCIL_STATE) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = depthStateCommand(context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) {
            recordDefinition(context->second, cmd, payload, payloadSize);
            *bytesRead = payloadSize;
        }
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_VIEW || cmd == SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_VIEW ||
        cmd == SVGA_3D_CMD_DX_CLEAR_DEPTH_STENCIL_VIEW) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = depthViewCommand(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW || cmd == SVGA_3D_CMD_DX_DESTROY_RENDER_TARGET_VIEW ||
        cmd == SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW || cmd == SVGA_3D_CMD_DX_SET_RENDER_TARGETS) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = renderTargetCommand(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_BIND_SHADER || cmd == SVGA_3D_CMD_DX_DEFINE_SHADER ||
        cmd == SVGA_3D_CMD_DX_DESTROY_SHADER || cmd == SVGA_3D_CMD_DX_SET_SHADER) {
        if (cmd == SVGA_3D_CMD_DX_BIND_SHADER) {
            if (payloadSize != 16) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            memcpy(&dxContext, payload, sizeof(dxContext));
        }
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = shaderCommand(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (isStreamOutputCommand(cmd)) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        auto status = streamOutputCommand(dev, context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) {
            recordDefinition(context->second, cmd, payload, payloadSize);
            *bytesRead = payloadSize;
        }
        return status;
    }
    const bool draw = cmd >= SVGA_3D_CMD_DX_DRAW && cmd <= SVGA_3D_CMD_DX_DRAW_AUTO;
    const bool bufferRange = cmd >= SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_V2 &&
                             cmd <= SVGA_3D_CMD_DX_SET_INDEX_BUFFER_OFFSET_AND_SIZE;
    if (cmd == SVGA_3D_CMD_DX_DEFINE_ELEMENT_LAYOUT || cmd == SVGA_3D_CMD_DX_DESTROY_ELEMENT_LAYOUT ||
        cmd == SVGA_3D_CMD_DX_SET_INPUT_LAYOUT || cmd == SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS ||
        cmd == SVGA_3D_CMD_DX_SET_INDEX_BUFFER || draw || bufferRange) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = draw ? drawCommand(dev, context->second, cmd, payload, payloadSize) :
                                   inputCommand(context->second, cmd, payload, payloadSize);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = payloadSize;
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_BIND_CONTEXT) {
        SVGA3dCmdDXBindContext bind;
        if (payloadSize != sizeof(bind))
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&bind, payload, sizeof(bind));
        auto context = dev->dxContexts.find(bind.cid);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (bind.mobid != SVGA3D_MOBID_INVALID) {
            if (!dev->guestMem->hasMob(bind.mobid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
            // Context state restoration requires the DX pipeline state.
            if (bind.validContents) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        }
        context->second.mobid = bind.mobid;
        *bytesRead = sizeof(bind);
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd != SVGA_3D_CMD_DX_DEFINE_CONTEXT && cmd != SVGA_3D_CMD_DX_DESTROY_CONTEXT)
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (payloadSize != sizeof(uint32_t))
        return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    uint32_t cid;
    memcpy(&cid, payload, sizeof(cid));
    if (cid == SVGA3D_INVALID_ID) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (cmd == SVGA_3D_CMD_DX_DEFINE_CONTEXT) {
        if (dev->dxContexts.count(cid)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (dev->dxContexts.size() >= dev->dxContextLimit)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        try { dev->dxContexts.try_emplace(cid); }
        catch (const std::bad_alloc &) { return SVGA3_VLKN_ERROR_OUT_OF_MEMORY; }
    } else {
        auto context = dev->dxContexts.find(cid);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        auto status = svga3_dx_drain_queries(dev, context->second);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        if (context->second.statisticsSlots) {
            status = dev->backend->flushCommandBuffer();
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        svga3_dx_release_draw_resources(dev, context->second);
        svga3_dx_release_queries(dev, context->second);
        dev->dxContexts.erase(context);
    }
    *bytesRead = sizeof(cid);
    return SVGA3_VLKN_SUCCESS;
}
}
