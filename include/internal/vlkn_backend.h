/*
 * SVGA3=VLKN - Vulkan Backend Device & Memory Management
 */

#ifndef ___VLKN_BACKEND_H___
#define ___VLKN_BACKEND_H___

#include <algorithm>
#include "svga3_vlkn.h"
#include "vlkn_dispatch.h"
#include "vlkn_resource_budgets.h"
#include <vector>
#include <array>
#include <string>
#include <memory>
#include <mutex>
#include <functional>

namespace svga3_vlkn {

/* Device-level calls are externally serialized. kSubmissionSlots command
 * buffers share one queue; each submission owns a fence and the recording
 * serial it carried. Submissions complete in queue order, so the completed
 * serial advances to the newest signalled submission whenever a new command
 * buffer begins, a slot is reused or the queue drains; retired resources
 * tagged with a serial are freed once it completes. Uploads retain disjoint
 * staging ranges until a full drain rewinds staging. Users of shared
 * rings must track their own per-serial ranges: completion can be partial.
 * The pre-flush hook only ends render passes; it must not call transfer APIs
 * because callers may hold the non-recursive staging mutex. */
struct PerformanceCounters {
    uint64_t presentationCalls = 0;
    uint64_t readbackBytes = 0;
    uint64_t framebufferCopyBytes = 0;
    uint64_t framebufferCopyCalls = 0;
    uint64_t queueSubmissions = 0;
    uint64_t queueWaitNanoseconds = 0;
    uint64_t identicalShaderDefinitions = 0;
    uint64_t dxFramebufferCreations = 0;
    uint64_t dxPipelineCreations = 0;
};

struct GraphicsDrawState {
    VkViewport viewport{};
    VkRect2D scissor{};
    std::array<float, 4> blendConstants{};
    float constantBias = 0, slopeBias = 0, biasClamp = 0;
    std::array<std::array<uint32_t, 2>, 3> stencil{};
};

class VlknBackend {
public:
    VlknBackend();
    ~VlknBackend();

    Svga3VlknStatus init(const Svga3VlknConfig *config);
    void shutdown();
    const char *initializationError() const { return m_initializationError; }
    Svga3VlknStatus waitIdle();
    void enableBoundedWaits() { m_boundedWaits = true; }
    bool usesBoundedWaits() const { return m_boundedWaits; }
    /* Submits recorded work, then stores in *fd a sync_file that signals once
     * everything submitted so far has completed, or -1 when that is already
     * true. The caller owns fd. Without SYNC_FD fence export this drains and
     * returns -1, preserving synchronous semantics. */
    Svga3VlknStatus exportCompletionFd(int *fd, bool combineSubmission);
    bool isDeviceLost() const { return m_deviceLost; }
    uint64_t completedSubmissionSerial() const { return m_completedSubmissionSerial; }
    uint64_t lastSubmittedSerial() const { return m_lastSubmittedSerial; }
    /* Serial of the newest recorded work: the open command buffer if one is
     * recording, else the last submission. */
    uint64_t newestWorkSerial() const { return m_cmdBufferRecording ? m_recordingSerial : m_lastSubmittedSerial; }
    /* Non-blocking: has the submission with this serial (and all before it)
     * finished on the GPU? */
    /* Wait for that submission only. The serial must have been submitted. */
    Svga3VlknStatus waitSubmission(uint64_t serial);
    /* The same with a deadline that is not an error to miss. */
    bool submissionCompletesWithin(uint64_t serial, uint64_t timeoutNs);
    bool submissionComplete(uint64_t serial) { pollCompletedSubmissions(); return m_completedSubmissionSerial >= serial; }

    /* Memory allocation helpers */
    /* Returns the memory type index, or -1 if no type in typeFilter has all
     * requested properties. Never falls back to a type lacking the properties. */
    int findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties,
                       VkMemoryPropertyFlags preferredProperties = 0);
    Svga3VlknStatus allocateMemory(VkDeviceSize size, uint32_t memoryTypeIndex, VkDeviceMemory *outMemory);
    void freeMemory(VkDeviceMemory memory);

    /* Buffer creation helpers */
    Svga3VlknStatus createBuffer(VkDeviceSize size,
                                 VkBufferUsageFlags usage,
                                 VkMemoryPropertyFlags properties,
                                 VkBuffer *outBuffer,
                                 VkDeviceMemory *outMemory,
                                 VkMemoryPropertyFlags preferredProperties = 0);
    void destroyBuffer(VkBuffer buffer, VkDeviceMemory memory);

    /* Staging buffer operations */
    Svga3VlknStatus uploadToBuffer(VkBuffer dstBuffer, VkDeviceSize dstOffset, const void *srcData, VkDeviceSize size);
    Svga3VlknStatus downloadFromBuffer(void *dstData, VkBuffer srcBuffer, VkDeviceSize srcOffset, VkDeviceSize size);
    void recordHostReadBarrier(VkCommandBuffer commands, VkBuffer buffer,
                               VkDeviceSize offset, VkDeviceSize size);
    // Optional coherent import of the registered framebuffer. Every use is
    // completed before returning to its owner; registration changes release it.
    VkBuffer importFramebuffer(void *pointer, size_t size, size_t requiredSize = 0);
    bool importScanoutImage(void *pointer, size_t size, uint32_t width, uint32_t height, uint32_t pitch,
                            VkImage &image, VkDeviceMemory &memory);
    void releaseScanoutImage();
    // Only platform-owned allocations valid through process exit may opt in:
    // the device-loss policy retains GPU allocations when completion is unknown.
    Svga3VlknStatus enableFramebufferImport(bool enabled);
    bool hasGeometryShaders() const {
        return m_features.geometryShader && m_features.shaderClipDistance && m_features.shaderCullDistance;
    }
    VkPhysicalDeviceTransformFeedbackPropertiesEXT transformFeedbackProperties{};
    PFN_vkCmdPushDescriptorSetKHR pushGraphicsDescriptors = nullptr;
    uint32_t maxPushDescriptors = 0;
    PFN_vkCmdBindTransformFeedbackBuffersEXT bindTransformFeedbackBuffers = nullptr;
    PFN_vkCmdBeginTransformFeedbackEXT beginTransformFeedback = nullptr;
    PFN_vkCmdEndTransformFeedbackEXT endTransformFeedback = nullptr;
    bool hasTransformFeedback() const {
        return bindTransformFeedbackBuffers && beginTransformFeedback && endTransformFeedback;
    }
    VkDeviceSize framebufferImportAlignment() const { return m_allowFramebufferImport ? m_hostImportAlignment : 0; }
    Svga3VlknStatus releaseFramebufferImport();

    // Opt-in measurements; callers serialize access through the device lock.
    PerformanceCounters *performanceCounters() { return m_measurePerformance ? &m_performanceCounters : nullptr; }
    void enablePerformanceCounters(bool enabled) { m_measurePerformance = enabled; }
    void resetPerformanceCounters() { m_performanceCounters = {}; }

    /* Command buffer management */
    VkCommandBuffer getActiveCommandBuffer();
    void bindGraphicsPipeline(VkCommandBuffer commands, VkPipeline pipeline, bool preserveDynamicState = true);
    void setGraphicsDrawState(VkCommandBuffer commands, const GraphicsDrawState &state);
    // Submit without draining. At most three command buffers are in flight.
    Svga3VlknStatus submitCommandBuffer(VkSemaphore completionSignal = VK_NULL_HANDLE);
    Svga3VlknStatus flushCommandBuffer();
    bool cmdBufferRecording() const { return m_cmdBufferRecording; }
    uint64_t recordingSerial() const { return m_recordingSerial; }
    void retireBuffer(VkBuffer buffer, VkDeviceMemory memory, void *mapped, uint64_t serial, size_t budgetBytes);
    void cleanupRetiredBuffers(bool forceAll = false);
    /* budgetBytes is charged until the retired allocation is destroyed. */
    void retireImage(VkImage image, VkDeviceMemory memory, std::vector<VkImageView> views,
                     size_t budgetBytes = 0);
    /* Frees retirements whose work has completed; true if any were freed. */
    bool reclaimRetired();
    /* Destroyed images or buffers whose memory the GPU may still use. */
    bool hasRetiredMemory();
    void cleanupRetiredImages();
    /* Destroyed once the command buffer currently being recorded (or, when
     * none is, the last submitted one) completes; at once if that has. */
    void retireFramebuffer(VkFramebuffer framebuffer);
    Svga3VlknStatus prepareDxDraw();
    /* Views are in attachment slot order, with depth last. They determine the formats
     * of a compatible render pass, so pipelines with other passes share the result. */
    VkFramebuffer getDxFramebuffer(const VkFramebufferCreateInfo &info, const std::array<VkImageView, 9> &views);
    void invalidateDxFramebufferViews(const std::vector<VkImageView> &views);
    void retireCachedPipeline(VkPipeline pipeline, VkPipelineLayout layout,
                              VkRenderPass renderPass, uint64_t serial, VkDescriptorSetLayout pushLayout);
    void retireDxSampler(VkSampler sampler, uint64_t serial);
    void retireDrawPipeline(VkPipeline pipeline, VkPipelineLayout layout,
                            VkRenderPass renderPass, VkFramebuffer framebuffer, VkDescriptorSet set,
                            VkDescriptorSetLayout pushLayout = VK_NULL_HANDLE);
    void retireDescriptorSets(std::vector<VkDescriptorSet> sets);
    /* Serial of the command buffer the next recorded command will join. */
    uint64_t nextCommandSerial() const { return m_cmdBufferRecording ? m_recordingSerial : m_recordingSerial + 1; }

    /* Render pass execution with state tracking and safety guard */
    bool isRenderPassActive() const { return m_renderPassActive; }
    void cmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *pBegin, VkSubpassContents contents);
    void cmdEndRenderPass(VkCommandBuffer cb);
    /* Close any open pass, through its owner, so a transfer can be recorded. */
    void endActiveRenderPass() {
        if (m_renderPassActive && m_preFlushHook) m_preFlushHook();
        if (m_renderPassActive) cmdEndRenderPass(m_cmdBuffer);
    }

    /* Active query tracking on the currently recording command buffer */
    VkQueryPool activeQueryPool() const { return m_activeQueryPool; }
    uint32_t activeQuerySlot() const { return m_activeQuerySlot; }
    uint64_t activeQueryAccumulated() const { return m_activeQueryAccumulated; }
    bool activeQueryFailed() const { return m_activeQueryFailed; }
    void setActiveQuery(VkQueryPool pool, uint32_t slot) {
        m_activeQueryPool = pool;
        m_activeQuerySlot = slot;
        m_activeQueryAccumulated = 0;
        m_activeQueryFailed = false;
    }
    void clearActiveQuery(VkQueryPool pool) {
        if (m_activeQueryPool == pool) {
            m_activeQueryPool = VK_NULL_HANDLE;
            m_activeQuerySlot = 0;
            m_activeQueryAccumulated = 0;
            m_activeQueryFailed = false;
        }
    }

    /* Accessors */
    VlknDispatchTable& dispatch() { return m_dispatch; }
    VkInstance instance() const { return m_instance; }
    VkPhysicalDevice physicalDevice() const { return m_physicalDevice; }
    VkDevice device() const { return m_device; }
    VkQueue queue() const { return m_queue; }
    bool enableSubmissionFenceWait(uint32_t spinMicroseconds);
    uint32_t queueFamilyIndex() const { return m_queueFamilyIndex; }
    uint32_t timestampValidBits() const { return m_timestampValidBits; }
    const VkPhysicalDeviceProperties& properties() const { return m_props; }
    /* Largest point the device rasterizes; 1 without the largePoints feature. */
    float maxPointSize() const {
        return m_features.largePoints ? std::max(1.0f, m_props.limits.pointSizeRange[1]) : 1.0f;
    }
    /* Smallest valid point; always positive. A reported minimum of zero
     * keeps fractional sizes, floored at one granularity step. */
    float minPointSize() const {
        if (!m_features.largePoints) return 1.0f;
        float low = m_props.limits.pointSizeRange[0];
        if (!(low > 0.0f)) {
            const float step = m_props.limits.pointSizeGranularity;
            low = step > 0.0f ? step : 0.125f;
        }
        return std::min(low, maxPointSize());
    }
    const VkPhysicalDeviceFeatures& features() const { return m_features; }
    bool shaderDrawParameters() const { return m_shaderDrawParameters; }
    bool provokingVertexLast() const { return m_provokingVertexLast; }
    bool bresenhamLines() const { return m_bresenhamLines; }
    bool customBorderColors() const { return m_customBorderColors; }
    bool imageFormatList() const { return m_imageFormatList; }
    // Largest per-instance vertex step; 1 without the divisor extension.
    uint32_t maxInstanceDivisor() const { return m_maxInstanceDivisor; }
    // Mirror-once addressing; devices without it clamp to the edge.
    VkSamplerAddressMode mirrorOnceAddressMode() const {
        return m_mirrorClampToEdge ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
    const VkPhysicalDeviceMemoryProperties& memoryProperties() const { return m_memProps; }
    VkDescriptorPool descriptorPool() const { return m_descriptorPool; }

    /* Validation & Driver Info */
    uint32_t validationErrors() const { return m_validationErrors; }
    uint32_t validationWarnings() const { return m_validationWarnings; }
    const std::vector<std::string>& validationMessages() const { return m_validationMessages; }
    void addValidationMessage(bool isError, const std::string &msg);

    const char* driverName() const { return m_props.deviceName; }
    uint32_t apiVersion() const { return m_props.apiVersion; }
    uint32_t driverVersion() const { return m_props.driverVersion; }
    uint32_t vendorId() const { return m_props.vendorID; }
    uint32_t deviceId() const { return m_props.deviceID; }
    bool isSoftware() const { return m_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU; }

    /* Device-wide aggregate resource budgets (guest-exhaustion guard).
     * Shared by the surface and context managers; see
     * vlkn_resource_budgets.h. */
    VlknResourceBudgets& resourceBudgets() { return m_budgets; }
    const VlknResourceBudgets& resourceBudgets() const { return m_budgets; }

    /* Default / shared RenderPass for color + depth/stencil */
    VkRenderPass getOrCreateRenderPass(VkFormat colorFormat, VkFormat depthFormat);
    VkRenderPass getOrCreateRenderPass(const std::array<VkFormat, 4> &colorFormats, VkFormat depthFormat,
                                     uint32_t clearFlags = 0);

    /* Staging Buffer Accessors */
    VkBuffer stagingBuffer() const { return m_stagingBuffer; }
    void* stagingMapped() const { return m_stagingMapped; }
    size_t stagingSize() const { return m_stagingSize; }
    std::mutex& stagingMutex() { return m_stagingMutex; }

    /* Staging bump allocator. The caller must hold stagingMutex(). Returns
     * the byte offset of a `size`-byte range, or kStagingAllocFailed when the
     * range does not fit in the remaining space. On failure the caller must
     * flushCommandBuffer() (which retires all pending ranges and resets the
     * bump) and retry once; if it still fails the transfer is larger than the
     * staging buffer and needs a temporary buffer. Returned offsets satisfy
     * optimalBufferCopyOffsetAlignment, so they are valid for both
     * vkCmdCopyBuffer and vkCmdCopyBufferToImage/vkCmdCopyImageToBuffer. */
    static constexpr VkDeviceSize kStagingAllocFailed = ~VkDeviceSize(0);
    VkDeviceSize stagingAlloc(VkDeviceSize size);
    void* stagingMappedAt(VkDeviceSize offset) {
        return static_cast<uint8_t*>(m_stagingMapped) + offset;
    }

    /* Fallback Buffer Accessors (always-valid dummy buffer for missing vertex/index inputs) */
    VkBuffer fallbackBuffer() const { return m_fallbackBuffer; }
    size_t fallbackSize() const { return m_fallbackSize; }
    /* Whether the CPU can read vertex/index/constant buffers at full speed. */
    bool hasCachedBufferMemory() const { return m_cachedBufferMemory; }
    /* Whether a queued buffer of this size should move to a new allocation
     * rather than be patched on the GPU. Allocation is cheap on integrated
     * GPUs, so patching small buffers gains little there. It also sped up the
     * guest's X server enough to flood the GPU with full-screen copies, which
     * lowered frame rates and stalled the display. */
    bool prefersBufferRename(size_t size) const {
        return m_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && size <= 512 * 1024;
    }

    /* Pre-flush hook (e.g. to end any active render passes before ending command buffer) */
    void setPreFlushHook(std::function<void()> hook) { m_preFlushHook = std::move(hook); }

private:
    bool m_deviceLost = false;
    bool m_boundedWaits = false;
    void observeDeviceResult(VkResult result);
    const char *m_initializationError = "Vulkan initialization failed";
    bool m_measurePerformance = false;
    PerformanceCounters m_performanceCounters{};
    Svga3VlknStatus initInstance(const Svga3VlknConfig *config);
    Svga3VlknStatus selectPhysicalDevice(const Svga3VlknConfig *config);
    Svga3VlknStatus initDevice(const Svga3VlknConfig *config);
    Svga3VlknStatus initStagingBuffer(size_t size);
    Svga3VlknStatus initFallbackBuffer(size_t size);

    VlknDispatchTable m_dispatch;
    VkInstance m_instance;
    VkPhysicalDevice m_physicalDevice;
    VkDevice m_device;
    VkQueue m_queue;
    uint32_t m_queueFamilyIndex;
    uint32_t m_timestampValidBits = 0;

    VkPhysicalDeviceProperties m_props;
    VkPhysicalDeviceFeatures m_features;
    bool m_shaderDrawParameters = false;
    bool m_provokingVertexLast = false;
    bool m_bresenhamLines = false;
    bool m_customBorderColors = false;
    bool m_imageFormatList = false;
    bool m_mirrorClampToEdge = false;
    uint32_t m_maxInstanceDivisor = 1;
    VkDeviceSize m_hostImportAlignment = 0;
    bool m_allowFramebufferImport = false;
    const void *m_scanoutImagePointer = nullptr;
    uint64_t m_scanoutImageSerial = 0;
    bool scanoutImageInUse();
    VkResult importHostMemory(void *pointer, size_t size, const VkMemoryRequirements &requirements,
                              VkDeviceMemory &memory);
    PFN_vkGetMemoryHostPointerPropertiesEXT m_getHostPointerProperties = nullptr;
    VkBuffer m_framebufferBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_framebufferMemory = VK_NULL_HANDLE;
    void *m_framebufferPointer = nullptr;
    size_t m_framebufferSize = 0;
    VkPhysicalDeviceMemoryProperties m_memProps;

    static constexpr uint32_t kSubmissionSlots = 16;
    struct SubmissionSlot {
        VkCommandBuffer commands = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool pending = false;
        bool needsReset = false;
        uint64_t serial = 0;
    };
    std::array<SubmissionSlot, kSubmissionSlots> m_submissions{};
    uint32_t m_currentSlot = 0;
    uint64_t m_lastSubmittedSerial = 0;
    Svga3VlknStatus prepareSubmissionSlot();
    void pollCompletedSubmissions();
    void advanceCompletedSerial(uint64_t serial);
    PFN_vkGetFenceStatus m_getFenceStatus = nullptr;
    Svga3VlknStatus drainSubmissions();
    const SubmissionSlot *pendingSubmission(uint64_t serial) const;
    VkResult waitForSubmission(VkFence fence);
    VkCommandPool m_cmdPool;
    VkCommandBuffer m_cmdBuffer;
    // Marker for waitIdle. Reused: NVIDIA needs about 0.5 ms to create and
    // destroy a fence.
    VkFence m_idleFence = VK_NULL_HANDLE;
    // Exportable fence signalled by an empty submission after earlier work.
    VkFence m_completionFence = VK_NULL_HANDLE;
    PFN_vkGetFenceFdKHR m_getFenceFd = nullptr;
    VkSemaphore m_completionSemaphore = VK_NULL_HANDLE;
    PFN_vkGetSemaphoreFdKHR m_getSemaphoreFd = nullptr;
    PFN_vkDestroySemaphore m_destroySemaphore = nullptr;
    PFN_vkResetFences m_resetSubmissionFence = nullptr;
    PFN_vkGetFenceStatus m_submissionFenceStatus = nullptr;
    PFN_vkWaitForFences m_waitSubmissionFence = nullptr;
    uint32_t m_fenceSpinMicroseconds = 0;
    bool m_cmdBufferRecording;
    bool m_renderPassActive;
    VkQueryPool m_activeQueryPool = VK_NULL_HANDLE;
    uint32_t m_activeQuerySlot = 0;
    uint64_t m_activeQueryAccumulated = 0;
    bool m_activeQueryFailed = false;
    VkPipeline m_boundGraphicsPipeline = VK_NULL_HANDLE;
    bool m_graphicsDrawStateValid = false;
    GraphicsDrawState m_graphicsDrawState{};
    uint64_t m_completedSubmissionSerial;
    uint64_t m_recordingSerial;

    struct RetiredBuffer {
        VkBuffer buffer;
        VkDeviceMemory memory;
        void *mapped;
        uint64_t serial;
        size_t budgetBytes;
    };
    std::vector<RetiredBuffer> m_retiredBuffers;
    struct RetiredImage {
        VkImage image;
        VkDeviceMemory memory;
        std::vector<VkImageView> views;
        uint64_t serial;
        size_t budgetBytes;
    };
    std::vector<RetiredImage> m_retiredImages;
    struct RetiredObjects {
        VkFramebuffer framebuffer;
        std::vector<VkDescriptorSet> sets;
        uint64_t serial;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout pushLayout = VK_NULL_HANDLE;
    };
    std::vector<RetiredObjects> m_retiredObjects;
    uint32_t m_recordedDxDraws = 0;
    void cleanupRetiredObjects(bool forceAll);

    VkDescriptorPool m_descriptorPool;

    /* Validation */
    VkDebugUtilsMessengerEXT m_debugMessenger;
    uint32_t m_validationErrors;
    uint32_t m_validationWarnings;
    std::vector<std::string> m_validationMessages;
    std::mutex m_validationMutex;

    std::function<void()> m_preFlushHook;

    /* Staging buffer */
    VkBuffer m_stagingBuffer;
    VkDeviceMemory m_stagingMemory;
    void *m_stagingMapped;
    size_t m_stagingSize;
    std::mutex m_stagingMutex;
    /* Bump offset into the staging buffer. Only touched while holding
     * m_stagingMutex. Reset to 0 whenever flushCommandBuffer() establishes
     * device idle, which retires all recorded staging ranges. */
    VkDeviceSize m_stagingBump;

    /* Fallback buffer */
    VkBuffer m_fallbackBuffer;
    VkDeviceMemory m_fallbackMemory;
    size_t m_fallbackSize;
    bool m_cachedBufferMemory = false;

    /* Default RenderPass cache */
    struct RenderPassEntry {
        std::array<VkFormat, 4> colorFormats;
        VkFormat depthFormat;
        VkRenderPass renderPass;
        uint32_t clearFlags;
    };
    std::vector<RenderPassEntry> m_renderPasses;
    struct DxFramebuffer {
        std::array<VkImageView, 9> views;
        uint32_t width, height;
        VkFramebuffer handle;
    };
    std::vector<DxFramebuffer> m_dxFramebuffers;
    std::mutex m_mutex;

    /* Aggregate device resource budgets (see vlkn_resource_budgets.h). */
    VlknResourceBudgets m_budgets;
};

} // namespace svga3_vlkn

#endif /* ___VLKN_BACKEND_H___ */
