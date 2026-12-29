/*
 * SVGA3=VLKN - Device Lifecycle and Public C Interface Implementation
 */

#include "svga3_device.h"
#include "svga3_gb.h"
#include <cstring>
#include <memory>
#include <cstdarg>
#include <cstdio>

extern "C" __attribute__((weak)) void log_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

/* Capability table definition */
struct CapTableEntry {
    uint32_t id;
    uint32_t val;
    bool supported;
};

static const CapTableEntry kDeviceCaps[] = {
    { SVGA3D_DEVCAP_3D, 1, true },
    { SVGA3D_DEVCAP_MAX_LIGHTS, 0, true },
    { SVGA3D_DEVCAP_MAX_TEXTURES, 1, true },
    { SVGA3D_DEVCAP_MAX_CLIP_PLANES, 0, true },
    { SVGA3D_DEVCAP_VERTEX_SHADER_VERSION, 0x300, true },
    { SVGA3D_DEVCAP_VERTEX_SHADER, 1, true },
    { SVGA3D_DEVCAP_FRAGMENT_SHADER_VERSION, 0x300, true },
    { SVGA3D_DEVCAP_FRAGMENT_SHADER, 1, true },
    { SVGA3D_DEVCAP_MAX_RENDER_TARGETS, 4, true },
    { SVGA3D_DEVCAP_S23E8_TEXTURES, 0, false },
    { SVGA3D_DEVCAP_S10E5_TEXTURES, 0, false },
    { SVGA3D_DEVCAP_MAX_FIXED_VERTEXBLEND, 0, true },
    { SVGA3D_DEVCAP_D16_BUFFER_FORMAT, 1, true },
    { SVGA3D_DEVCAP_D24S8_BUFFER_FORMAT, 1, true },
    { SVGA3D_DEVCAP_D24X8_BUFFER_FORMAT, 1, true },
    { SVGA3D_DEVCAP_QUERY_TYPES, 1, true },
    { SVGA3D_DEVCAP_TEXTURE_GRADIENT_SAMPLING, 0, true },
    { SVGA3D_DEVCAP_MAX_POINT_SIZE, 0x3f800000u, true }, /* FLOAT: 1.0 */
    { SVGA3D_DEVCAP_MAX_SHADER_TEXTURES, 0, false },
    { SVGA3D_DEVCAP_MAX_TEXTURE_WIDTH, 8192, true },
    { SVGA3D_DEVCAP_MAX_TEXTURE_HEIGHT, 8192, true },
    { SVGA3D_DEVCAP_MAX_VOLUME_EXTENT, 2048, true },
    { SVGA3D_DEVCAP_MAX_TEXTURE_REPEAT, 8192, true },
    { SVGA3D_DEVCAP_MAX_TEXTURE_ASPECT_RATIO, 8192, true },
    { SVGA3D_DEVCAP_MAX_TEXTURE_ANISOTROPY, 16, true },
    { SVGA3D_DEVCAP_MAX_PRIMITIVE_COUNT, 0x100000, true },
    { SVGA3D_DEVCAP_MAX_VERTEX_INDEX, 0xffffff, true },
    { SVGA3D_DEVCAP_MAX_VERTEX_SHADER_INSTRUCTIONS, 4096, true },
    { SVGA3D_DEVCAP_MAX_FRAGMENT_SHADER_INSTRUCTIONS, 4096, true },
    { SVGA3D_DEVCAP_MAX_VERTEX_SHADER_TEMPS, 32, true },
    { SVGA3D_DEVCAP_MAX_FRAGMENT_SHADER_TEMPS, 32, true },
    { SVGA3D_DEVCAP_TEXTURE_OPS, 0x9, true },
    { SVGA3D_DEVCAP_SURFACEFMT_X8R8G8B8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_A8R8G8B8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_A2R10G10B10, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_X1R5G5B5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_A1R5G5B5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_A4R4G4B4, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_R5G6B5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_LUMINANCE16, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_LUMINANCE8_ALPHA8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_ALPHA8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_LUMINANCE8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Z_D16, 0x10, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8, 0x10, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8, 0x10, true },
    { SVGA3D_DEVCAP_SURFACEFMT_DXT1, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_DXT2, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_DXT3, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_DXT4, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_DXT5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_BUMPX8L8V8U8, 0, true },
    { SVGA3D_DEVCAP_SURFACEFMT_A2W10V10U10, 0, true },
    { SVGA3D_DEVCAP_SURFACEFMT_BUMPU8V8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Q8W8V8U8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_CxV8U8, 0, true },
    { SVGA3D_DEVCAP_SURFACEFMT_R_S10E5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_R_S23E8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_RG_S10E5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_RG_S23E8, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_ARGB_S10E5, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_ARGB_S23E8, 0x4f, true },
    { SVGA3D_DEVCAP_MAX_VERTEX_SHADER_TEXTURES, 0, true },
    { SVGA3D_DEVCAP_MAX_SIMULTANEOUS_RENDER_TARGETS, 4, true },
    { SVGA3D_DEVCAP_SURFACEFMT_V16U16, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_G16R16, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_A16B16G16R16, 0x4f, true },
    { SVGA3D_DEVCAP_SURFACEFMT_UYVY, 0, true },
    { SVGA3D_DEVCAP_SURFACEFMT_YUY2, 0, true },
    { SVGA3D_DEVCAP_MULTISAMPLE_NONMASKABLESAMPLES, 0x0, true },
    { SVGA3D_DEVCAP_MULTISAMPLE_MASKABLESAMPLES, 0, true },
    { SVGA3D_DEVCAP_ALPHATOCOVERAGE, 0, true },
    { SVGA3D_DEVCAP_SUPERSAMPLE, 0, true },
    { SVGA3D_DEVCAP_AUTOGENMIPMAPS, 0, true },
    { SVGA3D_DEVCAP_SURFACEFMT_NV12, 0, true },
    { SVGA3D_DEVCAP_SURFACEFMT_AYUV, 0, true },
    { SVGA3D_DEVCAP_MAX_CONTEXT_IDS, svga3_vlkn::SVGA3_MAX_CONTEXTS, true },
    { SVGA3D_DEVCAP_MAX_SURFACE_IDS, svga3_vlkn::SVGA3_MAX_SURFACES, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Z_DF16, 0x10, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Z_DF24, 0x10, true },
    { SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT, 0x10, true },
    { SVGA3D_DEVCAP_SURFACEFMT_BC4_UNORM, 0, false },
    { SVGA3D_DEVCAP_SURFACEFMT_BC5_UNORM, 0, false }
};

static SVGA3dSurfaceFormat capabilityFormat(uint32_t cap) {
    switch (cap) {
    case SVGA3D_DEVCAP_SURFACEFMT_X8R8G8B8: return SVGA3D_X8R8G8B8;
    case SVGA3D_DEVCAP_SURFACEFMT_A8R8G8B8: return SVGA3D_A8R8G8B8;
    case SVGA3D_DEVCAP_SURFACEFMT_A2R10G10B10: return SVGA3D_A2R10G10B10;
    case SVGA3D_DEVCAP_SURFACEFMT_X1R5G5B5: return SVGA3D_X1R5G5B5;
    case SVGA3D_DEVCAP_SURFACEFMT_A1R5G5B5: return SVGA3D_A1R5G5B5;
    case SVGA3D_DEVCAP_SURFACEFMT_A4R4G4B4: return SVGA3D_A4R4G4B4;
    case SVGA3D_DEVCAP_SURFACEFMT_R5G6B5: return SVGA3D_R5G6B5;
    case SVGA3D_DEVCAP_SURFACEFMT_LUMINANCE16: return SVGA3D_LUMINANCE16;
    case SVGA3D_DEVCAP_SURFACEFMT_LUMINANCE8_ALPHA8: return SVGA3D_LUMINANCE8_ALPHA8;
    case SVGA3D_DEVCAP_SURFACEFMT_ALPHA8: return SVGA3D_ALPHA8;
    case SVGA3D_DEVCAP_SURFACEFMT_LUMINANCE8: return SVGA3D_LUMINANCE8;
    case SVGA3D_DEVCAP_SURFACEFMT_Z_D16: return SVGA3D_Z_D16;
    case SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8: return SVGA3D_Z_D24S8;
    case SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8: return SVGA3D_Z_D24X8;
    case SVGA3D_DEVCAP_SURFACEFMT_DXT1: return SVGA3D_DXT1;
    case SVGA3D_DEVCAP_SURFACEFMT_DXT2: return SVGA3D_DXT2;
    case SVGA3D_DEVCAP_SURFACEFMT_DXT3: return SVGA3D_DXT3;
    case SVGA3D_DEVCAP_SURFACEFMT_DXT4: return SVGA3D_DXT4;
    case SVGA3D_DEVCAP_SURFACEFMT_DXT5: return SVGA3D_DXT5;
    case SVGA3D_DEVCAP_SURFACEFMT_BUMPX8L8V8U8: return SVGA3D_BUMPX8L8V8U8;
    case SVGA3D_DEVCAP_SURFACEFMT_A2W10V10U10: return SVGA3D_A2W10V10U10;
    case SVGA3D_DEVCAP_SURFACEFMT_BUMPU8V8: return SVGA3D_BUMPU8V8;
    case SVGA3D_DEVCAP_SURFACEFMT_Q8W8V8U8: return SVGA3D_Q8W8V8U8;
    case SVGA3D_DEVCAP_SURFACEFMT_CxV8U8: return SVGA3D_CxV8U8;
    case SVGA3D_DEVCAP_SURFACEFMT_R_S10E5: return SVGA3D_R_S10E5;
    case SVGA3D_DEVCAP_SURFACEFMT_R_S23E8: return SVGA3D_R_S23E8;
    case SVGA3D_DEVCAP_SURFACEFMT_RG_S10E5: return SVGA3D_RG_S10E5;
    case SVGA3D_DEVCAP_SURFACEFMT_RG_S23E8: return SVGA3D_RG_S23E8;
    case SVGA3D_DEVCAP_SURFACEFMT_ARGB_S10E5: return SVGA3D_ARGB_S10E5;
    case SVGA3D_DEVCAP_SURFACEFMT_ARGB_S23E8: return SVGA3D_ARGB_S23E8;
    case SVGA3D_DEVCAP_SURFACEFMT_V16U16: return SVGA3D_V16U16;
    case SVGA3D_DEVCAP_SURFACEFMT_G16R16: return SVGA3D_G16R16;
    case SVGA3D_DEVCAP_SURFACEFMT_A16B16G16R16: return SVGA3D_A16B16G16R16;
    case SVGA3D_DEVCAP_SURFACEFMT_UYVY: return SVGA3D_UYVY;
    case SVGA3D_DEVCAP_SURFACEFMT_YUY2: return SVGA3D_YUY2;
    case SVGA3D_DEVCAP_SURFACEFMT_Z_DF16: return SVGA3D_Z_DF16;
    case SVGA3D_DEVCAP_SURFACEFMT_Z_DF24: return SVGA3D_Z_DF24;
    case SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT: return SVGA3D_Z_D24S8_INT;
    case SVGA3D_DEVCAP_SURFACEFMT_BC4_UNORM: return SVGA3D_BC4_UNORM;
    case SVGA3D_DEVCAP_SURFACEFMT_BC5_UNORM: return SVGA3D_BC5_UNORM;
    default: return SVGA3D_FORMAT_INVALID;
    }
}

extern "C" {

const char *svga3_vlkn_version(void) { return SVGA3_VLKN_VERSION; }

void svga3_vlkn_config_init(Svga3VlknConfigV1 *config) {
    if (!config) return;
    *config = {};
    config->structSize = sizeof(*config);
    config->version = SVGA3_VLKN_CONFIG_VERSION;
    config->device.apiVersion = VK_API_VERSION_1_1;
}

Svga3VlknStatus svga3_vlkn_device_create_ex(const Svga3VlknConfigV1 *config,
    Svga3VlknDevice **outDevice, char *diagnostic, size_t diagnosticSize)
{
    auto report = [&](Svga3VlknStatus status, const char *message) {
        if (diagnostic && diagnosticSize) snprintf(diagnostic, diagnosticSize, "%s", message);
        return status;
    };
    if (outDevice) *outDevice = nullptr;
    if (!outDevice || (config && (config->structSize < sizeof(*config) ||
                                  config->version != SVGA3_VLKN_CONFIG_VERSION)))
        return report(SVGA3_VLKN_ERROR_INVALID_PARAM, "Invalid output pointer, configuration size or version");
    Svga3VlknConfig cfg = config ? config->device : Svga3VlknConfig{};
    if (cfg.maxSurfaces > 4096 || cfg.maxContexts > svga3_vlkn::SVGA3_MAX_CONTEXTS)
        return report(SVGA3_VLKN_ERROR_INVALID_PARAM, "Resource limits exceed ceilings (4096 surfaces, 64 contexts)");
    try {
        auto dev = std::make_unique<Svga3VlknDevice>();
        dev->backend = std::make_unique<svga3_vlkn::VlknBackend>();
        Svga3VlknStatus st = dev->backend->init(&cfg);
        if (st != SVGA3_VLKN_SUCCESS)
            return report(st, dev->backend->initializationError());
        dev->dxContextLimit = std::min(cfg.maxContexts ? cfg.maxContexts : svga3_vlkn::SVGA3_MAX_CONTEXTS, svga3_vlkn::SVGA3_MAX_CONTEXTS);
        dev->surfaceMgr = std::make_unique<svga3_vlkn::VlknSurfaceManager>(dev->backend.get(), cfg.maxSurfaces ? cfg.maxSurfaces : svga3_vlkn::SVGA3_MAX_SURFACES);
        dev->contextMgr = std::make_unique<svga3_vlkn::VlknContextManager>(dev->backend.get(), dev->surfaceMgr.get(), dev->dxContextLimit);
        dev->guestMem = std::make_unique<svga3_vlkn::GuestMemoryManager>();
        dev->surfaceMgr->setContextManager(dev->contextMgr.get());
        auto *ctxMgr = dev->contextMgr.get();
        dev->backend->setPreFlushHook([ctxMgr]() { ctxMgr->endAllRenderPasses(); });
        *outDevice = dev.release();
        return report(SVGA3_VLKN_SUCCESS, "");
    } catch (const std::bad_alloc &) {
        return report(SVGA3_VLKN_ERROR_OUT_OF_MEMORY, "Host allocation failed during device initialization");
    } catch (const std::exception &error) {
        return report(SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED, error.what());
    } catch (...) {
        return report(SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED, "Unexpected device initialization failure");
    }
}

Svga3VlknDevice *svga3_vlkn_device_create(const Svga3VlknConfig *config) {
    Svga3VlknConfigV1 versioned;
    svga3_vlkn_config_init(&versioned);
    if (config) versioned.device = *config;
    Svga3VlknDevice *dev = nullptr;
    svga3_vlkn_device_create_ex(&versioned, &dev, nullptr, 0);
    return dev;
}

void svga3_vlkn_device_destroy(Svga3VlknDevice *dev)
{
    if (!dev) return;
    {
        std::lock_guard<std::mutex> lock(dev->mutex);
        if (dev->backend) {
            dev->backend->waitIdle();
            dev->backend->releaseFramebufferImport();
        }
        if (dev->surfaceMgr) {
            dev->surfaceMgr->setContextManager(nullptr);
        }
        for (auto &[cid, context] : dev->dxContexts) {
            svga3_vlkn::svga3_dx_release_draw_resources(dev, context);
            svga3_vlkn::svga3_dx_release_queries(dev, context);
        }
        dev->dxContexts.clear();
        dev->guestMem.reset();
        dev->contextMgr.reset();
        dev->surfaceMgr.reset();
        dev->backend.reset();
    }
    delete dev;
}

Svga3VlknStatus svga3_vlkn_device_reset(Svga3VlknDevice *dev)
{
    if (!dev) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend) {
        Svga3VlknStatus waitStatus = dev->backend->waitIdle();
        if (waitStatus != SVGA3_VLKN_SUCCESS) return waitStatus;
        waitStatus = dev->backend->releaseFramebufferImport();
        if (waitStatus != SVGA3_VLKN_SUCCESS) return waitStatus;
    }
    for (auto &[cid, context] : dev->dxContexts) {
        svga3_vlkn::svga3_dx_release_draw_resources(dev, context);
        svga3_vlkn::svga3_dx_release_queries(dev, context);
    }
    dev->dxContexts.clear();
    dev->gbSurfaces.clear();
    dev->pendingUploads.clear();
    dev->gbShaders.clear();
    dev->gbShaderBytes = 0;
    dev->gbShadersLoaded.clear();
    dev->screenTargets.clear();
    dev->gbContextMob.clear();
    if (dev->contextMgr) {
        dev->contextMgr->clear();
    }
    if (dev->surfaceMgr) {
        dev->surfaceMgr->clear();
    }
    if (dev->guestMem) {
        dev->guestMem->clear();
    }
    memset(&dev->stats, 0, sizeof(dev->stats));
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_device_submit(Svga3VlknDevice *dev) {
    if (!dev || !dev->backend) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    return dev->backend->submitCommandBuffer();
}

void svga3_vlkn_device_enable_bounded_waits(Svga3VlknDevice *dev)
{
    if (!dev || !dev->backend) return;
    std::lock_guard<std::mutex> lock(dev->mutex);
    dev->backend->enableBoundedWaits();
}

Svga3VlknStatus svga3_vlkn_device_set_async_fences(Svga3VlknDevice *dev, bool enabled) {
    if (!dev || !dev->backend || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    dev->asyncFences = enabled;
    dev->surfaceMgr->enableImageTransferBatching(enabled);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_device_export_completion_fd(Svga3VlknDevice *dev, int *fd) {
    if (fd) *fd = -1;
    if (!dev || !dev->backend || !fd) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    return dev->backend->exportCompletionFd(fd, dev->guestBacked);
}

Svga3VlknStatus svga3_vlkn_device_set_deferred_queries(Svga3VlknDevice *dev,
                                                       Svga3VlknCompareExchange compareExchange, void *opaque)
{
    if (!dev || !dev->backend || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    for (auto &[cid, context] : dev->dxContexts) {
        const auto status = svga3_vlkn::svga3_dx_drain_queries(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    dev->guestMem->setCompareExchange(compareExchange, opaque);
    dev->deferredQueries = compareExchange != nullptr;
    return SVGA3_VLKN_SUCCESS;
}

uint64_t svga3_vlkn_device_pending_query_serial(Svga3VlknDevice *dev)
{
    if (!dev || !dev->backend) return 0;
    std::lock_guard<std::mutex> lock(dev->mutex);
    for (const auto &[cid, context] : dev->dxContexts)
        if (!context.occlusion.markers.empty()) return dev->backend->lastSubmittedSerial();
    return 0;
}

Svga3VlknStatus svga3_vlkn_device_complete_queries(Svga3VlknDevice *dev, uint64_t serial)
{
    if (!dev || !dev->backend) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    for (auto &[cid, context] : dev->dxContexts) {
        if (context.occlusion.markers.empty()) continue;
        auto status = dev->backend->waitSubmission(serial);
        if (status == SVGA3_VLKN_SUCCESS) status = svga3_vlkn::svga3_dx_resolve_queries(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    return SVGA3_VLKN_SUCCESS;
}

bool svga3_vlkn_device_finishes_within(Svga3VlknDevice *dev, uint64_t timeoutNs)
{
    if (!dev || !dev->backend) return false;
    std::lock_guard<std::mutex> lock(dev->mutex);
    auto &backend = *dev->backend;
    return backend.submitCommandBuffer() == SVGA3_VLKN_SUCCESS &&
           backend.submissionCompletesWithin(backend.lastSubmittedSerial(), timeoutNs);
}

Svga3VlknStatus svga3_vlkn_device_wait_idle(Svga3VlknDevice *dev)
{
    if (!dev || !dev->backend) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    return dev->backend->waitIdle();
}

void svga3_vlkn_get_stats(Svga3VlknDevice *dev, Svga3VlknStats *outStats)
{
    if (!dev || !outStats) return;
    std::lock_guard<std::mutex> lock(dev->mutex);
    *outStats = dev->stats;
}

static uint32_t queryDxCapability(Svga3VlknDevice *dev, uint32_t index)
{
    auto &backend = *dev->backend;
    const auto &features = backend.features();
    const auto &limits = backend.properties().limits;
    switch (index) {
    case 95: // DXCONTEXT
    case 244: // SM41
        return backend.hasGeometryShaders() && backend.hasTransformFeedback() && backend.timestampValidBits() &&
               features.occlusionQueryPrecise && features.pipelineStatisticsQuery && limits.maxColorAttachments >= 8;
    case 97: // DX_MAX_VERTEXBUFFERS
        return std::min(32u, limits.maxVertexInputBindings);
    case 98: // DX_MAX_CONSTANT_BUFFERS
        return std::min(16u, limits.maxPerStageDescriptorUniformBuffers);
    }

    constexpr uint32_t supported = 1 << 0, sample = 1 << 1, color = 1 << 2, depth = 1 << 3;
    constexpr uint32_t blend = 1 << 4, mip = 1 << 5, array = 1 << 6, volume = 1 << 7, vertex = 1 << 8;
    if (index < 100 || index > 243) return 0;
    auto format = static_cast<SVGA3dSurfaceFormat>(index - 99);
    uint32_t flags = svga3_vlkn::svga3_dx_supports_vertex_format(backend, format) ? supported | vertex : 0;
    const bool aliasDepth24 = format == SVGA3D_R24_UNORM_X8 || format == SVGA3D_X24_G8_UINT;
    const bool aliasDepth32 = format == SVGA3D_R32_FLOAT_X8X24 || format == SVGA3D_X32_G8X24_UINT;
    if (aliasDepth24) format = SVGA3D_D24_UNORM_S8_UINT;
    if (aliasDepth32) format = SVGA3D_D32_FLOAT_S8X24_UINT;
    if (format == SVGA3D_BUFFER) return supported;
    const auto vkFormat = svga3_format_to_vk(format);
    if (vkFormat == VK_FORMAT_UNDEFINED ||
        (svga3_vlkn::svga3_format_is_compressed(format) && !features.textureCompressionBC)) return flags;
    VkFormatProperties properties{};
    backend.dispatch().vkGetPhysicalDeviceFormatProperties(backend.physicalDevice(), vkFormat, &properties);
    const auto available = properties.optimalTilingFeatures;
    if (!(available & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return flags;

    flags |= supported | sample;
    if (aliasDepth24 || aliasDepth32) return flags;
    if (available & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) flags |= color;
    if (available & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) flags |= depth;
    if (available & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) flags |= blend;
    if (limits.maxImageDimension2D > 1) flags |= mip;
    if (limits.maxImageArrayLayers > 1) flags |= array;
    if (!svga3_vlkn::svga3_format_is_depth_stencil(format) && backend.dispatch().vkGetInstanceProcAddr) {
        auto queryImage = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
            backend.dispatch().vkGetInstanceProcAddr(backend.instance(), "vkGetPhysicalDeviceImageFormatProperties"));
        VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT;
        if (flags & color) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageFormatProperties image{};
        if (queryImage && queryImage(backend.physicalDevice(), vkFormat, VK_IMAGE_TYPE_3D,
            VK_IMAGE_TILING_OPTIMAL, usage, VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT, &image) == VK_SUCCESS)
            flags |= volume;
    }
    return flags;
}

uint32_t svga3_vlkn_query_cap(Svga3VlknDevice *dev, uint32_t capIndex, uint32_t *outCapValue)
{
    if (!outCapValue) return 0;
    *outCapValue = 0;
    if (!dev || !dev->backend) return 0;
    std::lock_guard<std::mutex> lock(dev->mutex);

    if (dev->guestBacked && capIndex >= 95) {
        *outCapValue = queryDxCapability(dev, capIndex);
        return *outCapValue != 0;
    }

    for (size_t i = 0; i < sizeof(kDeviceCaps) / sizeof(kDeviceCaps[0]); ++i) {
        if (kDeviceCaps[i].id == capIndex) {
            if (!kDeviceCaps[i].supported) {
                return 0;
            }
            uint32_t val = kDeviceCaps[i].val;
            /* Mesa requires SVGA3DFORMAT_OP_ZSTENCIL before it exposes a
             * depth visual. 0x10 (SAME_FORMAT_RENDERTARGET) is not enough.
             * (Mirrors advertised_devcap in qemu_svga3d_preload.cpp.) */
            switch (capIndex) {
            case SVGA3D_DEVCAP_SURFACEFMT_BUMPU8V8:
            case SVGA3D_DEVCAP_SURFACEFMT_Q8W8V8U8:
            case SVGA3D_DEVCAP_SURFACEFMT_V16U16:
                val=SVGA3DFORMAT_OP_TEXTURE;
                if (dev && dev->backend) {
                    VkFormat format=capIndex==SVGA3D_DEVCAP_SURFACEFMT_BUMPU8V8 ? VK_FORMAT_R8G8_SNORM
                        : capIndex==SVGA3D_DEVCAP_SURFACEFMT_Q8W8V8U8 ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_R16G16_SNORM;
                    VkFormatProperties properties{};
                    dev->backend->dispatch().vkGetPhysicalDeviceFormatProperties(dev->backend->physicalDevice(),format,&properties);
                    if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) val=0;
                }
                break;
            case SVGA3D_DEVCAP_MAX_TEXTURE_ANISOTROPY:
                if (dev && dev->backend) val = dev->backend->features().samplerAnisotropy
                    ? uint32_t(std::max(1.0f, std::min(16.0f, dev->backend->properties().limits.maxSamplerAnisotropy))) : 1;
                break;
            case SVGA3D_DEVCAP_MAX_RENDER_TARGETS:
            case SVGA3D_DEVCAP_MAX_SIMULTANEOUS_RENDER_TARGETS:
                if (dev && dev->backend && !dev->backend->features().independentBlend) val = 1;
                break;
            case SVGA3D_DEVCAP_MAX_CONTEXT_IDS:
                if (dev && dev->contextMgr) val = dev->contextMgr->capacity();
                break;
            case SVGA3D_DEVCAP_MAX_SURFACE_IDS:
                if (dev && dev->surfaceMgr) val = dev->surfaceMgr->capacity();
                break;
            case SVGA3D_DEVCAP_SURFACEFMT_A4R4G4B4:
                /* Some hardware can render to native 4444 but cannot blend.
                 * Let Mesa choose a blend-capable fallback for GL_RGBA4. */
                if (dev && dev->backend) {
                    VkFormatProperties properties{};
                    auto& dispatch = dev->backend->dispatch();
                    dispatch.vkGetPhysicalDeviceFormatProperties(dev->backend->physicalDevice(),
                        VK_FORMAT_B4G4R4A4_UNORM_PACK16, &properties);
                    if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
                        val |= SVGA3DFORMAT_OP_NOALPHABLEND;
                }
                break;
    case SVGA3D_DEVCAP_SURFACEFMT_DXT1:
    case SVGA3D_DEVCAP_SURFACEFMT_DXT2:
    case SVGA3D_DEVCAP_SURFACEFMT_DXT3:
    case SVGA3D_DEVCAP_SURFACEFMT_DXT4:
    case SVGA3D_DEVCAP_SURFACEFMT_DXT5:
                val = SVGA3DFORMAT_OP_TEXTURE | SVGA3DFORMAT_OP_VOLUMETEXTURE | SVGA3DFORMAT_OP_CUBETEXTURE;
                break;
            case SVGA3D_DEVCAP_SURFACEFMT_Z_D16:
            case SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8:
            case SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8:
            case SVGA3D_DEVCAP_SURFACEFMT_Z_DF16:
            case SVGA3D_DEVCAP_SURFACEFMT_Z_DF24:
            case SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT:
                val = SVGA3DFORMAT_OP_ZSTENCIL
                    | SVGA3DFORMAT_OP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH
                    | SVGA3DFORMAT_OP_TEXTURE;
                break;
            default:
                break;
            }
            const auto &limits = dev->backend->properties().limits;
            switch (capIndex) {
            case SVGA3D_DEVCAP_MAX_TEXTURE_WIDTH:
            case SVGA3D_DEVCAP_MAX_TEXTURE_HEIGHT: val = std::min(val, limits.maxImageDimension2D); break;
            case SVGA3D_DEVCAP_MAX_VOLUME_EXTENT: val = std::min(val, limits.maxImageDimension3D); break;
            case SVGA3D_DEVCAP_MAX_RENDER_TARGETS:
            case SVGA3D_DEVCAP_MAX_SIMULTANEOUS_RENDER_TARGETS: val = std::min(val, limits.maxColorAttachments); break;
            case SVGA3D_DEVCAP_MAX_POINT_SIZE: {
                /* D3D9 hardware commonly reports 256; never exceed the device. */
                const float size = std::min(256.0f, dev->backend->maxPointSize());
                memcpy(&val, &size, sizeof(val));
                break;
            }
            default: break;
            }
            auto format = capabilityFormat(capIndex);
            if (format != SVGA3D_FORMAT_INVALID && val) {
                VkFormat vkFormat = svga3_format_to_vk(format);
                VkFormatProperties properties{};
                if (vkFormat != VK_FORMAT_UNDEFINED)
                    dev->backend->dispatch().vkGetPhysicalDeviceFormatProperties(dev->backend->physicalDevice(), vkFormat, &properties);
                const auto features = properties.optimalTilingFeatures;
                /* Surface allocation requires sampled-image support for every
                 * format, so advertise nothing the guest could not create. */
                if (!(features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
                    val = 0;
                if (!(features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
                    val &= ~(SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET | SVGA3DFORMAT_OP_SAME_FORMAT_RENDERTARGET);
                if (!(features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
                    val &= ~(SVGA3DFORMAT_OP_ZSTENCIL | SVGA3DFORMAT_OP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH);
                if ((val & SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET) && !(features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
                    val |= SVGA3DFORMAT_OP_NOALPHABLEND;
                /* R8G8 holds L in R and A in G; one Vulkan color factor cannot
                 * blend them with D3D's separate color and alpha factors. */
                if ((val & SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET) && format == SVGA3D_LUMINANCE8_ALPHA8)
                    val |= SVGA3DFORMAT_OP_NOALPHABLEND;
                if (svga3_vlkn::svga3_format_is_compressed(format) && !dev->backend->features().textureCompressionBC) val = 0;
            }
            *outCapValue = val;
            return 1;
        }
    }
    return 0;
}

Svga3VlknStatus svga3_vlkn_context_create(Svga3VlknDevice *dev, uint32_t cid)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    return dev->contextMgr->createContext(cid);
}

Svga3VlknStatus svga3_vlkn_context_destroy(Svga3VlknDevice *dev, uint32_t cid)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::svga3_gb_forget_context(dev, cid);
    return dev->contextMgr->destroyContext(cid);
}

bool svga3_vlkn_context_exists(Svga3VlknDevice *dev, uint32_t cid)
{
    if (!dev || !dev->contextMgr) return false;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return false;
    return dev->contextMgr->exists(cid);
}

Svga3VlknStatus svga3_vlkn_surface_define(Svga3VlknDevice *dev,
                                          uint32_t sid,
                                          uint32_t surfaceFlags,
                                          SVGA3dSurfaceFormat format,
                                          const SVGA3dSize *sizes,
                                          uint32_t numSizes)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    Svga3VlknStatus st = dev->surfaceMgr->defineSurface(sid, surfaceFlags, format, sizes, numSizes);
    if (st == SVGA3_VLKN_SUCCESS) {
        dev->stats.surfacesCreated++;
        svga3_vlkn::svga3_gb_forget_surface(dev, sid);
    }
    return st;
}

Svga3VlknStatus svga3_vlkn_surface_destroy(Svga3VlknDevice *dev, uint32_t sid)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    Svga3VlknStatus st = dev->surfaceMgr->destroySurface(sid);
    if (st == SVGA3_VLKN_SUCCESS) {
        dev->stats.surfacesDestroyed++;
        svga3_vlkn::svga3_gb_forget_surface(dev, sid);
    }
    return st;
}

bool svga3_vlkn_surface_exists(Svga3VlknDevice *dev, uint32_t sid)
{
    if (!dev || !dev->surfaceMgr) return false;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return false;
    return dev->surfaceMgr->exists(sid);
}

Svga3VlknStatus svga3_vlkn_surface_dma_upload(Svga3VlknDevice *dev,
                                              uint32_t sid,
                                              uint32_t mipLevel,
                                              const SVGA3dBox *box,
                                              const void *guestData,
                                              size_t guestStride)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    svga3_vlkn::VlknSurface *surf = dev->surfaceMgr->getSurface(sid);
    if (!surf) return SVGA3_VLKN_ERROR_NOT_FOUND;

    Svga3VlknStatus st = surf->dmaUpload(mipLevel, box, guestData, guestStride);
    if (st == SVGA3_VLKN_SUCCESS) {
        uint32_t w = box ? box->w : surf->width();
        uint32_t h = box ? box->h : surf->height();
        uint32_t d = box ? box->d : surf->depth();
        size_t bpp = svga3_vlkn::svga3_format_bytes_per_pixel(surf->svgaFormat());
        dev->stats.dmaBytesTransferred += static_cast<uint64_t>(w) * h * d * (bpp ? bpp : 4);
    }
    return st;
}

Svga3VlknStatus svga3_vlkn_surface_dma_download(Svga3VlknDevice *dev,
                                                uint32_t sid,
                                                uint32_t mipLevel,
                                                const SVGA3dBox *box,
                                                void *outGuestData,
                                                size_t guestStride)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    svga3_vlkn::VlknSurface *surf = dev->surfaceMgr->getSurface(sid);
    if (!surf) return SVGA3_VLKN_ERROR_NOT_FOUND;

    Svga3VlknStatus st = surf->dmaDownload(mipLevel, box, outGuestData, guestStride);
    if (st == SVGA3_VLKN_SUCCESS) {
        uint32_t w = box ? box->w : surf->width();
        uint32_t h = box ? box->h : surf->height();
        uint32_t d = box ? box->d : surf->depth();
        size_t bpp = svga3_vlkn::svga3_format_bytes_per_pixel(surf->svgaFormat());
        dev->stats.dmaBytesTransferred += static_cast<uint64_t>(w) * h * d * (bpp ? bpp : 4);
    }
    return st;
}

Svga3VlknStatus svga3_vlkn_surface_define_v2(Svga3VlknDevice *dev,
                                             uint32_t sid,
                                             uint32_t surfaceFlags,
                                             SVGA3dSurfaceFormat format,
                                             uint32_t multisampleCount,
                                             SVGA3dTextureFilter autogenFilter,
                                             const SVGA3dSize *sizes,
                                             uint32_t numSizes)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    Svga3VlknStatus st = dev->surfaceMgr->defineSurfaceV2(
        sid, surfaceFlags, format, multisampleCount, autogenFilter, sizes, numSizes
    );
    if (st == SVGA3_VLKN_SUCCESS) {
        dev->stats.surfacesCreated++;
        svga3_vlkn::svga3_gb_forget_surface(dev, sid);
    }
    return st;
}

Svga3VlknStatus svga3_vlkn_surface_set_active(Svga3VlknDevice *dev, uint32_t sid, bool active)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    return dev->surfaceMgr->setSurfaceActive(sid, active);
}

Svga3VlknStatus svga3_vlkn_surface_copy(Svga3VlknDevice *dev,
                                        uint32_t srcSid,
                                        uint32_t dstSid,
                                        const SVGA3dCopyBox *boxes,
                                        uint32_t numBoxes)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    return dev->surfaceMgr->copy(srcSid, dstSid, boxes, numBoxes);
}

Svga3VlknStatus svga3_vlkn_surface_stretch_blt(Svga3VlknDevice *dev,
                                               uint32_t srcSid,
                                               uint32_t dstSid,
                                               const SVGA3dBox *boxSrc,
                                               const SVGA3dBox *boxDest,
                                               SVGA3dStretchBltMode mode)
{
    if (!dev || !dev->surfaceMgr || !boxSrc || !boxDest) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    return dev->surfaceMgr->stretchBlt(srcSid, dstSid, *boxSrc, *boxDest, mode);
}

Svga3VlknStatus svga3_vlkn_surface_generate_mipmaps(Svga3VlknDevice *dev,
                                                     uint32_t sid,
                                                     SVGA3dTextureFilter filter)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    return dev->surfaceMgr->generateMipmaps(sid, filter);
}

Svga3VlknStatus svga3_vlkn_surface_blit_to_screen(Svga3VlknDevice *dev,
                                                   const SVGA3dSurfaceImageId *srcImage,
                                                   const SVGASignedRect *srcRect,
                                                   uint32_t destScreenId,
                                                   const SVGASignedRect *destRect,
                                                   const SVGASignedRect *clipRects,
                                                   uint32_t numClipRects)
{
    if (!dev || !dev->surfaceMgr || !srcImage || !srcRect || !destRect) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    const auto scanout = svga3_vlkn::svga3_gb_detach_scanout(dev);
    if (scanout != SVGA3_VLKN_SUCCESS) return scanout;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    return dev->surfaceMgr->blitSurfaceToScreen(*srcImage, *srcRect, destScreenId, *destRect, clipRects, numClipRects, dev->guestMem.get());
}

Svga3VlknStatus svga3_vlkn_surface_present(Svga3VlknDevice *dev,
                                            uint32_t sid,
                                            const SVGA3dCopyRect *rects,
                                            uint32_t numRects)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    const auto scanout = svga3_vlkn::svga3_gb_detach_scanout(dev);
    if (scanout != SVGA3_VLKN_SUCCESS) return scanout;
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    return dev->surfaceMgr->present(sid, rects, numRects, dev->guestMem.get());
}

Svga3VlknStatus svga3_vlkn_context_set_render_state(Svga3VlknDevice *dev,
                                                    uint32_t cid,
                                                    SVGA3dRenderStateName state,
                                                    uint32_t value)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setRenderState(state, value);
}

Svga3VlknStatus svga3_vlkn_context_get_render_state(Svga3VlknDevice *dev,
                                                    uint32_t cid,
                                                    SVGA3dRenderStateName state,
                                                    uint32_t *outValue)
{
    if (!dev || !dev->contextMgr || !outValue) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->getRenderState(state, outValue);
}

Svga3VlknStatus svga3_vlkn_context_set_render_target(Svga3VlknDevice *dev,
                                                     uint32_t cid,
                                                     SVGA3dRenderTargetType type,
                                                     uint32_t sid,
                                                     uint32_t face,
                                                     uint32_t mipmap)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setRenderTarget(type, sid, face, mipmap);
}

Svga3VlknStatus svga3_vlkn_context_set_viewport(Svga3VlknDevice *dev,
                                                uint32_t cid,
                                                const SVGA3dRect *rect)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setViewport(rect);
}

Svga3VlknStatus svga3_vlkn_context_set_scissor_rect(Svga3VlknDevice *dev,
                                                    uint32_t cid,
                                                    const SVGA3dRect *rect)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setScissorRect(rect);
}

Svga3VlknStatus svga3_vlkn_context_set_transform(Svga3VlknDevice *dev,
                                                 uint32_t cid,
                                                 SVGA3dTransformType type,
                                                 const float matrix[16])
{
    if (!dev || !dev->contextMgr || !matrix) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setTransform(type, matrix);
}

Svga3VlknStatus svga3_vlkn_context_get_transform(Svga3VlknDevice *dev,
                                                 uint32_t cid,
                                                 SVGA3dTransformType type,
                                                 float outMatrix[16])
{
    if (!dev || !dev->contextMgr || !outMatrix) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->getTransform(type, outMatrix);
}

Svga3VlknStatus svga3_vlkn_context_set_zrange(Svga3VlknDevice *dev,
                                              uint32_t cid,
                                              const SVGA3dZRange *zRange)
{
    if (!dev || !dev->contextMgr || !zRange) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setZRange(zRange);
}

Svga3VlknStatus svga3_vlkn_context_get_zrange(Svga3VlknDevice *dev,
                                              uint32_t cid,
                                              SVGA3dZRange *outZRange)
{
    if (!dev || !dev->contextMgr || !outZRange) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    *outZRange = ctx->getZRange();
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_context_set_texture_stage_state(Svga3VlknDevice *dev,
                                                           uint32_t cid,
                                                           uint32_t stage,
                                                           SVGA3dTextureStateName name,
                                                           uint32_t value)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setTextureStageState(stage, name, value);
}

Svga3VlknStatus svga3_vlkn_context_set_texture(Svga3VlknDevice *dev,
                                               uint32_t cid,
                                               uint32_t stage,
                                               uint32_t sid)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setTexture(stage, sid);
}

Svga3VlknStatus svga3_vlkn_context_set_clip_plane(Svga3VlknDevice *dev,
                                                  uint32_t cid,
                                                  uint32_t index,
                                                  const float plane[4])
{
    if (!dev || !dev->contextMgr || !plane) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setClipPlane(index, plane);
}

Svga3VlknStatus svga3_vlkn_context_set_material(Svga3VlknDevice *dev,
                                                uint32_t cid,
                                                SVGA3dFace face,
                                                const SVGA3dMaterial *material)
{
    if (!dev || !dev->contextMgr || !material) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setMaterial(face, material);
}

Svga3VlknStatus svga3_vlkn_context_set_light_data(Svga3VlknDevice *dev,
                                                  uint32_t cid,
                                                  uint32_t index,
                                                  const SVGA3dLightData *data)
{
    if (!dev || !dev->contextMgr || !data) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setLightData(index, data);
}

Svga3VlknStatus svga3_vlkn_context_set_light_enabled(Svga3VlknDevice *dev,
                                                     uint32_t cid,
                                                     uint32_t index,
                                                     uint32_t enabled)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setLightEnabled(index, enabled);
}

Svga3VlknStatus svga3_vlkn_context_define_shader(Svga3VlknDevice *dev,
                                                  uint32_t cid,
                                                  uint32_t shid,
                                                  SVGA3dShaderType type,
                                                  const uint32_t *bytecode,
                                                  uint32_t numDwords)
{
    if (!dev || !dev->contextMgr || !bytecode || numDwords == 0) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->defineShader(shid, type, bytecode, numDwords);
}

Svga3VlknStatus svga3_vlkn_context_destroy_shader(Svga3VlknDevice *dev,
                                                   uint32_t cid,
                                                   uint32_t shid,
                                                   SVGA3dShaderType type)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->destroyShader(shid, type);
}

Svga3VlknStatus svga3_vlkn_context_set_shader(Svga3VlknDevice *dev,
                                               uint32_t cid,
                                               SVGA3dShaderType type,
                                               uint32_t shid)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setShader(type, shid);
}

Svga3VlknStatus svga3_vlkn_context_set_shader_const(Svga3VlknDevice *dev,
                                                     uint32_t cid,
                                                     uint32_t reg,
                                                     SVGA3dShaderType type,
                                                     SVGA3dShaderConstType ctype,
                                                     const uint32_t values[4])
{
    if (!dev || !dev->contextMgr || !values) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->setShaderConst(reg, type, ctype, values);
}

Svga3VlknStatus svga3_vlkn_context_get_shader_const(Svga3VlknDevice *dev,
                                                     uint32_t cid,
                                                     uint32_t reg,
                                                     SVGA3dShaderType type,
                                                     SVGA3dShaderConstType ctype,
                                                     uint32_t outValues[4])
{
    if (!dev || !dev->contextMgr || !outValues) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->getShaderConst(reg, type, ctype, outValues);
}

Svga3VlknStatus svga3_vlkn_context_clear(Svga3VlknDevice *dev,
                                         uint32_t cid,
                                         SVGA3dClearFlag flags,
                                         uint32_t colorRGBA,
                                         float depth,
                                         uint32_t stencil,
                                         const SVGA3dRect *rects,
                                         uint32_t numRects)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    dev->contextMgr->endAllRenderPassesExcept(cid);
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    Svga3VlknStatus st = ctx->clear(flags, colorRGBA, depth, stencil, rects, numRects);
    if (st == SVGA3_VLKN_SUCCESS) {
        dev->stats.renderPassesExecuted++;
    }
    return st;
}

Svga3VlknStatus svga3_vlkn_context_draw(Svga3VlknDevice *dev,
                                        uint32_t cid,
                                        SVGA3dPrimitiveType primitiveType,
                                        const SVGA3dVertexDecl *decls,
                                        uint32_t numDecls,
                                        const SVGA3dPrimitiveRange *ranges,
                                        uint32_t numRanges)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    dev->contextMgr->endAllRenderPassesExcept(cid);
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    uint64_t prevVertices = ctx->vertexCount();
    Svga3VlknStatus st = ctx->draw(primitiveType, decls, numDecls, ranges, numRanges);
    if (st == SVGA3_VLKN_SUCCESS) {
        dev->stats.drawCallsSubmitted += numRanges;
        for (uint32_t i = 0; i < numRanges; ++i) {
            dev->stats.primitivesRendered += ranges[i].primitiveCount;
        }
        dev->stats.verticesRendered += ctx->vertexCount() - prevVertices;
    }
    return st;
}

Svga3VlknStatus svga3_vlkn_context_begin_query(Svga3VlknDevice *dev,
                                                uint32_t cid,
                                                SVGA3dQueryType type)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->beginQuery(type);
}

Svga3VlknStatus svga3_vlkn_context_end_query(Svga3VlknDevice *dev,
                                              uint32_t cid,
                                              SVGA3dQueryType type)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->endQuery(type);
}

Svga3VlknStatus svga3_vlkn_context_wait_for_query(Svga3VlknDevice *dev,
                                                    uint32_t cid,
                                                    SVGA3dQueryType type,
                                                    uint32_t *outResult)
{
    if (!dev || !dev->contextMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    svga3_vlkn::VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    return ctx->waitForQuery(type, outResult);
}

/*
 * Host Adapter C API
 */
Svga3VlknStatus svga3_vlkn_device_set_host_adapter(
    Svga3VlknDevice *dev,
    const Svga3HostAdapter *adapter)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    svga3_vlkn::svga3_gb_finish_uploads(dev);   // through the old adapter
    dev->guestMem->setAdapter(adapter);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_device_map_guest_ram(
    Svga3VlknDevice *dev,
    uint64_t gpaBase,
    void *hvaBase,
    size_t size)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    return dev->guestMem->registerRamBlock(gpaBase, hvaBase, size);
}

Svga3VlknStatus svga3_vlkn_device_unmap_guest_ram(
    Svga3VlknDevice *dev,
    uint64_t gpaBase)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    // The caller frees or replaces this memory whatever happens to the uploads.
    svga3_vlkn::svga3_gb_finish_uploads(dev);
    return dev->guestMem->unregisterRamBlock(gpaBase);
}

Svga3VlknStatus svga3_vlkn_device_set_framebuffer(
    Svga3VlknDevice *dev,
    void *fbHva,
    uint64_t fbGpa,
    size_t fbSize,
    uint32_t width,
    uint32_t height,
    uint32_t pitch,
    uint32_t bpp)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    /* An imported framebuffer only goes stale when its memory changes;
     * integrations may re-register the same framebuffer for every packet. */
    const auto &current = dev->guestMem->getFramebuffer();
    const bool memoryChanged = current.hva != fbHva || current.size != fbSize;
    if (memoryChanged || current.width != width || current.height != height || current.pitch != pitch ||
        current.bpp != (bpp > 8 ? bpp / 8 : bpp)) {
        auto status = svga3_vlkn::svga3_gb_detach_scanout(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        if (dev->surfaceMgr) {
            status = dev->surfaceMgr->finishPresents(nullptr);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }
    if (memoryChanged) svga3_vlkn::svga3_gb_finish_uploads(dev);   // MOB pages may lie in it
    if (dev->backend && memoryChanged) {
        const auto status = dev->backend->releaseFramebufferImport();
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    /* Registering also resets the scanout offset. */
    if (dev->surfaceMgr && current.scanoutOffset) dev->surfaceMgr->forgetScreenContents();
    return dev->guestMem->setFramebuffer(fbHva, fbGpa, fbSize, width, height, pitch, bpp);
}

Svga3VlknStatus svga3_vlkn_device_set_vram(Svga3VlknDevice *dev, void *hva, uint64_t gpa, size_t size)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    const auto &current = dev->guestMem->getVram();
    if (current.hva != hva || current.gpa != gpa || current.size != size)
        svga3_vlkn::svga3_gb_finish_uploads(dev);   // MOB pages may lie in it
    const uint8_t *previous = dev->guestMem->getVram().hva;
    const size_t previousSize = dev->guestMem->getVram().size;
    const auto status = dev->guestMem->setVram(hva, gpa, size);
    const auto &vram = dev->guestMem->getVram();
    if (dev->surfaceMgr && (vram.hva != previous || vram.size != previousSize)) dev->surfaceMgr->forgetScreenContents();
    return status;
}

Svga3VlknStatus svga3_vlkn_device_finish_presents(Svga3VlknDevice *dev)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    const auto status = svga3_vlkn::svga3_gb_detach_scanout(dev);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    return dev->surfaceMgr->finishPresents(dev->guestMem.get());
}

Svga3VlknStatus svga3_vlkn_device_deliver_presents(Svga3VlknDevice *dev)
{
    if (!dev || !dev->surfaceMgr) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    dev->surfaceMgr->deliverPresents(dev->guestMem.get());
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_device_set_guest_backed(Svga3VlknDevice *dev, bool enabled)
{
    if (!dev) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (!enabled) {
        const auto status = svga3_vlkn::svga3_gb_detach_scanout(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    dev->guestBacked = enabled;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_vlkn_device_set_framebuffer_import(Svga3VlknDevice *dev, bool enabled)
{
    if (!dev || !dev->backend) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (!enabled) {
        const auto status = svga3_vlkn::svga3_gb_detach_scanout(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    return dev->backend->enableFramebufferImport(enabled);
}

Svga3VlknStatus svga3_vlkn_device_set_scanout_offset(
    Svga3VlknDevice *dev,
    uint32_t scanoutOffset)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (dev->guestMem->getFramebuffer().scanoutOffset != scanoutOffset) {
        auto status = svga3_vlkn::svga3_gb_detach_scanout(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        if (dev->surfaceMgr) {
            status = dev->surfaceMgr->finishPresents(nullptr);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }
    return dev->guestMem->setScanoutOffset(scanoutOffset);
}

Svga3VlknStatus svga3_vlkn_gmr_define(
    Svga3VlknDevice *dev,
    uint32_t gmrId,
    uint32_t numPages)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    return dev->guestMem->defineGMR2(gmrId, numPages);
}

Svga3VlknStatus svga3_vlkn_gmr_remap(
    Svga3VlknDevice *dev,
    uint32_t gmrId,
    uint32_t flags,
    uint32_t offsetPages,
    uint32_t numPages,
    const void *descriptors,
    size_t descriptorBytes)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    size_t consumed = 0;
    return dev->guestMem->remapGMR2(gmrId, flags, offsetPages, numPages, descriptors, descriptorBytes, &consumed);
}

Svga3VlknStatus svga3_vlkn_gmr_register_legacy(
    Svga3VlknDevice *dev,
    uint32_t gmrId,
    uint32_t descriptorPPN)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    return dev->guestMem->registerLegacyGMR(gmrId, descriptorPPN);
}

Svga3VlknStatus svga3_vlkn_gmr_destroy(
    Svga3VlknDevice *dev,
    uint32_t gmrId)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    return dev->guestMem->destroyGMR(gmrId);
}

Svga3VlknStatus svga3_vlkn_guest_read(
    Svga3VlknDevice *dev,
    SVGAGuestPtr ptr,
    void *dstHost,
    size_t size)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    return dev->guestMem->readGuest(ptr, dstHost, size);
}

Svga3VlknStatus svga3_vlkn_guest_write(
    Svga3VlknDevice *dev,
    SVGAGuestPtr ptr,
    const void *srcHost,
    size_t size)
{
    if (!dev || !dev->guestMem) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(dev->mutex);
    if (const auto pending = svga3_vlkn::svga3_gb_finish_uploads(dev); pending != SVGA3_VLKN_SUCCESS) return pending;
    return dev->guestMem->writeGuest(ptr, srcHost, size);
}

} // extern "C"
