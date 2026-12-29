/* SPDX-License-Identifier: GPL-2.0-or-later */
// What a window resize sends: new surfaces bound to new MOBs, cleared or
// copied over, and the old ones destroyed. Counts the waits and uploads, and
// checks that contents the guest can see never depend on when a bind uploads.
#include "svga3_device.h"
#include "svga3_dx.h"
#include "svga3_gb.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <unistd.h>
#include <vector>

static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static struct { unsigned fences, waits, submits, uploads; } calls;
static PFN_vkCreateFence createFence;
static PFN_vkWaitForFences waitForFences;
static PFN_vkDeviceWaitIdle deviceWaitIdle;
static PFN_vkQueueSubmit queueSubmit;
static PFN_vkCmdCopyBufferToImage copyBufferToImage;

static VKAPI_ATTR VkResult VKAPI_CALL countFence(VkDevice d, const VkFenceCreateInfo *i, const VkAllocationCallbacks *a, VkFence *f)
{ ++calls.fences; return createFence(d, i, a, f); }
static VKAPI_ATTR VkResult VKAPI_CALL countWait(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t t)
{ if (t) ++calls.waits; return waitForFences(d, n, f, all, t); }
static VKAPI_ATTR VkResult VKAPI_CALL countIdle(VkDevice d) { ++calls.waits; return deviceWaitIdle(d); }
static VKAPI_ATTR VkResult VKAPI_CALL countSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f)
{ ++calls.submits; return queueSubmit(q, n, s, f); }
static VKAPI_ATTR void VKAPI_CALL countUpload(VkCommandBuffer c, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r)
{ calls.uploads += n; copyBufferToImage(c, b, i, l, n, r); }

static constexpr uint32_t cid = 4, size = 64, pages = size * size * 4 / 4096, invalid = SVGA3D_INVALID_ID;
static constexpr uint32_t red = 0xFF0000FF, green = 0xFF00FF00;      /* R8G8B8A8 */
static constexpr uint64_t ramBase = 0x100000;
static std::vector<uint32_t> ram(64 * 1024);                          /* 64 pages */
using Pixels = std::vector<uint32_t>;
using Commands = std::vector<uint32_t>;

static uint32_t *mobPixels(uint32_t mob) { return ram.data() + mob * pages * 1024; }
static void fill(uint32_t mob, uint32_t seed) { for (uint32_t i = 0; i < size * size; ++i) mobPixels(mob)[i] = seed + i; }
static Pixels contents(uint32_t mob) { return {mobPixels(mob), mobPixels(mob) + size * size}; }

static Commands operator+(Commands a, const Commands &b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static Commands command(uint32_t id, Commands body) { return Commands{id, uint32_t(body.size() * 4)} + body; }
static uint32_t bits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

static Commands defineMob(uint32_t mob)
{ return command(SVGA_3D_CMD_DEFINE_GB_MOB64, {mob, SVGA3D_MOBFMT_RANGE, uint32_t(ramBase / 4096) + mob * pages, 0, pages * 4096}); }
static Commands destroyMob(uint32_t mob) { return command(SVGA_3D_CMD_DESTROY_GB_MOB, {mob}); }
static Commands bind(uint32_t sid, uint32_t mob) { return command(SVGA_3D_CMD_BIND_GB_SURFACE, {sid, mob}); }
static Commands update(uint32_t sid, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return command(SVGA_3D_CMD_UPDATE_GB_IMAGE, {sid, 0, 0, x, y, 0, w, h, 1}); }
static Commands readback(uint32_t sid) { return command(SVGA_3D_CMD_READBACK_GB_IMAGE, {sid, 0, 0}); }
static Commands clearGreen(uint32_t sid)
{ return command(SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW, {sid, 0, bits(1), 0, bits(1)}); }
static Commands clearDepth(uint32_t sid, uint32_t flags, uint32_t stencil, float depth)
{ return command(SVGA_3D_CMD_DX_CLEAR_DEPTH_STENCIL_VIEW, {flags | stencil << 16, sid, bits(depth)}); }
static Commands copy(uint32_t dst, uint32_t src, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return command(SVGA_3D_CMD_DX_PRED_COPY_REGION, {dst, 0, src, 0, x, y, 0, w, h, 1, x, y, 0}); }

int main() {
    Svga3VlknConfig config{};
    config.enableValidationLayers = true;
    auto *dev = svga3_vlkn_device_create(&config);
    if (!dev) { std::puts("no Vulkan device"); return 1; }
    auto &backend = *dev->backend;
    auto &vk = backend.dispatch();
    createFence = vk.vkCreateFence; vk.vkCreateFence = countFence;
    waitForFences = vk.vkWaitForFences; vk.vkWaitForFences = countWait;
    deviceWaitIdle = vk.vkDeviceWaitIdle; vk.vkDeviceWaitIdle = countIdle;
    queueSubmit = vk.vkQueueSubmit; vk.vkQueueSubmit = countSubmit;
    copyBufferToImage = vk.vkCmdCopyBufferToImage; vk.vkCmdCopyBufferToImage = countUpload;

    CHECK(svga3_vlkn_device_set_guest_backed(dev, true) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_map_guest_ram(dev, ramBase, ram.data(), ram.size() * 4) == SVGA3_VLKN_SUCCESS);
    auto fifo = [&](const Commands &c) {
        size_t consumed = 0;
        return svga3_vlkn_fifo_execute(dev, c.data(), c.size() * 4, &consumed);
    };
    auto submit = [&](const Commands &c) {
        size_t offset = 0;
        return svga3_vlkn_command_buffer_execute(dev, cid, c.data(), c.size() * 4, &offset);
    };
    auto run = [&](const Commands &c) { return submit(c) == SVGA3_VLKN_SUCCESS; };
    auto fence = [&] {
        int fd = -1;
        const bool ok = svga3_vlkn_device_export_completion_fd(dev, &fd) == SVGA3_VLKN_SUCCESS;
        if (fd >= 0) close(fd);
        return ok;
    };
    auto pixels = [&](uint32_t sid) {
        Pixels out(size * size);
        CHECK(svga3_vlkn_surface_dma_download(dev, sid, 0, nullptr, out.data(), size * 4) == SVGA3_VLKN_SUCCESS);
        return out;
    };
    const Pixels allGreen(size * size, green);

    CHECK(fifo(command(SVGA_3D_CMD_DX_DEFINE_CONTEXT, {cid})) == SVGA3_VLKN_SUCCESS);
    for (uint32_t mob = 1; mob <= 8; ++mob) CHECK(run(defineMob(mob)));
    auto color = [](uint32_t sid, uint32_t mips = 1) {
        return command(SVGA_3D_CMD_DEFINE_GB_SURFACE,
                       {sid, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_R8G8B8A8_UNORM, mips, 0, 0, size, size, 1}) +
               command(SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW, {sid, sid, SVGA3D_R8G8B8A8_UNORM, 3, 0, 0, 1});
    };
    /* Surface 1 is the target under test, 2 a red source. */
    CHECK(run(color(1) + color(2)));
    CHECK(run(command(SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW, {2, bits(1), 0, 0, bits(1)})));

    /* A full clear or copy replaces everything a bind would have uploaded. */
    fill(1, 0x01000000);
    calls = {};
    CHECK(run(bind(1, 1) + clearGreen(1)) && fence());
    CHECK(calls.uploads == 0);
    CHECK(pixels(1) == allGreen);
    calls = {};
    CHECK(run(bind(1, 1)) && run(copy(1, 2, 0, 0, size, size)) && fence());
    CHECK(calls.uploads == 0);
    CHECK(pixels(1) == Pixels(size * size, red));

    /* Without one, the contents arrive, whoever asks first. */
    fill(1, 0x02000000);
    CHECK(run(bind(1, 1)));
    CHECK(pixels(1) == contents(1));
    CHECK(run(bind(2, 1) + copy(1, 2, 0, 0, size, size) + bind(1, invalid)));
    CHECK(pixels(1) == contents(1) && pixels(2) == contents(1));
    CHECK(run(command(SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW, {2, bits(1), 0, 0, bits(1)})));

    /* A partial copy leaves the MOB's texels around its box. */
    const uint32_t boxes[][4] = {{8, 16, 24, 8}, {0, 0, 10, size}, {0, 50, size, 14}, {63, 63, 1, 1}};
    for (const auto &b : boxes) {
        CHECK(run(clearGreen(1)));
        CHECK(run(bind(1, 1) + copy(1, 2, b[0], b[1], b[2], b[3])));
        Pixels expected = contents(1);
        for (uint32_t y = b[1]; y < b[1] + b[3]; ++y)
            std::fill_n(expected.begin() + y * size + b[0], b[2], red);
        CHECK(pixels(1) == expected);
    }
    /* A copy that is refused replaces nothing. */
    CHECK(run(bind(1, 1)) && !run(copy(1, 2, 0, 0, size + 1, size)));
    CHECK(pixels(1) == contents(1));

    /* These end the guest's obligation to keep the pages as they were. */
    const std::function<bool()> release[] = {
        fence,
        [&] { return run(bind(1, invalid)); },
        [&] { return run(destroyMob(1)); },
        [&] { return run(defineMob(1)); },
        [&] { return run(readback(1)); },
        [&] { return fifo(command(SVGA_3D_CMD_DX_BIND_CONTEXT, {cid, invalid, 0})) == SVGA3_VLKN_SUCCESS; },
        [&] { submit(command(SVGA_3D_CMD_DX_DRAW, {3, 0})); return true; },   /* no shaders: only the upload matters */
        [&] { return svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS; },
        [&] {
            return svga3_vlkn_device_unmap_guest_ram(dev, ramBase) == SVGA3_VLKN_SUCCESS &&
                   svga3_vlkn_device_map_guest_ram(dev, ramBase, ram.data(), ram.size() * 4) == SVGA3_VLKN_SUCCESS;
        },
    };
    for (const auto &done : release) {
        CHECK(run(defineMob(1) + clearGreen(1)));
        fill(1, 0x03000000);
        const Pixels bound = contents(1);
        CHECK(run(bind(1, 1)) && done());
        fill(1, 0x04000000);
        CHECK(pixels(1) == bound);
    }
    CHECK(run(defineMob(1)));

    /* Older guests send commands through the FIFO: uploaded at once. */
    fill(1, 0x05000000);
    const Pixels bound = contents(1);
    CHECK(fifo(bind(1, 1)) == SVGA3_VLKN_SUCCESS);
    fill(1, 0x06000000);
    CHECK(pixels(1) == bound);

    /* An update of one box after a bind still leaves the rest valid. */
    CHECK(run(clearGreen(1) + bind(1, 1)));
    mobPixels(1)[5 * size + 5] = red;
    CHECK(run(update(1, 5, 5, 1, 1)));
    CHECK(pixels(1) == contents(1));
    mobPixels(1)[6 * size + 6] = red;
    CHECK(run(clearGreen(1) + update(1, 6, 6, 1, 1)));
    Pixels expected = allGreen;
    expected[6 * size + 6] = red;
    CHECK(pixels(1) == expected);

    /* Rebinding: the last MOB wins, and old contents come back. */
    fill(2, 0x07000000);
    CHECK(run(clearGreen(1) + readback(1)) && fence() && contents(1) == allGreen);
    CHECK(run(bind(1, 2) + bind(1, invalid)));
    CHECK(pixels(1) == contents(2));
    CHECK(run(bind(1, 2) + bind(1, 1)));
    CHECK(pixels(1) == allGreen);

    /* A second mip level is not covered by clearing the first. */
    CHECK(run(color(3, 2)));
    fill(3, 0x08000000);
    fill(4, 0x09000000);
    CHECK(run(destroyMob(4) + command(SVGA_3D_CMD_DEFINE_GB_MOB64,
          {4, SVGA3D_MOBFMT_RANGE, uint32_t(ramBase / 4096) + 3 * pages, 0, 2 * pages * 4096})));
    CHECK(run(bind(3, 4) + clearGreen(3)));
    CHECK(pixels(3) == allGreen);
    Pixels mip(size * size / 4);
    CHECK(svga3_vlkn_surface_dma_download(dev, 3, 1, nullptr, mip.data(), size / 2 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(!std::memcmp(mip.data(), mobPixels(4), mip.size() * 4));
    CHECK(run(destroyMob(4) + defineMob(4)));

    /* Clearing only depth keeps the stencil the bind brought, and the other
     * way round. Zeroed pages take a different path from the rest. */
    CHECK(run(command(SVGA_3D_CMD_DEFINE_GB_SURFACE, {5, SVGA3D_SURFACE_HINT_DEPTHSTENCIL,
                       SVGA3D_D24_UNORM_S8_UINT, 1, 0, 0, size, size, 1}) +
              command(SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_VIEW, {5, 5, SVGA3D_D24_UNORM_S8_UINT, 3, 0, 0, 1, 0})));
    for (const uint32_t texel : {0u, 0x5A000000u}) {
        std::fill_n(mobPixels(5), size * size, texel);
        CHECK(run(clearDepth(5, SVGA3D_CLEAR_DEPTH | SVGA3D_CLEAR_STENCIL, 0x33, 0.5f)));
        CHECK(run(bind(5, 5)));
        CHECK(pixels(5) == contents(5));
        CHECK(run(bind(5, 5) + clearDepth(5, SVGA3D_CLEAR_DEPTH, 0, 1)));
        CHECK(pixels(5) == Pixels(size * size, texel | 0xFFFFFF));
        CHECK(run(bind(5, 5) + clearDepth(5, SVGA3D_CLEAR_STENCIL, 0x77, 0)));
        CHECK(pixels(5) == Pixels(size * size, 0x77000000));
        CHECK(run(bind(5, 5) + clearDepth(5, SVGA3D_CLEAR_DEPTH | SVGA3D_CLEAR_STENCIL, 0x11, 1)));
        CHECK(pixels(5) == Pixels(size * size, 0x11FFFFFF));
    }
    mobPixels(5)[size * size - 1] = 0x01000000;      /* zero everywhere but the last texel */
    std::fill_n(mobPixels(5), size * size - 1, 0);
    CHECK(run(bind(5, 5)));
    CHECK(pixels(5) == contents(5));

    /* Destroying a MOB with GPU work still queued neither waits nor submits. */
    CHECK(run(clearGreen(1)));
    calls = {};
    CHECK(run(destroyMob(6) + destroyMob(7)));
    CHECK(!calls.waits && !calls.submits && !calls.fences);
    CHECK(pixels(1) == allGreen);

    /* Destroyed surfaces keep their memory until the GPU is done. A budget
     * with room for one more surface must survive any number of them. */
    auto &budget = backend.resourceBudgets();
    CHECK(run(color(6)));
    CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS);
    budget.setMaxForTesting(budget.surfaceBytes(), budget.maxShaderBytecodeBytes(), budget.maxShaderModules());
    for (int i = 0; i < 20; ++i)
        CHECK(run(clearGreen(6) + command(SVGA_3D_CMD_DX_DESTROY_RENDER_TARGET_VIEW, {6}) +
                  command(SVGA_3D_CMD_DESTROY_GB_SURFACE, {6}) + destroyMob(8) + defineMob(8) + color(6)));
    CHECK(run(clearGreen(6)));
    CHECK(pixels(6) == allGreen);
    /* The cap itself still holds. */
    CHECK(!run(color(7)));

    /* Waiting for idle reuses its fence. */
    backend.enableBoundedWaits();
    calls = {};
    for (int i = 0; i < 5; ++i) {
        CHECK(run(clearGreen(1)));
        CHECK(svga3_vlkn_device_wait_idle(dev) == SVGA3_VLKN_SUCCESS);
    }
    CHECK(calls.fences <= 1);

    CHECK(!backend.validationErrors() && !backend.validationWarnings());
    svga3_vlkn_device_destroy(dev);
    if (failures) { std::printf("%u failures\n", failures); return 1; }
    std::puts("Bind uploads, MOB destruction and idle waits during resizes: PASS");
}
