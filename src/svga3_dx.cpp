/* Unsupported DX operations cannot touch legacy
 * contexts or treat view IDs as surface IDs. See svga3_dx.h for wire sources. */
#include "svga3_dx.h"
#include "svga3_device.h"
#include "svga3_gb.h"
#include <cmath>
#include <cstring>
#include <new>
namespace svga3_vlkn {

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

    const uint32_t srcLevels = src->mipLevels();
    const uint32_t dstLevels = dst->mipLevels();
    return dev->surfaceMgr->copy(copy.srcSid, copy.dstSid, &box, 1,
                                 copy.srcSubresource % srcLevels, copy.srcSubresource / srcLevels,
                                 copy.dstSubresource % dstLevels, copy.dstSubresource / dstLevels);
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
    }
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
        constexpr uint32_t texture1D = 2, texture2D = 3, textureCube = 5;
        if (define.dimension != texture1D && define.dimension != texture2D &&
            define.dimension != textureCube)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        const auto *surface = dev->surfaceMgr->getSurface(define.sid);
        if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (define.id == SVGA3D_INVALID_ID || !surface->image() || surface->isVolumeImage() ||
            surface->isDepthStencil() || svga3_format_is_compressed(surface->svgaFormat()) ||
            define.format != surface->svgaFormat() || define.mip >= surface->mipLevels() ||
            !define.layerCount || uint64_t(define.firstLayer) + define.layerCount > surface->arrayLayers())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (context.renderTargetViews.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (context.renderTargetViews.size() >= DxContext::maxRenderTargetViews)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        context.renderTargetViews.emplace(id, DxRenderTargetView{
            define.sid, define.mip, define.firstLayer, define.layerCount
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
        if (id != SVGA3D_INVALID_ID) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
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
        if (!surface || surface->isVolumeImage()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&color, data + sizeof(id), sizeof(color));
        for (float value : color.float32) {
            if (!std::isfinite(value)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        if (surface->svgaFormat() == SVGA3D_ALPHA8) color.float32[0] = color.float32[3];

        dev->contextMgr->endAllRenderPasses();
        const VkCommandBuffer cb = dev->backend->getActiveCommandBuffer();
        if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        constexpr auto layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        surface->transitionLayout(cb, layout);
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, target.mip, 1,
                                            target.firstLayer, target.layerCount};
        dev->backend->dispatch().vkCmdClearColorImage(cb, surface->image(), layout, &color, 1, &range);
        return SVGA3_VLKN_SUCCESS;
    }

    default:
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}

Svga3VlknStatus svga3_dx_dispatch(::Svga3VlknDevice *dev, uint32_t cmd,
                                const uint8_t *payload, size_t payloadSize,
                                size_t *bytesRead, uint32_t dxContext) {
    if (!dev || !bytesRead || (!payload && payloadSize))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    *bytesRead = 0;
    if (!dev->guestBacked) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (cmd == SVGA_3D_CMD_DX_BUFFER_COPY) {
        SVGA3dCmdDXBufferCopy copy;
        if (payloadSize != sizeof(copy))
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        memcpy(&copy, payload, sizeof(copy));
        auto status = copyBuffer(dev, copy);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = sizeof(copy);
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_PRED_COPY_REGION) {
        SVGA3dCmdDXPredCopyRegion copy;
        if (payloadSize != sizeof(copy)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!dev->dxContexts.count(dxContext)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&copy, payload, sizeof(copy));
        // DX contexts currently execute with the default, unpredicated state.
        const auto status = copyRegion(dev, copy);
        if (status == SVGA3_VLKN_SUCCESS) *bytesRead = sizeof(copy);
        return status;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_TOPOLOGY) {
        uint32_t topology;
        if (payloadSize != sizeof(topology)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        memcpy(&topology, payload, sizeof(topology));
        if (topology < SVGA3D_PRIMITIVE_TRIANGLELIST || topology > 10)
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
    if (cmd == SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW || cmd == SVGA_3D_CMD_DX_DESTROY_RENDER_TARGET_VIEW ||
        cmd == SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW || cmd == SVGA_3D_CMD_DX_SET_RENDER_TARGETS) {
        auto context = dev->dxContexts.find(dxContext);
        if (context == dev->dxContexts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto status = renderTargetCommand(dev, context->second, cmd, payload, payloadSize);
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
    } else if (!dev->dxContexts.erase(cid)) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }
    *bytesRead = sizeof(cid);
    return SVGA3_VLKN_SUCCESS;
}
}
