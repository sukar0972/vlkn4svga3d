/*
 * SVGA3=VLKN - SVGA3D Surface & Resource Manager
 */

#ifndef ___SVGA3_SURFACE_H___
#define ___SVGA3_SURFACE_H___

#include "svga3_vlkn.h"
#include "vlkn_backend.h"
#include <array>
#include <deque>
#include <functional>
#include <chrono>
#include <algorithm>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>
#include <memory>
#include <mutex>

namespace svga3_vlkn {

/* Security bounds for guest-controlled surface parameters. */
constexpr uint32_t SVGA3_MAX_MIP_LEVELS = 16;      /* 2^16 = 65536 max dimension */
constexpr uint32_t SVGA3_MAX_SURFACE_DIM = 16384;  /* Max width/height/depth */
constexpr size_t SVGA3_MAX_DMA_BYTES = 256 * 1024 * 1024; /* Max single DMA transfer */
constexpr uint32_t SVGA3_MAX_SURFACES = 4096;              /* Max live surfaces */
constexpr uint32_t SVGA3_MAX_RT_VIEWS = 256;               /* Max cached RT views per surface */

class VlknContextManager;

class GuestMemoryManager;
struct FramebufferInfo;

struct SurfaceMipLevel {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    size_t rowPitch;
    size_t slicePitch;
    size_t totalBytes;
};

/* A rectangle of pixels, right and bottom exclusive. Starts out as every pixel. */
struct PixelBounds {
    uint32_t left = 0, top = 0, right = UINT32_MAX, bottom = UINT32_MAX;
    static PixelBounds rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h) {
        const auto cap = [](uint64_t v) { return uint32_t(std::min<uint64_t>(v, UINT32_MAX)); };
        return {cap(x), cap(y), cap(x + w), cap(y + h)};
    }
    bool empty() const { return right <= left || bottom <= top; }
    bool contains(const PixelBounds &o) const {
        return o.empty() || (left <= o.left && top <= o.top && right >= o.right && bottom >= o.bottom);
    }
    PixelBounds intersect(const PixelBounds &o) const {
        return {std::max(left, o.left), std::max(top, o.top), std::min(right, o.right), std::min(bottom, o.bottom)};
    }
    PixelBounds unite(const PixelBounds &o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        return {std::min(left, o.left), std::min(top, o.top), std::max(right, o.right), std::max(bottom, o.bottom)};
    }
};

class VlknSurface {
public:
    VlknSurface(VlknBackend *backend,
                uint32_t sid,
                uint32_t surfaceFlags,
                SVGA3dSurfaceFormat format,
                const SVGA3dSize *sizes,
                uint32_t numSizes,
                uint32_t multisampleCount = 1,
                SVGA3dTextureFilter autogenFilter = SVGA3D_TEX_FILTER_NONE,
                uint32_t arrayLayers = 1);
    ~VlknSurface();

    Svga3VlknStatus allocate();
    void destroy();

    uint32_t sid() const { return m_sid; }
    uint32_t flags() const { return m_flags; }
    void addFlags(uint32_t flags) { m_flags |= flags; }
    SVGA3dSurfaceFormat svgaFormat() const { return m_svgaFormat; }
    VkFormat vkFormat() const { return m_vkFormat; }
    VkImage image() const { return m_image; }
    VkImageView imageView() const { return m_imageView; }
    VkImageView getRenderTargetView(uint32_t mip, uint32_t face, bool srgb = false);
    VkFormat viewFormat(bool srgb) const;
    bool copyCompatibleFormat(const VlknSurface &destination) const;
    VkImageView sampledView(bool srgb);
    bool isScanoutImage() const { return m_scanoutBackup.image != VK_NULL_HANDLE; }
    void attachScanout(const FramebufferInfo &framebuffer);
    Svga3VlknStatus detachScanout();
    VkImageView sampledView(VkImageViewType type, uint32_t baseMip, uint32_t mipCount,
                            uint32_t baseLayer, uint32_t layerCount, bool srgb, bool stencil = false);
    VkImageLayout currentLayout() const {
        if (m_subresourceLayouts.empty()) return m_currentLayout;
        for (auto layout:m_subresourceLayouts) if (layout!=m_subresourceLayouts[0]) return VK_IMAGE_LAYOUT_UNDEFINED;
        return m_subresourceLayouts[0];
    }
    VkImageLayout subresourceLayout(uint32_t mip, uint32_t face) const {
        return m_subresourceLayouts.empty() ? m_currentLayout : m_subresourceLayouts[face*m_mipLevels+mip];
    }
    void setSubresourceLayout(uint32_t mip, uint32_t face, VkImageLayout layout) {
        if (m_subresourceLayouts.empty()) m_subresourceLayouts.resize(m_mipLevels*m_arrayLayers,m_currentLayout);
        m_subresourceLayouts[face*m_mipLevels+mip]=layout;
        if (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) markWritten();
    }
    void transitionLayout(VkCommandBuffer cb, VkImageLayout layout);
    void setLayout(VkImageLayout layout) {
        m_currentLayout = layout;
        m_subresourceLayouts.clear();
        if (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            markWritten();
    }

    /* Pixels that may differ from what the screen shows. A present leaves the
     * image in a read-only layout, so whatever writes it next must record a
     * new layout, and that counts every pixel as written. Only a writer that
     * knows its bounds may narrow this: read unpresented() before recording
     * the write, then call markWritten(earlier, bounds) after it. Writes that
     * can keep the current layout (render passes) must always report. */
    const PixelBounds &unpresented() const { return m_unpresented; }
    void markWritten() { m_unpresented = PixelBounds{}; }
    void markWritten(const PixelBounds &earlier, const PixelBounds &bounds) {
        if (hasOneSubresource()) m_unpresented = earlier.unite(bounds);
        else markWritten();
    }
    bool hasOneSubresource() const {
        return m_image && !m_buffer && m_mipLevels == 1 && m_arrayLayers == 1 && m_multisampleCount == 1 &&
               !isVolumeImage() && !m_isDepthStencil;
    }
    /* The screen now shows this surface, except for `remaining`. */
    void setPresented(uint64_t screenGeneration, const PixelBounds &remaining) {
        m_shownGeneration = screenGeneration;
        m_unpresented = remaining;
    }
    uint64_t shownGeneration() const { return m_shownGeneration; }

    VkBuffer buffer() const { return m_buffer; }
    VkDeviceMemory bufferMemory() const { return m_bufferMemory; }
    void* bufferMapped() const { return m_bufferMapped; }
    size_t bufferSize() const { return m_bufferSize; }
    Svga3VlknStatus ensureBufferSize(size_t requiredSize);
    static constexpr uint32_t streamOutputFlag = 1u << 26;
    bool supportsStreamOutput() const {
        return m_svgaFormat == SVGA3D_BUFFER && (m_flags & streamOutputFlag) &&
               m_backend->hasTransformFeedback();
    }
    uint64_t lastBoundDrawSerial() const { return m_lastBoundDrawSerial; }
    void markBoundForDraw(uint64_t serial) {
        m_lastBoundDrawSerial = serial;
        m_boundRangeEnd = 0;
    }
    void markBoundRangeForDraw(uint64_t serial, size_t offset, size_t size);
    struct IndexBounds {
        uint32_t minimum = UINT32_MAX, maximum = 0;
        bool hasIndices = false;
    };
    Svga3VlknStatus indexBounds(uint32_t offset, uint32_t count, uint32_t elementBytes,
                               bool restart, IndexBounds &bounds);
    void invalidateIndexBounds() { m_indexBounds.count = 0; ++m_indexSummary.generation; }
    struct StreamOutputRange {
        uint32_t first = 0, end = 0, stride = 0;
    };
    const StreamOutputRange &streamOutputRange() const { return m_streamOutputRange; }
    /* A recorded GPU command writes this buffer: CPU readers wait for it. */
    void markGpuBufferWrite(uint64_t serial) {
        m_lastGpuBufferWrite = serial;
        invalidateIndexBounds();
    }
    void markStreamOutputWrite(uint64_t serial, StreamOutputRange range) {
        markBoundForDraw(serial);
        markGpuBufferWrite(serial);
        m_streamOutputRange = range;
    }

    uint32_t width() const { return m_width; }
    uint32_t height() const { return m_height; }
    uint32_t depth() const { return m_depth; }
    bool isVolumeImage() const { return m_depth > 1 || m_volumeImage; }
    bool is1DImage() const { return m_flags & SVGA3D_SURFACE_1D; }
    uint32_t mipLevels() const { return m_mipLevels; }
    uint32_t viewMipLevels() const { return m_viewMipLevels; }
    /* Expand the sampled view to cover `levels` mip levels. Returns false
     * if the wider view could not be created; the previous view is then
     * kept untouched, so callers may safely keep sampling through it. */
    bool ensureViewMipLevels(uint32_t levels);
    Svga3VlknStatus ensureVolumeImage();
    uint32_t arrayLayers() const { return m_arrayLayers; }
    uint32_t multisampleCount() const { return m_multisampleCount; }
    SVGA3dTextureFilter autogenFilter() const { return m_autogenFilter; }
    bool isDepthStencil() const { return m_isDepthStencil; }
    VkImageAspectFlags nativeAspectMask() const {
        if (!m_isDepthStencil) return VK_IMAGE_ASPECT_COLOR_BIT;
        const bool stencil = m_vkFormat == VK_FORMAT_D24_UNORM_S8_UINT ||
            m_vkFormat == VK_FORMAT_D32_SFLOAT_S8_UINT || m_vkFormat == VK_FORMAT_D16_UNORM_S8_UINT;
        return VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    }
    bool isCubeMap() const { return m_isCubeMap; }
    bool isActive() const { return m_active; }
    void setActive(bool active) { m_active = active; }

    const SurfaceMipLevel* getMipInfo(uint32_t mipLevel) const;
    bool usesLinearDma(uint32_t mipLevel, uint32_t x = 0, uint32_t width = 0) const;

    /* Bytes currently charged against the device-wide surface budget for
     * this surface (initial estimate, grown by ensureBufferSize). */
    size_t budgetedBytes() const { return m_budgetedBytes; }

    Svga3VlknStatus dmaUpload(uint32_t mipLevel,
                              const SVGA3dBox *box,
                              const void *guestData,
                              size_t guestStride,
                              bool isLinear, uint32_t face = 0);
    /* Reads bytes [at, at + size) of an upload into `out`. */
    using BufferSource = std::function<Svga3VlknStatus(size_t at, void *out, size_t size)>;
    /* Write [offset, offset + size) of the backing buffer. Earlier recorded
     * commands keep the old bytes; later ones see the new. */
    Svga3VlknStatus uploadBuffer(size_t offset, size_t size, const BufferSource &read);
    /* SURFACE_DMA suffix hints for the next buffer uploads. discard: prior
     * contents may be dropped. unsynchronized: the guest does not overwrite
     * data pending commands read, so no copy-on-write is needed. Either
     * being wrong only affects what the guest itself sees. */
    void setUploadHints(bool discard, bool unsynchronized) {
        m_uploadDiscard = discard; m_uploadUnsynchronized = unsynchronized;
    }
    Svga3VlknStatus dmaUpload(uint32_t mipLevel,
                              const SVGA3dBox *box,
                              const void *guestData,
                              size_t guestStride) {
        return dmaUpload(mipLevel, box, guestData, guestStride, false);
    }

    Svga3VlknStatus dmaDownload(uint32_t mipLevel,
                                const SVGA3dBox *box,
                                void *outGuestData,
                                size_t guestStride,
                                bool isLinear, uint32_t face = 0);
    Svga3VlknStatus dmaDownload(uint32_t mipLevel,
                                const SVGA3dBox *box,
                                void *outGuestData,
                                size_t guestStride) {
        return dmaDownload(mipLevel, box, outGuestData, guestStride, false);
    }

    Svga3VlknStatus dmaDownloadToStaging(uint32_t mipLevel,
                                        const SVGA3dBox *box,
                                        const void **outMappedData,
                                        size_t *outRowPitch,
                                        std::unique_lock<std::mutex> &outLock, uint32_t face = 0);


private:
    bool isPackedDepth() const {
        return m_svgaFormat == SVGA3D_Z_D24S8 || m_svgaFormat == SVGA3D_Z_D24S8_INT || m_svgaFormat == SVGA3D_Z_D24X8 || m_svgaFormat == SVGA3D_Z_DF24 ||
               m_svgaFormat == SVGA3D_R24G8_TYPELESS || m_svgaFormat == SVGA3D_D24_UNORM_S8_UINT ||
               m_svgaFormat == SVGA3D_D32_FLOAT_S8X24_UINT;
    }
    Svga3VlknStatus dmaPackedDepth(bool upload, uint32_t mipLevel, const SVGA3dBox *box,
                                  void *guestData, size_t guestStride, uint32_t face);
    std::vector<uint8_t> m_packedDepthReadback;
    VlknBackend *m_backend;
    uint32_t m_sid;
    uint32_t m_flags;
    SVGA3dSurfaceFormat m_svgaFormat;
    VkFormat m_vkFormat;

    uint32_t m_width;
    uint32_t m_height;
    uint32_t m_depth;
    bool m_volumeImage = false;
    uint32_t m_mipLevels;
    uint32_t m_arrayLayers;
    uint32_t m_multisampleCount;
    SVGA3dTextureFilter m_autogenFilter;
    bool m_isDepthStencil;
    bool m_isCubeMap;
    bool m_active;

    VkImage m_image;
    VkDeviceMemory m_memory;
    VkImageView m_imageView;
    /* Earlier sampled views remain valid for queued draws and cached
     * descriptors. Expansion is monotonic, so this is bounded by mip count. */
    std::vector<VkImageView> m_previousSampledViews;
    uint32_t m_viewMipLevels;
    VkImageLayout m_currentLayout;
    std::vector<VkImageLayout> m_subresourceLayouts;
    PixelBounds m_unpresented;
    uint64_t m_shownGeneration = 0;   /* 0: the screen never showed this surface */

    VkBuffer m_buffer;
    VkDeviceMemory m_bufferMemory;
    void *m_bufferMapped = nullptr;
    bool m_uploadDiscard = false, m_uploadUnsynchronized = false;
    /* A GPU-side write of `data` (kept in the staging buffer) that may not
     * have reached the mapped bytes yet. CPU readers of this buffer must go
     * through readCurrent() or currentBytes(), which apply these. */
    struct BufferPatch { uint64_t serial; size_t offset, size; const uint8_t *data; };
    std::deque<BufferPatch> m_patches;
    void dropCompletedPatches();
    bool overlapsPatch(size_t offset, size_t size) const;
    void readCurrent(size_t offset, void *out, size_t size) const;
    const uint8_t *currentBytes(size_t offset, size_t size, std::vector<uint8_t> &scratch) const;
    bool renameBuffer(size_t begin, size_t end, bool preserve);
    Svga3VlknStatus patchBuffer(size_t offset, size_t size, const BufferSource &read);
    size_t m_bufferSize;
    uint64_t m_lastBoundDrawSerial = 0, m_lastGpuBufferWrite = 0;
    size_t m_boundRangeStart = 0, m_boundRangeEnd = 0;
    StreamOutputRange m_streamOutputRange;


    /* Set when the constructor rejects guest parameters; allocate() then
     * fails closed instead of creating a malformed surface. */
    bool m_allocFailed = false;

    /* Bytes charged against the device aggregate surface budget. */
    size_t m_budgetedBytes = 0;
    size_t estimatedBytes() const;
    VkImageViewType defaultSampledViewType() const;

    struct ScanoutBackup {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };
    ScanoutBackup m_scanoutBackup;

    struct IndexBoundsCache {
        uint32_t offset = 0, count = 0, elementBytes = 0;
        bool restart = false;
        IndexBounds bounds;
    };
    IndexBoundsCache m_indexBounds;
    /* Min/max of each fixed block of indices, filled lazily. Sodium-style
     * renderers draw many index ranges of one shared buffer, so per-draw
     * bounds come from block summaries instead of a full rescan. A block is
     * valid while its generation matches; any buffer write bumps it. */
    struct IndexBlock {
        uint64_t generation = 0;
        uint32_t minimum = UINT32_MAX, maximum = 0;   /* over non-restart values */
        bool hasCut = false, hasOther = false;
    };
    struct IndexSummary {
        uint64_t generation = 1;
        uint32_t elementBytes = 0;
        std::vector<IndexBlock> blocks;
    };
    IndexSummary m_indexSummary;

    std::vector<SurfaceMipLevel> m_mips;
    std::unordered_map<uint64_t, VkImageView> m_rtViews;
    std::map<std::array<uint32_t, 6>, VkImageView> m_sampledViews;
};

class VlknSurfaceManager {
public:
    explicit VlknSurfaceManager(VlknBackend *backend, uint32_t capacity = SVGA3_MAX_SURFACES);
    ~VlknSurfaceManager();

    Svga3VlknStatus defineSurface(uint32_t sid,
                                  uint32_t surfaceFlags,
                                  SVGA3dSurfaceFormat format,
                                  const SVGA3dSize *sizes,
                                  uint32_t numSizes);

    Svga3VlknStatus defineSurfaceV2(uint32_t sid,
                                    uint32_t surfaceFlags,
                                    SVGA3dSurfaceFormat format,
                                    uint32_t multisampleCount,
                                    SVGA3dTextureFilter autogenFilter,
                                    const SVGA3dSize *sizes,
                                    uint32_t numSizes,
                                    uint32_t arrayLayers = 1);

    Svga3VlknStatus destroySurface(uint32_t sid);
    VlknSurface* getSurface(uint32_t sid);
    Svga3VlknStatus ensureVolumeSurface(uint32_t sid);
    bool exists(uint32_t sid) const;
    void clear();
    // Opt-in for FIFO integrations: eligible image transfers remain queued
    // until readback, presentation, a fence or explicit completion.
    void enableImageTransferBatching(bool enabled) { m_batchImageTransfers = enabled; }

    Svga3VlknStatus copy(uint32_t srcSid,
                         uint32_t dstSid,
                         const SVGA3dCopyBox *boxes,
                         uint32_t numBoxes,
                         uint32_t srcMip = 0,
                         uint32_t srcFace = 0,
                         uint32_t dstMip = 0,
                         uint32_t dstFace = 0,
                         bool dxImageCopy = false);

    Svga3VlknStatus stretchBlt(uint32_t srcSid,
                               uint32_t dstSid,
                               const SVGA3dBox &boxSrc,
                               const SVGA3dBox &boxDest,
                               SVGA3dStretchBltMode mode,
                               uint32_t srcMip = 0, uint32_t srcFace = 0,
                               uint32_t dstMip = 0, uint32_t dstFace = 0);

    Svga3VlknStatus surfaceDMA(const SVGA3dGuestImage &guest,
                               const SVGA3dSurfaceImageId &host,
                               SVGA3dTransferType transfer,
                               const SVGA3dCopyBox *boxes,
                               uint32_t numBoxes,
                               GuestMemoryManager *guestMem = nullptr,
                               const void *guestBuffer = nullptr,
                               size_t guestBufferSize = 0);

    Svga3VlknStatus generateMipmaps(uint32_t sid, SVGA3dTextureFilter filter,
                                    uint32_t firstMip = 0, uint32_t mipCount = VK_REMAINING_MIP_LEVELS,
                                    uint32_t firstLayer = 0, uint32_t layerCount = VK_REMAINING_ARRAY_LAYERS,
                                    bool deferCompletion = false);

    Svga3VlknStatus presentScanoutImage(VlknSurface &surface, const FramebufferInfo &framebuffer,
                                        const SVGA3dCopyRect &rect, bool deferSubmit);
    Svga3VlknStatus blitSurfaceToScreen(const SVGA3dSurfaceImageId &srcImage,
                                        const SVGASignedRect &srcRect,
                                        uint32_t destScreenId,
                                        const SVGASignedRect &destRect,
                                        const SVGASignedRect *clipRects,
                                        uint32_t numClipRects,
                                        GuestMemoryManager *guestMem = nullptr);

    Svga3VlknStatus present(uint32_t sid,
                            const SVGA3dCopyRect *rects,
                            uint32_t numRects,
                            GuestMemoryManager *guestMem = nullptr);

    Svga3VlknStatus setSurfaceActive(uint32_t sid, bool active);

    void setContextManager(VlknContextManager *ctxMgr) { m_contextMgr = ctxMgr; }


    size_t count() const;
    uint32_t capacity() const { return m_capacity; }

    /* Direct presents write the framebuffer asynchronously, and the display
     * learns about a region only once its present has finished on the GPU.
     * deliverPresents reports finished ones without blocking. While a later
     * present is still writing the same pixels it holds them back, but only
     * briefly: a guest that always has the next frame queued must not stop
     * the display from updating. finishPresents
     * waits for any in flight that overlap framebuffer bytes [lo, hi) before
     * the CPU touches them, then reports them. */
    void deliverPresents(GuestMemoryManager *guestMem);
    Svga3VlknStatus finishPresents(GuestMemoryManager *guestMem, size_t lo = 0, size_t hi = SIZE_MAX);

    /* Presents copy only the pixels written since the screen last showed the
     * same surface. Everything else that writes the screen, replaces its
     * memory or drops display damage must call this; the next present is then
     * a full copy. */
    void forgetScreenContents() { ++m_screenGeneration; }
    /* Debugging aid: after each partial present, compare the screen with the whole surface. */
    void checkPartialPresents(bool enabled) { m_checkPartialPresents = enabled; }
    uint64_t partialPresentsChecked() const { return m_partialPresentsChecked; }
    uint64_t partialPresentMismatches() const { return m_partialPresentMismatches; }

private:
    bool waitForRetiredMemory();
    /* A GPU access to framebuffer bytes [lo, hi) in flight; when `notify`,
     * `rect` is shown once it completes. */
    struct PendingPresent { uint64_t serial; SVGA3dCopyRect rect; size_t lo, hi; bool notify; };
    void notePendingPresent(size_t lo, size_t hi, const SVGA3dCopyRect &rect, bool notify);
    void notePendingPresent(const FramebufferInfo &fb, const SVGA3dCopyRect &rect);
    std::vector<PendingPresent> m_pendingPresents;
    /* When finished damage was first held back; empty once it is reported. */
    std::optional<std::chrono::steady_clock::time_point> m_presentsHeldSince;
    bool presentDirectly(VlknSurface &surface, uint32_t mip, uint32_t face, GuestMemoryManager &guestMem,
                         SVGA3dCopyRect rect, Svga3VlknStatus &status);
    void checkPartialPresent(VlknSurface &surface, const FramebufferInfo &fb);
    uint64_t m_screenGeneration = 1;
    bool m_checkPartialPresents = false;
    uint64_t m_partialPresentsChecked = 0, m_partialPresentMismatches = 0;
    VlknBackend *m_backend;
    VlknContextManager *m_contextMgr = nullptr;
    bool m_batchImageTransfers = false;
    uint32_t m_capacity;
    // Bounded, reusable CPU metadata; no framebuffer or GPU data is cached.
    std::vector<SVGA3dCopyRect> m_presentationRects;
    std::unordered_map<uint32_t, std::unique_ptr<VlknSurface>> m_surfaces;
    mutable std::mutex m_mutex;
};

/* Format helpers */
size_t svga3_format_bytes_per_pixel(SVGA3dSurfaceFormat format);
bool   svga3_format_has_stencil(SVGA3dSurfaceFormat format);
bool   svga3_format_is_depth_stencil(SVGA3dSurfaceFormat format);
bool   svga3_format_is_compressed(SVGA3dSurfaceFormat format);

bool is_buffer_all_zero(const void *data, uint32_t w, uint32_t h, size_t rowPitch, size_t bpp);
bool is_buffer_all_black_or_zero(const void *data, uint32_t w, uint32_t h, size_t rowPitch, size_t bpp);

} // namespace svga3_vlkn

#endif /* ___SVGA3_SURFACE_H___ */
