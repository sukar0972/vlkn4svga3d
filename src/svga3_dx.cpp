/* Unsupported DX operations cannot touch legacy
 * contexts or treat view IDs as surface IDs. See svga3_dx.h for wire sources. */
#include "svga3_dx.h"
#include "svga3_device.h"
#include "svga3_gb.h"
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
