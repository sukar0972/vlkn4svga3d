/*
 * SVGA3=VLKN - Vulkan Backend Device & Memory Management Implementation
 */

#include "vlkn_backend.h"
#include <algorithm>
#include <iterator>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <iostream>

extern "C" void log_msg(const char *fmt, ...);

namespace svga3_vlkn {

static VKAPI_ATTR VkBool32 VKAPI_CALL vlkn_debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
    void* pUserData)
{
    (void)type;
    VlknBackend *backend = static_cast<VlknBackend*>(pUserData);
    bool isError = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    std::string msg = (pCallbackData && pCallbackData->pMessage) ? pCallbackData->pMessage : "Unknown validation message";
    if (backend) {
        backend->addValidationMessage(isError, msg);
    }
    log_msg("[Vulkan Validation %s] %s\n", isError ? "ERROR" : "WARN", msg.c_str());
    return VK_FALSE;
}

VlknBackend::VlknBackend()
    : m_instance(VK_NULL_HANDLE)
    , m_physicalDevice(VK_NULL_HANDLE)
    , m_device(VK_NULL_HANDLE)
    , m_queue(VK_NULL_HANDLE)
    , m_queueFamilyIndex(0)
    , m_cmdPool(VK_NULL_HANDLE)
    , m_cmdBuffer(VK_NULL_HANDLE)
    , m_cmdBufferRecording(false)
    , m_renderPassActive(false)
    , m_completedSubmissionSerial(0)
    , m_recordingSerial(0)
    , m_descriptorPool(VK_NULL_HANDLE)
    , m_debugMessenger(VK_NULL_HANDLE)
    , m_validationErrors(0)
    , m_validationWarnings(0)
    , m_stagingBuffer(VK_NULL_HANDLE)
    , m_stagingMemory(VK_NULL_HANDLE)
    , m_stagingMapped(nullptr)
    , m_stagingSize(0)
    , m_stagingBump(0)
    , m_fallbackBuffer(VK_NULL_HANDLE)
    , m_fallbackMemory(VK_NULL_HANDLE)
    , m_fallbackSize(0)
{
    m_measurePerformance = std::getenv("SVGA3_VLKN_PERF_COUNTERS") != nullptr;
    memset(&m_dispatch, 0, sizeof(m_dispatch));
    memset(&m_props, 0, sizeof(m_props));
    memset(&m_features, 0, sizeof(m_features));
    memset(&m_memProps, 0, sizeof(m_memProps));
}

VlknBackend::~VlknBackend() {
    shutdown();
}

void VlknBackend::addValidationMessage(bool isError, const std::string &msg) {
    std::lock_guard<std::mutex> lock(m_validationMutex);
    if (isError) {
        m_validationErrors++;
    } else {
        m_validationWarnings++;
    }
    m_validationMessages.push_back(msg);
}

Svga3VlknStatus VlknBackend::init(const Svga3VlknConfig *config) {
    bool forceMock = config ? config->forceMockBackend : false;
    m_initializationError = "Vulkan loader or required entry points unavailable";
    if (!vlkn_dispatch_init(&m_dispatch, forceMock)) {
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    m_initializationError = "Vulkan instance or requested validation layer unavailable";
    Svga3VlknStatus st = initInstance(config);
    if (st != SVGA3_VLKN_SUCCESS) {
        /* NO fallback to mock when real Vulkan is requested! */
        return st;
    }

    m_initializationError = "No suitable Vulkan graphics device available";
    st = selectPhysicalDevice(config);
    if (st != SVGA3_VLKN_SUCCESS) return st;

    m_initializationError = "Vulkan device, command pool or descriptor pool creation failed";
    st = initDevice(config);
    if (st != SVGA3_VLKN_SUCCESS) return st;

    size_t stagingSize = (config && config->stagingBufferSize > 0) ? config->stagingBufferSize : (64 * 1024 * 1024);
    m_initializationError = "Staging buffer allocation or mapping failed";
    st = initStagingBuffer(stagingSize);
    if (st != SVGA3_VLKN_SUCCESS) return st;

    m_initializationError = "Fallback buffer allocation or mapping failed";
    st = initFallbackBuffer(1024 * 1024); /* 1MB static fallback vertex/index buffer */
    if (st != SVGA3_VLKN_SUCCESS) return st;

    return SVGA3_VLKN_SUCCESS;
}

void VlknBackend::shutdown() {
    m_budgets.setSurfaceReclaimer(nullptr);
    if (waitIdle() != SVGA3_VLKN_SUCCESS) {
        // Completion is unknown: retain allocations until a later reset or process exit.
        log_msg("[libqemu_svga3d] Retaining Vulkan resources after failed shutdown idle\n");
        return;
    }
    cleanupRetiredImages();
    if (m_device && m_measurePerformance) {
        const auto &c = m_performanceCounters;
        log_msg("[libqemu_svga3d] Performance totals: presents=%llu readback_bytes=%llu copy_bytes=%llu copy_calls=%llu submissions=%llu queue_wait_ns=%llu identical_shaders=%llu dx_pipelines=%llu dx_framebuffers=%llu\n",
                (unsigned long long)c.presentationCalls, (unsigned long long)c.readbackBytes,
                (unsigned long long)c.framebufferCopyBytes, (unsigned long long)c.framebufferCopyCalls,
                (unsigned long long)c.queueSubmissions, (unsigned long long)c.queueWaitNanoseconds,
                (unsigned long long)c.identicalShaderDefinitions,
                (unsigned long long)c.dxPipelineCreations, (unsigned long long)c.dxFramebufferCreations);
    }
    cleanupRetiredBuffers(true);
    cleanupRetiredObjects(true);
    for (const auto &framebuffer : m_dxFramebuffers)
        m_dispatch.vkDestroyFramebuffer(m_device, framebuffer.handle, nullptr);
    m_dxFramebuffers.clear();
    releaseFramebufferImport();

    for (auto &rp : m_renderPasses) {
        if (rp.renderPass) {
            m_dispatch.vkDestroyRenderPass(m_device, rp.renderPass, nullptr);
        }
    }
    m_renderPasses.clear();

    if (m_descriptorPool && m_device) {
        m_dispatch.vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
        m_descriptorPool = VK_NULL_HANDLE;
    }

    if (m_stagingMapped && m_stagingMemory) {
        m_dispatch.vkUnmapMemory(m_device, m_stagingMemory);
        m_stagingMapped = nullptr;
    }
    if (m_stagingBuffer) {
        m_dispatch.vkDestroyBuffer(m_device, m_stagingBuffer, nullptr);
        m_stagingBuffer = VK_NULL_HANDLE;
    }
    if (m_stagingMemory) {
        m_dispatch.vkFreeMemory(m_device, m_stagingMemory, nullptr);
        m_stagingMemory = VK_NULL_HANDLE;
    }

    if (m_fallbackBuffer) {
        m_dispatch.vkDestroyBuffer(m_device, m_fallbackBuffer, nullptr);
        m_fallbackBuffer = VK_NULL_HANDLE;
    }
    if (m_fallbackMemory) {
        m_dispatch.vkFreeMemory(m_device, m_fallbackMemory, nullptr);
        m_fallbackMemory = VK_NULL_HANDLE;
    }
    m_fallbackSize = 0;

    if (m_idleFence) m_dispatch.vkDestroyFence(m_device, m_idleFence, nullptr);
    m_idleFence = VK_NULL_HANDLE;
    if (m_completionFence) m_dispatch.vkDestroyFence(m_device, m_completionFence, nullptr);
    m_completionFence = VK_NULL_HANDLE;
    m_getFenceFd = nullptr;
    if (m_completionSemaphore) m_destroySemaphore(m_device, m_completionSemaphore, nullptr);
    m_completionSemaphore = VK_NULL_HANDLE;
    m_getSemaphoreFd = nullptr;
    for (auto &slot : m_submissions) {
        if (slot.fence) m_dispatch.vkDestroyFence(m_device, slot.fence, nullptr);
        slot.fence = VK_NULL_HANDLE;
    }
    if (m_cmdPool) {
        m_dispatch.vkDestroyCommandPool(m_device, m_cmdPool, nullptr);
        m_cmdPool = VK_NULL_HANDLE;
        m_cmdBuffer = VK_NULL_HANDLE;
        m_cmdBufferRecording = false;
    }

    if (m_device) {
        m_dispatch.vkDestroyDevice(m_device, nullptr);
        m_device = VK_NULL_HANDLE;
    }

    if (m_debugMessenger && m_instance && m_dispatch.vkDestroyDebugUtilsMessengerEXT) {
        m_dispatch.vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugMessenger, nullptr);
        m_debugMessenger = VK_NULL_HANDLE;
    }

    if (m_instance) {
        m_dispatch.vkDestroyInstance(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }

    vlkn_dispatch_cleanup(&m_dispatch);
}

void VlknBackend::observeDeviceResult(VkResult result) {
    if (result == VK_ERROR_DEVICE_LOST && !m_deviceLost) {
        m_deviceLost = true;
        m_cmdBufferRecording = false;
        m_renderPassActive = false;
        m_activeQueryPool = VK_NULL_HANDLE;
        m_activeQuerySlot = 0;
        m_activeQueryAccumulated = 0;
        m_activeQueryFailed = false;
        log_msg("[libqemu_svga3d] Vulkan device lost; disabling 3D until device recreation\n");
    }
}

Svga3VlknStatus VlknBackend::waitIdle() {
    if (m_deviceLost) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (!m_device) return SVGA3_VLKN_SUCCESS;
    if (!m_dispatch.vkDeviceWaitIdle) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    Svga3VlknStatus status = submitCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;
    VkResult result;
    if (m_boundedWaits) {
        // The marker covers command buffers and any pending empty export
        // submissions. vkDeviceWaitIdle has no deadline.
        if (m_idleFence) {
            result = m_dispatch.vkResetFences(m_device, 1, &m_idleFence);
        } else {
            VkFenceCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            result = m_dispatch.vkCreateFence(m_device, &info, nullptr, &m_idleFence);
        }
        if (result == VK_SUCCESS)
            result = m_dispatch.vkQueueSubmit(m_queue, 0, nullptr, m_idleFence);
        if (result == VK_SUCCESS) {
            result = waitForSubmission(m_idleFence);
            // The marker may still be in flight after a failed wait. Losing
            // the device keeps it from ever being reset or submitted again.
            if (result != VK_SUCCESS) observeDeviceResult(VK_ERROR_DEVICE_LOST);
        }
    } else {
        result = m_dispatch.vkDeviceWaitIdle(m_device);
    }
    observeDeviceResult(result);
    if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    for (auto &slot : m_submissions) slot.pending = false;
    m_completedSubmissionSerial = m_lastSubmittedSerial;
    m_stagingBump = 0;
    cleanupRetiredBuffers(false);
    cleanupRetiredImages();
    cleanupRetiredObjects(false);
    return SVGA3_VLKN_SUCCESS;
}

void VlknBackend::advanceCompletedSerial(uint64_t serial) {
    if (serial <= m_completedSubmissionSerial) return;
    m_completedSubmissionSerial = serial;
    // Queue order: every submission up to this serial has finished too.
    for (auto &slot : m_submissions)
        if (slot.pending && slot.serial <= serial) slot.pending = false;
    cleanupRetiredBuffers(false);
    cleanupRetiredImages();
    cleanupRetiredObjects(false);
}

/* Called before a command buffer begins. Staging is not rewound here:
 * callers allocate staging before starting the command buffer that copies
 * from it, so those ranges are live although nothing has been submitted. */
void VlknBackend::pollCompletedSubmissions() {
    if (m_getFenceStatus) {
        // Newest signalled submission wins; older ones are implied by order.
        uint64_t newest = 0;
        for (auto &slot : m_submissions) {
            if (!slot.pending || slot.serial <= newest) continue;
            VkResult result = m_getFenceStatus(m_device, slot.fence);
            if (result == VK_SUCCESS) newest = slot.serial;
            else if (result != VK_NOT_READY) observeDeviceResult(result);
        }
        advanceCompletedSerial(newest);
    }
    bool pending = false;
    for (const auto &slot : m_submissions) pending |= slot.pending;
    if (!pending) advanceCompletedSerial(m_lastSubmittedSerial);
}

/* Recorded commands may reference these objects; when nothing is being
 * recorded, the newest such command is the last submitted one, which is
 * m_recordingSerial. Already-completed retirements are freed at once. */
void VlknBackend::retireFramebuffer(VkFramebuffer framebuffer) {
    if (framebuffer == VK_NULL_HANDLE) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_retiredObjects.push_back({framebuffer, {}, m_recordingSerial});
    }
    if (m_recordingSerial <= m_completedSubmissionSerial) cleanupRetiredObjects(false);
}

Svga3VlknStatus VlknBackend::prepareDxDraw()
{
    // Bound transient pipelines retained by a single command buffer. The
    // submission ring in turn bounds the number of batches in flight.
    constexpr uint32_t maxDrawsPerBatch = 64;
    if (m_cmdBufferRecording && m_recordedDxDraws >= maxDrawsPerBatch)
        return submitCommandBuffer();
    return SVGA3_VLKN_SUCCESS;
}

VkFramebuffer VlknBackend::getDxFramebuffer(const VkFramebufferCreateInfo &info,
                                            const std::array<VkImageView, 9> &views)
{
    auto found = std::find_if(m_dxFramebuffers.begin(), m_dxFramebuffers.end(), [&](const auto &entry) {
        return entry.views == views && entry.width == info.width && entry.height == info.height;
    });
    if (found != m_dxFramebuffers.end()) {
        const auto handle = found->handle;
        std::rotate(found, std::next(found), m_dxFramebuffers.end());
        return handle;
    }
    constexpr size_t maxFramebuffers = 32;
    m_dxFramebuffers.reserve(maxFramebuffers);
    VkFramebuffer handle = VK_NULL_HANDLE;
    if (m_dispatch.vkCreateFramebuffer(m_device, &info, nullptr, &handle) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (m_dxFramebuffers.size() == maxFramebuffers) {
        retireFramebuffer(m_dxFramebuffers.front().handle);
        m_dxFramebuffers.erase(m_dxFramebuffers.begin());
    }
    m_dxFramebuffers.push_back({views, info.width, info.height, handle});
    if (m_measurePerformance) ++m_performanceCounters.dxFramebufferCreations;
    return handle;
}

void VlknBackend::invalidateDxFramebufferViews(const std::vector<VkImageView> &views)
{
    auto first = std::remove_if(m_dxFramebuffers.begin(), m_dxFramebuffers.end(), [&](const auto &entry) {
        for (const auto view : views) {
            if (view && std::find(entry.views.begin(), entry.views.end(), view) != entry.views.end()) {
                retireFramebuffer(entry.handle);
                return true;
            }
        }
        return false;
    });
    m_dxFramebuffers.erase(first, m_dxFramebuffers.end());
}

void VlknBackend::retireCachedPipeline(VkPipeline pipeline, VkPipelineLayout layout,
                                       VkRenderPass renderPass, uint64_t serial, VkDescriptorSetLayout pushLayout)
{
    if (!pipeline) return;
    if (serial <= m_completedSubmissionSerial) {
        m_dispatch.vkDestroyPipeline(m_device, pipeline, nullptr);
        m_dispatch.vkDestroyPipelineLayout(m_device, layout, nullptr);
        m_dispatch.vkDestroyRenderPass(m_device, renderPass, nullptr);
        if (pushLayout) m_dispatch.vkDestroyDescriptorSetLayout(m_device, pushLayout, nullptr);
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_retiredObjects.push_back({VK_NULL_HANDLE, {}, serial, pipeline, layout, renderPass, {}, pushLayout});
}

void VlknBackend::retireDxSampler(VkSampler sampler, uint64_t serial)
{
    if (!sampler) return;
    if (serial <= m_completedSubmissionSerial) {
        m_dispatch.vkDestroySampler(m_device, sampler, nullptr);
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_retiredObjects.push_back({VK_NULL_HANDLE, {}, serial, VK_NULL_HANDLE,
                                VK_NULL_HANDLE, VK_NULL_HANDLE, sampler});
}

void VlknBackend::retireDrawPipeline(VkPipeline pipeline, VkPipelineLayout layout,
                                     VkRenderPass renderPass, VkFramebuffer framebuffer, VkDescriptorSet set,
                                     VkDescriptorSetLayout pushLayout)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<VkDescriptorSet> sets;
    if (set) sets.push_back(set);
    if (framebuffer || set || pipeline || layout || renderPass || pushLayout)
        m_retiredObjects.push_back({framebuffer, std::move(sets), m_recordingSerial, pipeline, layout, renderPass, {}, pushLayout});
    ++m_recordedDxDraws;
}

void VlknBackend::retireDescriptorSets(std::vector<VkDescriptorSet> sets) {
    if (sets.empty()) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_retiredObjects.push_back({VK_NULL_HANDLE, std::move(sets), m_recordingSerial});
    }
    if (m_recordingSerial <= m_completedSubmissionSerial) cleanupRetiredObjects(false);
}

void VlknBackend::cleanupRetiredObjects(bool forceAll) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_retiredObjects.begin(); it != m_retiredObjects.end();) {
        if (!forceAll && it->serial > m_completedSubmissionSerial) { ++it; continue; }
        if (it->framebuffer && m_dispatch.vkDestroyFramebuffer)
            m_dispatch.vkDestroyFramebuffer(m_device, it->framebuffer, nullptr);
        if (it->pipeline) m_dispatch.vkDestroyPipeline(m_device, it->pipeline, nullptr);
        if (it->layout) m_dispatch.vkDestroyPipelineLayout(m_device, it->layout, nullptr);
        if (it->renderPass) m_dispatch.vkDestroyRenderPass(m_device, it->renderPass, nullptr);
        if (!it->sets.empty() && m_dispatch.vkFreeDescriptorSets)
            m_dispatch.vkFreeDescriptorSets(m_device, m_descriptorPool, uint32_t(it->sets.size()), it->sets.data());
        if (it->sampler) m_dispatch.vkDestroySampler(m_device, it->sampler, nullptr);
        if (it->pushLayout) m_dispatch.vkDestroyDescriptorSetLayout(m_device, it->pushLayout, nullptr);
        it = m_retiredObjects.erase(it);
    }
}

Svga3VlknStatus VlknBackend::prepareSubmissionSlot() {
    if (m_deviceLost) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    auto &slot = m_submissions[m_currentSlot];
    if (slot.pending) {
        const auto start = std::chrono::steady_clock::now();
        VkResult result = waitForSubmission(slot.fence);
        if (m_measurePerformance)
            m_performanceCounters.queueWaitNanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
        observeDeviceResult(result);
        if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        slot.pending = false;
        advanceCompletedSerial(slot.serial);
    }
    m_cmdBuffer = slot.commands;
    if (slot.needsReset) {
        VkResult result = m_dispatch.vkResetCommandBuffer(m_cmdBuffer, 0);
        observeDeviceResult(result);
        if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        slot.needsReset = false;
    }
    return SVGA3_VLKN_SUCCESS;
}

const VlknBackend::SubmissionSlot *VlknBackend::pendingSubmission(uint64_t serial) const {
    // Queue order: any later submission implies this one.
    const SubmissionSlot *found = nullptr;
    for (const auto &slot : m_submissions) {
        if (slot.pending && slot.serial >= serial && (!found || slot.serial < found->serial)) found = &slot;
    }
    return found;
}

bool VlknBackend::submissionCompletesWithin(uint64_t serial, uint64_t timeoutNs) {
    if (m_deviceLost || serial > m_lastSubmittedSerial) return false;
    if (submissionComplete(serial)) return true;
    const SubmissionSlot *found = pendingSubmission(serial);
    if (!found) return false;
    const auto wait = m_waitSubmissionFence ? m_waitSubmissionFence : m_dispatch.vkWaitForFences;
    const VkResult result = wait(m_device, 1, &found->fence, VK_TRUE, timeoutNs);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) return false;
    advanceCompletedSerial(found->serial);
    return true;
}

Svga3VlknStatus VlknBackend::waitSubmission(uint64_t serial) {
    if (m_deviceLost) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (serial > m_lastSubmittedSerial) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (submissionComplete(serial)) return SVGA3_VLKN_SUCCESS;
    const SubmissionSlot *found = pendingSubmission(serial);
    if (!found) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const VkResult result = waitForSubmission(found->fence);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    advanceCompletedSerial(found->serial);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::drainSubmissions() {
    if (m_deviceLost) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const auto start = std::chrono::steady_clock::now();
    if (m_boundedWaits) {
        // Queue order makes the newest pending fence sufficient for the drain.
        const SubmissionSlot *latest = nullptr;
        for (const auto &slot : m_submissions) {
            if (slot.pending && (!latest || slot.serial > latest->serial)) latest = &slot;
        }
        if (latest) {
            const VkResult result = waitForSubmission(latest->fence);
            observeDeviceResult(result);
            if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
            for (auto &slot : m_submissions) slot.pending = false;
        }
    } else {
        for (auto &slot : m_submissions) {
            if (!slot.pending) continue;
            VkResult result = waitForSubmission(slot.fence);
            observeDeviceResult(result);
            if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
            slot.pending = false;
        }
    }
    if (m_measurePerformance)
        m_performanceCounters.queueWaitNanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    m_completedSubmissionSerial = m_lastSubmittedSerial;
    m_stagingBump = 0;
    cleanupRetiredBuffers(false);
    cleanupRetiredImages();
    cleanupRetiredObjects(false);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::initInstance(const Svga3VlknConfig *config) {
    VkApplicationInfo appInfo = {};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = (config && config->appName) ? config->appName : "SVGA3=VLKN Engine";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "SVGA3=VLKN";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = (config && config->apiVersion) ? config->apiVersion : VK_API_VERSION_1_1;

    VkInstanceCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;

    std::vector<const char*> layers;
    std::vector<const char*> extensions;
    VkDebugUtilsMessengerCreateInfoEXT debugInfo = {};

    if (config && config->enableValidationLayers && !m_dispatch.isMock) {
        /* Check layer availability */
        uint32_t layerCount = 0;
        if (m_dispatch.vkEnumerateInstanceLayerProperties) {
            m_dispatch.vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
            if (layerCount > 0) {
                std::vector<VkLayerProperties> availableLayers(layerCount);
                m_dispatch.vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());
                for (const auto &l : availableLayers) {
                    if (strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                        layers.push_back("VK_LAYER_KHRONOS_validation");
                        break;
                    }
                }
            }
        }

        /* Check extension availability for debug utils */
        uint32_t extCount = 0;
        if (m_dispatch.vkEnumerateInstanceExtensionProperties) {
            m_dispatch.vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
            if (extCount > 0) {
                std::vector<VkExtensionProperties> availableExts(extCount);
                m_dispatch.vkEnumerateInstanceExtensionProperties(nullptr, &extCount, availableExts.data());
                for (const auto &e : availableExts) {
                    if (strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
                        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                        break;
                    }
                }
            }
        }

        if (!extensions.empty()) {
            debugInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            debugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            debugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            debugInfo.pfnUserCallback = vlkn_debug_callback;
            debugInfo.pUserData = this;
            createInfo.pNext = &debugInfo;
        }
    }

    if (!layers.empty()) {
        createInfo.enabledLayerCount = (uint32_t)layers.size();
        createInfo.ppEnabledLayerNames = layers.data();
    }
    if (!extensions.empty()) {
        createInfo.enabledExtensionCount = (uint32_t)extensions.size();
        createInfo.ppEnabledExtensionNames = extensions.data();
    }

    VkResult res = m_dispatch.vkCreateInstance(&createInfo, nullptr, &m_instance);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    if (!vlkn_dispatch_init_instance(&m_dispatch, m_instance)) {
        log_msg("[libqemu_svga3d] vlkn_dispatch_init_instance failed\n");
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    if (config && config->enableValidationLayers && !m_dispatch.isMock && !extensions.empty()) {
        PFN_vkCreateDebugUtilsMessengerEXT pfnCreateDebugUtils =
            (PFN_vkCreateDebugUtilsMessengerEXT)m_dispatch.vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT");
        if (pfnCreateDebugUtils) {
            pfnCreateDebugUtils(m_instance, &debugInfo, nullptr, &m_debugMessenger);
        }
    }

    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::selectPhysicalDevice(const Svga3VlknConfig *config) {
    uint32_t deviceCount = 0;
    m_dispatch.vkEnumeratePhysicalDevices(m_instance, &deviceCount, nullptr);
    if (deviceCount == 0) {
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    std::vector<VkPhysicalDevice> devices(deviceCount);
    m_dispatch.vkEnumeratePhysicalDevices(m_instance, &deviceCount, devices.data());

    /* Score and select best physical device:
     * Discrete GPU > Integrated GPU > Virtual GPU > Other > CPU */
    int bestScore = -1;
    m_physicalDevice = devices[0];
    for (uint32_t i = 0; i < deviceCount; ++i) {
        VkPhysicalDeviceProperties props;
        m_dispatch.vkGetPhysicalDeviceProperties(devices[i], &props);
        int score = 0;
        if (props.deviceType == 2 /* DISCRETE_GPU */) {
            score = (config && config->preferIntegratedGpu) ? 800 : 1000;
        } else if (props.deviceType == 1 /* INTEGRATED_GPU */) {
            score = (config && config->preferIntegratedGpu) ? 1000 : 900;
        } else if (props.deviceType == 3 /* VIRTUAL_GPU */) {
            score = 500;
        } else if (props.deviceType == 0 /* OTHER */) {
            score = 100;
        } else if (props.deviceType == 4 /* CPU */) {
            score = 10;
        }
        if (score > bestScore) {
            bestScore = score;
            m_physicalDevice = devices[i];
        }
    }

    m_dispatch.vkGetPhysicalDeviceProperties(m_physicalDevice, &m_props);
    m_dispatch.vkGetPhysicalDeviceFeatures(m_physicalDevice, &m_features);
    m_dispatch.vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &m_memProps);

    log_msg("[libqemu_svga3d] Selected Vulkan device: %s (type=%d, API=%u.%u.%u, driver=0x%x)\n",
            m_props.deviceName, m_props.deviceType,
            (m_props.apiVersion >> 22) & 0x7F,
            (m_props.apiVersion >> 12) & 0x3FF,
            m_props.apiVersion & 0xFFF,
            m_props.driverVersion);

    /* Find graphics queue family */
    uint32_t queueFamilyCount = 0;
    m_dispatch.vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    m_dispatch.vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &queueFamilyCount, queueFamilies.data());

    bool foundGraphicsQueue = false;
    m_queueFamilyIndex = 0;
    for (uint32_t i = 0; i < queueFamilyCount; ++i) {
        if (queueFamilies[i].queueFlags & 0x00000001 /* GRAPHICS_BIT */) {
            m_queueFamilyIndex = i;
            m_timestampValidBits = queueFamilies[i].timestampValidBits;
            foundGraphicsQueue = true;
            break;
        }
    }
    if (!foundGraphicsQueue) {
        log_msg("[libqemu_svga3d] No graphics queue family found on selected device\n");
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::initDevice(const Svga3VlknConfig *config) {
    float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueCreateInfo = {};
    queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueCreateInfo.queueFamilyIndex = m_queueFamilyIndex;
    queueCreateInfo.queueCount = 1;
    queueCreateInfo.pQueuePriorities = &queuePriority;

    VkPhysicalDeviceFeatures enabledFeatures = {};
    if (!m_features.robustBufferAccess) {
        log_msg("[libqemu_svga3d] robustBufferAccess is required for untrusted guest vertex/index fetches\n");
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }
    enabledFeatures.robustBufferAccess = VK_TRUE;
    enabledFeatures.dualSrcBlend = m_features.dualSrcBlend;
    enabledFeatures.samplerAnisotropy = m_features.samplerAnisotropy;
    enabledFeatures.textureCompressionBC = m_features.textureCompressionBC;
    enabledFeatures.depthClamp = m_features.depthClamp;
    enabledFeatures.depthBiasClamp = m_features.depthBiasClamp;
    enabledFeatures.fillModeNonSolid = m_features.fillModeNonSolid;
    enabledFeatures.wideLines = m_features.wideLines;
    enabledFeatures.largePoints = m_features.largePoints;
    enabledFeatures.independentBlend = m_features.independentBlend;
    enabledFeatures.occlusionQueryPrecise = m_features.occlusionQueryPrecise;
    enabledFeatures.pipelineStatisticsQuery = m_features.pipelineStatisticsQuery;
    const bool geometryShaders = m_features.geometryShader && m_features.shaderClipDistance && m_features.shaderCullDistance;
    enabledFeatures.geometryShader = geometryShaders;
    enabledFeatures.shaderClipDistance = m_features.shaderClipDistance;
    enabledFeatures.shaderCullDistance = geometryShaders;

    VkDeviceCreateInfo deviceCreateInfo = {};
    deviceCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceCreateInfo.queueCreateInfoCount = 1;
    deviceCreateInfo.pQueueCreateInfos = &queueCreateInfo;
    deviceCreateInfo.pEnabledFeatures = &enabledFeatures;

    VkPhysicalDeviceCustomBorderColorFeaturesEXT borderFeatures = {};
    borderFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
    VkPhysicalDeviceTransformFeedbackFeaturesEXT feedbackFeatures{};
    feedbackFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT;
    VkPhysicalDeviceProvokingVertexFeaturesEXT provokingFeatures{};
    provokingFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT;
    VkPhysicalDeviceLineRasterizationFeaturesEXT lineFeatures{};
    lineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT;
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisorFeatures{};
    divisorFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT;
    const char *feedbackExtension = VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME;
    const char *borderExtension = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    bool syncFdFences = false, syncFdSemaphores = false;
    VkPhysicalDeviceShaderDrawParametersFeatures drawParameters{};
    drawParameters.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    const uint32_t requestedVersion = config && config->apiVersion ? config->apiVersion : VK_API_VERSION_1_1;
    if (requestedVersion >= VK_API_VERSION_1_1 && !m_dispatch.isMock && m_dispatch.vkGetInstanceProcAddr) {
        auto enumerate = (PFN_vkEnumerateDeviceExtensionProperties)m_dispatch.vkGetInstanceProcAddr(m_instance, "vkEnumerateDeviceExtensionProperties");
        auto getFeatures = (PFN_vkGetPhysicalDeviceFeatures2)m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceFeatures2");
        if (getFeatures && m_props.apiVersion >= VK_API_VERSION_1_1) {
            VkPhysicalDeviceFeatures2 features{};
            features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            features.pNext = &drawParameters;
            getFeatures(m_physicalDevice, &features);
        }
        uint32_t count = 0;
        if (enumerate && enumerate(m_physicalDevice, nullptr, &count, nullptr) == VK_SUCCESS) {
            std::vector<VkExtensionProperties> extensions(count);
            if (enumerate(m_physicalDevice, nullptr, &count, extensions.data()) == VK_SUCCESS) {
                for (const auto &extension : extensions) {
                    const uint32_t requestedVersion = (config && config->apiVersion) ? config->apiVersion : VK_API_VERSION_1_1;
                    if (strcmp(extension.extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0) {
                        const auto getProperties = (PFN_vkGetPhysicalDeviceProperties2)
                            m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceProperties2");
                        if (getProperties) {
                            VkPhysicalDevicePushDescriptorPropertiesKHR push{};
                            push.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR;
                            VkPhysicalDeviceProperties2 properties{};
                            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                            properties.pNext = &push;
                            getProperties(m_physicalDevice, &properties);
                            maxPushDescriptors = push.maxPushDescriptors;
                        }
                    }
                    if (getFeatures && strcmp(extension.extensionName, borderExtension) == 0) {
                        VkPhysicalDeviceFeatures2 features = {};
                        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                        features.pNext = &borderFeatures;
                        getFeatures(m_physicalDevice, &features);
                        m_customBorderColors = borderFeatures.customBorderColors && borderFeatures.customBorderColorWithoutFormat;
                    }
                    if (getFeatures && strcmp(extension.extensionName, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME) == 0) {
                        VkPhysicalDeviceFeatures2 features{};
                        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                        features.pNext = &provokingFeatures;
                        getFeatures(m_physicalDevice, &features);
                    }
                    if (getFeatures && strcmp(extension.extensionName, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) == 0) {
                        VkPhysicalDeviceFeatures2 features{};
                        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                        features.pNext = &divisorFeatures;
                        getFeatures(m_physicalDevice, &features);
                        const auto getProperties = (PFN_vkGetPhysicalDeviceProperties2)
                            m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceProperties2");
                        if (divisorFeatures.vertexAttributeInstanceRateDivisor && getProperties) {
                            VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT divisor{};
                            divisor.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT;
                            VkPhysicalDeviceProperties2 properties{};
                            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                            properties.pNext = &divisor;
                            getProperties(m_physicalDevice, &properties);
                            m_maxInstanceDivisor = std::max(divisor.maxVertexAttribDivisor, 1u);
                        }
                    }
                    if (getFeatures && strcmp(extension.extensionName, VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME) == 0) {
                        VkPhysicalDeviceFeatures2 features{};
                        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                        features.pNext = &lineFeatures;
                        getFeatures(m_physicalDevice, &features);
                    }
                    if (getFeatures && strcmp(extension.extensionName, feedbackExtension) == 0) {
                        VkPhysicalDeviceFeatures2 features{};
                        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                        features.pNext = &feedbackFeatures;
                        getFeatures(m_physicalDevice, &features);
                        auto getProperties = (PFN_vkGetPhysicalDeviceProperties2)
                            m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceProperties2");
                        if (feedbackFeatures.transformFeedback && getProperties) {
                            VkPhysicalDeviceProperties2 properties{};
                            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                            transformFeedbackProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_PROPERTIES_EXT;
                            properties.pNext = &transformFeedbackProperties;
                            getProperties(m_physicalDevice, &properties);
                        } else {
                            feedbackFeatures.transformFeedback = VK_FALSE;
                        }
                    }
                    if (strcmp(extension.extensionName, VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME) == 0)
                        m_mirrorClampToEdge = true;
                    // maintenance2, required by image_format_list, is core in 1.1.
                    if (requestedVersion >= VK_API_VERSION_1_1 && m_props.apiVersion >= VK_API_VERSION_1_1 &&
                        strcmp(extension.extensionName, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) == 0)
                        m_imageFormatList = true;
                    if (requestedVersion >= VK_API_VERSION_1_1 && m_props.apiVersion >= VK_API_VERSION_1_1 &&
                        strcmp(extension.extensionName, VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME) == 0) {
                        auto fenceProperties = (PFN_vkGetPhysicalDeviceExternalFenceProperties)
                            m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceExternalFenceProperties");
                        if (fenceProperties) {
                            VkPhysicalDeviceExternalFenceInfo info{};
                            info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO;
                            info.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
                            VkExternalFenceProperties result{};
                            result.sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES;
                            fenceProperties(m_physicalDevice, &info, &result);
                            syncFdFences = (result.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT) != 0;
                        }
                    }
                    if (m_props.apiVersion >= VK_API_VERSION_1_1 &&
                        strcmp(extension.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) == 0) {
                        auto externalSemaphore = (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties)
                            m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceExternalSemaphoreProperties");
                        if (externalSemaphore) {
                            VkPhysicalDeviceExternalSemaphoreInfo info{};
                            info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
                            info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                            VkExternalSemaphoreProperties result{};
                            result.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
                            externalSemaphore(m_physicalDevice, &info, &result);
                            syncFdSemaphores = (result.externalSemaphoreFeatures &
                                                VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
                        }
                    }
                    if (requestedVersion >= VK_API_VERSION_1_1 && m_props.apiVersion >= VK_API_VERSION_1_1 &&
                        strcmp(extension.extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) == 0) {
                        auto properties = (PFN_vkGetPhysicalDeviceProperties2)m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceProperties2");
                        auto external = (PFN_vkGetPhysicalDeviceExternalBufferProperties)m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceExternalBufferProperties");
                        if (properties && external) {
                            VkPhysicalDeviceExternalMemoryHostPropertiesEXT host{};
                            host.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
                            VkPhysicalDeviceProperties2 props{};
                            props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                            props.pNext = &host;
                            properties(m_physicalDevice, &props);
                            VkPhysicalDeviceExternalBufferInfo info{};
                            info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
                            info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                            info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
                            VkExternalBufferProperties result{};
                            result.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
                            external(m_physicalDevice, &info, &result);
                            const auto flags = result.externalMemoryProperties.externalMemoryFeatures;
                            if ((flags & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) &&
                                !(flags & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT))
                                m_hostImportAlignment = host.minImportedHostPointerAlignment;
                        }
                    }
                }
            }
        }
    }
    std::vector<const char *> deviceExtensions;
    if (syncFdFences) deviceExtensions.push_back(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME);
    if (syncFdSemaphores) deviceExtensions.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
    if (m_imageFormatList) deviceExtensions.push_back(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
    if (m_mirrorClampToEdge) deviceExtensions.push_back(VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);
    if (maxPushDescriptors) deviceExtensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if (m_hostImportAlignment) deviceExtensions.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (m_customBorderColors) {
        deviceCreateInfo.pNext = &borderFeatures;
        deviceExtensions.push_back(borderExtension);
    }
    if (feedbackFeatures.transformFeedback) {
        feedbackFeatures.geometryStreams = VK_FALSE;
        feedbackFeatures.pNext = const_cast<void *>(deviceCreateInfo.pNext);
        deviceCreateInfo.pNext = &feedbackFeatures;
        deviceExtensions.push_back(feedbackExtension);
    }
    if (provokingFeatures.provokingVertexLast) {
        provokingFeatures.pNext = const_cast<void *>(deviceCreateInfo.pNext);
        deviceCreateInfo.pNext = &provokingFeatures;
        deviceExtensions.push_back(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
        m_provokingVertexLast = true;
    }
    if (m_maxInstanceDivisor > 1) {
        divisorFeatures.vertexAttributeInstanceRateZeroDivisor = VK_FALSE;
        divisorFeatures.pNext = const_cast<void *>(deviceCreateInfo.pNext);
        deviceCreateInfo.pNext = &divisorFeatures;
        deviceExtensions.push_back(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    }
    if (lineFeatures.bresenhamLines) {
        VkPhysicalDeviceLineRasterizationFeaturesEXT enabledLines{};
        enabledLines.sType = lineFeatures.sType;
        enabledLines.bresenhamLines = VK_TRUE;
        lineFeatures = enabledLines;
        lineFeatures.pNext = const_cast<void *>(deviceCreateInfo.pNext);
        deviceCreateInfo.pNext = &lineFeatures;
        deviceExtensions.push_back(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);
        m_bresenhamLines = true;
    }
    if (drawParameters.shaderDrawParameters) {
        drawParameters.pNext = const_cast<void *>(deviceCreateInfo.pNext);
        deviceCreateInfo.pNext = &drawParameters;
        m_shaderDrawParameters = true;
    }
    deviceCreateInfo.enabledExtensionCount = deviceExtensions.size();
    deviceCreateInfo.ppEnabledExtensionNames = deviceExtensions.data();

    VkResult res = m_dispatch.vkCreateDevice(m_physicalDevice, &deviceCreateInfo, nullptr, &m_device);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    if (!vlkn_dispatch_init_device(&m_dispatch, m_instance, m_device)) {
        log_msg("[libqemu_svga3d] vlkn_dispatch_init_device failed: missing device entry points\n");
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    if (maxPushDescriptors && m_dispatch.vkGetDeviceProcAddr) {
        pushGraphicsDescriptors = (PFN_vkCmdPushDescriptorSetKHR)
            m_dispatch.vkGetDeviceProcAddr(m_device, "vkCmdPushDescriptorSetKHR");
    }

    if (feedbackFeatures.transformFeedback) {
        auto proc = m_dispatch.vkGetDeviceProcAddr;
        bindTransformFeedbackBuffers = (PFN_vkCmdBindTransformFeedbackBuffersEXT)
            proc(m_device, "vkCmdBindTransformFeedbackBuffersEXT");
        beginTransformFeedback = (PFN_vkCmdBeginTransformFeedbackEXT)
            proc(m_device, "vkCmdBeginTransformFeedbackEXT");
        endTransformFeedback = (PFN_vkCmdEndTransformFeedbackEXT)
            proc(m_device, "vkCmdEndTransformFeedbackEXT");
    }
    m_dispatch.vkGetDeviceQueue(m_device, m_queueFamilyIndex, 0, &m_queue);
    if (m_hostImportAlignment)
        m_getHostPointerProperties = (PFN_vkGetMemoryHostPointerPropertiesEXT)m_dispatch.vkGetDeviceProcAddr(m_device, "vkGetMemoryHostPointerPropertiesEXT");

    /* Create Command Pool */
    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = m_queueFamilyIndex;
    poolInfo.flags = 0x00000002; /* VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT */

    res = m_dispatch.vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_cmdPool);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_cmdPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (auto &slot : m_submissions) {
        res = m_dispatch.vkAllocateCommandBuffers(m_device, &allocInfo, &slot.commands);
        if (res != VK_SUCCESS) return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
        res = m_dispatch.vkCreateFence(m_device, &fenceInfo, nullptr, &slot.fence);
        if (res != VK_SUCCESS) return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }
    m_cmdBuffer = m_submissions[0].commands;
    m_budgets.setSurfaceReclaimer([this]() { return reclaimRetired(); });
    if (!m_dispatch.isMock && m_dispatch.vkGetDeviceProcAddr)
        m_getFenceStatus = (PFN_vkGetFenceStatus)m_dispatch.vkGetDeviceProcAddr(m_device, "vkGetFenceStatus");
    if (syncFdFences) {
        auto getFd = (PFN_vkGetFenceFdKHR)m_dispatch.vkGetDeviceProcAddr(m_device, "vkGetFenceFdKHR");
        VkExportFenceCreateInfo exportInfo{};
        exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO;
        exportInfo.handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
        VkFenceCreateInfo completionInfo{};
        completionInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        completionInfo.pNext = &exportInfo;
        if (getFd && m_dispatch.vkCreateFence(m_device, &completionInfo, nullptr, &m_completionFence) == VK_SUCCESS)
            m_getFenceFd = getFd;
        else
            m_completionFence = VK_NULL_HANDLE;
    }

    if (syncFdSemaphores && m_dispatch.vkGetDeviceProcAddr) {
        auto createSemaphore = (PFN_vkCreateSemaphore)m_dispatch.vkGetDeviceProcAddr(m_device, "vkCreateSemaphore");
        auto destroySemaphore = (PFN_vkDestroySemaphore)m_dispatch.vkGetDeviceProcAddr(m_device, "vkDestroySemaphore");
        auto getFd = (PFN_vkGetSemaphoreFdKHR)m_dispatch.vkGetDeviceProcAddr(m_device, "vkGetSemaphoreFdKHR");
        VkExportSemaphoreCreateInfo exportInfo{};
        exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
        exportInfo.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkSemaphoreCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        info.pNext = &exportInfo;
        if (createSemaphore && destroySemaphore && getFd &&
            createSemaphore(m_device, &info, nullptr, &m_completionSemaphore) == VK_SUCCESS) {
            m_getSemaphoreFd = getFd;
            m_destroySemaphore = destroySemaphore;
        } else {
            m_completionSemaphore = VK_NULL_HANDLE;
        }
    }

    /* Create Descriptor Pool for shader uniform buffers and texture samplers */
    VkDescriptorPoolSize poolSizes[] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 8192 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096 * 16 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096 },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 4096 },
    };
    VkDescriptorPoolCreateInfo descPoolInfo = {};
    descPoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    descPoolInfo.maxSets = 4096;
    descPoolInfo.poolSizeCount = uint32_t(std::size(poolSizes));
    descPoolInfo.pPoolSizes = poolSizes;
    descPoolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;

    res = m_dispatch.vkCreateDescriptorPool(m_device, &descPoolInfo, nullptr, &m_descriptorPool);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_VULKAN_INIT_FAILED;
    }

    return SVGA3_VLKN_SUCCESS;
}

int VlknBackend::findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties,
                                VkMemoryPropertyFlags preferredProperties) {
    if (preferredProperties) {
        const int preferred = findMemoryType(typeFilter, properties | preferredProperties);
        if (preferred >= 0) return preferred;
    }
    for (uint32_t i = 0; i < m_memProps.memoryTypeCount; ++i) {
        if ((typeFilter & (1 << i)) &&
            (m_memProps.memoryTypes[i].propertyFlags & properties) == properties) {
            return (int)i;
        }
    }
    /* No fallback: returning a type without the requested properties (e.g.
     * device-local memory for a HOST_VISIBLE|HOST_COHERENT request) would
     * silently produce unmappable or incoherent allocations. Callers must
     * treat -1 as "no suitable memory type" and fail the allocation. */
    return -1;
}

Svga3VlknStatus VlknBackend::allocateMemory(VkDeviceSize size, uint32_t memoryTypeIndex, VkDeviceMemory *outMemory) {
    /* A memory type index is only meaningful below memoryTypeCount. The
     * bug in issue #10 passed findMemoryType()'s -1 failure return here,
     * where it wrapped to 0xFFFFFFFF. Individual call sites guard their
     * findMemoryType() results, and this central check makes the whole
     * class of failure impossible regardless of caller. */
    if (memoryTypeIndex >= m_memProps.memoryTypeCount) {
        log_msg("[libqemu_svga3d] allocateMemory: invalid memory type index %u (type count %u)\n",
                memoryTypeIndex, m_memProps.memoryTypeCount);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = size;
    allocInfo.memoryTypeIndex = memoryTypeIndex;

    VkResult res = m_dispatch.vkAllocateMemory(m_device, &allocInfo, nullptr, outMemory);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    return SVGA3_VLKN_SUCCESS;
}

void VlknBackend::freeMemory(VkDeviceMemory memory) {
    if (m_deviceLost) return;
    if (memory) {
        m_dispatch.vkFreeMemory(m_device, memory, nullptr);
    }
}

Svga3VlknStatus VlknBackend::createBuffer(VkDeviceSize size,
                                         VkBufferUsageFlags usage,
                                         VkMemoryPropertyFlags properties,
                                         VkBuffer *outBuffer,
                                         VkDeviceMemory *outMemory,
                                         VkMemoryPropertyFlags preferredProperties)
{
    // Queued vertex/index updates snapshot old mapped bytes. Cached coherent
    // memory keeps those CPU reads cheap while preserving the required flags.
    if (!preferredProperties && (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
        (usage & (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT)))
        preferredProperties = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkResult res = m_dispatch.vkCreateBuffer(m_device, &bufferInfo, nullptr, outBuffer);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    VkMemoryRequirements memReqs;
    m_dispatch.vkGetBufferMemoryRequirements(m_device, *outBuffer, &memReqs);

    int memType = findMemoryType(memReqs.memoryTypeBits, properties, preferredProperties);
    if (memType < 0) {
        log_msg("[libqemu_svga3d] createBuffer: no memory type satisfies the requested properties\n");
        m_dispatch.vkDestroyBuffer(m_device, *outBuffer, nullptr);
        *outBuffer = VK_NULL_HANDLE;
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    if (preferredProperties)
        log_msg("[libqemu_svga3d] Transfer memory type=%d properties=0x%x preferred=0x%x\n",
                memType, m_memProps.memoryTypes[memType].propertyFlags, preferredProperties);
    Svga3VlknStatus st = allocateMemory(memReqs.size, (uint32_t)memType, outMemory);
    if (st != SVGA3_VLKN_SUCCESS) {
        m_dispatch.vkDestroyBuffer(m_device, *outBuffer, nullptr);
        *outBuffer = VK_NULL_HANDLE;
        return st;
    }

    VkResult bindRes = m_dispatch.vkBindBufferMemory(m_device, *outBuffer, *outMemory, 0);
    if (bindRes != VK_SUCCESS) {
        log_msg("[libqemu_svga3d] createBuffer: vkBindBufferMemory failed (%d)\n", bindRes);
        m_dispatch.vkDestroyBuffer(m_device, *outBuffer, nullptr);
        *outBuffer = VK_NULL_HANDLE;
        m_dispatch.vkFreeMemory(m_device, *outMemory, nullptr);
        *outMemory = VK_NULL_HANDLE;
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    return SVGA3_VLKN_SUCCESS;
}

void VlknBackend::destroyBuffer(VkBuffer buffer, VkDeviceMemory memory) {
    if (m_deviceLost) { retireBuffer(buffer, memory, nullptr, m_recordingSerial, 0); return; }
    if (buffer) m_dispatch.vkDestroyBuffer(m_device, buffer, nullptr);
    if (memory) m_dispatch.vkFreeMemory(m_device, memory, nullptr);
}

Svga3VlknStatus VlknBackend::initStagingBuffer(size_t size) {
    m_stagingSize = size;
    // This shared buffer also supplies CPU readbacks for every presented
    // frame. Prefer cached memory, retaining coherent memory as a requirement
    // and the existing allocation choice when no cached coherent type fits.
    Svga3VlknStatus st = createBuffer(size,
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      &m_stagingBuffer,
                                      &m_stagingMemory,
                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (st != SVGA3_VLKN_SUCCESS) return st;

    VkResult res = m_dispatch.vkMapMemory(m_device, m_stagingMemory, 0, size, 0, &m_stagingMapped);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::initFallbackBuffer(size_t size) {
    m_fallbackSize = size;
    Svga3VlknStatus st = createBuffer(size,
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      &m_fallbackBuffer,
                                      &m_fallbackMemory);
    if (st != SVGA3_VLKN_SUCCESS) return st;
    VkMemoryRequirements requirements{};
    m_dispatch.vkGetBufferMemoryRequirements(m_device, m_fallbackBuffer, &requirements);
    m_cachedBufferMemory = findMemoryType(requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
        VK_MEMORY_PROPERTY_HOST_CACHED_BIT) >= 0;

    void *mapped = nullptr;
    VkResult res = m_dispatch.vkMapMemory(m_device, m_fallbackMemory, 0, size, 0, &mapped);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    /* Fill buffer with 1.0f float values (0x3F800000) so any attribute read produces 1.0f */
    uint32_t *words = static_cast<uint32_t*>(mapped);
    size_t numWords = size / sizeof(uint32_t);
    for (size_t i = 0; i < numWords; ++i) {
        words[i] = 0x3F800000;
    }
    m_dispatch.vkUnmapMemory(m_device, m_fallbackMemory);
    return SVGA3_VLKN_SUCCESS;
}

VkDeviceSize VlknBackend::stagingAlloc(VkDeviceSize size) {
    /* Caller holds m_stagingMutex. */
    if (!m_stagingBuffer || !m_stagingMapped || size > m_stagingSize) {
        return kStagingAllocFailed;
    }
    /* optimalBufferCopyOffsetAlignment is a power of two; 16 covers the
     * largest texel block, so the offset is valid for buffer and image
     * copies alike. */
    VkDeviceSize align = m_props.limits.optimalBufferCopyOffsetAlignment;
    if (align < 16) align = 16;
    VkDeviceSize offset = (m_stagingBump + align - 1) & ~(align - 1);
    if (offset > m_stagingSize || m_stagingSize - offset < size) {
        return kStagingAllocFailed;
    }
    m_stagingBump = offset + size;
    return offset;
}

Svga3VlknStatus VlknBackend::uploadToBuffer(VkBuffer dstBuffer, VkDeviceSize dstOffset, const void *srcData, VkDeviceSize size) {
    std::lock_guard<std::mutex> lock(m_stagingMutex);
    if (size > m_stagingSize) {
        /* Allocate a temporary staging buffer for large transfers */
        VkBuffer tempBuffer;
        VkDeviceMemory tempMemory;
        Svga3VlknStatus st = createBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                          &tempBuffer, &tempMemory);
        if (st != SVGA3_VLKN_SUCCESS) return st;

        void *mapped = nullptr;
        VkResult mapRes = m_dispatch.vkMapMemory(m_device, tempMemory, 0, size, 0, &mapped);
        if (mapRes != VK_SUCCESS || !mapped) {
            log_msg("[libqemu_svga3d] uploadToBuffer: vkMapMemory failed (%d)\n", mapRes);
            destroyBuffer(tempBuffer, tempMemory);
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }
        memcpy(mapped, srcData, (size_t)size);
        m_dispatch.vkUnmapMemory(m_device, tempMemory);

        VkCommandBuffer cb = getActiveCommandBuffer();
        if (!cb) {
            destroyBuffer(tempBuffer, tempMemory);
            return SVGA3_VLKN_ERROR_DEVICE_LOST;
        }
        VkBufferCopy region = {};
        region.srcOffset = 0;
        region.dstOffset = dstOffset;
        region.size = size;
        VkBufferMemoryBarrier dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        dependency.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        dependency.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dependency.srcQueueFamilyIndex = dependency.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        dependency.buffer = dstBuffer;
        dependency.offset = dstOffset;
        dependency.size = size;
        m_dispatch.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &dependency, 0, nullptr);
        m_dispatch.vkCmdCopyBuffer(cb, tempBuffer, dstBuffer, 1, &region);
        dependency.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dependency.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        m_dispatch.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 0, nullptr, 1, &dependency, 0, nullptr);
        const uint64_t serial = recordingSerial();
        Svga3VlknStatus flushSt = submitCommandBuffer();
        retireBuffer(tempBuffer, tempMemory, nullptr, serial, 0);
        return flushSt;
    }

    /* Bump-allocate so a pending unflushed range is never clobbered. */
    VkDeviceSize stagingOffset = stagingAlloc(size);
    if (stagingOffset == kStagingAllocFailed) {
        Svga3VlknStatus fst = flushCommandBuffer();
        if (fst != SVGA3_VLKN_SUCCESS) return fst;
        stagingOffset = stagingAlloc(size);
        if (stagingOffset == kStagingAllocFailed) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    memcpy(stagingMappedAt(stagingOffset), srcData, (size_t)size);

    VkCommandBuffer cb = getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    VkBufferCopy region = {};
    region.srcOffset = stagingOffset;
    region.dstOffset = dstOffset;
    region.size = size;
    VkBufferMemoryBarrier dependency{};
    dependency.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    dependency.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    dependency.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dependency.srcQueueFamilyIndex = dependency.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    dependency.buffer = dstBuffer;
    dependency.offset = dstOffset;
    dependency.size = size;
    m_dispatch.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 1, &dependency, 0, nullptr);
    m_dispatch.vkCmdCopyBuffer(cb, m_stagingBuffer, dstBuffer, 1, &region);
    dependency.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dependency.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    m_dispatch.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        0, 0, nullptr, 1, &dependency, 0, nullptr);
    return submitCommandBuffer();
}

Svga3VlknStatus VlknBackend::downloadFromBuffer(void *dstData, VkBuffer srcBuffer, VkDeviceSize srcOffset, VkDeviceSize size) {
    std::lock_guard<std::mutex> lock(m_stagingMutex);
    if (size > m_stagingSize) {
        /* Allocate a temporary staging buffer for large transfers (mirrors uploadToBuffer) */
        VkBuffer tempBuffer;
        VkDeviceMemory tempMemory;
        Svga3VlknStatus st = createBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                          &tempBuffer, &tempMemory);
        if (st != SVGA3_VLKN_SUCCESS) return st;

        VkCommandBuffer cb = getActiveCommandBuffer();
        if (!cb) {
            destroyBuffer(tempBuffer, tempMemory);
            return SVGA3_VLKN_ERROR_DEVICE_LOST;
        }
        VkBufferCopy region = {};
        region.srcOffset = srcOffset;
        region.dstOffset = 0;
        region.size = size;
        m_dispatch.vkCmdCopyBuffer(cb, srcBuffer, tempBuffer, 1, &region);
        recordHostReadBarrier(cb, tempBuffer, 0, size);
        const uint64_t serial = recordingSerial();
        st = flushCommandBuffer();
        if (st != SVGA3_VLKN_SUCCESS) {
            retireBuffer(tempBuffer, tempMemory, nullptr, serial, 0);
            return st;
        }

        void *mapped = nullptr;
        VkResult mapRes = m_dispatch.vkMapMemory(m_device, tempMemory, 0, size, 0, &mapped);
        if (mapRes != VK_SUCCESS || !mapped) {
            log_msg("[libqemu_svga3d] downloadFromBuffer: vkMapMemory failed (%d)\n", mapRes);
            destroyBuffer(tempBuffer, tempMemory);
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }
        memcpy(dstData, mapped, (size_t)size);
        m_dispatch.vkUnmapMemory(m_device, tempMemory);

        destroyBuffer(tempBuffer, tempMemory);
        return SVGA3_VLKN_SUCCESS;
    }

    /* Bump-allocate so a pending unflushed range is never clobbered. This
     * is a reader: the flush below also drains any pending uploads first. */
    VkDeviceSize stagingOffset = stagingAlloc(size);
    if (stagingOffset == kStagingAllocFailed) {
        Svga3VlknStatus fst = flushCommandBuffer();
        if (fst != SVGA3_VLKN_SUCCESS) return fst;
        stagingOffset = stagingAlloc(size);
        if (stagingOffset == kStagingAllocFailed) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    VkCommandBuffer cb = getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    VkBufferCopy region = {};
    region.srcOffset = srcOffset;
    region.dstOffset = stagingOffset;
    region.size = size;

    m_dispatch.vkCmdCopyBuffer(cb, srcBuffer, m_stagingBuffer, 1, &region);
    recordHostReadBarrier(cb, m_stagingBuffer, stagingOffset, size);
    Svga3VlknStatus st = flushCommandBuffer();
    if (st != SVGA3_VLKN_SUCCESS) return st;

    memcpy(dstData, stagingMappedAt(stagingOffset), (size_t)size);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::enableFramebufferImport(bool enabled) {
    if (!enabled) {
        auto status = releaseFramebufferImport();
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    m_allowFramebufferImport = enabled;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknBackend::releaseFramebufferImport() {
    if (scanoutImageInUse()) {
        const auto status = waitIdle();
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    if (!m_framebufferBuffer) {
        m_framebufferPointer = nullptr;
        m_framebufferSize = 0;
        return SVGA3_VLKN_SUCCESS;
    }
    auto status = flushCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;
    destroyBuffer(m_framebufferBuffer, m_framebufferMemory);
    m_framebufferBuffer = VK_NULL_HANDLE;
    m_framebufferMemory = VK_NULL_HANDLE;
    m_framebufferPointer = nullptr;
    m_framebufferSize = 0;
    return SVGA3_VLKN_SUCCESS;
}

VkBuffer VlknBackend::importFramebuffer(void *pointer, size_t size, size_t requiredSize) {
    if (!m_allowFramebufferImport || m_deviceLost || !m_getHostPointerProperties || !m_hostImportAlignment ||
        !pointer || (pointer == m_scanoutImagePointer && scanoutImageInUse()) || uintptr_t(pointer) % m_hostImportAlignment || !size)
        return VK_NULL_HANDLE;
    if (requiredSize) {
        if (requiredSize > size || requiredSize > SIZE_MAX - (m_hostImportAlignment - 1)) return VK_NULL_HANDLE;
        const size_t rounded = ((requiredSize + m_hostImportAlignment - 1) / m_hostImportAlignment) * m_hostImportAlignment;
        if (rounded > size) return VK_NULL_HANDLE;
        size = rounded;
    }
    if (size % m_hostImportAlignment) return VK_NULL_HANDLE;
    if (pointer == m_framebufferPointer && size == m_framebufferSize) return m_framebufferBuffer;
    if (releaseFramebufferImport() != SVGA3_VLKN_SUCCESS) return VK_NULL_HANDLE;
    // Remember failed imports too; an unavailable platform mapping must not
    // cause allocation attempts on every frame. Re-registration clears it.
    m_framebufferPointer = pointer;
    m_framebufferSize = size;

    VkExternalMemoryBufferCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.pNext = &external;
    info.size = size;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = m_dispatch.vkCreateBuffer(m_device, &info, nullptr, &buffer);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) return VK_NULL_HANDLE;
    VkMemoryRequirements requirements{};
    m_dispatch.vkGetBufferMemoryRequirements(m_device, buffer, &requirements);
    result = importHostMemory(pointer, size, requirements, memory);
    if (result == VK_SUCCESS) result = m_dispatch.vkBindBufferMemory(m_device, buffer, memory, 0);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) {
        destroyBuffer(buffer, memory);
        return VK_NULL_HANDLE;
    }
    m_framebufferBuffer = buffer;
    m_framebufferMemory = memory;
    log_msg("[libqemu_svga3d] Imported coherent framebuffer: %p size=%zu\n", pointer, size);
    return buffer;
}

void VlknBackend::recordHostReadBarrier(VkCommandBuffer commands, VkBuffer buffer,
                                       VkDeviceSize offset, VkDeviceSize size) {
    // Queue completion supplies execution ordering; this dependency makes
    // transfer writes available and visible to the subsequent CPU reads.
    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = buffer;
    barrier.offset = offset;
    barrier.size = size;
    m_dispatch.vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
}

VkResult VlknBackend::importHostMemory(void *pointer, size_t size, const VkMemoryRequirements &requirements,
                                        VkDeviceMemory &memory)
{
    if (requirements.size > size) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    VkMemoryHostPointerPropertiesEXT host{};
    host.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
    constexpr auto handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    auto result = m_getHostPointerProperties(m_device, handle, pointer, &host);
    if (result != VK_SUCCESS) return result;
    const int type = findMemoryType(requirements.memoryTypeBits & host.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (type < 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    VkImportMemoryHostPointerInfoEXT import{};
    import.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
    import.handleType = handle;
    import.pHostPointer = pointer;
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.pNext = &import;
    allocation.allocationSize = size;
    allocation.memoryTypeIndex = uint32_t(type);
    return m_dispatch.vkAllocateMemory(m_device, &allocation, nullptr, &memory);
}

bool VlknBackend::importScanoutImage(void *pointer, size_t size, uint32_t width, uint32_t height, uint32_t pitch,
                                     VkImage &image, VkDeviceMemory &memory)
{
    if (!m_allowFramebufferImport || m_deviceLost || !m_getHostPointerProperties || !m_hostImportAlignment ||
        !pointer || scanoutImageInUse() || uintptr_t(pointer) % m_hostImportAlignment ||
        size % m_hostImportAlignment || uint64_t(pitch) * height > size)
        return false;

    auto queryFormat = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        m_dispatch.vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceImageFormatProperties2"));
    auto queryLayout = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(
        m_dispatch.vkGetDeviceProcAddr(m_device, "vkGetImageSubresourceLayout"));
    if (!queryFormat || !queryLayout) return false;

    constexpr auto handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    constexpr auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkPhysicalDeviceExternalImageFormatInfo externalFormat{};
    externalFormat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
    externalFormat.handleType = handle;
    VkPhysicalDeviceImageFormatInfo2 query{};
    query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    query.pNext = &externalFormat;
    query.format = VK_FORMAT_B8G8R8A8_UNORM;
    query.type = VK_IMAGE_TYPE_2D;
    query.tiling = VK_IMAGE_TILING_LINEAR;
    query.usage = usage;
    query.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkExternalImageFormatProperties externalProperties{};
    externalProperties.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    properties.pNext = &externalProperties;
    if (queryFormat(m_physicalDevice, &query, &properties) != VK_SUCCESS ||
        width > properties.imageFormatProperties.maxExtent.width ||
        height > properties.imageFormatProperties.maxExtent.height)
        return false;
    const auto features = externalProperties.externalMemoryProperties.externalMemoryFeatures;
    if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
        (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT))
        return false;

    VkExternalMemoryImageCreateInfo externalImage{};
    externalImage.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    externalImage.handleTypes = handle;
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.pNext = &externalImage;
    info.flags = query.flags;
    info.imageType = query.type;
    info.format = query.format;
    info.extent = {width, height, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = query.tiling;
    info.usage = usage;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    auto result = m_dispatch.vkCreateImage(m_device, &info, nullptr, &image);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) return false;

    const VkImageSubresource subresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout{};
    queryLayout(m_device, image, &subresource, &layout);
    VkMemoryRequirements requirements{};
    m_dispatch.vkGetImageMemoryRequirements(m_device, image, &requirements);
    if (requirements.size > size || layout.offset || layout.rowPitch != pitch ||
        releaseFramebufferImport() != SVGA3_VLKN_SUCCESS) {
        m_dispatch.vkDestroyImage(m_device, image, nullptr);
        image = VK_NULL_HANDLE;
        return false;
    }
    result = importHostMemory(pointer, size, requirements, memory);
    if (result == VK_SUCCESS) result = m_dispatch.vkBindImageMemory(m_device, image, memory, 0);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) {
        m_dispatch.vkDestroyImage(m_device, image, nullptr);
        if (memory) freeMemory(memory);
        image = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        return false;
    }
    m_scanoutImagePointer = pointer;
    m_scanoutImageSerial = UINT64_MAX;
    return true;
}

void VlknBackend::releaseScanoutImage()
{
    m_scanoutImageSerial = recordingSerial();
}

bool VlknBackend::scanoutImageInUse()
{
    if (!m_scanoutImagePointer) return false;
    if (m_scanoutImageSerial == UINT64_MAX || !submissionComplete(m_scanoutImageSerial)) return true;
    m_scanoutImagePointer = nullptr;
    return false;
}

VkCommandBuffer VlknBackend::getActiveCommandBuffer() {
    if (m_deviceLost) return VK_NULL_HANDLE;
    if (!m_cmdBufferRecording) {
        if (m_activeQueryPool != VK_NULL_HANDLE && !m_activeQueryFailed && m_activeQuerySlot == 15) {
            for (auto &slot : m_submissions) {
                if (!slot.pending) continue;
                VkResult wRes = waitForSubmission(slot.fence);
                observeDeviceResult(wRes);
                if (wRes != VK_SUCCESS) { m_activeQueryFailed = true; return VK_NULL_HANDLE; }
                slot.pending = false;
            }
            m_completedSubmissionSerial = m_lastSubmittedSerial;
            cleanupRetiredBuffers(false);
            cleanupRetiredImages();
            cleanupRetiredObjects(false);
            uint64_t slotResults[16] = {};
            VkResult qRes = m_dispatch.vkGetQueryPoolResults(
                m_device, m_activeQueryPool, 0, 16, sizeof(slotResults), slotResults,
                sizeof(uint64_t), VK_QUERY_RESULT_64_BIT |
                (m_boundedWaits ? 0 : VK_QUERY_RESULT_WAIT_BIT));
            observeDeviceResult(qRes);
            if (qRes != VK_SUCCESS) { m_activeQueryFailed = true; return VK_NULL_HANDLE; }
            for (uint64_t v : slotResults) m_activeQueryAccumulated += v;
            m_activeQuerySlot = UINT32_MAX;
        }
        if (prepareSubmissionSlot() != SVGA3_VLKN_SUCCESS) return VK_NULL_HANDLE;
        pollCompletedSubmissions();
        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkResult result = m_dispatch.vkBeginCommandBuffer(m_cmdBuffer, &beginInfo);
        observeDeviceResult(result);
        if (result != VK_SUCCESS) return VK_NULL_HANDLE;
        m_cmdBufferRecording = true;
        m_boundGraphicsPipeline = VK_NULL_HANDLE;
        m_graphicsDrawStateValid = false;
        m_recordedDxDraws = 0;
        ++m_recordingSerial;
        if (m_activeQueryPool != VK_NULL_HANDLE && !m_activeQueryFailed) {
            m_activeQuerySlot = (m_activeQuerySlot == UINT32_MAX) ? 0 : (m_activeQuerySlot + 1);
            m_dispatch.vkCmdResetQueryPool(m_cmdBuffer, m_activeQueryPool, m_activeQuerySlot, 1);
            m_dispatch.vkCmdBeginQuery(m_cmdBuffer, m_activeQueryPool, m_activeQuerySlot, 0);
        }
    }
    return m_cmdBuffer;
}

void VlknBackend::bindGraphicsPipeline(VkCommandBuffer commands, VkPipeline pipeline, bool preserveDynamicState) {
    if (!preserveDynamicState) m_graphicsDrawStateValid = false;
    // Binding state belongs to the shared command buffer, not a context.
    // A new recording invalidates it; interleaved contexts update it here.
    if (pipeline != m_boundGraphicsPipeline) {
        m_dispatch.vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        m_boundGraphicsPipeline = pipeline;
    }
}

void VlknBackend::setGraphicsDrawState(VkCommandBuffer commands, const GraphicsDrawState &state) {
    // Rasterizing pipelines declare these states dynamic. Values persist
    // across compatible pipeline binds and render passes, but not recordings.
    const auto &old = m_graphicsDrawState;
    const bool first = !m_graphicsDrawStateValid;
    if (first || memcmp(&state.viewport, &old.viewport, sizeof(state.viewport)))
        m_dispatch.vkCmdSetViewport(commands, 0, 1, &state.viewport);
    if (first || memcmp(&state.scissor, &old.scissor, sizeof(state.scissor)))
        m_dispatch.vkCmdSetScissor(commands, 0, 1, &state.scissor);
    if (first || state.blendConstants != old.blendConstants)
        m_dispatch.vkCmdSetBlendConstants(commands, state.blendConstants.data());
    if (first || memcmp(&state.constantBias, &old.constantBias, sizeof(float)) ||
        memcmp(&state.slopeBias, &old.slopeBias, sizeof(float)) ||
        memcmp(&state.biasClamp, &old.biasClamp, sizeof(float)))
        m_dispatch.vkCmdSetDepthBias(commands, state.constantBias, state.biasClamp, state.slopeBias);
    const PFN_vkCmdSetStencilReference setters[] = {m_dispatch.vkCmdSetStencilReference,
        m_dispatch.vkCmdSetStencilCompareMask, m_dispatch.vkCmdSetStencilWriteMask};
    for (size_t i = 0; i < state.stencil.size(); ++i) {
        const auto &faces = state.stencil[i];
        const bool front = first || faces[0] != old.stencil[i][0];
        const bool back = first || faces[1] != old.stencil[i][1];
        if ((front || back) && faces[0] == faces[1])
            setters[i](commands, VK_STENCIL_FACE_FRONT_AND_BACK, faces[0]);
        else {
            if (front) setters[i](commands, VK_STENCIL_FACE_FRONT_BIT, faces[0]);
            if (back) setters[i](commands, VK_STENCIL_FACE_BACK_BIT, faces[1]);
        }
    }
    m_graphicsDrawState = state;
    m_graphicsDrawStateValid = true;
}

void VlknBackend::retireBuffer(VkBuffer buffer, VkDeviceMemory memory, void *mapped, uint64_t serial, size_t budgetBytes) {
    if (buffer == VK_NULL_HANDLE && memory == VK_NULL_HANDLE) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_retiredBuffers.push_back({buffer, memory, mapped, serial, budgetBytes});
    }
    if (serial <= m_completedSubmissionSerial) cleanupRetiredBuffers(false);
}

void VlknBackend::retireImage(VkImage image, VkDeviceMemory memory, std::vector<VkImageView> views,
                              size_t budgetBytes) {
    invalidateDxFramebufferViews(views);
    if (budgetBytes) m_budgets.chargeSurfaceBytes(budgetBytes);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_retiredImages.push_back({image,memory,std::move(views),m_recordingSerial,budgetBytes});
    }
    // Unused by any pending command: free now rather than at the next advance.
    if (m_recordingSerial <= m_completedSubmissionSerial) cleanupRetiredImages();
}

bool VlknBackend::hasRetiredMemory() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_retiredImages.empty() || !m_retiredBuffers.empty();
}

bool VlknBackend::reclaimRetired() {
    size_t before;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        before = m_retiredImages.size() + m_retiredBuffers.size() + m_retiredObjects.size();
    }
    if (!before || m_deviceLost) return false;
    pollCompletedSubmissions();
    cleanupRetiredBuffers(false);
    cleanupRetiredImages();
    cleanupRetiredObjects(false);
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_retiredImages.size() + m_retiredBuffers.size() + m_retiredObjects.size() < before;
}

void VlknBackend::cleanupRetiredImages() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it=m_retiredImages.begin();it!=m_retiredImages.end();) {
        if (it->serial > m_completedSubmissionSerial) { ++it; continue; }
        for (auto view:it->views) if (view) m_dispatch.vkDestroyImageView(m_device,view,nullptr);
        if (it->image) m_dispatch.vkDestroyImage(m_device,it->image,nullptr);
        if (it->memory) m_dispatch.vkFreeMemory(m_device,it->memory,nullptr);
        m_budgets.releaseSurfaceBytes(it->budgetBytes);
        it=m_retiredImages.erase(it);
    }
}

void VlknBackend::cleanupRetiredBuffers(bool forceAll) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_retiredBuffers.begin(); it != m_retiredBuffers.end(); ) {
        if (forceAll || it->serial <= m_completedSubmissionSerial) {
            if (it->mapped && it->memory && m_dispatch.vkUnmapMemory) {
                m_dispatch.vkUnmapMemory(m_device, it->memory);
            }
            if (it->buffer && m_dispatch.vkDestroyBuffer) {
                m_dispatch.vkDestroyBuffer(m_device, it->buffer, nullptr);
            }
            if (it->memory && m_dispatch.vkFreeMemory) {
                m_dispatch.vkFreeMemory(m_device, it->memory, nullptr);
            }
            m_budgets.releaseSurfaceBytes(it->budgetBytes);
            it = m_retiredBuffers.erase(it);
        } else {
            ++it;
        }
    }
}

void VlknBackend::cmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *pBegin, VkSubpassContents contents) {
    if (m_renderPassActive) {
        log_msg("[libqemu_svga3d] WARNING: cmdBeginRenderPass called while render pass active; ending previous\n");
        m_dispatch.vkCmdEndRenderPass(cb);
        m_renderPassActive = false;
    }
    m_dispatch.vkCmdBeginRenderPass(cb, pBegin, contents);
    m_renderPassActive = true;
}

void VlknBackend::cmdEndRenderPass(VkCommandBuffer cb) {
    if (!m_renderPassActive) {
        log_msg("[libqemu_svga3d] WARNING: cmdEndRenderPass called while NO render pass active; skipping to prevent crash\n");
        return;
    }
    if (!m_cmdBufferRecording) {
        log_msg("[libqemu_svga3d] WARNING: cmdEndRenderPass called while command buffer not recording; skipping\n");
        m_renderPassActive = false;
        return;
    }
    m_dispatch.vkCmdEndRenderPass(cb);
    m_renderPassActive = false;
}

bool VlknBackend::enableSubmissionFenceWait(uint32_t spinMicroseconds) {
    if (!m_device || m_deviceLost || m_dispatch.isMock || !m_dispatch.vkGetDeviceProcAddr) return false;
    auto create = (PFN_vkCreateFence)m_dispatch.vkGetDeviceProcAddr(m_device, "vkCreateFence");
    auto destroy = (PFN_vkDestroyFence)m_dispatch.vkGetDeviceProcAddr(m_device, "vkDestroyFence");
    auto reset = (PFN_vkResetFences)m_dispatch.vkGetDeviceProcAddr(m_device, "vkResetFences");
    auto status = (PFN_vkGetFenceStatus)m_dispatch.vkGetDeviceProcAddr(m_device, "vkGetFenceStatus");
    auto wait = (PFN_vkWaitForFences)m_dispatch.vkGetDeviceProcAddr(m_device, "vkWaitForFences");
    if (!create || !destroy || !reset || !status || !wait) return false;
    // Each slot already owns a fence. Preserve the old mode if resolution fails.
    m_resetSubmissionFence = reset;
    m_submissionFenceStatus = status;
    m_waitSubmissionFence = wait;
    m_fenceSpinMicroseconds = std::min(spinMicroseconds, 2000u);
    return true;
}

VkResult VlknBackend::waitForSubmission(VkFence fence) {
    VkResult result = VK_NOT_READY;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(m_fenceSpinMicroseconds);
    while (m_fenceSpinMicroseconds && result == VK_NOT_READY && std::chrono::steady_clock::now() < deadline)
        result = m_submissionFenceStatus(m_device, fence);
    if (result == VK_NOT_READY) {
        const auto wait = m_waitSubmissionFence ? m_waitSubmissionFence : m_dispatch.vkWaitForFences;
        constexpr uint64_t timeoutNs = 2'000'000'000;
        result = wait(m_device, 1, &fence, VK_TRUE, m_boundedWaits ? timeoutNs : UINT64_MAX);
    }
    if (m_boundedWaits && result != VK_SUCCESS) {
        // Completion is unknown. Preserve serials and resources and stop
        // issuing work rather than recycling a possibly in-flight slot.
        if (result == VK_TIMEOUT)
            log_msg("[libqemu_svga3d] Vulkan fence wait timed out\n");
        observeDeviceResult(VK_ERROR_DEVICE_LOST);
    }
    return result;
}

Svga3VlknStatus VlknBackend::exportCompletionFd(int *fd, bool combineSubmission) {
    if (!fd) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    *fd = -1;
    const VkSemaphore signal = combineSubmission && m_cmdBufferRecording ? m_completionSemaphore : VK_NULL_HANDLE;
    const uint64_t precedingSerial = m_lastSubmittedSerial;
    Svga3VlknStatus status = submitCommandBuffer(signal);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    if (signal && m_lastSubmittedSerial != precedingSerial) {
        VkSemaphoreGetFdInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        info.semaphore = signal;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        const VkResult result = m_getSemaphoreFd(m_device, &info, fd);
        // SYNC_FD export transfers the signal payload, so subsequent
        // submissions may reuse the semaphore while QEMU watches the file.
        if (result == VK_SUCCESS) return SVGA3_VLKN_SUCCESS;
        *fd = -1;
        observeDeviceResult(result);
        status = drainSubmissions();
        if (status == SVGA3_VLKN_SUCCESS) {
            m_destroySemaphore(m_device, m_completionSemaphore, nullptr);
            m_completionSemaphore = VK_NULL_HANDLE;
        }
        return status;
    }
    if (combineSubmission) pollCompletedSubmissions();
    bool pending = false;
    for (const auto &slot : m_submissions) pending |= slot.pending;
    if (!pending) return SVGA3_VLKN_SUCCESS;
    if (!m_getFenceFd) return drainSubmissions();
    /* A submission with no batches signals its fence once all work earlier
     * on the queue has completed. SYNC_FD export has copy transference: it
     * resets the fence, leaving the sync file as the only completion handle,
     * so the same fence is reusable immediately. */
    VkResult result = m_dispatch.vkQueueSubmit(m_queue, 0, nullptr, m_completionFence);
    observeDeviceResult(result);
    // A recoverable failure leaves the real work pending: wait it out so
    // that -1 still means "complete". drainSubmissions reports device loss.
    if (result != VK_SUCCESS) return m_deviceLost ? SVGA3_VLKN_ERROR_DEVICE_LOST : drainSubmissions();
    VkFenceGetFdInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR;
    info.fence = m_completionFence;
    info.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
    result = m_getFenceFd(m_device, &info, fd);
    if (result == VK_SUCCESS) return SVGA3_VLKN_SUCCESS;
    // Export failed and the fence may still be pending: wait it out and reset
    // it so later exports start from an unsignalled fence.
    *fd = -1;
    observeDeviceResult(result);
    result = waitForSubmission(m_completionFence);
    observeDeviceResult(result);
    if (result != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    result = m_dispatch.vkResetFences(m_device, 1, &m_completionFence);
    observeDeviceResult(result);
    return result == VK_SUCCESS ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_DEVICE_LOST;
}

Svga3VlknStatus VlknBackend::flushCommandBuffer() {
    Svga3VlknStatus status = submitCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;
    return drainSubmissions();
}

Svga3VlknStatus VlknBackend::submitCommandBuffer(VkSemaphore completionSignal) {
    if (m_deviceLost) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (!m_cmdBufferRecording) return SVGA3_VLKN_SUCCESS;

    /* Hook runs without the flush holding any backend lock, but transfer
     * callers may hold m_stagingMutex (non-recursive) across this whole
     * function — see the threading contract in vlkn_backend.h. The hook
     * must not call transfer APIs. */
    if (m_preFlushHook) {
        auto hook = m_preFlushHook;
        m_preFlushHook = nullptr;
        hook();
        m_preFlushHook = hook;
        if (!m_cmdBufferRecording) return SVGA3_VLKN_SUCCESS;
    }

    auto &slot = m_submissions[m_currentSlot];
    auto resetFence = m_resetSubmissionFence ? m_resetSubmissionFence : m_dispatch.vkResetFences;
    VkResult fenceResult = resetFence(m_device, 1, &slot.fence);
    observeDeviceResult(fenceResult);
    if (fenceResult != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;

    if (m_renderPassActive) {
        m_dispatch.vkCmdEndRenderPass(m_cmdBuffer);
        m_renderPassActive = false;
    }
    if (m_activeQueryPool != VK_NULL_HANDLE && !m_activeQueryFailed) {
        m_dispatch.vkCmdEndQuery(m_cmdBuffer, m_activeQueryPool, m_activeQuerySlot);
    }

    VkResult res = m_dispatch.vkEndCommandBuffer(m_cmdBuffer);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        log_msg("[libqemu_svga3d] vkEndCommandBuffer error: %d\n", res);
        m_cmdBufferRecording = false;
        m_renderPassActive = false;
        if (m_activeQueryPool != VK_NULL_HANDLE) m_activeQueryFailed = true;
        VkResult resetRes = m_deviceLost ? VK_ERROR_DEVICE_LOST : m_dispatch.vkResetCommandBuffer(m_cmdBuffer, 0);
        observeDeviceResult(resetRes);
        if (resetRes != VK_SUCCESS)
            log_msg("[libqemu_svga3d] vkResetCommandBuffer error after end failure: %d\n", resetRes);
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }
    m_cmdBufferRecording = false;

    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &m_cmdBuffer;
    if (completionSignal) {
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &completionSignal;
    }

    res = m_dispatch.vkQueueSubmit(m_queue, 1, &submitInfo, slot.fence);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        log_msg("[libqemu_svga3d] vkQueueSubmit error: %d\n", res);
        if (m_activeQueryPool != VK_NULL_HANDLE) m_activeQueryFailed = true;
        VkResult resetRes = m_deviceLost ? VK_ERROR_DEVICE_LOST : m_dispatch.vkResetCommandBuffer(m_cmdBuffer, 0);
        observeDeviceResult(resetRes);
        if (resetRes != VK_SUCCESS)
            log_msg("[libqemu_svga3d] vkResetCommandBuffer error after submit failure: %d\n", resetRes);
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }
    slot.pending = true;
    slot.needsReset = true;
    slot.serial = m_recordingSerial;
    m_lastSubmittedSerial = m_recordingSerial;
    if (m_measurePerformance) ++m_performanceCounters.queueSubmissions;
    m_currentSlot = (m_currentSlot + 1) % kSubmissionSlots;
    return SVGA3_VLKN_SUCCESS;
}

VkRenderPass VlknBackend::getOrCreateRenderPass(VkFormat colorFormat, VkFormat depthFormat) {
    return getOrCreateRenderPass({colorFormat, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED}, depthFormat);
}

VkRenderPass VlknBackend::getOrCreateRenderPass(const std::array<VkFormat, 4> &colorFormats, VkFormat depthFormat,
                                              uint32_t clearFlags) {
    clearFlags &= SVGA3D_CLEAR_COLOR | SVGA3D_CLEAR_DEPTH | SVGA3D_CLEAR_STENCIL;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto &entry : m_renderPasses) {
        if (entry.colorFormats == colorFormats && entry.depthFormat == depthFormat && entry.clearFlags == clearFlags) {
            return entry.renderPass;
        }
    }

    VkAttachmentDescription attachments[5] = {};
    uint32_t attachmentCount = 0;

    VkAttachmentReference colorRefs[4] = {};
    uint32_t colorCount = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        colorRefs[i].attachment = VK_ATTACHMENT_UNUSED;
        colorRefs[i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        if (colorFormats[i] == VK_FORMAT_UNDEFINED) continue;
        auto &a = attachments[attachmentCount];
        a.format = colorFormats[i];
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = (clearFlags & SVGA3D_CLEAR_COLOR) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorRefs[i].attachment = attachmentCount++;
        colorCount = i + 1;
    }

    VkAttachmentReference depthRef = {};
    depthRef.attachment = VK_ATTACHMENT_UNUSED;
    depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    if (depthFormat != VK_FORMAT_UNDEFINED) {
        attachments[attachmentCount].format = depthFormat;
        attachments[attachmentCount].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[attachmentCount].loadOp = (clearFlags & SVGA3D_CLEAR_DEPTH) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        attachments[attachmentCount].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool hasStencil = (depthFormat == VK_FORMAT_D24_UNORM_S8_UINT ||
                           depthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                           depthFormat == VK_FORMAT_D16_UNORM_S8_UINT);
        attachments[attachmentCount].stencilLoadOp = hasStencil ?
            ((clearFlags & SVGA3D_CLEAR_STENCIL) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD) : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[attachmentCount].stencilStoreOp = hasStencil ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[attachmentCount].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        attachments[attachmentCount].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        depthRef.attachment = attachmentCount;
        attachmentCount++;
    }

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (colorCount) {
        subpass.colorAttachmentCount = colorCount;
        subpass.pColorAttachments = colorRefs;
    }
    if (depthRef.attachment != VK_ATTACHMENT_UNUSED) {
        subpass.pDepthStencilAttachment = &depthRef;
    }

    VkRenderPassCreateInfo rpInfo = {};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = attachmentCount;
    rpInfo.pAttachments = attachments;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;

    VkRenderPass rp = VK_NULL_HANDLE;
    VkResult res = m_dispatch.vkCreateRenderPass(m_device, &rpInfo, nullptr, &rp);
    if (res != VK_SUCCESS) {
        observeDeviceResult(res);
        log_msg("[libqemu_svga3d] getOrCreateRenderPass: vkCreateRenderPass failed (%d)\n", res);
        return VK_NULL_HANDLE;
    }

    m_renderPasses.push_back({ colorFormats, depthFormat, rp, clearFlags });
    return rp;
}

} // namespace svga3_vlkn
