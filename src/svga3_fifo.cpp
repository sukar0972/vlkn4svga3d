/*
 * SVGA3=VLKN - SVGA3D FIFO Command Stream Processor Implementation
 */

#include "svga3_device.h"
#include "svga3_dx.h"
#include "svga3_gb.h"
#include "svga3_fifo_framing.h"
#include "../data/svga3d_reference.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <mutex>
#include <new>
#include <cstdlib>

extern "C" void log_msg(const char *fmt, ...);

namespace svga3_vlkn {

Svga3VlknStatus svga3_vlkn_present_client_surfaces(Svga3VlknDevice *dev, const char *) {
    if (!dev || !dev->backend) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    /* Fences complete all queued work, including offscreen/depth-only draws.
     * Scanout follows the guest's explicit presentation commands. */
    if (dev->contextMgr) {
        dev->contextMgr->endAllRenderPasses();
        dev->contextMgr->clearPendingWindowPresents();
    }
    return dev->backend->flushCommandBuffer();
}

Svga3VlknStatus processFifoPacket(Svga3VlknDevice *dev,
                                  uint32_t cmd,
                                  const uint8_t *payload,
                                  size_t payloadSize,
                                  size_t *bytesRead, uint32_t dxContext, bool commandBuffer)
{
    *bytesRead = 0;

    /* Optional FIFO tracing for rendering investigation. */
    // Tracing is configured when the process starts; avoid walking the
    // environment on every command/draw when tracing is disabled.
    static const bool traceFifo = [] {
        const char *mode = std::getenv("SVGA3_VLKN_TRACE_FIFO");
        return mode && std::strcmp(mode, "dxbc") != 0;
    }();
    if (traceFifo) {
        fprintf(stderr, "[fifo-trace] cmd=%u payloadSize=%zu\n", cmd, payloadSize);
    }
    if (!dev->pendingUploads.empty() && !svga3_gb_allows_pending_uploads(cmd)) {
        const auto status = svga3_gb_finish_uploads(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }

    switch (cmd) {
        case SVGA_3D_CMD_SURFACE_DEFINE: {
            if (payloadSize < sizeof(SVGA3dCmdDefineSurface)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDefineSurface*>(payload);
            if (!dev->guestBacked && !svga3d_to_vk_format(pCmd->format) &&
                svga3_format_to_vk(pCmd->format) != VK_FORMAT_UNDEFINED)
                return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
            size_t offset = sizeof(SVGA3dCmdDefineSurface);

            uint32_t numFaces = (pCmd->surfaceFlags & SVGA3D_SURFACE_CUBEMAP) ? 6 : 1;
            uint32_t numMipLevels = pCmd->face[0].numMipLevels;
            /* 64-bit: numFaces * numMipLevels wrapped in 32-bit for huge
             * numMipLevels, shrinking sizesBytes and bypassing the bounds
             * check below. Cap mip levels at a sane maximum first. */
            if (numMipLevels > SVGA3_MAX_MIP_LEVELS) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            uint64_t totalSizes = (uint64_t)numFaces * numMipLevels;

            size_t sizesBytes = (size_t)totalSizes * sizeof(SVGA3dSize);
            if (offset + sizesBytes > payloadSize) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            const auto *sizes = reinterpret_cast<const SVGA3dSize*>(payload + offset);
            offset += sizesBytes;

            Svga3VlknStatus st = dev->surfaceMgr->defineSurface(
                pCmd->sid, pCmd->surfaceFlags, pCmd->format, sizes, (uint32_t)totalSizes
            );
            if (st == SVGA3_VLKN_SUCCESS) {
                dev->stats.surfacesCreated++;
                svga3_gb_forget_surface(dev, pCmd->sid);   /* the ID now names a new surface */
                if (totalSizes > 0) {
                    log_msg("[libqemu_svga3d] SURFACE_DEFINE: sid=%u, fmt=%u, w=%u, h=%u, mips=%u\n",
                            pCmd->sid, pCmd->format, sizes[0].width, sizes[0].height, numMipLevels);
                }
            }
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SURFACE_DESTROY: {
            if (payloadSize < sizeof(SVGA3dCmdDestroySurface)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDestroySurface*>(payload);
            Svga3VlknStatus st = dev->surfaceMgr->destroySurface(pCmd->sid);
            if (st == SVGA3_VLKN_SUCCESS) {
                svga3_gb_forget_surface(dev, pCmd->sid);
                dev->stats.surfacesDestroyed++;
            }
            *bytesRead = sizeof(SVGA3dCmdDestroySurface);
            return st;
        }

        case SVGA_3D_CMD_SURFACE_COPY: {
            if (payloadSize < sizeof(SVGA3dCmdSurfaceCopy)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSurfaceCopy*>(payload);
            size_t offset = sizeof(SVGA3dCmdSurfaceCopy);

            size_t remaining = payloadSize - offset;
            uint32_t numBoxes = remaining / sizeof(SVGA3dCopyBox);
            const auto *boxes = reinterpret_cast<const SVGA3dCopyBox*>(payload + offset);
            offset += numBoxes * sizeof(SVGA3dCopyBox);

            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            // A copy into the primary screen target is usually followed by a
            // screen update. Let that update submit both transfers together.
            const bool screenCopy = dev->guestBacked && std::any_of(dev->screenTargets.begin(),
                dev->screenTargets.end(), [&](const auto &entry) {
                    const auto &target = entry.second;
                    return target.bound && !target.xRoot && !target.yRoot && target.sid == pCmd->dest.sid &&
                           target.face == pCmd->dest.face && target.mip == pCmd->dest.mipmap;
                });
            Svga3VlknStatus st = dev->surfaceMgr->copy(pCmd->src.sid, pCmd->dest.sid, boxes, numBoxes,
                                                       pCmd->src.mipmap, pCmd->src.face,
                                                       pCmd->dest.mipmap, pCmd->dest.face, screenCopy);
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SURFACE_STRETCHBLT: {
            if (payloadSize < sizeof(SVGA3dCmdSurfaceStretchBlt)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSurfaceStretchBlt*>(payload);
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            Svga3VlknStatus st = dev->surfaceMgr->stretchBlt(
                pCmd->src.sid, pCmd->dest.sid, pCmd->boxSrc, pCmd->boxDest, pCmd->mode,
                pCmd->src.mipmap,pCmd->src.face,pCmd->dest.mipmap,pCmd->dest.face
            );
            *bytesRead = sizeof(SVGA3dCmdSurfaceStretchBlt);
            return st;
        }

        case SVGA_3D_CMD_SURFACE_DMA: {
            if (payloadSize < sizeof(SVGA3dCmdSurfaceDMA)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSurfaceDMA*>(payload);
            size_t offset = sizeof(SVGA3dCmdSurfaceDMA);

            size_t remaining = payloadSize - offset;
            /* vmwgfx appends an SVGA3dCmdSurfaceDMASuffix after the boxes.
             * Its flags are hints only; maximumOffset needs no handling since
             * every guest access is bounds-checked anyway. */
            SVGA3dSurfaceDMAFlags dmaFlags{};
            if (remaining % sizeof(SVGA3dCopyBox) == sizeof(SVGA3dCmdSurfaceDMASuffix)) {
                SVGA3dCmdSurfaceDMASuffix suffix;
                memcpy(&suffix, payload + payloadSize - sizeof(suffix), sizeof(suffix));
                if (suffix.suffixSize == sizeof(suffix)) dmaFlags = suffix.flags;
            }
            uint32_t numBoxes = remaining / sizeof(SVGA3dCopyBox);
            const auto *boxes = reinterpret_cast<const SVGA3dCopyBox*>(payload + offset);

            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();

            static uint32_t dma_count = 0;
            dma_count++;
            if (traceFifo && (dma_count <= 5 || (dma_count % 500) == 0)) {
                log_msg("[libqemu_svga3d] SURFACE_DMA #%u: guest=(gmrId=%u, offset=%u, pitch=%u) host.sid=%u transfer=%u numBoxes=%u\n",
                        dma_count, pCmd->guest.ptr.gmrId, pCmd->guest.ptr.offset, pCmd->guest.pitch,
                        pCmd->host.sid, pCmd->transfer, numBoxes);
                for (uint32_t b = 0; b < numBoxes && b < 2; ++b) {
                    log_msg("   box[%u]: (%u,%u,%u %ux%ux%u) src=(%u,%u,%u)\n",
                            b, boxes[b].x, boxes[b].y, boxes[b].z, boxes[b].w, boxes[b].h, boxes[b].d,
                            boxes[b].srcx, boxes[b].srcy, boxes[b].srcz);
                }
            }

            auto *hinted = pCmd->transfer == SVGA3D_WRITE_HOST_VRAM ? dev->surfaceMgr->getSurface(pCmd->host.sid) : nullptr;
            if (hinted) hinted->setUploadHints(dmaFlags.discard, dmaFlags.unsynchronized);
            /* VRAM is one contiguous host mapping: transfers use it directly
             * instead of copying row by row through the guest-memory path,
             * with the same size and offset limits. */
            const FramebufferInfo noFramebuffer{};
            const auto &fb = dev->guestMem ? dev->guestMem->getVram() : noFramebuffer;
            const bool vramIsScanout = dev->guestMem && fb.hva == dev->guestMem->getFramebuffer().hva;
            const auto *target = pCmd->transfer == SVGA3D_READ_HOST_VRAM ?
                dev->surfaceMgr->getSurface(pCmd->host.sid) : nullptr;
            const bool linearReadback = target && std::any_of(boxes, boxes + numBoxes,
                [&](const SVGA3dCopyBox &box) {
                    return target->usesLinearDma(pCmd->host.mipmap, box.x, box.w);
                });
            /* CPU access needs the prior scanout writers to finish. Image
             * readback already waits for its own copy on the same queue. */
            if (pCmd->guest.ptr.gmrId == SVGA_GMR_FRAMEBUFFER && fb.hva && vramIsScanout &&
                (pCmd->transfer == SVGA3D_WRITE_HOST_VRAM || linearReadback)) {
                Svga3VlknStatus wait = dev->surfaceMgr->finishPresents(dev->guestMem.get(), pCmd->guest.ptr.offset, SIZE_MAX);
                if (wait != SVGA3_VLKN_SUCCESS) { if (hinted) hinted->setUploadHints(false, false); return wait; }
            }
            const bool imageReadback = target && !linearReadback;
            Svga3VlknStatus st = pCmd->guest.ptr.gmrId == SVGA_GMR_FRAMEBUFFER && fb.hva &&
                                 (pCmd->transfer == SVGA3D_WRITE_HOST_VRAM || imageReadback)
                ? dev->surfaceMgr->surfaceDMA(pCmd->guest, pCmd->host, pCmd->transfer,
                                              boxes, numBoxes, nullptr, fb.hva, fb.size)
                : dev->surfaceMgr->surfaceDMA(pCmd->guest, pCmd->host, pCmd->transfer,
                                              boxes, numBoxes, dev->guestMem.get());
            if (hinted) hinted->setUploadHints(false, false);

            *bytesRead = payloadSize;
            return st;
        }

        case SVGA_3D_CMD_CONTEXT_DEFINE: {
            if (payloadSize < sizeof(SVGA3dCmdDefineContext)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDefineContext*>(payload);
            log_msg("[libqemu_svga3d] CONTEXT_DEFINE: cid=%u\n", pCmd->cid);
            Svga3VlknStatus st = dev->contextMgr->createContext(pCmd->cid);
            *bytesRead = sizeof(SVGA3dCmdDefineContext);
            return st;
        }

        case SVGA_3D_CMD_CONTEXT_DESTROY: {
            if (payloadSize < sizeof(SVGA3dCmdDestroyContext)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDestroyContext*>(payload);
            log_msg("[libqemu_svga3d] CONTEXT_DESTROY: cid=%u\n", pCmd->cid);
            svga3_gb_forget_context(dev, pCmd->cid);

            Svga3VlknStatus st = dev->contextMgr->destroyContext(pCmd->cid);
            *bytesRead = sizeof(SVGA3dCmdDestroyContext);
            return st;
        }

        case SVGA_3D_CMD_SETRENDERSTATE: {
            if (payloadSize < sizeof(SVGA3dCmdSetRenderState)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetRenderState*>(payload);
            size_t offset = sizeof(SVGA3dCmdSetRenderState);

            size_t remaining = payloadSize - offset;
            if (remaining % sizeof(SVGA3dRenderState) != 0) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) {
                return SVGA3_VLKN_ERROR_NOT_FOUND;
            }

            uint32_t numStates = static_cast<uint32_t>(remaining / sizeof(SVGA3dRenderState));
            const auto *states = reinterpret_cast<const SVGA3dRenderState*>(payload + offset);
            offset += numStates * sizeof(SVGA3dRenderState);

            Svga3VlknStatus st = SVGA3_VLKN_SUCCESS;
            for (uint32_t i = 0; i < numStates; ++i) {
                st = ctx->setRenderState(states[i].state, states[i].uintValue);
                if (st != SVGA3_VLKN_SUCCESS) break;
            }

            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SETRENDERTARGET: {
            if (payloadSize < sizeof(SVGA3dCmdSetRenderTarget)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetRenderTarget*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            static uint32_t srt_count = 0;
            uint32_t cur_srt = ++srt_count;
            if (traceFifo && (cur_srt <= 5 || (cur_srt % 500) == 0)) {
                log_msg("[libqemu_svga3d] SETRENDERTARGET (cid=%u #%u): type=%u, target.sid=%u, face=%u, mip=%u\n",
                        pCmd->cid, cur_srt, pCmd->type, pCmd->target.sid, pCmd->target.face, pCmd->target.mipmap);
            }

            Svga3VlknStatus st = ctx->setRenderTarget(
                pCmd->type, pCmd->target.sid, pCmd->target.face, pCmd->target.mipmap
            );
            *bytesRead = sizeof(SVGA3dCmdSetRenderTarget);
            return st;
        }

        case SVGA_3D_CMD_SETTEXTURESTATE: {
            if (payloadSize < sizeof(SVGA3dCmdSetTextureState)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetTextureState*>(payload);
            size_t offset = sizeof(SVGA3dCmdSetTextureState);

            size_t remaining = payloadSize - offset;
            if (remaining % sizeof(SVGA3dTextureState) != 0) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            uint32_t numStates = static_cast<uint32_t>(remaining / sizeof(SVGA3dTextureState));
            const auto *states = reinterpret_cast<const SVGA3dTextureState*>(payload + offset);
            offset += numStates * sizeof(SVGA3dTextureState);

            static uint32_t sts_count = 0;
            sts_count++;
            if (sts_count <= 5 || (sts_count % 500) == 0) {
                log_msg("[libqemu_svga3d] SETTEXTURESTATE #%u: cid=%u, numStates=%u\n", sts_count, pCmd->cid, numStates);
                for (uint32_t i = 0; i < numStates; ++i) {
                    log_msg("   [%u] stage=%u, name=%u, val=0x%x (%u)\n",
                            i, states[i].stage, states[i].name, states[i].value, states[i].value);
                }
            }

            Svga3VlknStatus st = SVGA3_VLKN_SUCCESS;
            for (uint32_t i = 0; i < numStates; ++i) {
                if (states[i].name == SVGA3D_TS_BIND_TEXTURE) {
                    st = ctx->setTexture(states[i].stage, states[i].value);
                } else {
                    st = ctx->setTextureStageState(states[i].stage, states[i].name, states[i].value);
                }
                if (st != SVGA3_VLKN_SUCCESS) break;
            }

            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SETTRANSFORM: {
            if (payloadSize < sizeof(SVGA3dCmdSetTransform)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetTransform*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setTransform(pCmd->type, pCmd->matrix);
            *bytesRead = sizeof(SVGA3dCmdSetTransform);
            return st;
        }

        case SVGA_3D_CMD_SETZRANGE: {
            if (payloadSize < sizeof(SVGA3dCmdSetZRange)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetZRange*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setZRange(&pCmd->zRange);
            *bytesRead = sizeof(SVGA3dCmdSetZRange);
            return st;
        }

        case SVGA_3D_CMD_SETMATERIAL: {
            if (payloadSize < sizeof(SVGA3dCmdSetMaterial)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetMaterial*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setMaterial(pCmd->face, &pCmd->material);
            *bytesRead = sizeof(SVGA3dCmdSetMaterial);
            return st;
        }

        case SVGA_3D_CMD_SETLIGHTDATA: {
            if (payloadSize < sizeof(SVGA3dCmdSetLightData)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetLightData*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setLightData(pCmd->index, &pCmd->data);
            *bytesRead = sizeof(SVGA3dCmdSetLightData);
            return st;
        }

        case SVGA_3D_CMD_SETLIGHTENABLED: {
            if (payloadSize < sizeof(SVGA3dCmdSetLightEnabled)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetLightEnabled*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setLightEnabled(pCmd->index, pCmd->enabled);
            *bytesRead = sizeof(SVGA3dCmdSetLightEnabled);
            return st;
        }

        case SVGA_3D_CMD_SETVIEWPORT: {
            if (payloadSize < sizeof(SVGA3dCmdSetViewport)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetViewport*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            static uint32_t vp_count = 0;
            vp_count++;
            if (vp_count <= 5 || (vp_count % 500) == 0) {
                log_msg("[libqemu_svga3d] SETVIEWPORT #%u: cid=%u, rect=(%u,%u %ux%u)\n",
                        vp_count, pCmd->cid, pCmd->rect.x, pCmd->rect.y, pCmd->rect.w, pCmd->rect.h);
            }

            Svga3VlknStatus st = ctx->setViewport(&pCmd->rect);
            *bytesRead = sizeof(SVGA3dCmdSetViewport);
            return st;
        }

        case SVGA_3D_CMD_SETSCISSORRECT: {
            if (payloadSize < sizeof(SVGA3dCmdSetScissorRect)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetScissorRect*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setScissorRect(&pCmd->rect);
            *bytesRead = sizeof(SVGA3dCmdSetScissorRect);
            return st;
        }

        case SVGA_3D_CMD_SETCLIPPLANE: {
            if (payloadSize < sizeof(SVGA3dCmdSetClipPlane)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetClipPlane*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->setClipPlane(pCmd->index, pCmd->plane);
            *bytesRead = sizeof(SVGA3dCmdSetClipPlane);
            return st;
        }

        case SVGA_3D_CMD_CLEAR: {
            if (payloadSize < sizeof(SVGA3dCmdClear)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdClear*>(payload);
            dev->contextMgr->endAllRenderPassesExcept(pCmd->cid);
            size_t offset = sizeof(SVGA3dCmdClear);

            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            size_t remaining = payloadSize - offset;
            uint32_t numRects = remaining / sizeof(SVGA3dRect);
            const auto *rects = reinterpret_cast<const SVGA3dRect*>(payload + offset);
            offset += numRects * sizeof(SVGA3dRect);

            Svga3VlknStatus st = ctx->clear(
                pCmd->clearFlag, pCmd->color, pCmd->depth, pCmd->stencil, rects, numRects
            );
            if (st == SVGA3_VLKN_SUCCESS) {
                dev->stats.renderPassesExecuted++;
                static uint32_t clr_count = 0;
            uint32_t cur_clr = ++clr_count;
                if (traceFifo && (cur_clr <= 5 || (cur_clr % 500) == 0)) {
                    log_msg("[libqemu_svga3d] CLEAR (cid=%u #%u): flags=0x%x, color=0x%08x, depth=%f, numRects=%u\n",
                            pCmd->cid, cur_clr, pCmd->clearFlag, pCmd->color, pCmd->depth, numRects);
                    for (uint32_t r = 0; r < numRects && r < 4; ++r) {
                        log_msg("   rect[%u]: (%u,%u %ux%u)\n", r, rects[r].x, rects[r].y, rects[r].w, rects[r].h);
                    }
                }
            }
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_DRAW_PRIMITIVES: {
            if (payloadSize < sizeof(SVGA3dCmdDrawPrimitives)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDrawPrimitives*>(payload);
            dev->contextMgr->endAllRenderPassesExcept(pCmd->cid);
            size_t offset = sizeof(SVGA3dCmdDrawPrimitives);

            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            /* Cap guest-controlled counts: unbounded decls blow up pipeline
             * creation (binding vectors, vkCreateGraphicsPipelines past
             * device limits) and unbounded ranges bloat command buffers. */
            if (pCmd->numVertexDecls > SVGA3_MAX_VERTEX_DECLS) {
                log_msg("[libqemu_svga3d] DRAW_PRIMITIVES error: numVertexDecls %u exceeds max %u\n",
                        pCmd->numVertexDecls, SVGA3_MAX_VERTEX_DECLS);
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            if (pCmd->numRanges > SVGA3_MAX_PRIMITIVE_RANGES) {
                log_msg("[libqemu_svga3d] DRAW_PRIMITIVES error: numRanges %u exceeds max %u\n",
                        pCmd->numRanges, SVGA3_MAX_PRIMITIVE_RANGES);
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            size_t declsBytes = pCmd->numVertexDecls * sizeof(SVGA3dVertexDecl);
            size_t rangesBytes = pCmd->numRanges * sizeof(SVGA3dPrimitiveRange);

            if (offset + declsBytes + rangesBytes > payloadSize) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            const auto *decls = reinterpret_cast<const SVGA3dVertexDecl*>(payload + offset);
            offset += declsBytes;

            const auto *ranges = reinterpret_cast<const SVGA3dPrimitiveRange*>(payload + offset);
            offset += rangesBytes;

            size_t divisorBytes = payloadSize - offset;
            if (divisorBytes) {
                if (divisorBytes != pCmd->numVertexDecls * sizeof(SVGA3dVertexDivisor))
                    return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
                const auto *divisors = reinterpret_cast<const SVGA3dVertexDivisor *>(payload + offset);
                for (uint32_t i = 0; i < pCmd->numVertexDecls; ++i) {
                    if (divisors[i].s.instanceData || divisors[i].s.indexedData || divisors[i].s.count > 1) {
                        log_msg("[libqemu_svga3d] Geometry instancing is unsupported\n");
                        return SVGA3_VLKN_ERROR_INVALID_PARAM;
                    }
                }
                offset += divisorBytes;
            }
            /* Default primitive type: TriangleList */
            SVGA3dPrimitiveType primType = SVGA3D_PRIMITIVE_TRIANGLELIST;
            if (pCmd->numRanges > 0) {
                primType = (SVGA3dPrimitiveType)ranges[0].primType;
            }

            static uint32_t draw_count = 0;
            uint32_t cur_draw = ++draw_count;
            if (traceFifo && (cur_draw <= 5 || (cur_draw % 500) == 0)) {
                log_msg("[libqemu_svga3d] DRAW_PRIMITIVES (cid=%u #%u): primType=%u, numVertexDecls=%u, numRanges=%u\n",
                        pCmd->cid, cur_draw, (uint32_t)primType, pCmd->numVertexDecls, pCmd->numRanges);
                for (uint32_t i = 0; i < pCmd->numVertexDecls; ++i) {
                    log_msg("   decl[%u]: usage=%u, usageIdx=%u, type=%u, sid=%u, offset=%u, stride=%u\n",
                            i, decls[i].identity.usage, decls[i].identity.usageIndex,
                            decls[i].identity.type, decls[i].array.surfaceId,
                            decls[i].array.offset, decls[i].array.stride);
                }
                for (uint32_t i = 0; i < pCmd->numRanges; ++i) {
                    log_msg("   range[%u]: primType=%u, primCount=%u, idxSid=%u, idxOff=%u, idxStride=%u, idxBias=%d\n",
                            i, ranges[i].primType, ranges[i].primitiveCount,
                            ranges[i].indexArray.surfaceId, ranges[i].indexArray.offset,
                            ranges[i].indexArray.stride, ranges[i].indexBias);
                }
            }

            uint64_t prevVertices = ctx->vertexCount();
            Svga3VlknStatus st = ctx->draw(
                primType, decls, pCmd->numVertexDecls, ranges, pCmd->numRanges
            );
            if (st == SVGA3_VLKN_SUCCESS) {
                dev->stats.drawCallsSubmitted += pCmd->numRanges;
                for (uint32_t i = 0; i < pCmd->numRanges; ++i) {
                    dev->stats.primitivesRendered += ranges[i].primitiveCount;
                }
                dev->stats.verticesRendered += ctx->vertexCount() - prevVertices;
            }
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_BEGIN_QUERY: {
            if (payloadSize < sizeof(SVGA3dCmdBeginQuery)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdBeginQuery*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->beginQuery(pCmd->type);
            *bytesRead = sizeof(SVGA3dCmdBeginQuery);
            return st;
        }

        case SVGA_3D_CMD_END_QUERY: {
            if (payloadSize < sizeof(SVGA3dCmdEndQuery)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdEndQuery*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->endQuery(pCmd->type);
            if (dev->guestMem && pCmd->guestResult.gmrId != SVGA_GMR_NULL) {
                SVGA3dQueryResult result{};
                result.totalSize = sizeof(result);
                result.state = st == SVGA3_VLKN_SUCCESS ? SVGA3D_QUERYSTATE_PENDING : SVGA3D_QUERYSTATE_FAILED;
                auto writeStatus = dev->guestMem->writeGuest(pCmd->guestResult, &result, sizeof(result));
                if (writeStatus != SVGA3_VLKN_SUCCESS) st = writeStatus;
            }
            *bytesRead = sizeof(SVGA3dCmdEndQuery);
            return st;
        }

        case SVGA_3D_CMD_WAIT_FOR_QUERY: {
            if (payloadSize < sizeof(SVGA3dCmdWaitForQuery)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdWaitForQuery*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            uint32_t result = 0;
            Svga3VlknStatus st = ctx->waitForQuery(pCmd->type, &result);
            if (dev->guestMem && pCmd->guestResult.gmrId != SVGA_GMR_NULL) {
                SVGA3dQueryResult res = {};
                res.totalSize = sizeof(SVGA3dQueryResult);
                res.state = st == SVGA3_VLKN_SUCCESS ? SVGA3D_QUERYSTATE_SUCCEEDED : SVGA3D_QUERYSTATE_FAILED;
                res.result32 = result;
                auto writeStatus = dev->guestMem->writeGuest(pCmd->guestResult, &res, sizeof(res));
                if (writeStatus != SVGA3_VLKN_SUCCESS) st = writeStatus;
            }
            *bytesRead = sizeof(SVGA3dCmdWaitForQuery);
            return st;
        }

        case SVGA_3D_CMD_PRESENT: {
            if (payloadSize < sizeof(SVGA3dCmdPresent)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdPresent*>(payload);
            size_t offset = sizeof(SVGA3dCmdPresent);

            size_t remaining = payloadSize - offset;
            uint32_t numRects = remaining / sizeof(SVGA3dCopyRect);
            const auto *rects = reinterpret_cast<const SVGA3dCopyRect*>(payload + offset);
            offset += numRects * sizeof(SVGA3dCopyRect);

            const auto scanout = svga3_gb_detach_scanout(dev);
            if (scanout != SVGA3_VLKN_SUCCESS) return scanout;
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            static uint32_t pres_count = 0;
            pres_count++;
            if (pres_count <= 5 || (pres_count % 500) == 0) {
                log_msg("[libqemu_svga3d] PRESENT #%u: sid=%u, numRects=%u\n", pres_count, pCmd->sid, numRects);
                if (numRects > 0 && rects) {
                    log_msg("[libqemu_svga3d]   rect0: dst=(%u,%u %ux%u) src=(%u,%u)\n",
                            rects[0].x, rects[0].y, rects[0].w, rects[0].h, rects[0].srcx, rects[0].srcy);
                }
            }
            Svga3VlknStatus st = dev->surfaceMgr->present(pCmd->sid, rects, numRects, dev->guestMem.get());
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SHADER_DEFINE: {
            if (payloadSize < sizeof(SVGA3dCmdDefineShader)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDefineShader*>(payload);
            size_t offset = sizeof(SVGA3dCmdDefineShader);

            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            size_t remaining = payloadSize - offset;
            uint32_t numDwords = remaining / sizeof(uint32_t);
            const uint32_t *bytecode = reinterpret_cast<const uint32_t*>(payload + offset);
            offset += numDwords * sizeof(uint32_t);

            log_msg("[libqemu_svga3d] SHADER_DEFINE: cid=%u, shid=%u, type=%u, numDwords=%u\n",
                    pCmd->cid, pCmd->shid, pCmd->type, numDwords);
            Svga3VlknStatus st = ctx->defineShader(pCmd->shid, pCmd->type, bytecode, numDwords);
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SHADER_DESTROY: {
            if (payloadSize < sizeof(SVGA3dCmdDestroyShader)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDestroyShader*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            Svga3VlknStatus st = ctx->destroyShader(pCmd->shid, pCmd->type);
            *bytesRead = sizeof(SVGA3dCmdDestroyShader);
            return st;
        }

        case SVGA_3D_CMD_SET_SHADER: {
            if (payloadSize < sizeof(SVGA3dCmdSetShader)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetShader*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            /* Guest-backed shaders are device-wide; define this one in the
             * context (or refresh it after a rebind) before selecting it. */
            if (pCmd->shid != SVGA3D_INVALID_ID) {
                Svga3VlknStatus prep = svga3_gb_prepare_shader(dev, pCmd->cid, pCmd->type, pCmd->shid);
                if (prep != SVGA3_VLKN_SUCCESS) return prep;
            }
            Svga3VlknStatus st = ctx->setShader(pCmd->type, pCmd->shid);
            *bytesRead = sizeof(SVGA3dCmdSetShader);
            return st;
        }

        case SVGA_3D_CMD_SET_SHADER_CONST: {
            if (payloadSize < sizeof(SVGA3dCmdSetShaderConst)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdSetShaderConst*>(payload);
            VlknContext *ctx = dev->contextMgr->getContext(pCmd->cid);
            if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;

            /* Mesa batches consecutive constants in a single command: the
             * 16-byte header (cid, reg, type, ctype) is followed by N 16-byte
             * values[4] records. Apply every record; the old code silently
             * dropped all but the first. */
            size_t headerSize = offsetof(SVGA3dCmdSetShaderConst, values);
            size_t bodySize = payloadSize - headerSize;
            if (bodySize == 0 || bodySize % sizeof(pCmd->values) != 0) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            /* Validate shader type and constant type before any mutation. */
            if (pCmd->type != SVGA3D_SHADERTYPE_VS && pCmd->type != SVGA3D_SHADERTYPE_PS) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            uint32_t maxReg;
            if (pCmd->ctype == SVGA3D_CONST_TYPE_FLOAT) {
                maxReg = 256;
            } else if (pCmd->ctype == SVGA3D_CONST_TYPE_INT ||
                       pCmd->ctype == SVGA3D_CONST_TYPE_BOOL) {
                maxReg = 16;
            } else {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            unsigned numConsts = static_cast<unsigned>(bodySize / sizeof(pCmd->values));
            /* Validate the entire batch upfront using subtraction to avoid
             * overflow in reg + numConsts. */
            if (pCmd->reg >= maxReg || numConsts > maxReg - pCmd->reg) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            const float (*values)[4] =
                reinterpret_cast<const float (*)[4]>(payload + headerSize);
            Svga3VlknStatus st = SVGA3_VLKN_SUCCESS;
            for (unsigned i = 0; i < numConsts; ++i) {
                st = ctx->setShaderConst(pCmd->reg + i, pCmd->type, pCmd->ctype,
                                         reinterpret_cast<const uint32_t*>(values[i]));
                if (st != SVGA3_VLKN_SUCCESS) break;
            }
            *bytesRead = payloadSize;
            return st;
        }

        case SVGA_3D_CMD_BLIT_SURFACE_TO_SCREEN: {
            if (payloadSize < sizeof(SVGA3dCmdBlitSurfaceToScreen)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdBlitSurfaceToScreen*>(payload);
            size_t offset = sizeof(SVGA3dCmdBlitSurfaceToScreen);

            size_t remaining = payloadSize - offset;
            uint32_t numClipRects = remaining / sizeof(SVGASignedRect);
            const auto *clipRects = reinterpret_cast<const SVGASignedRect*>(payload + offset);
            offset += numClipRects * sizeof(SVGASignedRect);

            const auto scanout = svga3_gb_detach_scanout(dev);
            if (scanout != SVGA3_VLKN_SUCCESS) return scanout;
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            Svga3VlknStatus st = dev->surfaceMgr->blitSurfaceToScreen(
                pCmd->srcImage, pCmd->srcRect, pCmd->destScreenId, pCmd->destRect,
                clipRects, numClipRects, dev->guestMem.get()
            );
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_SURFACE_DEFINE_V2: {
            if (payloadSize < sizeof(SVGA3dCmdDefineSurface_v2)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdDefineSurface_v2*>(payload);
            if (!dev->guestBacked && !svga3d_to_vk_format(pCmd->format) &&
                svga3_format_to_vk(pCmd->format) != VK_FORMAT_UNDEFINED)
                return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
            size_t offset = sizeof(SVGA3dCmdDefineSurface_v2);

            uint32_t numFaces = (pCmd->surfaceFlags & SVGA3D_SURFACE_CUBEMAP) ? 6 : 1;
            uint32_t numMipLevels = pCmd->face[0].numMipLevels;
            /* 64-bit: numFaces * numMipLevels wrapped in 32-bit for huge
             * numMipLevels, shrinking sizesBytes and bypassing the bounds
             * check below. Cap mip levels at a sane maximum first. */
            if (numMipLevels > SVGA3_MAX_MIP_LEVELS) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            uint64_t totalSizes = (uint64_t)numFaces * numMipLevels;

            size_t sizesBytes = (size_t)totalSizes * sizeof(SVGA3dSize);
            if (offset + sizesBytes > payloadSize) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            const auto *sizes = reinterpret_cast<const SVGA3dSize*>(payload + offset);
            offset += sizesBytes;

            Svga3VlknStatus st = dev->surfaceMgr->defineSurfaceV2(
                pCmd->sid, pCmd->surfaceFlags, pCmd->format,
                pCmd->multisampleCount, pCmd->autogenFilter,
                sizes, (uint32_t)totalSizes
            );
            if (st == SVGA3_VLKN_SUCCESS) {
                dev->stats.surfacesCreated++;
                svga3_gb_forget_surface(dev, pCmd->sid);   /* the ID now names a new surface */
            }
            *bytesRead = offset;
            return st;
        }

        case SVGA_3D_CMD_GENERATE_MIPMAPS: {
            if (payloadSize < sizeof(SVGA3dCmdGenerateMipmaps)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGA3dCmdGenerateMipmaps*>(payload);
            Svga3VlknStatus st = dev->surfaceMgr->generateMipmaps(pCmd->sid, pCmd->filter);
            *bytesRead = sizeof(SVGA3dCmdGenerateMipmaps);
            return st;
        }

        case SVGA_3D_CMD_ACTIVATE_SURFACE: {
            if (payloadSize < sizeof(uint32_t)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            uint32_t sid = *reinterpret_cast<const uint32_t*>(payload);
            Svga3VlknStatus st = dev->surfaceMgr->setSurfaceActive(sid, true);
            *bytesRead = sizeof(uint32_t);
            return st;
        }

        case SVGA_3D_CMD_DEACTIVATE_SURFACE: {
            if (payloadSize < sizeof(uint32_t)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            uint32_t sid = *reinterpret_cast<const uint32_t*>(payload);
            Svga3VlknStatus st = dev->surfaceMgr->setSurfaceActive(sid, false);
            *bytesRead = sizeof(uint32_t);
            return st;
        }

        /* 2D / GMR / Host FIFO Commands */
        case SVGA_CMD_DEFINE_GMR2: {
            if (payloadSize < sizeof(SVGAFifoCmdDefineGMR2)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGAFifoCmdDefineGMR2*>(payload);
            Svga3VlknStatus st = SVGA3_VLKN_SUCCESS;
            if (dev->guestMem) {
                st = dev->guestMem->defineGMR2(pCmd->gmrId, pCmd->numPages);
            }
            *bytesRead = sizeof(SVGAFifoCmdDefineGMR2);
            return st;
        }

        case SVGA_CMD_REMAP_GMR2: {
            if (payloadSize < sizeof(SVGAFifoCmdRemapGMR2)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGAFifoCmdRemapGMR2*>(payload);
            size_t offset = sizeof(SVGAFifoCmdRemapGMR2);

            size_t descBytes = 0;
            if (pCmd->flags & SVGA_REMAP_GMR2_VIA_GMR) {
                descBytes = sizeof(SVGAGuestPtr);
            } else if (pCmd->flags & SVGA_REMAP_GMR2_SINGLE_PPN) {
                descBytes = (pCmd->flags & SVGA_REMAP_GMR2_PPN64) ? sizeof(uint64_t) : sizeof(uint32_t);
            } else {
                descBytes = static_cast<size_t>(pCmd->numPages) *
                    ((pCmd->flags & SVGA_REMAP_GMR2_PPN64) ? sizeof(uint64_t) : sizeof(uint32_t));
            }

            if (offset + descBytes > payloadSize) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }

            const void *descriptors = payload + offset;
            offset += descBytes;

            Svga3VlknStatus st = SVGA3_VLKN_SUCCESS;
            if (dev->guestMem) {
                st = dev->guestMem->remapGMR2(
                    pCmd->gmrId, pCmd->flags, pCmd->offsetPages, pCmd->numPages,
                    descriptors, descBytes
                );
            }
            *bytesRead = offset;
            return st;
        }

        case SVGA_CMD_UPDATE_VERBOSE:
        case SVGA_CMD_UPDATE: {
            if (payloadSize < sizeof(SVGAFifoCmdUpdate)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGAFifoCmdUpdate*>(payload);
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            /* The guest reports pixels it wrote itself. */
            if (dev->surfaceMgr) dev->surfaceMgr->forgetScreenContents();
            if (dev->guestMem) {
                dev->guestMem->notifyDisplayUpdate(pCmd->x, pCmd->y, pCmd->width, pCmd->height);
            }
            *bytesRead = payloadSize;
            return SVGA3_VLKN_SUCCESS;
        }

        case SVGA_CMD_FENCE: {
            if (payloadSize < sizeof(uint32_t)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            // A command-buffer host exports completion at this packet boundary.
            if (!(commandBuffer && dev->asyncFences) && dev->backend && !dev->backend->isDeviceLost()) {
                // Async hosts learn completion via export_completion_fd.
                Svga3VlknStatus fst = dev->asyncFences ? dev->backend->submitCommandBuffer()
                                                       : dev->backend->flushCommandBuffer();
                if (fst != SVGA3_VLKN_SUCCESS &&
                    (dev->backend->usesBoundedWaits() || !dev->backend->isDeviceLost())) return fst;
            }
            *bytesRead = sizeof(uint32_t);
            return SVGA3_VLKN_SUCCESS;
        }

        case SVGA_CMD_ESCAPE: {
            if (payloadSize < sizeof(SVGAFifoCmdEscape)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGAFifoCmdEscape*>(payload);
            size_t totalEscapeBytes = sizeof(SVGAFifoCmdEscape) + ((static_cast<size_t>(pCmd->size) + 3) & ~3);
            if (totalEscapeBytes > payloadSize) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            *bytesRead = totalEscapeBytes;
            return SVGA3_VLKN_SUCCESS;
        }

        case SVGA_CMD_RECT_COPY: {
            if (payloadSize < sizeof(SVGAFifoCmdRectCopy)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            const auto *pCmd = reinterpret_cast<const SVGAFifoCmdRectCopy*>(payload);
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            if (dev->surfaceMgr) dev->surfaceMgr->forgetScreenContents();
            if (dev->guestMem) {
                dev->guestMem->notifyDisplayUpdate(pCmd->destX, pCmd->destY, pCmd->width, pCmd->height);
            }
            *bytesRead = sizeof(SVGAFifoCmdRectCopy);
            return SVGA3_VLKN_SUCCESS;
        }

        default:
            /* DX path owns its command range; unknown DX commands fail
             * closed inside svga3_dx_dispatch. D3D9 cases above are untouched. */
            if (svga3_gb_is_command(cmd)) {
                if (!dev->guestBacked) {   /* not advertised: treat as unknown */
                    *bytesRead = payloadSize;
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
                }
                return svga3_gb_dispatch(dev, cmd, payload, payloadSize, bytesRead, commandBuffer);
            }
            if (cmd >= SVGA_3D_CMD_DX_BASE && cmd < SVGA_3D_CMD_DX_MAX) {
                return svga3_dx_dispatch(dev, cmd, payload, payloadSize, bytesRead, dxContext);
            }
            if (cmd >= SVGA_3D_CMD_BASE && cmd < SVGA_3D_CMD_FUTURE_MAX) {
                /* Skip unrecognized 3D command gracefully when bounded by header */
                *bytesRead = payloadSize;
                return SVGA3_VLKN_SUCCESS;
            }
            /* Unknown command without header - cannot know its length */
            *bytesRead = 0;
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}

} // namespace svga3_vlkn

extern "C" {

Svga3VlknStatus svga3_vlkn_fifo_packet_size(const void *buffer, size_t available, size_t *packetSize) {
    if (packetSize) *packetSize = 0;
    if (!packetSize || !buffer) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    auto read = [&](uint64_t index) {
        uint32_t value;
        memcpy(&value, static_cast<const uint8_t *>(buffer) + index * 4, 4);
        return value;
    };
    uint64_t words = 0;
    auto result = svga3_vlkn::fifoFrame(available / 4, read, words);
    if (result != svga3_vlkn::FifoFrameStatus::Complete)
        return result == svga3_vlkn::FifoFrameStatus::Incomplete ? SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER : SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    *packetSize = size_t(words * 4);
    return SVGA3_VLKN_SUCCESS;
}

static Svga3VlknStatus executeCommands(Svga3VlknDevice *dev, const void *commandBuffer,
                                      size_t bufferSizeBytes, size_t *bytesConsumed,
                                      uint32_t dxContext, bool strict)
{
    if (bytesConsumed) *bytesConsumed = 0;
    if (!dev || !commandBuffer || bufferSizeBytes < sizeof(uint32_t))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (strict && !dev->guestBacked) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (dev->backend->usesBoundedWaits() && dev->backend->isDeviceLost())
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (dxContext != SVGA3D_INVALID_ID && !dev->dxContexts.count(dxContext))
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    const uint8_t *ptr = reinterpret_cast<const uint8_t*>(commandBuffer);
    size_t remaining = bufferSizeBytes;
    size_t totalConsumed = 0;
    while (remaining >= sizeof(uint32_t)) {
        auto read = [&](uint64_t i) {
            uint32_t value;
            std::memcpy(&value, ptr + i * 4, sizeof(value));
            return value;
        };
        uint64_t words = 0;
        auto framing = svga3_vlkn::fifoFrame(remaining / 4, read, words);
        if (framing != svga3_vlkn::FifoFrameStatus::Complete) {
            if (bytesConsumed) *bytesConsumed = totalConsumed;
            return framing == svga3_vlkn::FifoFrameStatus::Incomplete ?
                SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER : SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        }
        uint32_t cmd = read(0);
        bool is3D = cmd >= SVGA_3D_CMD_BASE && cmd < SVGA_3D_CMD_FUTURE_MAX;
        size_t headerBytes = is3D ? 8 : 4;
        size_t payloadSize = is3D ? read(1) : words * 4 - headerBytes;
        size_t packetRead = 0;
        Svga3VlknStatus st;
        if (is3D && dev->backend->isDeviceLost()) {
            // Framing is still validated above. Consume entire dropped packets.
            static uint64_t dropped = 0;
            if (++dropped <= 3 || dropped % 1024 == 0)
                log_msg("[libqemu_svga3d] Dropping framed 3D command %u after device loss\n", cmd);
            st = SVGA3_VLKN_SUCCESS;
        } else {
            try {
                st = svga3_vlkn::processFifoPacket(dev, cmd, ptr + headerBytes, payloadSize, &packetRead, dxContext, strict);
            } catch (const std::bad_alloc &) {
                st = SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            }
        }
        // Known, framed 2D commands with no core implementation and unimplemented
        // DX wire commands are skipped. Known D3D9 commands propagate errors.
        size_t packetBytes = words * 4;
        ptr += packetBytes;
        remaining -= packetBytes;
        totalConsumed += packetBytes;
        dev->stats.totalCommandsProcessed++;
        const bool isDx = (cmd >= SVGA_3D_CMD_DX_BASE && cmd < SVGA_3D_CMD_DX_MAX);
        const bool skipUnsupported = !strict && (st == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND) && (!is3D || isDx);
        if (st != SVGA3_VLKN_SUCCESS && !skipUnsupported) {
            if (bytesConsumed) *bytesConsumed = strict ? totalConsumed - packetBytes : totalConsumed;
            return st;
        }
    }
    if (remaining) {
        if (bytesConsumed) *bytesConsumed = totalConsumed;
        return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    }

    if (bytesConsumed) *bytesConsumed = totalConsumed;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_fifo_execute(Svga3VlknDevice *dev, const void *commandBuffer,
                                        size_t bufferSizeBytes, size_t *bytesConsumed)
{
    return executeCommands(dev, commandBuffer, bufferSizeBytes, bytesConsumed, SVGA3D_INVALID_ID, false);
}

Svga3VlknStatus svga3_vlkn_command_buffer_execute(Svga3VlknDevice *dev, uint32_t dxContext,
                                                  const void *commands, size_t bytes, size_t *errorOffset)
{
    return executeCommands(dev, commands, bytes, errorOffset, dxContext, true);
}

} // extern "C"
