/* Mock-backed checks of the DX pipeline cache: creations over a repeated frame,
 * the device-wide bounds, and that nothing in use is destroyed or found again. */
#include "svga3_device.h"
#include "svga3_dx.h"
#include "svga3_gb.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

constexpr size_t maxPipelines = 1024, maxShaderBytes = 32 * 1024 * 1024;
constexpr uint64_t ramBase = 0x100000;
static std::vector<uint8_t> ram(16 * 4096);

static PFN_vkCreateGraphicsPipelines savedCreate;
static PFN_vkDestroyPipeline savedDestroy;
static PFN_vkCreateFramebuffer savedFramebuffer;
static PFN_vkCmdBindPipeline savedBind;
static PFN_vkQueueSubmit savedSubmit;
static PFN_vkCreateShaderModule savedModule;
static size_t created, framebuffers, moduleBytes;
static std::set<VkPipeline> live, recorded;
static VkPipeline bound;
static bool destroyedInUse;

static VkResult VKAPI_CALL countCreate(VkDevice device, VkPipelineCache cache, uint32_t count,
                                       const VkGraphicsPipelineCreateInfo *info,
                                       const VkAllocationCallbacks *alloc, VkPipeline *out)
{
    const auto result = savedCreate(device, cache, count, info, alloc, out);
    if (result == VK_SUCCESS) {
        created += count;
        live.insert(out, out + count);
    }
    return result;
}

static void VKAPI_CALL countDestroy(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *alloc)
{
    destroyedInUse |= recorded.count(pipeline) || !live.erase(pipeline);
    savedDestroy(device, pipeline, alloc);
}

static VkResult VKAPI_CALL countFramebuffer(VkDevice device, const VkFramebufferCreateInfo *info,
                                            const VkAllocationCallbacks *alloc, VkFramebuffer *out)
{
    ++framebuffers;
    return savedFramebuffer(device, info, alloc, out);
}

static VkResult VKAPI_CALL countModule(VkDevice device, const VkShaderModuleCreateInfo *info,
                                       const VkAllocationCallbacks *alloc, VkShaderModule *out)
{
    moduleBytes += info->codeSize;
    return savedModule(device, info, alloc, out);
}

static void VKAPI_CALL trackBind(VkCommandBuffer commands, VkPipelineBindPoint point, VkPipeline pipeline)
{
    bound = pipeline;
    recorded.insert(pipeline);
    savedBind(commands, point, pipeline);
}

static VkResult VKAPI_CALL trackSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *info, VkFence fence)
{
    // The mock completes submitted work at once.
    recorded.clear();
    return savedSubmit(queue, count, info, fence);
}

static Svga3VlknDevice *dev;

static bool execute(uint32_t cid, const std::vector<uint32_t> &words)
{
    size_t offset = 0;
    return svga3_vlkn_command_buffer_execute(dev, cid, words.data(), words.size() * 4, &offset) == SVGA3_VLKN_SUCCESS;
}

// The sample mask is pipeline state, so each value needs its own pipeline.
static bool drawWithMask(uint32_t cid, uint32_t mask)
{
    return execute(cid, {1162, 24, SVGA3D_INVALID_ID, 0, 0, 0, 0, mask, 1152, 8, 3, 0});
}

static bool defineShader(uint32_t cid, uint32_t id, uint32_t type, uint32_t bytes, uint32_t offset)
{
    return execute(cid, {1201, 12, id, type, bytes, 1203, 16, cid, id, 1, offset, 1150, 8, id, type});
}

int main()
{
    Svga3VlknConfig cfg{};
    cfg.forceMockBackend = true;
    dev = svga3_vlkn_device_create(&cfg);
    CHECK(dev && svga3_vlkn_device_set_guest_backed(dev, true) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_map_guest_ram(dev, ramBase, ram.data(), ram.size()) == SVGA3_VLKN_SUCCESS);

    const uint32_t vs[] = {
        0x10040, 7, 0x04000067, 0x001020f2, 0, 1, 0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 1, 15, 3, 0,
    };
    uint32_t ps[] = {
        0x40, 14, 0x03000065, 0x001020f2, 0,
        0x08000036, 0x001020f2, 0, 0x00004002, 0, 0x3f800000, 0, 0x3f800000, 0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
    };
    // A long pixel shader: many instructions with distinct constants.
    std::vector<uint32_t> longPs(ps, ps + 5);
    longPs.insert(longPs.end(), {0x02000068, 2, 0x08000036, 0x001000f2, 0, 0x00004002, 1, 2, 3, 4});
    for (uint32_t value = 0; longPs.size() < 3900; value += 4)
        longPs.insert(longPs.end(), {0x0c000032, 0x001000f2, 1, 0x00100e46, 0, 0x00100e46, 0, 0x00004002,
                                     value + 5, value + 6, value + 7, value + 8});
    longPs.insert(longPs.end(), ps + 5, ps + 14);
    longPs[1] = uint32_t(longPs.size());
    longPs.insert(longPs.end(), std::begin(ps) + 14, std::end(ps));
    const uint32_t longBytes = uint32_t(longPs.size() * 4);
    memcpy(ram.data(), vs, sizeof(vs));
    memcpy(ram.data() + 256, ps, sizeof(ps));
    ps[9] = 0x3f800000;
    memcpy(ram.data() + 512, ps, sizeof(ps));
    memcpy(ram.data() + 4096, longPs.data(), longBytes);
    const Svga3GbDefineMob64 mob{1, SVGA3D_MOBFMT_RANGE, ramBase / 4096, uint32_t(ram.size())};
    uint32_t mobPacket[2 + sizeof(mob) / 4] = {1135, sizeof(mob)};
    memcpy(mobPacket + 2, &mob, sizeof(mob));
    size_t consumed = 0;
    CHECK(svga3_vlkn_fifo_execute(dev, mobPacket, sizeof(mobPacket), &consumed) == SVGA3_VLKN_SUCCESS);
    SVGA3dSize extent{16, 16, 1};
    CHECK(svga3_vlkn_surface_define(dev, 1, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_R8G8B8A8_UNORM,
                                   &extent, 1) == SVGA3_VLKN_SUCCESS);

    auto defineContext = [&](uint32_t cid) {
        return execute(SVGA3D_INVALID_ID, {1143, 4, cid}) &&
            defineShader(cid, 1, 1, sizeof(vs), 0) && defineShader(cid, 2, 2, sizeof(ps), 256) &&
            execute(cid, {1187, 28, 1, 1, SVGA3D_R8G8B8A8_UNORM, 3, 0, 0, 1, 1161, 8, SVGA3D_INVALID_ID, 1,
                          1160, 4, SVGA3D_PRIMITIVE_TRIANGLELIST,
                          1174, 28, 0, 0, 0, 0x41800000, 0x41800000, 0, 0x3f800000});
    };
    CHECK(defineContext(1) && defineContext(2));

    auto &vk = dev->backend->dispatch();
    savedCreate = vk.vkCreateGraphicsPipelines; vk.vkCreateGraphicsPipelines = countCreate;
    savedDestroy = vk.vkDestroyPipeline; vk.vkDestroyPipeline = countDestroy;
    savedFramebuffer = vk.vkCreateFramebuffer; vk.vkCreateFramebuffer = countFramebuffer;
    savedBind = vk.vkCmdBindPipeline; vk.vkCmdBindPipeline = trackBind;
    savedSubmit = vk.vkQueueSubmit; vk.vkQueueSubmit = trackSubmit;
    savedModule = vk.vkCreateShaderModule; vk.vkCreateShaderModule = countModule;

    // A repeated frame of 64 pipelines creates each of them once.
    for (uint32_t frame = 0; frame < 4; ++frame) {
        if (frame == 2) framebuffers = 0;
        for (uint32_t i = 1; i <= 64; ++i) CHECK(drawWithMask(1, i));
        CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS);
    }
    CHECK(created == 64 && live.size() == 64);
    CHECK(framebuffers == 0);

    // The bound covers all contexts and evicts the least recently used pipeline.
    CHECK(drawWithMask(1, 1));
    const auto kept = bound;
    for (uint32_t i = 1; i < maxPipelines; ++i) CHECK(drawWithMask(1 + i % 2, 1000 + i));
    CHECK(created == 64 + maxPipelines - 1);
    CHECK(drawWithMask(1, 1) && bound == kept);
    CHECK(drawWithMask(2, 1) && bound != kept);
    CHECK(created == 64 + maxPipelines);
    CHECK(drawWithMask(1, 1001 + 1) && drawWithMask(1, 1000 + 2));
    for (uint32_t i = 0; i < 3 * maxPipelines; ++i) {
        CHECK(drawWithMask(1 + i % 2, 10000 + i));
        // Pipelines replaced in the open batch stay alive until it completes.
        CHECK(live.size() <= maxPipelines + 64);
    }
    CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS);
    CHECK(live.size() == maxPipelines && !destroyedInUse);

    // Destroying a context releases its pipelines only. A new context can get the same address.
    CHECK(execute(SVGA3D_INVALID_ID, {1144, 4, 2}) && svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS);
    CHECK(live.size() == maxPipelines / 2 && !destroyedInUse);
    size_t before = created;
    CHECK(defineContext(2) && drawWithMask(2, 10000 + 3 * maxPipelines - 1) && created == before + 1);

    // A redefined shader id gets a new pipeline, also when only the bound code changes.
    CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS && drawWithMask(2, 7));
    auto old = bound;
    CHECK(execute(2, {1202, 4, 2}) && defineShader(2, 2, 2, sizeof(ps), 512));
    CHECK(drawWithMask(2, 7) && bound != old);
    old = bound;
    CHECK(execute(2, {1203, 16, 2, 2, 1, 512}) && drawWithMask(2, 7) && bound == old);
    CHECK(execute(2, {1203, 16, 2, 2, 1, 256}) && drawWithMask(2, 7) && bound != old);
    // Destroying a shader without code does not release pipelines without that stage.
    old = bound;
    before = live.size();
    CHECK(execute(2, {1201, 12, 9, 2, sizeof(ps), 1202, 4, 9}) && live.size() == before);
    CHECK(drawWithMask(2, 7) && bound == old);
    // Only a few replaced pipelines stay, but none goes before its commands complete.
    for (uint32_t i = 0; i < 40; ++i)
        CHECK(execute(2, {1203, 16, 2, 2, 1, i % 2 ? 256u : 512u}) && drawWithMask(2, 7) && bound != old);
    CHECK(recorded.size() > 40 && !destroyedInUse);
    CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS && live.size() <= before + 16);
    CHECK(execute(SVGA3D_INVALID_ID, {1144, 4, 2}) && live.size() == maxPipelines / 2);

    // An emptied shader table makes every pipeline of the context unreachable.
    CHECK(execute(SVGA3D_INVALID_ID, {1207, 16, 1, 1, 10, 0}));
    CHECK(live.empty() && !destroyedInUse);

    // Long shaders reach the byte bound before the pipeline count.
    CHECK(defineShader(1, 1, 1, sizeof(vs), 0) && defineShader(1, 2, 2, longBytes, 4096));
    moduleBytes = 0;
    CHECK(drawWithMask(1, 1));
    const size_t pipelineBytes = moduleBytes;
    for (uint32_t i = 2; i <= maxPipelines; ++i) CHECK(drawWithMask(1, i));
    CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS && !destroyedInUse);
    CHECK(live.size() == maxShaderBytes / pipelineBytes && live.size() < maxPipelines);

    CHECK(svga3_vlkn_device_reset(dev) == SVGA3_VLKN_SUCCESS && live.empty() && !destroyedInUse);
    svga3_vlkn_device_destroy(dev);
    std::puts("DX pipeline cache reuse, bounds, replacement and lifetime: PASS");
}
