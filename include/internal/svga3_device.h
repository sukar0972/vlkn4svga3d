/*
 * SVGA3=VLKN - Main Device Engine Implementation
 */

#ifndef ___SVGA3_DEVICE_H___
#define ___SVGA3_DEVICE_H___

#include "svga3_vlkn.h"
#include "vlkn_backend.h"
#include "svga3_surface.h"
#include "svga3_context.h"
#include "svga3_guest_mem.h"
#include "svga3_dx.h"
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace svga3_vlkn {
/* Guest-backed objects (SVGA_CAP_GBOBJECTS). Surfaces, contexts and shaders
 * live in the existing managers; these records add their MOB backing. */
struct GbSurface {
    uint32_t mobid = 0xFFFFFFFFu;
    uint32_t format = 0;
    uint32_t width = 0, height = 0, depth = 0;
    uint32_t mipLevels = 1, faces = 1;
};
struct GbShader {
    uint32_t type = 0, sizeInBytes = 0;
    std::vector<uint32_t> code;   /* empty until bound to a MOB */
    uint64_t generation = 0;      /* bumps on every bind */
};
struct GbScreenTarget {
    uint32_t width = 0, height = 0;
    int32_t xRoot = 0, yRoot = 0;
    bool bound = false;
    uint32_t sid = 0, face = 0, mip = 0;
};
}

struct Svga3VlknDevice {
    std::unique_ptr<svga3_vlkn::VlknBackend> backend;
    std::unique_ptr<svga3_vlkn::VlknSurfaceManager> surfaceMgr;
    std::unique_ptr<svga3_vlkn::VlknContextManager> contextMgr;
    std::unique_ptr<svga3_vlkn::GuestMemoryManager> guestMem;

    std::unordered_map<uint32_t, svga3_vlkn::DxContext> dxContexts;
    size_t dxContextLimit = 256;
    svga3_vlkn::DxPipelineCache dxPipelines;
    bool asyncFences = false;  // FENCE submits; the host reports completion
    bool deferredQueries = false;  // the host calls complete_queries before a fence
    bool guestBacked = false;  // GB commands are rejected unless advertised
    std::unordered_map<uint32_t, svga3_vlkn::GbSurface> gbSurfaces;
    /* Render targets whose bound MOB has not been uploaded yet, in bind order.
     * See svga3_gb_finish_uploads. */
    std::vector<uint32_t> pendingUploads;
    size_t gbShaderBytes = 0;  // bytecode held by gbShaders
    std::unordered_map<uint32_t, svga3_vlkn::GbShader> gbShaders;
    /* (cid << 32 | shid) -> shader generation defined in that context */
    std::unordered_map<uint64_t, uint64_t> gbShadersLoaded;
    uint64_t gbShaderGeneration = 0;
    std::unordered_map<uint32_t, svga3_vlkn::GbScreenTarget> screenTargets;
    /* GB context MOBs: READBACK_GB_CONTEXT saves the context's state there
     * as legacy state commands; BIND with validContents replays them. */
    std::unordered_map<uint32_t, uint32_t> gbContextMob;      // cid -> bound MOB

    Svga3VlknStats stats;
    std::mutex mutex;

    Svga3VlknDevice() {
        memset(&stats, 0, sizeof(stats));
    }
};

namespace svga3_vlkn {

/* FIFO packet execution worker */
Svga3VlknStatus processFifoPacket(Svga3VlknDevice *dev,
                                  uint32_t cmd,
                                  const uint8_t *payload,
                                  size_t payloadSize,
                                  size_t *bytesRead, uint32_t dxContext = SVGA3D_INVALID_ID, bool commandBuffer = false);

/* Present rendered client window surfaces to framebuffer */
Svga3VlknStatus svga3_vlkn_present_client_surfaces(Svga3VlknDevice *dev, const char *reason);

} // namespace svga3_vlkn

#endif /* ___SVGA3_DEVICE_H___ */
