#include "vlkn_mock_dispatch.h"
#include "svga3_device.h"
#include "svga3_context.h"
#include "svga3_surface.h"
#include "vlkn_backend.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <thread>
#include <unordered_map>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
static unsigned barriers, imageCopies, bufferCopies;
static VkImage narrowImage;
static unsigned narrowBarriers;
static bool narrowRanges=true;
static void VKAPI_CALL noBlitProperties(VkPhysicalDevice,VkFormat,VkFormatProperties *out) { *out={}; out->optimalTilingFeatures=VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT; }
static void VKAPI_CALL noFormatProperties(VkPhysicalDevice,VkFormat,VkFormatProperties *out) { *out={}; }
static PFN_vkCreateSampler savedSampler;
static VkSamplerCreateInfo samplerInfo;
static unsigned samplerAttempts;
static bool rejectAniso, rejectAllSamplers;
static VkResult VKAPI_CALL captureSampler(VkDevice device,const VkSamplerCreateInfo *info,const VkAllocationCallbacks *alloc,VkSampler *out) {
    samplerInfo=*info; ++samplerAttempts;
    if (rejectAllSamplers || (rejectAniso && info->anisotropyEnable)) { *out=VK_NULL_HANDLE; return VK_ERROR_OUT_OF_HOST_MEMORY; }
    return savedSampler(device,info,alloc,out);
}
static VkImageAspectFlags clearAspect;
static void VKAPI_CALL captureClear(VkCommandBuffer, uint32_t count, const VkClearAttachment *attachments, uint32_t, const VkClearRect *) { clearAspect = count ? attachments[count-1].aspectMask : 0; }
static PFN_vkCreateRenderPass savedRenderPass;
static PFN_vkCmdBeginRenderPass savedBeginRenderPass;
static std::unordered_map<VkRenderPass, VkImageAspectFlags> loadClearAspects;
static VkResult VKAPI_CALL captureRenderPass(VkDevice device, const VkRenderPassCreateInfo *info,
                                            const VkAllocationCallbacks *allocator, VkRenderPass *out) {
    const auto result=savedRenderPass(device,info,allocator,out);
    if (result==VK_SUCCESS) {
        VkImageAspectFlags aspects=0;
        const auto *depth=info->pSubpasses[0].pDepthStencilAttachment;
        if (depth && depth->attachment!=VK_ATTACHMENT_UNUSED) {
            const auto &attachment=info->pAttachments[depth->attachment];
            if (attachment.loadOp==VK_ATTACHMENT_LOAD_OP_CLEAR) aspects|=VK_IMAGE_ASPECT_DEPTH_BIT;
            if (attachment.stencilLoadOp==VK_ATTACHMENT_LOAD_OP_CLEAR) aspects|=VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        loadClearAspects[*out]=aspects;
    }
    return result;
}
static void VKAPI_CALL captureBeginRenderPass(VkCommandBuffer commands, const VkRenderPassBeginInfo *info, VkSubpassContents contents) {
    clearAspect=loadClearAspects[info->renderPass];
    savedBeginRenderPass(commands,info,contents);
}
static VkIndexType boundIndexType = VK_INDEX_TYPE_UINT32;
static void VKAPI_CALL countBarriers(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier *, uint32_t, const VkBufferMemoryBarrier *, uint32_t count, const VkImageMemoryBarrier *images) { ++barriers;
    for (uint32_t i=0;i<count;++i) if (images[i].image==narrowImage && narrowImage) {
        ++narrowBarriers; auto &r=images[i].subresourceRange;
        narrowRanges &= r.baseMipLevel==1 && r.levelCount==1 && r.baseArrayLayer==3 && r.layerCount==1;
    }
}
static void VKAPI_CALL countImageCopies(VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, const VkImageCopy *) { ++imageCopies; }
static void VKAPI_CALL countBufferCopies(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *) { ++bufferCopies; }
static void VKAPI_CALL captureIndex(VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType type) { boundIndexType = type; }
static PFN_vkDestroyImage savedDestroyImage;
static VkImage watchedImage;
static unsigned watchedDestroys, waitCalls, failWaitAt;
static VkResult VKAPI_CALL failQueueWait(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t) { return ++waitCalls==failWaitAt ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS; }
static VkResult VKAPI_CALL failDeviceWait(VkDevice) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
static void VKAPI_CALL watchDestroyImage(VkDevice device,VkImage image,const VkAllocationCallbacks *alloc) {
    if (image==watchedImage) ++watchedDestroys;
    savedDestroyImage(device,image,alloc);
}
static int checkDeferredImages() {
    Svga3VlknConfig cfg{}; cfg.forceMockBackend=true;
    auto *dev=svga3_vlkn_device_create(&cfg); CHECK(dev);
    auto &dispatch=dev->backend->dispatch();
    savedDestroyImage=dispatch.vkDestroyImage; dispatch.vkDestroyImage=watchDestroyImage;
    auto savedWait=dispatch.vkWaitForFences; auto savedIdle=dispatch.vkDeviceWaitIdle;
    SVGA3dSize size{4,4,1};
    for (bool volume : {false,true}) {
        CHECK(dev->surfaceMgr->defineSurface(1,0,SVGA3D_A8R8G8B8,&size,1)==SVGA3_VLKN_SUCCESS);
        CHECK(dev->backend->flushCommandBuffer()==SVGA3_VLKN_SUCCESS);
        auto *surface=dev->surfaceMgr->getSurface(1);
        watchedImage=surface->image(); watchedDestroys=waitCalls=0; failWaitAt=volume?2:1;
        surface->transitionLayout(dev->backend->getActiveCommandBuffer(),VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        dispatch.vkWaitForFences=failQueueWait;
        if (volume) CHECK(surface->ensureVolumeImage()!=SVGA3_VLKN_SUCCESS);
        else CHECK(dev->surfaceMgr->destroySurface(1)==SVGA3_VLKN_SUCCESS);
        CHECK(watchedDestroys==0);
        dispatch.vkDeviceWaitIdle=failDeviceWait;
        CHECK(dev->backend->waitIdle()!=SVGA3_VLKN_SUCCESS && watchedDestroys==0);
        dispatch.vkDeviceWaitIdle=savedIdle; dispatch.vkWaitForFences=savedWait;
        CHECK(dev->backend->waitIdle()==SVGA3_VLKN_SUCCESS && watchedDestroys==1);
        if (volume) CHECK(dev->surfaceMgr->destroySurface(1)==SVGA3_VLKN_SUCCESS);
    }
    dispatch.vkDestroyImage=savedDestroyImage;
    svga3_vlkn_device_destroy(dev);
    return 0;
}
static PFN_vkDestroyFramebuffer savedDestroyFramebuffer;
static unsigned framebufferDestroys;
static void VKAPI_CALL countFramebufferDestroys(VkDevice device, VkFramebuffer framebuffer,
                                                 const VkAllocationCallbacks *allocator) {
    ++framebufferDestroys;
    savedDestroyFramebuffer(device, framebuffer, allocator);
}

/* Invalidating a surface used by pending commands must not wait for the GPU:
 * its framebuffer is retired with the recording serial and destroyed exactly
 * once, after those commands complete. Even a failing fence wait is never hit. */
static int checkSurfaceInvalidationDefersDestruction() {
    Svga3VlknConfig cfg{};
    cfg.forceMockBackend = true;
    auto *dev = svga3_vlkn_device_create(&cfg);
    CHECK(dev);
    const SVGA3dSize size{4, 4, 1};
    const SVGA3dSize replacementSize{8, 8, 1};
    const uint32_t sid = 1;
    CHECK(dev->contextMgr->createContext(1) == SVGA3_VLKN_SUCCESS);
    auto *ctx = dev->contextMgr->getContext(1);
    auto &backend = *dev->backend;
    auto &dispatch = backend.dispatch();
    const auto savedWait = dispatch.vkWaitForFences;
    savedDestroyFramebuffer = dispatch.vkDestroyFramebuffer;
    dispatch.vkDestroyFramebuffer = countFramebufferDestroys;

    enum class Operation { Destroy, Redefine, RedefineV2, ConvertToVolume };
    for (const auto operation : {Operation::Destroy, Operation::Redefine,
                                 Operation::RedefineV2, Operation::ConvertToVolume}) {
        CHECK(svga3_vlkn_surface_define(dev, sid, 0, SVGA3D_A8R8G8B8, &size, 1) == SVGA3_VLKN_SUCCESS);
        CHECK(ctx->setRenderTarget(SVGA3D_RT_COLOR0, sid, 0, 0) == SVGA3_VLKN_SUCCESS);
        CHECK(ctx->clear(SVGA3D_CLEAR_COLOR, 0, 1, 0, nullptr, 0) == SVGA3_VLKN_SUCCESS);
        CHECK(backend.isRenderPassActive());
        framebufferDestroys = 0;
        waitCalls = 0;
        // Volume conversion copies the old image and may wait; the rest must not.
        const bool mayWait = operation == Operation::ConvertToVolume;
        failWaitAt = 1;
        if (!mayWait) dispatch.vkWaitForFences = failQueueWait;
        auto status = SVGA3_VLKN_ERROR_DEVICE_LOST;
        switch (operation) {
        case Operation::Destroy:
            status = svga3_vlkn_surface_destroy(dev, sid);
            break;
        case Operation::Redefine:
            status = svga3_vlkn_surface_define(dev, sid, 0, SVGA3D_A8R8G8B8, &replacementSize, 1);
            break;
        case Operation::RedefineV2:
            status = svga3_vlkn_surface_define_v2(dev, sid, 0, SVGA3D_A8R8G8B8, 0,
                                                 SVGA3D_TEX_FILTER_NONE, &replacementSize, 1);
            break;
        case Operation::ConvertToVolume:
            status = dev->surfaceMgr->ensureVolumeSurface(sid);
            break;
        }
        dispatch.vkWaitForFences = savedWait;
        CHECK(status == SVGA3_VLKN_SUCCESS && !backend.isDeviceLost());
        CHECK(mayWait || (waitCalls == 0 && framebufferDestroys == 0));
        // Destroyed memory stays charged until the commands using it finish.
        if (operation == Operation::Destroy) CHECK(backend.resourceBudgets().surfaceBytes() != 0);
        CHECK(backend.flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
        CHECK(framebufferDestroys == 1);
        if (dev->surfaceMgr->exists(sid)) CHECK(svga3_vlkn_surface_destroy(dev, sid) == SVGA3_VLKN_SUCCESS);
        CHECK(backend.flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
        CHECK(framebufferDestroys == 1 && !dev->surfaceMgr->exists(sid));
        CHECK(backend.resourceBudgets().surfaceBytes() == 0);
    }
    dispatch.vkDestroyFramebuffer = savedDestroyFramebuffer;
    svga3_vlkn_device_destroy(dev);
    std::puts("Surface invalidation defers framebuffer destruction past pending commands without waiting: PASS");
    return 0;
}

static unsigned lossSubmitCalls, lossResetCalls;
static PFN_vkQueueSubmit realLossSubmit;
static PFN_vkResetCommandBuffer realLossReset;
static VkResult VKAPI_CALL countLossSubmit(VkQueue q,uint32_t n,const VkSubmitInfo *info,VkFence fence) {
    ++lossSubmitCalls; return realLossSubmit(q,n,info,fence);
}
static VkResult VKAPI_CALL countLossReset(VkCommandBuffer cb,VkCommandBufferResetFlags flags) {
    ++lossResetCalls; return realLossReset(cb,flags);
}
static VkResult VKAPI_CALL loseQueueWait(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t) { return VK_ERROR_DEVICE_LOST; }
static VkResult VKAPI_CALL loseDeviceWait(VkDevice) { return VK_ERROR_DEVICE_LOST; }
static VkResult VKAPI_CALL loseBegin(VkCommandBuffer,const VkCommandBufferBeginInfo *) { return VK_ERROR_DEVICE_LOST; }
static VkResult VKAPI_CALL loseEnd(VkCommandBuffer) { return VK_ERROR_DEVICE_LOST; }
static int checkStickyLossModes() {
    for (unsigned mode=0;mode<4;++mode) {
        Svga3VlknConfig cfg{}; cfg.forceMockBackend=true;
        auto *dev=svga3_vlkn_device_create(&cfg); CHECK(dev);
        auto &backend=*dev->backend; auto &dispatch=backend.dispatch();
        realLossSubmit=dispatch.vkQueueSubmit; realLossReset=dispatch.vkResetCommandBuffer;
        dispatch.vkQueueSubmit=countLossSubmit; dispatch.vkResetCommandBuffer=countLossReset;
        lossSubmitCalls=lossResetCalls=0;
        uint64_t completed=backend.completedSubmissionSerial();
        if (mode==0) {
            dispatch.vkBeginCommandBuffer=loseBegin;
            CHECK(backend.getActiveCommandBuffer()==VK_NULL_HANDLE);
        } else {
            CHECK(backend.getActiveCommandBuffer()!=VK_NULL_HANDLE);
            if (mode==1) dispatch.vkEndCommandBuffer=loseEnd;
            if (mode==2) dispatch.vkWaitForFences=loseQueueWait;
            if (mode==3) {
                dispatch.vkDeviceWaitIdle=loseDeviceWait;
                CHECK(backend.waitIdle()==SVGA3_VLKN_ERROR_DEVICE_LOST);
            } else CHECK(backend.flushCommandBuffer()==SVGA3_VLKN_ERROR_DEVICE_LOST);
        }
        CHECK(backend.isDeviceLost() && !backend.cmdBufferRecording());
        CHECK(backend.completedSubmissionSerial()==completed && lossResetCalls==0);
        unsigned submitted=lossSubmitCalls;
        CHECK(submitted==((mode==2 || mode==3)?1u:0u));
        CHECK(backend.getActiveCommandBuffer()==VK_NULL_HANDLE);
        CHECK(backend.flushCommandBuffer()==SVGA3_VLKN_ERROR_DEVICE_LOST);
        CHECK(backend.waitIdle()==SVGA3_VLKN_ERROR_DEVICE_LOST);
        CHECK(lossSubmitCalls==submitted && lossResetCalls==0);
        svga3_vlkn_device_destroy(dev);
        CHECK(lossSubmitCalls==submitted && lossResetCalls==0);
    }
    std::puts("Device loss during begin/end/queue wait/device wait stays lost without resets or resubmits: PASS");
    return 0;
}
static uint64_t observedTimeout;
static unsigned unexpectedIdleCalls;
static VkResult VKAPI_CALL timeoutQueueWait(VkDevice, uint32_t, const VkFence *,
                                            VkBool32, uint64_t timeout) {
    observedTimeout = timeout;
    return VK_TIMEOUT;
}

static VkResult VKAPI_CALL unexpectedIdle(VkDevice) {
    ++unexpectedIdleCalls;
    return VK_ERROR_DEVICE_LOST;
}

static int checkBoundedWaits() {
    enum class WaitSite { Idle, Export, SlotReuse };
    for (const auto site : {WaitSite::Idle, WaitSite::Export, WaitSite::SlotReuse}) {
        Svga3VlknConfig cfg{};
        cfg.forceMockBackend = true;
        auto *dev = svga3_vlkn_device_create(&cfg);
        CHECK(dev);
        auto &backend = *dev->backend;
        svga3_vlkn_device_enable_bounded_waits(dev);
        int idleFd = 42;
        CHECK(svga3_vlkn_device_export_completion_fd(dev, &idleFd) == SVGA3_VLKN_SUCCESS);
        CHECK(idleFd == -1);
        CHECK(backend.getActiveCommandBuffer());
        const uint64_t completedBeforeWait = backend.completedSubmissionSerial();
        observedTimeout = 0;
        unexpectedIdleCalls = 0;
        backend.dispatch().vkWaitForFences = timeoutQueueWait;
        backend.dispatch().vkDeviceWaitIdle = unexpectedIdle;
        switch (site) {
        case WaitSite::Idle:
            CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_ERROR_DEVICE_LOST);
            break;
        case WaitSite::Export: {
            int fd = 42;
            CHECK(svga3_vlkn_device_export_completion_fd(dev, &fd) == SVGA3_VLKN_ERROR_DEVICE_LOST);
            CHECK(fd == -1);
            break;
        }
        case WaitSite::SlotReuse:
            for (unsigned i = 0; i < 128 && backend.getActiveCommandBuffer(); ++i)
                CHECK(backend.submitCommandBuffer() == SVGA3_VLKN_SUCCESS);
            break;
        }
        CHECK(observedTimeout > 0 && observedTimeout <= 2'000'000'000);
        CHECK(unexpectedIdleCalls == 0);
        CHECK(backend.completedSubmissionSerial() == completedBeforeWait);
        CHECK(!backend.getActiveCommandBuffer());
        CHECK(svga3_vlkn_device_reset(dev) == SVGA3_VLKN_ERROR_DEVICE_LOST);
        svga3_vlkn_device_destroy(dev);
    }
    std::puts("Bounded idle, export and slot waits retain pending submissions on timeout: PASS");
    return 0;
}

static int checkPresentDamageAndLinearReadback() {
    Svga3VlknConfig cfg{};
    cfg.forceMockBackend = true;
    auto *dev = svga3_vlkn_device_create(&cfg);
    CHECK(dev);
    unsigned updates = 0;
    Svga3HostAdapter adapter{};
    adapter.opaque = &updates;
    adapter.displayUpdate = [](void *opaque, int32_t, int32_t, int32_t, int32_t) {
        ++*static_cast<unsigned *>(opaque);
    };
    svga3_vlkn_device_set_host_adapter(dev, &adapter);
    std::array<uint8_t, 8192> vram{};
    CHECK(svga3_vlkn_device_set_framebuffer(dev, vram.data(), 0, vram.size(), 16, 16, 64, 32) ==
          SVGA3_VLKN_SUCCESS);
    auto &surfaces = *dev->surfaceMgr;
    const SVGA3dSize extent{16, 16, 1};
    CHECK(surfaces.defineSurface(1, 0, SVGA3D_A8R8G8B8, &extent, 1) == SVGA3_VLKN_SUCCESS);
    auto &image = *surfaces.getSurface(1);
    const auto &fb = dev->guestMem->getFramebuffer();
    const SVGA3dCopyRect first{0, 0, 8, 8, 0, 0}, overlap{1, 1, 8, 8, 0, 0};
    CHECK(surfaces.presentScanoutImage(image, fb, first, true) == SVGA3_VLKN_SUCCESS);
    CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
    CHECK(surfaces.presentScanoutImage(image, fb, overlap, true) == SVGA3_VLKN_SUCCESS);
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == 0);
    CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == 2);

    /* Always one more present in flight, far more of them than the pending
     * list holds: the display must still get an update every refresh or so. */
    const auto start = std::chrono::steady_clock::now();
    unsigned presents = 0;
    CHECK(surfaces.presentScanoutImage(image, fb, first, true) == SVGA3_VLKN_SUCCESS);
    while (presents < 1000 || std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100)) {
        CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
        CHECK(surfaces.presentScanoutImage(image, fb, first, true) == SVGA3_VLKN_SUCCESS);
        surfaces.deliverPresents(dev->guestMem.get());
        ++presents;
    }
    CHECK(updates > 2);
    CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
    surfaces.deliverPresents(dev->guestMem.get());

    /* The time limit releases finished damage only, never the present that is still running. */
    updates = 0;
    CHECK(surfaces.presentScanoutImage(image, fb, first, true) == SVGA3_VLKN_SUCCESS);
    CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
    CHECK(surfaces.presentScanoutImage(image, fb, overlap, true) == SVGA3_VLKN_SUCCESS);
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == 1);
    CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == 2);

    const SVGA3dSize row{16, 1, 1};
    CHECK(surfaces.defineSurface(2, 0, SVGA3D_A8R8G8B8, &row, 1) == SVGA3_VLKN_SUCCESS);
    auto &linear = *surfaces.getSurface(2);
    CHECK(linear.image());
    linear.addFlags(SVGA3D_SURFACE_HINT_VERTEXBUFFER);
    CHECK(linear.ensureBufferSize(16) == SVGA3_VLKN_SUCCESS);
    const uint8_t bytes[] = {7, 8, 9, 10};
    const auto length = static_cast<uint32_t>(sizeof(bytes));
    const auto capacity = static_cast<uint32_t>(linear.bufferSize());
    const SVGA3dBox upload{capacity - length, 0, 0, length, 1, 1};
    CHECK(linear.dmaUpload(0, &upload, bytes, length, true, 0) == SVGA3_VLKN_SUCCESS);
    CHECK(surfaces.presentScanoutImage(image, fb, first, true) == SVGA3_VLKN_SUCCESS);
    const uint64_t writeSerial = dev->backend->newestWorkSerial();
    std::fill_n(vram.begin(), 9, 0xa5);
    struct {
        uint32_t opcode, size;
        SVGA3dCmdSurfaceDMA dma;
        SVGA3dCopyBox box;
    } wire{SVGA_3D_CMD_SURFACE_DMA, sizeof(SVGA3dCmdSurfaceDMA) + sizeof(SVGA3dCopyBox),
           {{ {SVGA_GMR_FRAMEBUFFER, 0}, 8 }, {2, 0, 0}, SVGA3D_READ_HOST_VRAM},
           {capacity - length, 0, 0, 8, 1, 1, 0, 0, 0}};
    size_t consumed = 0;
    CHECK(svga3_vlkn_fifo_execute(dev, &wire, sizeof(wire), &consumed) == SVGA3_VLKN_SUCCESS);
    CHECK(dev->backend->completedSubmissionSerial() >= writeSerial);
    CHECK(std::equal(std::begin(bytes), std::end(bytes), vram.begin()));
    CHECK(std::all_of(vram.begin() + length, vram.begin() + 8, [](uint8_t b) { return b == 0; }));
    CHECK(vram[8] == 0xa5);

    CHECK(surfaces.presentScanoutImage(image, fb, first, true) == SVGA3_VLKN_SUCCESS);
    const unsigned beforeReset = updates;
    CHECK(svga3_vlkn_device_reset(dev) == SVGA3_VLKN_SUCCESS);
    surfaces.deliverPresents(dev->guestMem.get());
    CHECK(updates == beforeReset);
    svga3_vlkn_device_destroy(dev);
    std::puts("Overlapping and continuous presents, reset damage and linear scanout readback: PASS");
    return 0;
}

int main() {
    CHECK(checkPresentDamageAndLinearReadback() == 0);
    CHECK(checkStickyLossModes()==0);
    CHECK(checkBoundedWaits()==0);
    CHECK(checkDeferredImages()==0);
    CHECK(checkSurfaceInvalidationDefersDestruction()==0);
    Svga3VlknConfig cfg{}; cfg.forceMockBackend = true;
    auto *dev = svga3_vlkn_device_create(&cfg); CHECK(dev);
    CHECK(dev->contextMgr->createContext(1) == SVGA3_VLKN_SUCCESS);
    auto *ctx = dev->contextMgr->getContext(1);
    uint32_t pointCap = 0;
    CHECK(svga3_vlkn_query_cap(dev,SVGA3D_DEVCAP_MAX_POINT_SIZE,&pointCap));
    float pointSize; std::memcpy(&pointSize, &pointCap, sizeof(pointSize));
    CHECK(pointSize == 189.0f); /* mock device pointSizeRange[1] */
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSIZE,0x3f800000) == SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSIZE,0x41000000) == SVGA3_VLKN_SUCCESS); /* 8.0 */
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSIZE,0xbf800000) == SVGA3_VLKN_ERROR_INVALID_PARAM); /* -1.0 */
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSIZE,0x7fc00000) == SVGA3_VLKN_ERROR_INVALID_PARAM); /* NaN */
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSPRITEENABLE,1) == SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSPRITEENABLE,0) == SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_GAMMA,0x7fc00000) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setRenderState(SVGA3D_RS_OUTPUTGAMMA,0x7fc00000) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    uint32_t ffCap=1;
    for (auto cap : {SVGA3D_DEVCAP_MAX_LIGHTS,SVGA3D_DEVCAP_MAX_CLIP_PLANES})
        CHECK(svga3_vlkn_query_cap(dev,cap,&ffCap) && ffCap==0);
    CHECK(ctx->setRenderState(SVGA3D_RS_LIGHTINGENABLE,1)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setRenderState(SVGA3D_RS_CLIPPLANEENABLE,1)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setLightEnabled(0,1)==SVGA3_VLKN_ERROR_INVALID_PARAM && !ctx->isLightEnabled(0));
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_TEXTURETRANSFORMFLAGS,2)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setTextureStageState(1,SVGA3D_TS_COLOROP,SVGA3D_TC_MODULATE)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_COLOROP,SVGA3D_TC_ADD)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_COLOROP,SVGA3D_TC_MODULATE)==SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_query_cap(dev,SVGA3D_DEVCAP_MAX_TEXTURES,&ffCap) && ffCap==1);
    SVGA3dPrimitiveRange noTargetRange{};
    noTargetRange.primType=SVGA3D_PRIMITIVE_TRIANGLELIST; noTargetRange.primitiveCount=1;
    noTargetRange.indexArray.surfaceId=SVGA3D_INVALID_ID;
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,nullptr,0,&noTargetRange,1)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(ctx->setRenderTarget(SVGA3D_RT_DEPTH,9999,0,0)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->clear(SVGA3D_CLEAR_DEPTH,0,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setRenderTarget(SVGA3D_RT_DEPTH,SVGA3D_INVALID_ID,0,0)==SVGA3_VLKN_SUCCESS);
    for (uint32_t factor : {uint32_t(SVGA3D_BLENDOP_SRC1COLOR),uint32_t(SVGA3D_BLENDOP_INVSRC1COLOR),
        uint32_t(SVGA3D_BLENDOP_SRC1ALPHA),uint32_t(SVGA3D_BLENDOP_INVSRC1ALPHA),UINT32_MAX})
        CHECK(ctx->setRenderState(SVGA3D_RS_SRCBLEND,factor)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    auto &features=const_cast<VkPhysicalDeviceFeatures &>(dev->backend->features());
    auto savedFeatures=features;
    features.fillModeNonSolid=features.independentBlend=VK_FALSE;
    CHECK(ctx->setRenderState(SVGA3D_RS_FILLMODE,SVGA3D_FILLMODE_LINE)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    uint32_t maxTargets=0;
    CHECK(svga3_vlkn_query_cap(dev,SVGA3D_DEVCAP_MAX_RENDER_TARGETS,&maxTargets) && maxTargets==1);
    CHECK(ctx->setRenderTarget(SVGA3D_RT_COLOR1,1,0,0)==SVGA3_VLKN_ERROR_INVALID_PARAM);
    features=savedFeatures;
    SVGA3dZRange depthRange{0.25f,0.75f};
    CHECK(ctx->setZRange(&depthRange)==SVGA3_VLKN_SUCCESS);
    SVGA3dRect firstViewport{0,0,4,4}; CHECK(ctx->setViewport(&firstViewport)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->getZRange().min==0.25f && ctx->getZRange().max==0.75f);
    depthRange={-1,2}; CHECK(ctx->setZRange(&depthRange)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->getZRange().min==0 && ctx->getZRange().max==1);
    SVGA3dSize imageSize{4,4,1}, bufferSize{256,1,1};
    for (unsigned sid : {1u,2u,3u}) CHECK(dev->surfaceMgr->defineSurface(sid,0,SVGA3D_A8R8G8B8,&imageSize,1) == SVGA3_VLKN_SUCCESS);
    CHECK(dev->surfaceMgr->defineSurface(4,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&bufferSize,1) == SVGA3_VLKN_SUCCESS);
    CHECK(dev->surfaceMgr->defineSurface(5,SVGA3D_SURFACE_HINT_INDEXBUFFER,SVGA3D_BUFFER,&bufferSize,1) == SVGA3_VLKN_SUCCESS);
    for (auto format : {SVGA3D_UYVY,SVGA3D_YUY2,SVGA3D_NV12,SVGA3D_AYUV,SVGA3D_CxV8U8,SVGA3D_A2W10V10U10,SVGA3D_X8L8V8U8,static_cast<SVGA3dSurfaceFormat>(UINT32_MAX)})
        CHECK(dev->surfaceMgr->defineSurface(99,0,format,&imageSize,1) == SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT && !dev->surfaceMgr->getSurface(99));
    CHECK(dev->surfaceMgr->defineSurfaceV2(99,0,SVGA3D_A8R8G8B8,4,SVGA3D_TEX_FILTER_NONE,&imageSize,1) != SVGA3_VLKN_SUCCESS && !dev->surfaceMgr->getSurface(99));
    auto *old = dev->surfaceMgr->getSurface(1);
    auto oldImage = old->image();
    size_t budget = dev->backend->resourceBudgets().surfaceBytes();
    svga3_mock_fail_bind_image_memory(1);
    CHECK(dev->surfaceMgr->defineSurface(1,0,SVGA3D_A8R8G8B8,&imageSize,1) != SVGA3_VLKN_SUCCESS);
    CHECK(dev->surfaceMgr->getSurface(1) == old && old->image() == oldImage && dev->backend->resourceBudgets().surfaceBytes() == budget);
    svga3_mock_fail_bind_image_memory(1);
    CHECK(dev->surfaceMgr->defineSurfaceV2(1,0,SVGA3D_A8R8G8B8,1,SVGA3D_TEX_FILTER_LINEAR,&imageSize,1) != SVGA3_VLKN_SUCCESS);
    CHECK(dev->surfaceMgr->getSurface(1) == old && old->image() == oldImage && dev->backend->resourceBudgets().surfaceBytes() == budget);
    CHECK(ctx->setRenderTarget(SVGA3D_RT_COLOR0,1,0,0) == SVGA3_VLKN_SUCCESS);
    SVGA3dRect viewport{0,0,4,4}; CHECK(ctx->setViewport(&viewport) == SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_BIND_TEXTURE,3) == SVGA3_VLKN_SUCCESS);
    CHECK(dev->backend->flushCommandBuffer() == SVGA3_VLKN_SUCCESS);
    auto &dispatch = dev->backend->dispatch();
    auto savedBarrier = dispatch.vkCmdPipelineBarrier;
    auto savedImageCopy = dispatch.vkCmdCopyImage;
    auto savedBufferCopy = dispatch.vkCmdCopyBuffer;
    auto savedIndex = dispatch.vkCmdBindIndexBuffer;
    dispatch.vkCmdPipelineBarrier = countBarriers; dispatch.vkCmdCopyImage = countImageCopies;
    dispatch.vkCmdCopyBuffer = countBufferCopies; dispatch.vkCmdBindIndexBuffer = captureIndex;
    auto srcLayout = old->currentLayout(), dstLayout = dev->surfaceMgr->getSurface(2)->currentLayout();
    SVGA3dCopyBox boxes[2]{{0,0,0,1,1,1,0,0,0},{4,0,0,1,1,1,0,0,0}};
    CHECK(dev->surfaceMgr->copy(1,2,boxes,2) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(!barriers && !imageCopies && !bufferCopies && old->currentLayout() == srcLayout && dev->surfaceMgr->getSurface(2)->currentLayout() == dstLayout);
    boxes[1].x = dev->surfaceMgr->getSurface(5)->bufferSize(); boxes[1].w = 4;
    CHECK(dev->surfaceMgr->copy(4,5,boxes,2) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(!barriers && !bufferCopies);
    SVGA3dVertexDecl decl{};
    decl.identity.type = SVGA3D_DECLTYPE_FLOAT3; decl.identity.usage = SVGA3D_DECLUSAGE_POSITION;
    decl.array.surfaceId = 4; decl.array.stride = UINT32_MAX;
    SVGA3dPrimitiveRange range{};
    range.primType = SVGA3D_PRIMITIVE_TRIANGLELIST; range.primitiveCount = 1;
    range.indexArray.surfaceId = SVGA3D_INVALID_ID;
    auto *texture = dev->surfaceMgr->getSurface(3); auto textureLayout = texture->currentLayout();
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(!barriers && texture->currentLayout() == textureLayout);
    decl.array.stride = 12; decl.identity.type = static_cast<SVGA3dDeclType>(UINT32_MAX);
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_ERROR_INVALID_PARAM && !barriers);
    decl.identity.type = SVGA3D_DECLTYPE_FLOAT3;
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSPRITEENABLE, 1) == SVGA3_VLKN_SUCCESS);
    auto points = range;
    points.primType = SVGA3D_PRIMITIVE_POINTLIST;
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_POINTLIST, &decl, 1, &points, 1) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
    CHECK(ctx->setRenderState(SVGA3D_RS_POINTSPRITEENABLE, 0) == SVGA3_VLKN_SUCCESS);
    range.indexArray.surfaceId = 5; range.indexWidth = 2; range.indexArray.stride = 4;
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_ERROR_INVALID_PARAM && !barriers);
    range.indexArray.stride = 0;
    SVGA3dVertexDecl duplicate[2]{decl,decl};
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,duplicate,2,&range,1)==SVGA3_VLKN_ERROR_INVALID_PARAM && !barriers);
    duplicate[1].identity.usage=SVGA3D_DECLUSAGE_TEXCOORD; duplicate[1].identity.usageIndex=8;
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,duplicate,2,&range,1)==SVGA3_VLKN_ERROR_INVALID_PARAM && !barriers);
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_SUCCESS && boundIndexType == VK_INDEX_TYPE_UINT16);
    savedSampler=dispatch.vkCreateSampler; dispatch.vkCreateSampler=captureSampler;
    CHECK(ctx->setTexture(0,3)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_MINFILTER,SVGA3D_TEX_FILTER_ANISOTROPIC)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_MAGFILTER,SVGA3D_TEX_FILTER_ANISOTROPIC)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL,UINT32_MAX)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS);
    CHECK(samplerInfo.minFilter==VK_FILTER_LINEAR && samplerInfo.magFilter==VK_FILTER_LINEAR && samplerInfo.anisotropyEnable && samplerInfo.maxAnisotropy==16);
    features.samplerAnisotropy=VK_FALSE;
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL,123)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS && !samplerInfo.anisotropyEnable);
    CHECK(svga3_vlkn_query_cap(dev,SVGA3D_DEVCAP_MAX_TEXTURE_ANISOTROPY,&maxTargets) && maxTargets==1);
    features=savedFeatures; rejectAniso=true;
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL,124)==SVGA3_VLKN_SUCCESS);
    samplerAttempts=0;
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS && samplerAttempts==2 && !samplerInfo.anisotropyEnable);
    rejectAllSamplers=true;
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL,125)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)!=SVGA3_VLKN_SUCCESS);
    rejectAniso=rejectAllSamplers=false; samplerAttempts=0;
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS && samplerAttempts==1);
    CHECK(ctx->setTextureStageState(0,SVGA3D_TS_ADDRESSU,SVGA3D_TEX_ADDRESS_MIRRORONCE)==SVGA3_VLKN_SUCCESS);
    CHECK(ctx->draw(SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS && samplerInfo.addressModeU==VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    dispatch.vkCreateSampler=savedSampler;
    SVGA3dSize mipSizes[2]{{4,4,1},{2,2,1}};
    for (auto format : {SVGA3D_DXT1,SVGA3D_Z_D16}) {
        CHECK(dev->surfaceMgr->defineSurface(98,0,format,mipSizes,2)==SVGA3_VLKN_SUCCESS);
        uint64_t serial=dev->backend->recordingSerial();
        CHECK(dev->surfaceMgr->generateMipmaps(98,SVGA3D_TEX_FILTER_LINEAR)==SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT && dev->backend->recordingSerial()==serial);
    }
    CHECK(dev->surfaceMgr->defineSurface(98,0,SVGA3D_A8R8G8B8,mipSizes,2)==SVGA3_VLKN_SUCCESS);
    auto savedProperties=dispatch.vkGetPhysicalDeviceFormatProperties;
    dispatch.vkGetPhysicalDeviceFormatProperties=noBlitProperties;
    uint64_t serial=dev->backend->recordingSerial();
    CHECK(dev->surfaceMgr->generateMipmaps(98,SVGA3D_TEX_FILTER_LINEAR)==SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT && dev->backend->recordingSerial()==serial);
    dispatch.vkGetPhysicalDeviceFormatProperties=noFormatProperties;
    CHECK(dev->surfaceMgr->defineSurface(99,0,SVGA3D_V8U8,&imageSize,1)==SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT);
    uint32_t signedCap=1;
    CHECK(svga3_vlkn_query_cap(dev,SVGA3D_DEVCAP_SURFACEFMT_BUMPU8V8,&signedCap) && signedCap==0);
    dispatch.vkGetPhysicalDeviceFormatProperties=savedProperties;
    CHECK(svga3_vlkn_query_cap(dev,SVGA3D_DEVCAP_AUTOGENMIPMAPS,&signedCap) && signedCap==0);
    auto savedClear = dispatch.vkCmdClearAttachments;
    dispatch.vkCmdClearAttachments = captureClear;
    // Observe cleared aspects for both attachment load clears and rectangle
    // clears, without requiring either command encoding.
    savedRenderPass=dispatch.vkCreateRenderPass;
    savedBeginRenderPass=dispatch.vkCmdBeginRenderPass;
    dispatch.vkCreateRenderPass=captureRenderPass;
    dispatch.vkCmdBeginRenderPass=captureBeginRenderPass;
    for (auto format : {SVGA3D_Z_D16,SVGA3D_Z_D24X8,SVGA3D_Z_D24S8}) {
        CHECK(dev->surfaceMgr->defineSurface(6,SVGA3D_SURFACE_HINT_DEPTHSTENCIL,format,&imageSize,1) == SVGA3_VLKN_SUCCESS);
        CHECK(ctx->setRenderTarget(SVGA3D_RT_DEPTH,6,0,0) == SVGA3_VLKN_SUCCESS);
        clearAspect = 0;
        CHECK(ctx->clear(static_cast<SVGA3dClearFlag>(SVGA3D_CLEAR_DEPTH|SVGA3D_CLEAR_STENCIL),0,1,3,nullptr,0) == SVGA3_VLKN_SUCCESS);
        CHECK(clearAspect == (format != SVGA3D_Z_D24S8 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT));
    }
    CHECK(dev->surfaceMgr->defineSurface(699,0,SVGA3D_Z_D15S1,&imageSize,1)==SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT);
    CHECK(dev->surfaceMgr->defineSurface(699,0,SVGA3D_Z_DF24,&imageSize,1)==SVGA3_VLKN_SUCCESS);
    CHECK(!svga3_vlkn::svga3_format_has_stencil(SVGA3D_Z_DF24));
    dev->surfaceMgr->destroySurface(699);
    CHECK(!svga3_vlkn::svga3_format_has_stencil(SVGA3D_Z_D15S1));
    dev->contextMgr->endAllRenderPasses();
    SVGA3dSize cubeMips[12];
    for (unsigned i=0;i<12;++i) cubeMips[i]={i%2 ? 2u : 4u,i%2 ? 2u : 4u,1};
    CHECK(dev->surfaceMgr->defineSurface(700,SVGA3D_SURFACE_CUBEMAP,SVGA3D_A8R8G8B8,cubeMips,12)==SVGA3_VLKN_SUCCESS);
    auto *cube=dev->surfaceMgr->getSurface(700); narrowImage=cube->image();
    SVGA3dBox tile{0,0,0,2,2,1}; uint32_t data[4]={1,2,3,4};
    CHECK(cube->dmaUpload(1,&tile,data,8,false,3)==SVGA3_VLKN_SUCCESS);
    const void *mapped=nullptr; size_t pitch=0;
    { std::unique_lock<std::mutex> lock;
      CHECK(cube->dmaDownloadToStaging(1,&tile,&mapped,&pitch,lock,3)==SVGA3_VLKN_SUCCESS); }
    CHECK(narrowRanges && narrowBarriers==3);
    CHECK(cube->subresourceLayout(0,0)==VK_IMAGE_LAYOUT_UNDEFINED && cube->subresourceLayout(1,3)==VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    narrowImage=VK_NULL_HANDLE;
    cube->transitionLayout(dev->backend->getActiveCommandBuffer(),VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(cube->currentLayout()==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    dispatch.vkCmdClearAttachments = savedClear;
    dispatch.vkCreateRenderPass=savedRenderPass;
    dispatch.vkCmdBeginRenderPass=savedBeginRenderPass;
    loadClearAspects.clear();
    dispatch.vkCmdPipelineBarrier = savedBarrier; dispatch.vkCmdCopyImage = savedImageCopy;
    dispatch.vkCmdCopyBuffer = savedBufferCopy; dispatch.vkCmdBindIndexBuffer = savedIndex;
    svga3_vlkn_device_destroy(dev);
    std::puts("Atomic surface replacement/copy, early draw validation and indexWidth: PASS");
}
