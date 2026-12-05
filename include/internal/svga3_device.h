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
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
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

    std::unordered_set<uint32_t> dxContexts;
    size_t dxContextLimit = 256;
    bool asyncFences = false;  // FENCE submits; the host reports completion
    bool guestBacked = false;  // GB commands are rejected unless advertised
    std::unordered_map<uint32_t, svga3_vlkn::GbSurface> gbSurfaces;
    size_t gbShaderBytes = 0;  // bytecode held by gbShaders
    std::unordered_map<uint32_t, svga3_vlkn::GbShader> gbShaders;
    /* (cid << 32 | shid) -> shader generation defined in that context */
    std::unordered_map<uint64_t, uint64_t> gbShadersLoaded;
    uint64_t gbShaderGeneration = 0;
    std::unordered_map<uint32_t, svga3_vlkn::GbScreenTarget> screenTargets;
    /* GB context eviction: READBACK_GB_CONTEXT writes a token into the
     * context MOB and DESTROY parks the live context under it; BIND with
     * validContents finds the token (the MOB may have moved) and resumes. */
    std::unordered_map<uint32_t, uint32_t> gbContextMob;      // cid -> bound MOB
    std::unordered_map<uint32_t, uint64_t> gbContextSaved;    // cid -> token
    std::unordered_map<uint64_t, std::unique_ptr<svga3_vlkn::VlknContext>> parkedContexts;
    std::vector<uint64_t> parkedOrder;                        // oldest first
    uint64_t nextContextToken = 1;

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
                                  size_t *bytesRead);

/* Present rendered client window surfaces to framebuffer */
Svga3VlknStatus svga3_vlkn_present_client_surfaces(Svga3VlknDevice *dev, const char *reason);

} // namespace svga3_vlkn

#endif /* ___SVGA3_DEVICE_H___ */
