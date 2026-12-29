/* Guest-backed objects on a real Vulkan device (lavapipe in CI): MOB page
 * tables, GB surface upload/readback through a MOB, GB shaders selected by
 * SET_SHADER, queries written into a MOB, and screen-target presentation.
 * Opcodes are literal wire numbers from VMware's svga3d_cmd.h. */
#include "svga3_device.h"
#include "svga3_gb.h"
#include "validation_check.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

static unsigned failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static constexpr uint64_t kRamBase = 0x100000;       /* guest physical base */
static constexpr size_t kRamPages = 256;
static std::vector<uint8_t> ram(kRamPages * 4096);
static uint8_t *page(uint64_t ppn) { return ram.data() + (ppn - kRamBase / 4096) * 4096; }
static uint64_t ppnOf(size_t index) { return kRamBase / 4096 + index; }

template <typename T>
static Svga3VlknStatus packet(Svga3VlknDevice *d, uint32_t cmd, const T &body, size_t extra = 0,
                             const void *tail = nullptr) {
    const uint32_t size = uint32_t(sizeof(T) + extra);
    std::vector<uint8_t> wire((8 + size + 3) & ~3u);
    memcpy(wire.data(), &cmd, 4);
    memcpy(wire.data() + 4, &size, 4);
    memcpy(wire.data() + 8, &body, sizeof(T));
    if (extra) memcpy(wire.data() + 8 + sizeof(T), tail, extra);
    size_t consumed = 0;
    auto st = svga3_vlkn_fifo_execute(d, wire.data(), wire.size(), &consumed);
    CHECK(consumed == wire.size());
    return st;
}

static PFN_vkAllocateMemory realAllocateMemory;
static unsigned allocationCount;
static VkResult VKAPI_CALL countAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                              const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
    ++allocationCount;
    return realAllocateMemory(device, info, callbacks, memory);
}

int main() {
    Svga3VlknConfig cfg{};
    cfg.enableValidationLayers = true;
    auto *d = svga3_vlkn_device_create(&cfg);
    if (!d) { printf("no Vulkan device\n"); return 1; }
    /* Guest-backed commands are rejected until the device advertises them. */
    CHECK(packet(d, 1135, Svga3GbDefineMob64{1, SVGA3D_MOBFMT_EMPTY, 0, 0}) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
    CHECK(!d->guestMem->hasMob(1));
    CHECK(svga3_vlkn_device_set_guest_backed(d, true) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_map_guest_ram(d, kRamBase, ram.data(), ram.size()) == SVGA3_VLKN_SUCCESS);

    /* MOB 1: three data pages through a two-level 64-bit page table. Data
     * pages are deliberately out of order to prove the walk is used. */
    const uint64_t data[3] = {ppnOf(20), ppnOf(12), ppnOf(30)};
    memcpy(page(ppnOf(2)), data, sizeof(data));                 /* level-1 table */
    const uint64_t level1 = ppnOf(2);
    memcpy(page(ppnOf(1)), &level1, sizeof(level1));            /* level-2 root */
    Svga3GbDefineMob64 mob{1, SVGA3D_MOBFMT_PT64_2, ppnOf(1), 3 * 4096};
    CHECK(packet(d, 1135, mob) == SVGA3_VLKN_SUCCESS);
    CHECK(d->guestMem->mobSize(1) == 3 * 4096);
    const uint32_t marker = 0xA5A5F00D;
    memcpy(page(ppnOf(12)) + 8, &marker, 4);                      /* MOB offset 4096 + 8 */
    uint32_t got = 0;
    CHECK(d->guestMem->readGuest(svga3_vlkn::GuestMemoryManager::mobPtr(1, 4096 + 8), &got, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(got == marker);
    Svga3GbDefineMob64 tooBig{2, SVGA3D_MOBFMT_PT64_0, ppnOf(40), 2 * 4096};
    CHECK(packet(d, 1135, tooBig) == SVGA3_VLKN_ERROR_INVALID_PARAM);   /* depth 0 holds one page */

    /* MOB 3: one-level 32-bit table over contiguous pages 50..53. */
    const uint32_t pt32[4] = {uint32_t(ppnOf(50)), uint32_t(ppnOf(51)), uint32_t(ppnOf(52)), uint32_t(ppnOf(53))};
    memcpy(page(ppnOf(3)), pt32, sizeof(pt32));
    Svga3GbDefineMob mob32{3, SVGA3D_MOBFMT_PT_1, uint32_t(ppnOf(3)), 4 * 4096};
    CHECK(packet(d, 1093, mob32) == SVGA3_VLKN_SUCCESS);

    const auto pageBoundary = svga3_vlkn::GuestMemoryManager::mobPtr(3, 4096 - sizeof(marker));
    const uint32_t boundaryWrite[] = {marker, marker + 1};
    CHECK(d->guestMem->writeGuest(pageBoundary, boundaryWrite, sizeof(boundaryWrite)) == SVGA3_VLKN_SUCCESS);
    uint32_t boundaryRead[2]{};
    CHECK(d->guestMem->readGuest(pageBoundary, boundaryRead, sizeof(boundaryRead)) == SVGA3_VLKN_SUCCESS);
    CHECK(boundaryRead[0] == marker && boundaryRead[1] == marker + 1);
    CHECK(memcmp(page(ppnOf(51)), &boundaryWrite[1], sizeof(marker)) == 0);

    /* GB surface: 32x32 A8R8G8B8 with two mips, backed by MOB 3. */
    Svga3GbDefineSurface surf{10, 0, SVGA3D_A8R8G8B8, 2, 0, 0, {32, 32, 1}};
    CHECK(packet(d, 1097, surf) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{10, 3}) == SVGA3_VLKN_SUCCESS);
    /* Mip 0 fills bytes [0, 4096); mip 1 (16x16) starts at 4096. Write a
     * gradient into mip 0 and a constant into mip 1 through guest RAM. */
    std::vector<uint32_t> mip0(32 * 32), mip1(16 * 16, 0xFF00FF00u);
    for (size_t i = 0; i < mip0.size(); ++i) mip0[i] = 0xFF000000u | uint32_t(i * 977);
    memcpy(page(ppnOf(50)), mip0.data(), 4096);
    memcpy(page(ppnOf(51)), mip1.data(), 1024);
    CHECK(packet(d, 1102, Svga3GbSid{10}) == SVGA3_VLKN_SUCCESS);   /* UPDATE_GB_SURFACE */
    /* Binding adopts the MOB contents without any update command. */
    Svga3GbDefineSurface bound{11, 0, SVGA3D_A8R8G8B8, 1, 0, 0, {32, 32, 1}};
    CHECK(packet(d, 1097, bound) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{11, 3}) == SVGA3_VLKN_SUCCESS);
    std::vector<uint32_t> adopted(32 * 32);
    CHECK(svga3_vlkn_surface_dma_download(d, 11, 0, nullptr, adopted.data(), 32 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(adopted == mip0);
    CHECK(packet(d, 1098, Svga3GbSid{11}) == SVGA3_VLKN_SUCCESS);
    std::vector<uint32_t> host(32 * 32);
    CHECK(svga3_vlkn_surface_dma_download(d, 10, 0, nullptr, host.data(), 32 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host == mip0);
    std::vector<uint32_t> host1(16 * 16);
    CHECK(svga3_vlkn_surface_dma_download(d, 10, 1, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1 == mip1);

    const uint32_t dxSubresource[] = {10, 1};
    memset(page(ppnOf(51)), 0, 1024);
    CHECK(packet(d, 1183, dxSubresource) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS);
    CHECK(memcmp(page(ppnOf(51)), mip1.data(), 1024) == 0);
    const uint32_t blue = 0xFF0000FFu;
    memcpy(page(ppnOf(51)) + (2 * 16 + 3) * 4, &blue, 4);
    const uint32_t dxUpdate[] = {10, 1, 3, 2, 0, 1, 1, 1};
    CHECK(packet(d, 1182, dxUpdate) == SVGA3_VLKN_SUCCESS);
    mip1[2 * 16 + 3] = blue;
    const uint32_t invalidSubresource[] = {10, 2};
    CHECK(packet(d, 1184, invalidSubresource) == SVGA3_VLKN_ERROR_INVALID_PARAM);

    /* DX region copy selects the source subresource rather than mip zero. */
    const Svga3GbDefineSurface copyTarget{18, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_A8R8G8B8, 1, 0, 0, {16, 16, 1}};
    CHECK(packet(d, 1097, copyTarget) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1143, uint32_t{4}) == SVGA3_VLKN_SUCCESS);
    uint32_t region[] = {1178, 52, 18, 0, 10, 1, 0, 0, 0, 16, 16, 1, 0, 0, 0};
    size_t badOffset = 0;
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, region, sizeof(region), &badOffset) == SVGA3_VLKN_SUCCESS);
    region[5] = 2;
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, region, sizeof(region), &badOffset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(badOffset == 0);
    std::fill(host1.begin(), host1.end(), 0);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1 == mip1);

    std::fill(mip0.begin(), mip0.end(), 0xff224488);
    CHECK(svga3_vlkn_surface_dma_upload(d, 10, 0, nullptr, mip0.data(), 32 * 4) == SVGA3_VLKN_SUCCESS);
    const uint32_t generateAndCopyMip[] = {
        1185, 32, 3, 10, SVGA3D_A8R8G8B8, 3, 0, 0, 2, 1,
        1181, 4, 3,
        1178, 52, 18, 0, 10, 1, 0, 0, 0, 16, 16, 1, 0, 0, 0,
        1186, 4, 3,
    };
    d->backend->enablePerformanceCounters(true);
    d->backend->resetPerformanceCounters();
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, generateAndCopyMip, sizeof(generateAndCopyMip), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->backend->performanceCounters()->queueSubmissions == 0);
    d->backend->enablePerformanceCounters(false);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(std::all_of(host1.begin(), host1.end(), [](uint32_t pixel) { return pixel == 0xff224488; }));

    const Svga3GbDefineSurface overlapSurface{38, 0, SVGA3D_A8R8G8B8, 1, 0, 0, {4, 1, 1}};
    CHECK(packet(d, 1097, overlapSurface) == SVGA3_VLKN_SUCCESS);
    const std::array<uint32_t, 4> stripes{0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
    CHECK(svga3_vlkn_surface_dma_upload(d, 38, 0, nullptr, stripes.data(), sizeof(stripes)) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t copyInPlace[] = {
        SVGA_3D_CMD_INTRA_SURFACE_COPY, 48, 38, 0, 0, 1, 0, 0, 3, 1, 1, 0, 0, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, copyInPlace, sizeof(copyInPlace), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    std::array<uint32_t, 4> shifted{};
    CHECK(svga3_vlkn_surface_dma_download(d, 38, 0, nullptr, shifted.data(), sizeof(shifted)) ==
          SVGA3_VLKN_SUCCESS);
    CHECK((shifted == std::array<uint32_t, 4>{stripes[0], stripes[0], stripes[1], stripes[2]}));
    CHECK(packet(d, 1098, Svga3GbSid{38}) == SVGA3_VLKN_SUCCESS);

    const Svga3GbDefineSurface linearColor{38, 0, SVGA3D_R8G8B8A8_UNORM, 1, 0, 0, {2, 1, 1}};
    const Svga3GbDefineSurface srgbColor{39, 0, SVGA3D_R8G8B8A8_UNORM_SRGB, 1, 0, 0, {2, 1, 1}};
    CHECK(packet(d, 1097, linearColor) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1097, srgbColor) == SVGA3_VLKN_SUCCESS);
    const uint32_t rawColor[] = {0xff221180, 0xff123456};
    CHECK(svga3_vlkn_surface_dma_upload(d, 38, 0, nullptr, rawColor, sizeof(rawColor)) == SVGA3_VLKN_SUCCESS);
    const uint32_t copyColorTwin[] = {1179, 8, 39, 38};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, copyColorTwin, sizeof(copyColorTwin), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    uint32_t copiedColor[2]{};
    CHECK(svga3_vlkn_surface_dma_download(d, 39, 0, nullptr, copiedColor, sizeof(copiedColor)) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(memcmp(copiedColor, rawColor, sizeof(rawColor)) == 0);
    CHECK(packet(d, 1098, Svga3GbSid{39}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1098, Svga3GbSid{38}) == SVGA3_VLKN_SUCCESS);

    VkFormatProperties normalizedColor{};
    d->backend->dispatch().vkGetPhysicalDeviceFormatProperties(d->backend->physicalDevice(),
        VK_FORMAT_R16G16B16A16_UNORM, &normalizedColor);
    if ((normalizedColor.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
        (normalizedColor.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        const Svga3GbDefineSurface normalized{38, SVGA3D_SURFACE_HINT_RENDERTARGET,
                                             SVGA3D_R16G16B16A16_UNORM, 1, 0, 0, {2, 2, 1}};
        CHECK(packet(d, 1097, normalized) == SVGA3_VLKN_SUCCESS);
        const uint32_t clearNormalized[] = {
            1187, 28, 7, 38, SVGA3D_R16G16B16A16_UNORM, 3, 0, 0, 1,
            1176, 20, 7, 0, 0x3f800000, 0, 0x3f800000,
            1188, 4, 7,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, clearNormalized, sizeof(clearNormalized), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        std::array<uint16_t, 16> normalizedPixels{};
        CHECK(svga3_vlkn_surface_dma_download(d, 38, 0, nullptr, normalizedPixels.data(), 16) ==
              SVGA3_VLKN_SUCCESS);
        for (size_t i = 0; i < normalizedPixels.size(); ++i)
            CHECK(normalizedPixels[i] == ((i & 1) ? UINT16_MAX : 0));
        CHECK(packet(d, 1098, Svga3GbSid{38}) == SVGA3_VLKN_SUCCESS);
    }

    const uint32_t colorCommands[] = {
        1187, 28, 5, 18, SVGA3D_A8R8G8B8, 3, 0, 0, 1,
        1161, 8, SVGA3D_INVALID_ID, 5,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, colorCommands, sizeof(colorCommands), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(std::all_of(host1.begin(), host1.end(), [](uint32_t pixel) { return pixel == 0xFFFF0000u; }));
    // Real DX draw: pass through a MOB-backed vertex buffer and draw green.
    const uint32_t vs[] = {
        0x10040, 15, 0x0300005f, 0x001010f2, 0,
        0x04000067, 0x001020f2, 0, 1,
        0x05000036, 0x001020f2, 0, 0x00101e46, 0, 0x0100003e,
        0x08a92d12, 1, 1, 0, 0, 0, 15, 3, 0, 0, 1, 15, 3, 0,
    };
    const uint32_t psGreen[] = {
        0x40, 14, 0x03000065, 0x001020f2, 0,
        0x08000036, 0x001020f2, 0, 0x00004002, 0, 0x3f800000, 0, 0x3f800000,
        0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
    };
    constexpr float triangle[] = {-1, -1, 0, 1, 1, -1, 0, 1, 0, 1, 0, 1};
    memcpy(page(ppnOf(60)), vs, sizeof(vs));
    memcpy(page(ppnOf(60)) + 256, psGreen, sizeof(psGreen));
    constexpr uint16_t indices[] = {0, 1, 2, UINT16_MAX, 0, 1, 2};
    memcpy(page(ppnOf(61)), triangle, sizeof(triangle));
    memcpy(page(ppnOf(61)) + sizeof(triangle), indices, sizeof(indices));
    CHECK(packet(d, 1135, Svga3GbDefineMob64{18, SVGA3D_MOBFMT_PT64_0, ppnOf(60), 4096}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{19, SVGA3D_MOBFMT_PT64_0, ppnOf(61), 4096}) == SVGA3_VLKN_SUCCESS);
    const Svga3GbDefineSurface vertices{19, 0, SVGA3D_BUFFER, 1, 0, 0, {sizeof(triangle) + sizeof(indices), 1, 1}};
    CHECK(packet(d, 1097, vertices) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{19, 19}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{43, SVGA3D_MOBFMT_PT64_0, ppnOf(124), 4096}) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{44, SVGA3D_MOBFMT_RANGE, ppnOf(125), 8192}) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t bindShaderTable[] = {1207, 16, 4, 43, 10, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, bindShaderTable,
          sizeof(bindShaderTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{40, SVGA3D_MOBFMT_PT64_0, ppnOf(120), 4096}) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{41, SVGA3D_MOBFMT_RANGE, ppnOf(121), 8192}) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t bindElementTable[] = {1207, 16, 4, 40, 3, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, bindElementTable,
                                          sizeof(bindElementTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t setupDraw[] = {
        1201, 12, 1, 1, sizeof(vs), 1201, 12, 2, 2, sizeof(psGreen),
        1203, 16, 4, 1, 18, 0, 1203, 16, 4, 2, 18, 256,
        1150, 8, 1, 1, 1150, 8, 2, 2,
        1191, 28, 1, 0, 0, 122, 0, 0, 0,
        1157, 4, 1, 1158, 16, 0, 19, 16, 0, 1160, 4, 1,
        1174, 28, 0, 0, 0, 0x41800000, 0x41800000, 0, 0x3f800000,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, setupDraw, sizeof(setupDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t readbackElementTable[] = {1208, 8, 4, 3};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, readbackElementTable,
                                          sizeof(readbackElementTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    auto *elementTable = page(ppnOf(120));
    uint32_t layoutHeader[2]{};
    memcpy(layoutHeader, elementTable + 1024, sizeof(layoutHeader));
    CHECK(layoutHeader[0] == 1 && layoutHeader[1] == 1);
    memcpy(page(ppnOf(121)), elementTable, 4096);
    const uint32_t restoreElementTable[] = {1207, 16, 4, 41, 3, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, restoreElementTable,
                                          sizeof(restoreElementTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).inputLayout == 1);
    const uint32_t invalidCount = 33;
    memcpy(elementTable + 1028, &invalidCount, sizeof(invalidCount));
    const uint32_t rejectElementTable[] = {1207, 16, 4, 40, 3, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, rejectElementTable,
                                          sizeof(rejectElementTable), &badOffset) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(d->dxContexts.at(4).inputLayout == 1 && d->dxContexts.at(4).cotableMobs[3] == 41);
    CHECK(packet(d, 1094, Svga3GbMobId{40}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{41}) == SVGA3_VLKN_SUCCESS);
    const uint32_t readShaderTable[] = {1208, 8, 4, 10};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, readShaderTable,
                                          sizeof(readShaderTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    uint32_t shaderEntry[4]{};
    memcpy(shaderEntry, page(ppnOf(124)) + 2 * 32, sizeof(shaderEntry));
    CHECK(shaderEntry[0] == 2 && shaderEntry[1] == sizeof(psGreen) &&
          shaderEntry[2] == 256 && shaderEntry[3] == 18);
    memcpy(page(ppnOf(125)), page(ppnOf(124)), 4096);
    const uint32_t restoreShaderTable[] = {1207, 16, 4, 44, 10, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, restoreShaderTable,
                                          sizeof(restoreShaderTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).activeShaders[1] == 2);
    const uint32_t growShaderTable[] = {1237, 16, 4, 1, 10, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, growShaderTable,
          sizeof(growShaderTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t shrinkShaderTable[] = {1237, 16, 4, 18, 10, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, shrinkShaderTable,
          sizeof(shrinkShaderTable), &badOffset) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(d->dxContexts.at(4).cotableMobs[10] == 1);
    CHECK(packet(d, 1094, Svga3GbMobId{43}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{44}) == SVGA3_VLKN_SUCCESS);
    const uint32_t truncatedDraw[] = {1152, 8, 3, 1};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, truncatedDraw, sizeof(truncatedDraw), &badOffset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    std::array<uint32_t, 99> viewports{};
    viewports[0] = 1174;
    viewports[1] = 388;
    viewports[5] = viewports[6] = 0x41800000;
    viewports[8] = 0x3f800000;
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, viewports.data(), sizeof(viewports), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    std::array<uint32_t, 67> scissors{};
    scissors[0] = 1175;
    scissors[1] = 260;
    scissors[5] = scissors[6] = 16;
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, scissors.data(), sizeof(scissors), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t draw[] = {1152, 8, 3, 0};
    d->backend->enablePerformanceCounters(true);
    d->backend->resetPerformanceCounters();
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, draw, sizeof(draw), &badOffset) == SVGA3_VLKN_SUCCESS);
    const auto pipeline = d->dxPipelines.entries().back().pipeline;
    CHECK(pipeline != VK_NULL_HANDLE);
    const uint32_t rebind[] = {1203, 16, 4, 1, 18, 0, 1203, 16, 4, 2, 18, 256};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, rebind, sizeof(rebind), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, draw, sizeof(draw), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxPipelines.entries().back().pipeline == pipeline);
    const uint32_t alternatePipeline[] = {1160, 4, SVGA3D_PRIMITIVE_TRIANGLEFAN, 1152, 8, 3, 0};
    const uint32_t originalPipeline[] = {1160, 4, SVGA3D_PRIMITIVE_TRIANGLELIST, 1152, 8, 3, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, alternatePipeline, sizeof(alternatePipeline), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxPipelines.entries().back().pipeline != pipeline);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, originalPipeline, sizeof(originalPipeline), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxPipelines.entries().back().pipeline == pipeline);

    CHECK(d->backend->performanceCounters()->queueSubmissions == 0);
    CHECK(d->backend->performanceCounters()->dxFramebufferCreations == 1);
    d->backend->enablePerformanceCounters(false);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);
    CHECK(host1[0] == 0xFFFF0000u);

    const Svga3GbDefineSurface alphaTarget{38, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_A8_UNORM,
                                           1, 0, 0, {16, 16, 1}};
    CHECK(packet(d, 1097, alphaTarget) == SVGA3_VLKN_SUCCESS);
    const uint32_t drawAlpha[] = {
        1187, 28, 7, 38, SVGA3D_A8_UNORM, 3, 0, 0, 1,
        1161, 8, SVGA3D_INVALID_ID, 7,
        1176, 20, 7, 0, 0, 0, 0x3e800000,
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawAlpha, sizeof(drawAlpha), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    std::array<uint8_t, 16 * 16> alphaPixels{};
    CHECK(svga3_vlkn_surface_dma_download(d, 38, 0, nullptr, alphaPixels.data(), 16) == SVGA3_VLKN_SUCCESS);
    CHECK(alphaPixels[8 * 16 + 8] == 255 && alphaPixels[0] == 64);
    const uint32_t rgbOnlyBlend[28] = {1193, 104, 3, 0, 0, 0x07000000, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, rgbOnlyBlend, sizeof(rgbOnlyBlend), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t maskedAlpha[] = {
        1162, 24, 3, 0, 0, 0, 0, UINT32_MAX,
        1176, 20, 7, 0, 0, 0, 0x3e800000, 1152, 8, 3, 0,
        1194, 4, 3, 1161, 8, SVGA3D_INVALID_ID, 5, 1188, 4, 7,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, maskedAlpha, sizeof(maskedAlpha), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 38, 0, nullptr, alphaPixels.data(), 16) == SVGA3_VLKN_SUCCESS);
    CHECK(alphaPixels[8 * 16 + 8] == 64);
    constexpr uint32_t blendFactor = SVGA3D_BLENDOP_BLENDFACTOR;
    const uint32_t alphaConstantBlend[28] = {
        1193, 104, 3, 0, 1 | (blendFactor << 8) | (1 << 16) | (1 << 24),
        blendFactor | (1 << 8) | (1 << 16) | (8u << 24), 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, alphaConstantBlend, sizeof(alphaConstantBlend), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t drawWithAlphaConstant[] = {
        1187, 28, 7, 38, SVGA3D_A8_UNORM, 3, 0, 0, 1,
        1161, 8, SVGA3D_INVALID_ID, 7,
        1162, 24, 3, 0x3f800000, 0x3f000000, 0x3e800000, 0x3e000000, UINT32_MAX,
        1152, 8, 3, 0, 1194, 4, 3, 1161, 8, SVGA3D_INVALID_ID, 5, 1188, 4, 7,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawWithAlphaConstant, sizeof(drawWithAlphaConstant), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 38, 0, nullptr, alphaPixels.data(), 16) == SVGA3_VLKN_SUCCESS);
    CHECK(alphaPixels[8 * 16 + 8] == 32);
    CHECK(packet(d, 1098, Svga3GbSid{38}) == SVGA3_VLKN_SUCCESS);

    const Svga3GbDefineSurface xrgbTarget{38, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_B8G8R8X8_UNORM,
                                         1, 0, 0, {16, 16, 1}};
    CHECK(packet(d, 1097, xrgbTarget) == SVGA3_VLKN_SUCCESS);
    const uint32_t destinationAlphaBlend[28] = {1193, 104, 3, 0, 0x01010701, 0x0f010101, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, destinationAlphaBlend, sizeof(destinationAlphaBlend),
                                          &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t drawOpaque[] = {
        1187, 28, 7, 38, SVGA3D_B8G8R8X8_UNORM, 3, 0, 0, 1,
        1161, 8, SVGA3D_INVALID_ID, 7,
        1176, 20, 7, 0, 0, 0, 0x3e800000,
        1162, 24, 3, 0, 0, 0, 0, UINT32_MAX,
        1152, 8, 3, 0, 1194, 4, 3, 1161, 8, SVGA3D_INVALID_ID, 5, 1188, 4, 7,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawOpaque, sizeof(drawOpaque), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 38, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK((host1[8 * 16 + 8] & 0x00FFFFFFu) == 0x0000FF00u);
    CHECK(packet(d, 1098, Svga3GbSid{38}) == SVGA3_VLKN_SUCCESS);

    const uint32_t drawVariants[] = {
        1159, 12, 19, 89, sizeof(triangle),
        1153, 12, 3, 0, 0,
        1154, 16, 3, 2, 0, 0,
        1155, 20, 3, 2, 0, 0, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawVariants, sizeof(drawVariants), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const SVGA3dBox changedIndex{sizeof(triangle), 0, 0, sizeof(uint16_t), 1, 1};
    const uint32_t indexedDraw[] = {1153, 12, 3, 0, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, indexedDraw, sizeof(indexedDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const auto combinedBuffer = d->surfaceMgr->getSurface(19)->buffer();
    const SVGA3dBox unusedIndex{sizeof(triangle) + 6 * sizeof(uint16_t), 0, 0, sizeof(uint16_t), 1, 1};
    CHECK(svga3_vlkn_surface_dma_upload(d, 19, 0, &unusedIndex, &indices[6], sizeof(indices[6])) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->surfaceMgr->getSurface(19)->buffer() == combinedBuffer);
    const uint16_t oversizedIndex = 31;
    CHECK(svga3_vlkn_surface_dma_upload(d, 19, 0, &changedIndex, &oversizedIndex, sizeof(oversizedIndex)) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, indexedDraw, sizeof(indexedDraw), &badOffset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(svga3_vlkn_surface_dma_upload(d, 19, 0, &changedIndex, indices, sizeof(indices[0])) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, indexedDraw, sizeof(indexedDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t strip[] = {
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1160, 4, SVGA3D_PRIMITIVE_TRIANGLESTRIP, 1153, 12, 7, 0, 0,
        1160, 4, SVGA3D_PRIMITIVE_TRIANGLELIST,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, strip, sizeof(strip), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);
    const uint32_t negativeVertex[] = {1153, 12, 3, 0, UINT32_MAX};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, negativeVertex, sizeof(negativeVertex), &badOffset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    const uint32_t smallVertexRange[] = {1284, 20, 0, 19, 16, 0, 32, 1152, 8, 3, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, smallVertexRange, sizeof(smallVertexRange), &badOffset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(badOffset == 28);
    const uint32_t smallIndexRange[] = {1285, 16, 19, 89, sizeof(triangle), 4, 1153, 12, 3, 0, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, smallIndexRange, sizeof(smallIndexRange), &badOffset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(badOffset == 24);
    const uint32_t restoreRanges[] = {
        1286, 16, 0, 16, 0, sizeof(triangle),
        1287, 12, 89, sizeof(triangle), 14,
        1153, 12, 3, 0, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, restoreRanges, sizeof(restoreRanges), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    if (d->backend->features().fillModeNonSolid) {
        const uint32_t drawWireframe[] = {
            1197, 32, 4, 0x00000102, 0, 0, 0, 1, 0x3f800000, 0,
            1164, 4, 4, 1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
            1152, 8, 3, 0, 1164, 4, SVGA3D_INVALID_ID, 1198, 4, 4,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawWireframe, sizeof(drawWireframe), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    }
    const uint32_t psUnlinkedInput[] = {
        0x40, 14, 0x03001062, 0x001010f2, 7,
        0x03000065, 0x001020f2, 0,
        0x05000036, 0x001020f2, 0, 0x00101e46, 7, 0x0100003e,
    };
    memcpy(page(ppnOf(60)) + 2200, psUnlinkedInput, sizeof(psUnlinkedInput));
    const uint32_t drawUnlinked[] = {
        1201, 12, 11, 2, sizeof(psUnlinkedInput),
        1203, 16, 4, 11, 18, 2200, 1150, 8, 11, 2,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1152, 8, 3, 0,
        1150, 8, 2, 2, 1202, 4, 11,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawUnlinked, sizeof(drawUnlinked), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0 && host1[0] == 0xFFFF0000u);
    const Svga3GbDefineSurface drawDepth{21, SVGA3D_SURFACE_HINT_DEPTHSTENCIL,
                                       SVGA3D_Z_D16, 1, 0, 0, {16, 16, 1}};
    CHECK(packet(d, 1097, drawDepth) == SVGA3_VLKN_SUCCESS);
    const uint32_t depthTest[] = {
        1189, 32, 6, 21, SVGA3D_Z_D16, 3, 0, 0, 1, 0,
        1195, 20, 1, 0x00020101, 0, 0, 0, // depth enable, write, LESS
        1163, 8, 1, 0,
        1161, 8, 6, 5,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1177, 12, SVGA3D_CLEAR_DEPTH, 6, 0,
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, depthTest, sizeof(depthTest), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{40, SVGA3D_MOBFMT_PT64_0, ppnOf(120), 4096}) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t bindAttachmentTables[] = {1207, 16, 4, 40, 0, 0, 1207, 16, 4, 40, 1, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, bindAttachmentTables,
                                          sizeof(bindAttachmentTables), &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t restoreAttachments[] = {
        1187, 28, 5, 18, SVGA3D_A8R8G8B8, 3, 0, 0, 1,
        1189, 32, 6, 21, SVGA3D_Z_D16, 3, 0, 0, 1, 0, 1161, 8, 6, 5,
        1208, 8, 4, 0, 1207, 16, 4, 40, 0, 4096,
        1208, 8, 4, 1, 1207, 16, 4, 40, 1, 4096,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, restoreAttachments,
                                          sizeof(restoreAttachments), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).renderTargets[0] == 5 && d->dxContexts.at(4).depthStencilTarget == 6);
    uint32_t depthEntry[8]{};
    memcpy(depthEntry, page(ppnOf(120)) + 6 * 32, sizeof(depthEntry));
    CHECK(depthEntry[0] == 21 && depthEntry[1] == SVGA3D_Z_D16 && depthEntry[2] == 3 && depthEntry[5] == 1);
    CHECK(packet(d, 1094, Svga3GbMobId{40}) == SVGA3_VLKN_SUCCESS);
    const uint32_t depthOnly[] = {
        1177, 12, SVGA3D_CLEAR_DEPTH, 6, 0x3f800000,
        1161, 4, 6, 1150, 8, SVGA3D_INVALID_ID, 2,
        1152, 8, 3, 0,
        1161, 8, 6, 5, 1150, 8, 2, 2,
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, depthOnly, sizeof(depthOnly), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    const Svga3GbDefineSurface depth1D{41, SVGA3D_SURFACE_HINT_DEPTHSTENCIL | SVGA3D_SURFACE_1D,
                                      SVGA3D_Z_D16, 1, 0, 0, {16, 1, 1}};
    CHECK(packet(d, 1097, depth1D) == SVGA3_VLKN_SUCCESS);
    const uint32_t drawDepth1D[] = {
        1189, 32, 8, 41, SVGA3D_Z_D16, 2, 0, 0, 1, 0,
        1177, 12, SVGA3D_CLEAR_DEPTH, 8, 0x3f800000,
        1161, 4, 8, 1150, 8, SVGA3D_INVALID_ID, 2,
        1174, 28, 0, 0, 0, 0x41800000, 0x3f800000, 0, 0x3f800000,
        1152, 8, 3, 0,
        1161, 8, 6, 5, 1150, 8, 2, 2, 1190, 4, 8,
        1174, 28, 0, 0, 0, 0x41800000, 0x41800000, 0, 0x3f800000,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawDepth1D, sizeof(drawDepth1D), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    std::array<uint16_t, 16> depth1DTexels{};
    CHECK(svga3_vlkn_surface_dma_download(d, 41, 0, nullptr, depth1DTexels.data(), sizeof(depth1DTexels)) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(depth1DTexels[0] == UINT16_MAX && depth1DTexels[8] == 0);
    CHECK(packet(d, 1098, Svga3GbSid{41}) == SVGA3_VLKN_SUCCESS);
    const uint32_t psDepth[] = {
        0x40, 20, 0x03000065, 0x001020f2, 0,
        0x02000065, 0x0000c001, // dcl_output oDepth
        0x04000036, 0x0000c001, 0x00004001, 0x3f600000, // oDepth = 0.875
        0x08000036, 0x001020f2, 0, 0x00004002, 0, 0x3f800000, 0, 0x3f800000,
        0x0100003e,
    };
    memcpy(page(ppnOf(60)) + 2200, psDepth, sizeof(psDepth));
    const uint32_t drawFragmentDepth[] = {
        1201, 12, 11, 2, sizeof(psDepth), 1203, 16, 4, 11, 18, 2200, 1150, 8, 11, 2,
        1177, 12, SVGA3D_CLEAR_DEPTH, 6, 0x3f000000, // clear to 0.5
        1152, 8, 3, 0,
        1150, 8, 2, 2, 1202, 4, 11,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawFragmentDepth, sizeof(drawFragmentDepth), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    const uint32_t passDepth[] = {
        1177, 12, SVGA3D_CLEAR_DEPTH, 6, 0x3f800000,
        1152, 8, 3, 0,
        1196, 4, 1,
        1190, 4, 6,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, passDepth, sizeof(passDepth), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);
    CHECK(packet(d, 1098, Svga3GbSid{21}) == SVGA3_VLKN_SUCCESS);

    const uint32_t blendSetup[28] = {1193, 104, 1, 0, 0x01020201, 0x0f010102, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, blendSetup, sizeof(blendSetup), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t blendDraw[] = {
        1162, 24, 1, 0, 0, 0, 0, UINT32_MAX,
        1197, 32, 1, 0x00000103, 0, 0, 0, 0x00000101, 0x3f800000, 0,
        1164, 4, 1,
        1175, 20, 0, 8, 0, 16, 16,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1152, 8, 3, 0,
        1194, 4, 1,
        1198, 4, 1,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, blendDraw, sizeof(blendDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFFFF00u);
    CHECK(host1[8 * 16 + 7] == 0xFFFF0000u);

    const uint32_t psConstant[] = {
        0x40, 16, 0x03000065, 0x001020f2, 0,
        0x04000059, 0x00208e46, 0, 1,
        0x06000036, 0x001020f2, 0, 0x00208e46, 0, 0,
        0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
    };
    const float cyan[] = {0, 1, 1, 1};
    memcpy(page(ppnOf(60)) + 512, psConstant, sizeof(psConstant));
    memcpy(page(ppnOf(62)), cyan, sizeof(cyan));
    memcpy(page(ppnOf(62)) + 256, cyan, sizeof(cyan));
    const Svga3GbDefineSurface uniforms{23, 0, SVGA3D_BUFFER, 1, 0, 0, {256 + sizeof(cyan), 1, 1}};
    CHECK(packet(d, 1097, uniforms) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{23, SVGA3D_MOBFMT_PT64_0, ppnOf(62), 4096}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{23, 23}) == SVGA3_VLKN_SUCCESS);
    const uint32_t constantDraw[] = {
        1201, 12, 3, 2, sizeof(psConstant),
        1203, 16, 4, 3, 18, 512,
        1150, 8, 3, 2,
        1148, 20, 0, 2, 23, 0, sizeof(cyan),
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, constantDraw, sizeof(constantDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FFFFu);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, draw, sizeof(draw), &badOffset) == SVGA3_VLKN_SUCCESS);
    if (d->backend->shaderDrawParameters()) {
        // Mesa 22.3.6 SVGA shader for pos[gl_VertexID], captured from the GLX probe.
        const uint32_t vsVertexId[] = {
            0x00010041, 0x0000006a, 0x0100086a, 0x04000061, 0x00101012, 0x00000001, 0x00000006, 0x04000067,
            0x001020f2, 0x00000000, 0x00000001, 0x02000068, 0x0000000a, 0x04000059, 0x00208e46, 0x00000000,
            0x00000006, 0x00001835, 0x00000016, 0x0fffffff, 0x00000000, 0x3f800000, 0x00000000, 0x00000000,
            0x3f800000, 0x3f000000, 0xbf800000, 0x00000000, 0x00000001, 0x00000002, 0xffffffff, 0x00000003,
            0x00000004, 0x00000005, 0x00000006, 0x00000000, 0x00000001, 0x00000002, 0x00000003, 0x0800001e,
            0x001000f2, 0x00000005, 0x0010100a, 0x00000001, 0x00208e46, 0x00000000, 0x00000005, 0x06000036,
            0x001000f2, 0x00000007, 0x00208e46, 0x00000000, 0x00000003, 0x06000036, 0x001000f2, 0x00000008,
            0x00208e46, 0x00000000, 0x00000004, 0x07000001, 0x00100012, 0x00000000, 0x0010000a, 0x00000005,
            0x0010900a, 0x00000000, 0x05000036, 0x00100012, 0x00000009, 0x0010000a, 0x00000000, 0x08000036,
            0x00100032, 0x00000000, 0x06208546, 0x00000000, 0x00000000, 0x00100e4a, 0x00000009, 0x05000036,
            0x00100032, 0x00000006, 0x00100546, 0x00000000, 0x05000036, 0x001000c2, 0x00000006, 0x00109996,
            0x00000000, 0x07000038, 0x00100072, 0x00000006, 0x00100e46, 0x00000006, 0x00100e46, 0x00000007,
            0x09000032, 0x001020f2, 0x00000000, 0x00100ffa, 0x00000006, 0x00100e46, 0x00000008, 0x00100e46,
            0x00000006, 0x0100003e,
        };
        struct VertexConstants {
            float positions[3][4];
            float scale[4];
            float offset[4];
            uint32_t vertexIdBias[4];
        } uniforms{{{-0.75f, -0.75f}, {0.75f, -0.75f}, {0, 0.75f}},
                   {1, 1, 1, 1}, {}, {}};
        const Svga3GbDefineSurface positions{49, 0, SVGA3D_BUFFER, 1, 0, 0, {sizeof(uniforms), 1, 1}};
        CHECK(packet(d, 1097, positions) == SVGA3_VLKN_SUCCESS);
        const uint32_t vertexIdSetup[] = {
            1201, 12, 10, 1, sizeof(vsVertexId), 1203, 16, 4, 10, 18, 1728,
            1150, 8, 10, 1, 1150, 8, 2, 2,
            1157, 4, SVGA3D_INVALID_ID, 1158, 16, 0, SVGA3D_INVALID_ID, 0, 0,
            1148, 20, 0, 1, 49, 0, sizeof(uniforms),
        };
        memcpy(page(ppnOf(60)) + 1728, vsVertexId, sizeof(vsVertexId));
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, vertexIdSetup, sizeof(vertexIdSetup), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        const auto &vertexIdShader = d->dxContexts.at(4).shaders.at(10).code;
        CHECK(vertexIdShader.inputMask == 0);
        auto badShader = std::vector<uint32_t>(std::begin(vsVertexId), std::end(vsVertexId));
        badShader[78] = 10; // r10 is outside the declared temp bank r0..r9.
        memcpy(page(ppnOf(60)) + 1728, badShader.data(), sizeof(vsVertexId));
        const uint32_t bindVertexId[] = {1203, 16, 4, 10, 18, 1728};
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, bindVertexId, sizeof(bindVertexId), &badOffset) ==
              SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER);
        memcpy(page(ppnOf(60)) + 1728, vsVertexId, sizeof(vsVertexId));
        const uint32_t clear[] = {1176, 20, 5, 0, 0, 0x3f800000, 0x3f800000};
        const auto checkDraw = [&](const auto &commands, uint32_t center) {
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, clear, sizeof(clear), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, commands, sizeof(commands), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(host1[8 * 16 + 8] == center);
            CHECK(host1[0] == 0xFF0000FFu);
        };
        CHECK(svga3_vlkn_surface_dma_upload(d, 49, 0, nullptr, &uniforms, sizeof(uniforms)) ==
              SVGA3_VLKN_SUCCESS);
        checkDraw(draw, 0xFF00FF00u);
        if (d->backend->features().shaderClipDistance) {
            // A negative scalar SV_ClipDistance must reject the entire triangle.
            auto clip = std::vector<uint32_t>(std::begin(vsVertexId), std::end(vsVertexId));
            clip.insert(clip.begin() + 11, {0x04000067, 0x00102012, 4, 2});
            clip.insert(clip.end() - 1, {0x05000036, 0x00102012, 4, 0x00004001, 0xbf800000});
            clip[1] = uint32_t(clip.size());
            const uint32_t clipBytes = clip[1] * 4;
            memcpy(page(ppnOf(60)) + 3000, clip.data(), clipBytes);
            const uint32_t setupClip[] = {1201, 12, 13, 1, clipBytes, 1203, 16, 4, 13, 18, 3000,
                                           1150, 8, 13, 1};
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, setupClip, sizeof(setupClip), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            checkDraw(draw, 0xFF0000FFu);
            clip[clip.size() - 2] = 0x3f800000;
            memcpy(page(ppnOf(60)) + 3000, clip.data(), clipBytes);
            const uint32_t bindClip[] = {1203, 16, 4, 13, 18, 3000};
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, bindClip, sizeof(bindClip), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            checkDraw(draw, 0xFF00FF00u);
            const uint32_t restore[] = {1150, 8, 10, 1, 1202, 4, 13};
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, restore, sizeof(restore), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
        }
        const uint32_t nonzeroFirst[] = {1152, 8, 3, 8};
        checkDraw(nonzeroFirst, 0xFF00FF00u);
        const uint32_t indexedWithBias[] = {1159, 12, 19, 89, sizeof(triangle), 1155, 20, 3, 2, 4, 8, 1};
        checkDraw(indexedWithBias, 0xFF00FF00u);
        uniforms.vertexIdBias[0] = 8;
        CHECK(svga3_vlkn_surface_dma_upload(d, 49, 0, nullptr, &uniforms, sizeof(uniforms)) ==
              SVGA3_VLKN_SUCCESS);
        checkDraw(draw, 0xFF0000FFu); // Every position lookup is out of bounds.

        const uint32_t restoreInput[] = {
            1202, 4, 10, 1150, 8, 1, 1, 1157, 4, 1, 1158, 16, 0, 19, 16, 0,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, restoreInput, sizeof(restoreInput), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        checkDraw(draw, 0xFF00FF00u);
        CHECK(packet(d, 1098, Svga3GbSid{49}) == SVGA3_VLKN_SUCCESS);
        const uint32_t restorePixelShader[] = {1150, 8, 3, 2, 1152, 8, 3, 0};
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, restorePixelShader, sizeof(restorePixelShader), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
    }
    const auto uniformBuffer = d->surfaceMgr->getSurface(23)->buffer();
    const SVGA3dBox secondConstant{256, 0, 0, sizeof(cyan), 1, 1};
    CHECK(svga3_vlkn_surface_dma_upload(d, 23, 0, &secondConstant, cyan, sizeof(cyan)) == SVGA3_VLKN_SUCCESS);
    CHECK(d->surfaceMgr->getSurface(23)->buffer() == uniformBuffer);
    const float white[] = {1, 1, 1, 1};
    const SVGA3dBox firstConstant{0, 0, 0, sizeof(white), 1, 1};
    CHECK(svga3_vlkn_surface_dma_upload(d, 23, 0, &firstConstant, white, sizeof(white)) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FFFFu);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, draw, sizeof(draw), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFFFFFFu);
    const uint32_t constantOffset[] = {1221, 8, 0, 256, 1152, 8, 3, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, constantOffset, sizeof(constantOffset), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FFFFu);
    // Mesa resends a whole buffer to change part of it. Each queued draw must
    // read the constants it was issued with, without a new allocation each time.
    const uint32_t scissored[] = {1221, 8, 0, 0, 1197, 32, 9, 0x00000103, 0, 0, 0, 0x00000101, 0x3f800000, 0, 1164, 4, 9};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, scissored, sizeof(scissored), &badOffset) == SVGA3_VLKN_SUCCESS);
    realAllocateMemory = d->backend->dispatch().vkAllocateMemory;
    d->backend->dispatch().vkAllocateMemory = countAllocateMemory;
    const auto columnColor = [](uint32_t x) { return x % 7 * 40 << 16 | x % 5 * 60 << 8 | x % 3 * 120 | 0xFF000000u; };
    for (uint32_t x = 0; x < 16; ++x) {
        const float color[] = {x % 7 * 40 / 255.0f, x % 5 * 60 / 255.0f, x % 3 * 120 / 255.0f, 1};
        memcpy(page(ppnOf(62)), color, sizeof(color));
        CHECK(packet(d, 1101, Svga3GbImageBox{{23, 0, 0}, {0, 0, 0, 256 + sizeof(cyan), 1, 1}}) == SVGA3_VLKN_SUCCESS);
        const uint32_t column[] = {1175, 20, 0, x, 0, x + 1, 16, 1152, 8, 3, 0};
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, column, sizeof(column), &badOffset) == SVGA3_VLKN_SUCCESS);
    }
    d->backend->dispatch().vkAllocateMemory = realAllocateMemory;
    CHECK(allocationCount == 0 || d->backend->prefersBufferRename(256 + sizeof(cyan)));
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    for (uint32_t x = 6; x < 10; ++x) CHECK(host1[8 * 16 + x] == columnColor(x));
    const uint32_t unscissored[] = {1198, 4, 9, 1175, 20, 0, 0, 0, 16, 16};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, unscissored, sizeof(unscissored), &badOffset) == SVGA3_VLKN_SUCCESS);
    /* A full-screen update copies only what changed since the last one, and
     * everything whenever something else may have written the screen. */
    CHECK(svga3_vlkn_device_set_framebuffer_import(d, true) == SVGA3_VLKN_SUCCESS);
    if (d->backend->framebufferImportAlignment()) {
        constexpr size_t bytes = 65536;
        constexpr uint32_t W = 16, whole = W * W;
        const auto allocate = [&] {
            return std::unique_ptr<uint32_t, decltype(&std::free)>(
                static_cast<uint32_t *>(std::aligned_alloc(bytes, bytes)), &std::free);
        };
        const auto screen = allocate(), other = allocate();
        std::vector<uint8_t> vram(4096);
        auto *shown = screen.get();
        const auto show = [&](uint32_t *memory) {
            shown = memory;
            return svga3_vlkn_device_set_framebuffer(d, memory, 0, bytes, W, W, W * 4, 32);
        };
        const auto bind = [&](uint32_t sid) { return packet(d, 1126, Svga3GbBindScreenTarget{0, {sid, 0, 0}}); };
        /* Copied pixels; the screen must then match all of `sid`. */
        const auto update = [&](uint32_t sid, uint32_t w = 16, uint32_t h = 16, bool complete = true) {
            d->backend->resetPerformanceCounters();
            CHECK(packet(d, 1127, Svga3GbUpdateScreenTarget{0, 0, 0, w, h}) == SVGA3_VLKN_SUCCESS);
            const auto copied = d->backend->performanceCounters()->readbackBytes / 4;
            CHECK(svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS);
            std::vector<uint32_t> pixels(whole);
            CHECK(svga3_vlkn_surface_dma_download(d, sid, 0, nullptr, pixels.data(), W * 4) == SVGA3_VLKN_SUCCESS);
            CHECK(!complete || memcmp(pixels.data(), shown, whole * 4) == 0);
            return copied;
        };
        const auto run = [&](const auto &commands) {
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, commands.data(), sizeof(commands), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
        };
        uint32_t shade = 0;
        const auto recolor = [&] {   /* the next draws use a color not seen before */
            const float color[] = {float(++shade % 7) / 8, float(shade % 11) / 16, float(shade % 13) / 16, 1};
            const SVGA3dBox box{0, 0, 0, sizeof(color), 1, 1};
            CHECK(svga3_vlkn_surface_dma_upload(d, 23, 0, &box, color, sizeof(color)) == SVGA3_VLKN_SUCCESS);
        };
        const auto drawIn = [&](uint32_t l, uint32_t t, uint32_t r, uint32_t b) {
            recolor();
            run(std::array<uint32_t, 11>{1175, 20, 0, l, t, r, b, 1152, 8, 3, 0});
        };
        const auto clearTarget = [&] {
            run(std::array<uint32_t, 7>{1176, 20, 5, (++shade % 2) * 0x3f800000, 0, 0x3f000000, 0x3f800000});
        };
        const auto upload = [&](uint32_t sid, SVGA3dBox box) {
            std::vector<uint32_t> pixels(size_t(box.w) * box.h, 0xff000000u | ++shade * 0x10305u);
            CHECK(svga3_vlkn_surface_dma_upload(d, sid, 0, &box, pixels.data(), box.w * 4) == SVGA3_VLKN_SUCCESS);
        };
        const SVGA3dBox everything{0, 0, 0, W, W, 1};
        const Svga3GbDefineSurface second{28, 0, SVGA3D_A8R8G8B8, 1, 0, 0, {W, W, 1}};

        d->backend->enablePerformanceCounters(true);
        d->surfaceMgr->checkPartialPresents(true);
        run(std::array<uint32_t, 13>{1197, 32, 5, 0x00000103, 0, 0, 0, 0x00000101, 0x3f800000, 0, 1164, 4, 5});
        CHECK(show(screen.get()) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_set_vram(d, vram.data(), 0xE0000000ull, vram.size()) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1124, Svga3GbDefineScreenTarget{0, W, W, 0, 0, 0, 0}) == SVGA3_VLKN_SUCCESS);
        CHECK(bind(18) == SVGA3_VLKN_SUCCESS);
        memset(screen.get(), 0x5a, bytes);
        CHECK(update(18) == whole);
        CHECK(update(18) == 0);

        /* Writers of the surface. */
        drawIn(6, 7, 10, 12);
        CHECK(update(18) == 4 * 5);
        drawIn(6, 7, 8, 9);
        drawIn(8, 8, 10, 12);
        CHECK(update(18) == 4 * 5);
        drawIn(6, 7, 7, 8);
        run(std::array<uint32_t, 13>{1197, 32, 6, 0x00000103, 0, 0, 0, 1, 0x3f800000, 0, 1164, 4, 6});   /* no scissor */
        run(std::array<uint32_t, 7>{1152, 8, 3, 0, 1164, 4, 5});
        CHECK(update(18) == whole);
        clearTarget();
        CHECK(update(18) == whole);
        drawIn(8, 8, 9, 9);
        clearTarget();
        CHECK(update(18) == whole);
        upload(18, {3, 4, 0, 5, 2, 1});
        CHECK(update(18) == 5 * 2);
        upload(18, {0, 0, 0, 1, 1, 1});
        drawIn(8, 8, 10, 9);
        CHECK(update(18) == 10 * 9);
        CHECK(packet(d, 1097, second) == SVGA3_VLKN_SUCCESS);
        upload(28, everything);
        const SVGA3dCopyBox boxes[] = {{1, 2, 0, 3, 4, 1, 0, 0, 0}, {5, 5, 0, 2, 2, 1, 0, 0, 0}};
        CHECK(svga3_vlkn_surface_copy(d, 28, 18, boxes, 1) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == 3 * 4);
        CHECK(svga3_vlkn_surface_copy(d, 28, 18, boxes, 2) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == 6 * 5);
        const SVGA3dCopyBox within{9, 9, 0, 2, 3, 1, 0, 0, 0};
        CHECK(svga3_vlkn_surface_copy(d, 18, 18, &within, 1) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == 2 * 3);
        const SVGA3dBox from{0, 0, 0, 4, 4, 1}, to{4, 4, 0, 8, 8, 1};
        upload(28, everything);
        CHECK(svga3_vlkn_surface_stretch_blt(d, 28, 18, &from, &to, SVGA3D_STRETCH_BLT_POINT) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        /* A legacy context finds the image already in the layout a small draw left. */
        CHECK(svga3_vlkn_context_create(d, 77) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_context_set_render_target(d, 77, SVGA3D_RT_COLOR0, 18, 0, 0) == SVGA3_VLKN_SUCCESS);
        const SVGA3dRect all{0, 0, W, W};
        CHECK(svga3_vlkn_context_set_viewport(d, 77, &all) == SVGA3_VLKN_SUCCESS);
        drawIn(8, 8, 9, 9);
        CHECK(svga3_vlkn_context_clear(d, 77, SVGA3D_CLEAR_COLOR, 0xff13579b, 1, 0, nullptr, 0) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        CHECK(svga3_vlkn_context_destroy(d, 77) == SVGA3_VLKN_SUCCESS);

        /* An update that leaves changes out must not lose them. */
        clearTarget();
        CHECK(update(18, 8, 8, false) == 8 * 8);
        CHECK(update(18) == whole);
        upload(18, {12, 12, 0, 2, 2, 1});
        CHECK(update(18, 4, 4, false) == 0);
        CHECK(update(18, W, 13, false) == 2);
        CHECK(update(18) == 4);

        /* Writers and replacements of the screen: always a full copy. */
        CHECK(svga3_vlkn_device_finish_presents(d) == SVGA3_VLKN_SUCCESS);
        memset(screen.get(), 0x11, whole * 4);
        CHECK(update(18) == whole);
        memset(other.get(), 0x22, bytes);
        CHECK(show(other.get()) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        clearTarget();
        CHECK(update(18) == whole);
        CHECK(show(screen.get()) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        CHECK(show(screen.get()) == SVGA3_VLKN_SUCCESS);   /* registering it again changes nothing */
        CHECK(update(18) == 0);
        CHECK(svga3_vlkn_device_set_framebuffer(d, screen.get(), 0, bytes, W, W, W * 8, 32) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18, W, W, false) == whole);
        CHECK(show(screen.get()) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        CHECK(svga3_vlkn_device_set_scanout_offset(d, 4096) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18, W, W, false) == whole);
        CHECK(memcmp(screen.get() + 1024, screen.get(), whole * 4) == 0);
        memset(screen.get(), 0x33, whole * 4);
        CHECK(show(screen.get()) == SVGA3_VLKN_SUCCESS);   /* also puts the offset back to 0 */
        CHECK(update(18) == whole);
        const uint32_t guestUpdate[] = {SVGA_CMD_UPDATE, 0, 0, W, W};
        size_t used = 0;
        CHECK(svga3_vlkn_fifo_execute(d, guestUpdate, sizeof(guestUpdate), &used) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        const uint32_t rectCopy[] = {SVGA_CMD_RECT_COPY, 0, 0, 4, 4, 2, 2};
        CHECK(svga3_vlkn_fifo_execute(d, rectCopy, sizeof(rectCopy), &used) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);

        /* Another source, a blank screen and a reused surface ID. */
        upload(28, everything);
        CHECK(bind(28) == SVGA3_VLKN_SUCCESS);
        CHECK(update(28) == whole);
        CHECK(bind(18) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        CHECK(bind(SVGA3D_INVALID_ID) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1127, Svga3GbUpdateScreenTarget{0, 0, 0, 4, 4}) == SVGA3_VLKN_SUCCESS);
        CHECK(bind(18) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        CHECK(bind(28) == SVGA3_VLKN_SUCCESS);
        CHECK(update(28) == whole);
        CHECK(packet(d, 1098, Svga3GbSid{28}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1097, second) == SVGA3_VLKN_SUCCESS);
        upload(28, {0, 0, 0, W, W, 1});
        CHECK(bind(28) == SVGA3_VLKN_SUCCESS);
        CHECK(update(28) == whole);
        CHECK(packet(d, 1097, second) == SVGA3_VLKN_SUCCESS);   /* redefined while on screen */
        upload(28, everything);
        CHECK(bind(28) == SVGA3_VLKN_SUCCESS);
        CHECK(update(28) == whole);
        CHECK(bind(18) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);

        /* Other presentation commands write the screen without a bind. */
        const SVGA3dSurfaceImageId source{28, 0, 0};
        const SVGASignedRect small{0, 0, 4, 4}, large{2, 2, 10, 10}, clips[] = {{0, 0, 1, 1}, {2, 2, 4, 4}};
        const auto blit = [&](const SVGASignedRect &to, uint32_t clipCount) {
            CHECK(d->surfaceMgr->blitSurfaceToScreen(source, small, 0, to, clips, clipCount, d->guestMem.get()) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(update(18) == whole);
        };
        upload(28, everything);
        blit(small, 0);
        blit(large, 0);
        blit(small, 2);
        const SVGA3dCopyRect copied[] = {{1, 1, 3, 3, 0, 0}, {9, 9, 3, 3, 0, 0}};
        for (uint32_t count = 1; count <= 2; ++count) {
            CHECK(d->surfaceMgr->present(28, copied, count, d->guestMem.get()) == SVGA3_VLKN_SUCCESS);
            CHECK(update(18) == whole);
        }

        /* The guest writes VRAM without telling us, so a screen inside it is never tracked. */
        CHECK(svga3_vlkn_device_set_vram(d, nullptr, 0, 0) == SVGA3_VLKN_SUCCESS);
        for (unsigned i = 0; i < 2; ++i) {
            memset(screen.get(), 0x44, whole * 4);
            CHECK(update(18) == whole);
        }
        CHECK(svga3_vlkn_device_set_vram(d, vram.data(), 0xE0000000ull, vram.size()) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);
        CHECK(svga3_vlkn_device_set_vram(d, nullptr, 0, 0) == SVGA3_VLKN_SUCCESS);
        memset(screen.get(), 0x55, whole * 4);
        CHECK(svga3_vlkn_device_set_vram(d, vram.data(), 0xE0000000ull, vram.size()) == SVGA3_VLKN_SUCCESS);
        CHECK(update(18) == whole);

        /* The comparison itself must notice a stale pixel. */
        CHECK(d->surfaceMgr->partialPresentsChecked() > 0 && d->surfaceMgr->partialPresentMismatches() == 0);
        screen.get()[5] ^= 1;
        CHECK(update(18, W, W, false) == 0);
        CHECK(d->surfaceMgr->partialPresentMismatches() == 1);

        d->surfaceMgr->checkPartialPresents(false);
        CHECK(packet(d, 1125, Svga3GbStid{0}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1098, Svga3GbSid{28}) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_set_vram(d, nullptr, 0, 0) == SVGA3_VLKN_SUCCESS);
        std::vector<uint32_t> plain(whole);
        CHECK(svga3_vlkn_device_set_framebuffer(d, plain.data(), 0, whole * 4, W, W, W * 4, 32) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_set_framebuffer_import(d, false) == SVGA3_VLKN_SUCCESS);
        run(std::array<uint32_t, 13>{1175, 20, 0, 0, 0, W, W, 1164, 4, SVGA3D_INVALID_ID, 1198, 4, 5});
        d->backend->enablePerformanceCounters(false);
        printf("partial presents: %llu compared with the whole surface\n",
               static_cast<unsigned long long>(d->surfaceMgr->partialPresentsChecked()));
    } else {
        printf("partial presents: SKIPPED, no framebuffer import\n");
    }
    CHECK(packet(d, 1098, Svga3GbSid{23}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{23}) == SVGA3_VLKN_SUCCESS);

    const uint32_t psSample[] = {
        0x40, 39, 0x03000065, 0x001020f2, 0,
        0x04001858, 0x00107000, 0, 0x1111, 0x0300005a, 0x00106000, 0,
        0x02000068, 1,
        0x08000036, 0x001000f2, 0, 0x00004002, 0x3f400000, 0x3f400000, 0, 0,
        0x0b000048, 0x001000f2, 0, 0x00100e46, 0, // sample_l with explicit zero LOD
        0x00107e46, 0, 0x00106000, 0, 0x00004001, 0,
        0x05000036, 0x001020f2, 0, 0x00100e46, 0, 0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
    };
    memcpy(page(ppnOf(60)) + 768, psSample, sizeof(psSample));
    const Svga3GbDefineSurface sampled{24, 0, SVGA3D_A8R8G8B8, 1, 0, 0, {2, 2, 1}};
    const uint32_t texels[] = {0xff00ff00, 0xff00ff00, 0, 0xff00ff00, 0xff0000ff};
    const Svga3GbDefineSurface texelBuffer{29, 0, SVGA3D_BUFFER, 1, 0, 0, {4 + sizeof(texels), 1, 1}};
    CHECK(packet(d, 1097, sampled) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1097, texelBuffer) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{29, SVGA3D_MOBFMT_PT64_0, ppnOf(63), 4096}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{29, 29}) == SVGA3_VLKN_SUCCESS);
    memcpy(page(ppnOf(63)) + 4, texels, sizeof(texels));
    const uint32_t transfer[] = {
        1219, 12, 29, 4, sizeof(texels),
        1210, 48, 29, 4, 12, 24, 24, 0, 0, 0, 0, 2, 2, 1,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, transfer, sizeof(transfer), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{40, SVGA3D_MOBFMT_PT64_0, ppnOf(120), 4096}) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{41, SVGA3D_MOBFMT_RANGE, ppnOf(121), 8192}) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t bindResourceTable[] = {1207, 16, 4, 40, 2, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, bindResourceTable,
                                          sizeof(bindResourceTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t bindSamplerTable[] = {1207, 16, 4, 40, 7, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, bindSamplerTable,
                                          sizeof(bindSamplerTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t sampledDraw[] = {
        1201, 12, 4, 2, sizeof(psSample),
        1203, 16, 4, 4, 18, 768,
        1150, 8, 4, 2,
        1185, 32, 3, 24, SVGA3D_A8R8G8B8, 3, 0, 0, 1, 1,
        1149, 12, 0, 2, 3,
        1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0,
        1151, 12, 0, 2, 2,
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, sampledDraw, sizeof(sampledDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const auto samplerHandle = d->dxContexts.at(4).samplers.at(2).handle;
    CHECK(samplerHandle != VK_NULL_HANDLE);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, draw, sizeof(draw), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).samplers.at(2).handle == samplerHandle);
    const uint32_t readbackResourceTable[] = {1208, 8, 4, 2};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, readbackResourceTable,
                                          sizeof(readbackResourceTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    uint32_t resourceEntry[8]{};
    memcpy(resourceEntry, page(ppnOf(120)) + 3 * 32, sizeof(resourceEntry));
    CHECK(resourceEntry[0] == 24 && resourceEntry[1] == SVGA3D_A8R8G8B8 &&
          resourceEntry[2] == 3 && resourceEntry[5] == 1 && resourceEntry[6] == 1);
    memcpy(page(ppnOf(121)), page(ppnOf(120)), 4096);
    const uint32_t restoreResourceTable[] = {1207, 16, 4, 41, 2, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, restoreResourceTable,
                                          sizeof(restoreResourceTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).shaderResources[1][0] == 3);
    const uint32_t readbackSamplerTable[] = {1208, 8, 4, 7};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, readbackSamplerTable,
                                          sizeof(readbackSamplerTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(page(ppnOf(120))[2 * 64 + 4] == 3);
    memcpy(page(ppnOf(121)), page(ppnOf(120)), 4096);
    const uint32_t restoreSamplerTable[] = {1207, 16, 4, 41, 7, 4096};
    CHECK(svga3_vlkn_command_buffer_execute(d, SVGA3D_INVALID_ID, restoreSamplerTable,
                                          sizeof(restoreSamplerTable), &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).activeSamplers[1][0] == 2);
    CHECK(packet(d, 1094, Svga3GbMobId{40}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{41}) == SVGA3_VLKN_SUCCESS);
    auto offsetShader = std::vector<uint32_t>(std::begin(psSample), std::end(psSample));
    offsetShader[22] = 0x8c000048;
    offsetShader.insert(offsetShader.begin() + 23, 1 | (15 << 9)); // sample_l offset x = -1
    ++offsetShader[1];
    const auto offsetBytes = uint32_t(offsetShader.size() * sizeof(uint32_t));
    memcpy(page(ppnOf(60)) + 2800, offsetShader.data(), offsetBytes);
    const uint32_t sampleWithOffset[] = {
        1201, 12, 12, 2, offsetBytes, 1203, 16, 4, 12, 18, 2800, 1150, 8, 12, 2,
        1152, 8, 3, 0, 1202, 4, 12,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, sampleWithOffset, sizeof(sampleWithOffset), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);

    for (uint32_t mip : {0u, 1u}) {
        const uint32_t querySize[] = {
            0x40, 17, 0x03000065, 0x001020f2, 0,
            0x04001858, 0x00107000, 0, 0x5555,
            0x0700003d, 0x001020f2, 0, 0x00004001, mip, 0x00107e46, 0,
            0x0100003e, 0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
        };
        memcpy(page(ppnOf(60)) + 2800, querySize, sizeof(querySize));
        const uint32_t drawResourceSize[] = {
            1201, 12, 12, 2, sizeof(querySize), 1203, 16, 4, 12, 18, 2800, 1150, 8, 12, 2,
            1152, 8, 3, 0, 1202, 4, 12,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawResourceSize, sizeof(drawResourceSize), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == (mip == 0 ? 0xFFFFFF00u : 0xFF000000u));
    }
    std::vector<uint32_t> extraSamplers{1150, 8, 4, 2};
    for (uint32_t id = 100; id < 400; ++id) {
        const uint32_t define[] = {1199, 44, id, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0};
        extraSamplers.insert(extraSamplers.end(), std::begin(define), std::end(define));
    }
    for (uint32_t id = 100; id < 167; ++id) {
        const uint32_t drawSampler[] = {1151, 12, 0, 2, id, 1152, 8, 3, 0};
        extraSamplers.insert(extraSamplers.end(), std::begin(drawSampler), std::end(drawSampler));
    }
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, extraSamplers.data(), extraSamplers.size() * sizeof(uint32_t),
          &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).samplers.size() == 301);
    CHECK(d->dxContexts.at(4).residentSamplers.size() == 64);
    extraSamplers.clear();
    for (uint32_t id = 100; id < 400; ++id) {
        const uint32_t destroy[] = {1200, 4, id};
        extraSamplers.insert(extraSamplers.end(), std::begin(destroy), std::end(destroy));
    }
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, extraSamplers.data(), extraSamplers.size() * sizeof(uint32_t),
          &badOffset) == SVGA3_VLKN_SUCCESS);
    const uint32_t vsImplicitSample[] = {
        0x10040, 37, 0x0300005f, 0x001010f2, 0,
        0x04000067, 0x001020f2, 0, 1, 0x03000065, 0x001020f2, 1,
        0x04001858, 0x00107000, 0, 0x5555, 0x0300005a, 0x00106000, 0,
        0x05000036, 0x001020f2, 0, 0x00101e46, 0,
        0x0c000045, 0x001020f2, 1, 0x00004002, 0x3f400000, 0x3f400000, 0, 0,
        0x00107e46, 0, 0x00106000, 0, 0x0100003e,
    };
    const uint32_t psVertexSample[] = {
        0x40, 14, 0x03001062, 0x001010f2, 1, 0x03000065, 0x001020f2, 0,
        0x05000036, 0x001020f2, 0, 0x00101e46, 1, 0x0100003e,
    };
    memcpy(page(ppnOf(60)) + 2800, vsImplicitSample, sizeof(vsImplicitSample));
    memcpy(page(ppnOf(60)) + 3000, psVertexSample, sizeof(psVertexSample));
    const uint32_t drawVertexSample[] = {
        1201, 12, 11, 1, sizeof(vsImplicitSample), 1203, 16, 4, 11, 18, 2800,
        1201, 12, 12, 2, sizeof(psVertexSample), 1203, 16, 4, 12, 18, 3000,
        1150, 8, 11, 1, 1150, 8, 12, 2, 1149, 12, 0, 1, 3, 1151, 12, 0, 1, 2,
        1152, 8, 3, 0, 1150, 8, 1, 1, 1150, 8, 4, 2, 1202, 4, 11, 1202, 4, 12,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawVertexSample, sizeof(drawVertexSample), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
    const uint32_t destroySamplerAndView[] = {1200, 4, 2, 1186, 4, 3};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, destroySamplerAndView, sizeof(destroySamplerAndView),
          &badOffset) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
    if (d->backend->features().textureCompressionBC) {
        const Svga3GbDefineSurface compressed{38, 0, SVGA3D_BC1_TYPELESS, 1, 0, 0, {4, 4, 1}};
        CHECK(packet(d, 1097, compressed) == SVGA3_VLKN_SUCCESS);
        const std::array<uint32_t, 2> redBlock{0xf800, 0};
        CHECK(svga3_vlkn_surface_dma_upload(d, 38, 0, nullptr, redBlock.data(), sizeof(redBlock)) ==
              SVGA3_VLKN_SUCCESS);
        const uint32_t sampleCompressed[] = {
            1185, 32, 3, 38, SVGA3D_BC1_UNORM_SRGB, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
            1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0,
            1151, 12, 0, 2, 2, 1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, sampleCompressed, sizeof(sampleCompressed), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
        CHECK(packet(d, 1098, Svga3GbSid{38}) == SVGA3_VLKN_SUCCESS);
    }

    if (d->backend->customBorderColors()) {
        uint32_t borderShader[std::size(psSample)];
        std::copy(std::begin(psSample), std::end(psSample), borderShader);
        borderShader[18] = 0xbe800000; // sample outside the U coordinate range
        memcpy(page(ppnOf(60)) + 2800, borderShader, sizeof(borderShader));
        const uint32_t drawBorder[] = {
            1201, 12, 11, 2, sizeof(borderShader), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
            1185, 32, 3, 24, SVGA3D_A8R8G8B8, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
            1199, 44, 2, 0, 0x00030304, 0, 0, 0x3f800000, 0, 0x3f800000, 0x3f800000, 0, 0,
            1151, 12, 0, 2, 2, 1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3, 1202, 4, 11,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawBorder, sizeof(drawBorder), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFFFF00FFu);
    }
    {
        uint32_t mirrorShader[std::size(psSample)];
        std::copy(std::begin(psSample), std::end(psSample), mirrorShader);
        mirrorShader[18] = 0xbf400000; // U = -0.75 mirrors onto the blue texel at 0.75
        memcpy(page(ppnOf(60)) + 2800, mirrorShader, sizeof(mirrorShader));
        const uint32_t drawMirror[] = {
            1201, 12, 11, 2, sizeof(mirrorShader), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
            1185, 32, 3, 24, SVGA3D_A8R8G8B8, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
            1199, 44, 2, 0, 0x00030305, 0, 0, 0, 0, 0, 0, 0, 0,
            1151, 12, 0, 2, 2, 1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3, 1202, 4, 11,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawMirror, sizeof(drawMirror), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        const bool mirrors = d->backend->mirrorOnceAddressMode() == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
        CHECK(host1[8 * 16 + 8] == (mirrors ? 0xFF0000FFu : 0xFF00FF00u));
    }
    const Svga3GbDefineSurfaceV2 arrayTexture{30, 0, SVGA3D_A8R8G8B8, 1, 0, 0, {2, 2, 1}, 2, 0};
    CHECK(packet(d, 1134, arrayTexture) == SVGA3_VLKN_SUCCESS);
    uint32_t arrayShader[std::size(psSample)];
    std::copy(std::begin(psSample), std::end(psSample), arrayShader);
    arrayShader[5] = 0x04004058; // dcl_resource_tex2darray
    memcpy(page(ppnOf(60)) + 2800, arrayShader, sizeof(arrayShader));
    const uint32_t drawArray[] = {
        1210, 48, 29, 4, 12, 24, 30, 1, 0, 0, 0, 2, 2, 1,
        1201, 12, 11, 2, sizeof(arrayShader), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
        1185, 32, 3, 30, SVGA3D_A8R8G8B8, 3, 0, 1, 1, 1,
        1149, 12, 0, 2, 3,
        1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0,
        1151, 12, 0, 2, 2,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1152, 8, 3, 0,
        1200, 4, 2, 1186, 4, 3, 1202, 4, 11,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawArray, sizeof(drawArray), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
    CHECK(packet(d, 1098, Svga3GbSid{30}) == SVGA3_VLKN_SUCCESS);
    const Svga3GbDefineSurface volumeTexture{35, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_A8R8G8B8, 1, 0, 0, {2, 2, 2}};
    CHECK(packet(d, 1097, volumeTexture) == SVGA3_VLKN_SUCCESS);
    const uint32_t volumeShader[] = {
        0x40, 47, 0x03000065, 0x001020f2, 0,
        0x04002858, 0x00107000, 0, 0x5555, 0x0300005a, 0x00106000, 0,
        0x02000068, 1,
        0x08000036, 0x001000f2, 0, 0x00004002, 0x3f400000, 0x3f400000, 0x3f400000, 0,
        0x13000049, 0x001000f2, 0, 0x00100e46, 0, // sample_d on the second Z slice
        0x00107e46, 0, 0x00106000, 0,
        0x00004002, 0, 0, 0, 0, 0x00004002, 0, 0, 0, 0,
        0x05000036, 0x001020f2, 0, 0x00100e46, 0, 0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
    };
    memcpy(page(ppnOf(60)) + 2800, volumeShader, sizeof(volumeShader));
    const uint32_t drawVolume[] = {
        1210, 48, 29, 4, 12, 24, 35, 0, 0, 0, 1, 2, 2, 1,
        1201, 12, 11, 2, sizeof(volumeShader), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
        1185, 32, 3, 35, SVGA3D_A8R8G8B8, 4, 0, 0, 1, 1,
        1149, 12, 0, 2, 3,
        1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0,
        1151, 12, 0, 2, 2,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1152, 8, 3, 0,
        1200, 4, 2, 1186, 4, 3, 1202, 4, 11,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawVolume, sizeof(drawVolume), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
    const uint32_t clearSlice[] = {
        1187, 28, 7, 35, SVGA3D_A8R8G8B8, 4, 0, 0, 1,
        1176, 20, 7, 0, 0, 0, 0x3f800000,
        1188, 4, 7,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, clearSlice, sizeof(clearSlice), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const SVGA3dBox firstSlice{0, 0, 0, 2, 2, 1}, secondSlice{0, 0, 1, 2, 2, 1};
    std::array<uint32_t, 4> slicePixels{};
    CHECK(svga3_vlkn_surface_dma_download(d, 35, 0, &firstSlice, slicePixels.data(), 8) == SVGA3_VLKN_SUCCESS);
    CHECK(slicePixels[3] == 0xFF000000u);
    CHECK(svga3_vlkn_surface_dma_download(d, 35, 0, &secondSlice, slicePixels.data(), 8) == SVGA3_VLKN_SUCCESS);
    CHECK(slicePixels[3] == 0xFF0000FFu);
    const uint32_t drawSlice[] = {
        1187, 28, 7, 35, SVGA3D_A8R8G8B8, 4, 0, 1, 1,
        1161, 8, SVGA3D_INVALID_ID, 7, 1150, 8, 2, 2,
        1174, 28, 0, 0, 0, 0x40000000, 0x40000000, 0, 0x3f800000,
        1175, 20, 0, 0, 0, 2, 2,
        1152, 8, 3, 0,
        1174, 28, 0, 0, 0, 0x41800000, 0x41800000, 0, 0x3f800000,
        1175, 20, 0, 8, 0, 16, 16,
        1161, 8, SVGA3D_INVALID_ID, 5, 1188, 4, 7,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawSlice, sizeof(drawSlice), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 35, 0, &secondSlice, slicePixels.data(), 8) == SVGA3_VLKN_SUCCESS);
    CHECK(slicePixels[3] == 0xFF00FF00u);

    CHECK(packet(d, 1098, Svga3GbSid{35}) == SVGA3_VLKN_SUCCESS);

    const Svga3GbDefineSurface lineTexture{36, SVGA3D_SURFACE_1D, SVGA3D_A8R8G8B8, 1, 0, 0, {2, 1, 1}};
    CHECK(packet(d, 1097, lineTexture) == SVGA3_VLKN_SUCCESS);
    const uint32_t lineTexels[] = {0xff00ff00, 0xff0000ff};
    CHECK(svga3_vlkn_surface_dma_upload(d, 36, 0, nullptr, lineTexels, sizeof(lineTexels)) == SVGA3_VLKN_SUCCESS);
    uint32_t lineShader[std::size(psSample)];
    std::copy(std::begin(psSample), std::end(psSample), lineShader);
    lineShader[5] = 0x04001058; // dcl_resource_tex1d
    memcpy(page(ppnOf(60)) + 2800, lineShader, sizeof(lineShader));
    const uint32_t drawLineTexture[] = {
        1201, 12, 11, 2, sizeof(lineShader), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
        1185, 32, 3, 36, SVGA3D_A8R8G8B8, 2, 0, 0, 1, 1,
        1149, 12, 0, 2, 3, 1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0,
        1151, 12, 0, 2, 2, 1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000, 1152, 8, 3, 0,
        1200, 4, 2, 1186, 4, 3, 1202, 4, 11,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawLineTexture, sizeof(drawLineTexture), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
    CHECK(packet(d, 1098, Svga3GbSid{36}) == SVGA3_VLKN_SUCCESS);

    const Svga3GbDefineSurface sampledDepth{34, SVGA3D_SURFACE_HINT_DEPTHSTENCIL,
                                             SVGA3D_D32_FLOAT, 1, 0, 0, {2, 2, 1}};
    CHECK(packet(d, 1097, sampledDepth) == SVGA3_VLKN_SUCCESS);
    const float depthTexels[] = {0, 0, 0, 1};
    CHECK(svga3_vlkn_surface_dma_upload(d, 34, 0, nullptr, depthTexels, 8) == SVGA3_VLKN_SUCCESS);
    const uint32_t sampleDepth[] = {
        1150, 8, 4, 2,
        1185, 32, 3, 34, SVGA3D_R32_FLOAT, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
        1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0, 1151, 12, 0, 2, 2,
        1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, sampleDepth, sizeof(sampleDepth), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    uint32_t compareShader[std::size(psSample)];
    std::copy(std::begin(psSample), std::end(psSample), compareShader);
    // Mesa uses a regular dcl_sampler token with the comparison instruction.
    compareShader[22] = 0x0b000047; // sample_c_lz
    compareShader[32] = 0x3f000000; // reference depth 0.5, less than the sampled 1.0
    memcpy(page(ppnOf(60)) + 2800, compareShader, sizeof(compareShader));
    const uint32_t compareDepth[] = {
        1201, 12, 11, 2, sizeof(compareShader), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
        1185, 32, 3, 34, SVGA3D_R32_FLOAT, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
        1199, 44, 2, 128, 0x00030303, 0, 0x0200, 0, 0, 0, 0, 0, 0,
        1151, 12, 0, 2, 2, 1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3, 1202, 4, 11,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, compareDepth, sizeof(compareDepth), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFFFFFFu);
    CHECK(packet(d, 1098, Svga3GbSid{34}) == SVGA3_VLKN_SUCCESS);
    constexpr uint64_t bindDepthStencil = 1u << 25;
    const Svga3GbDefineSurfaceV3 typelessDepth{34, bindDepthStencil, SVGA3D_R16_TYPELESS,
                                               1, 0, 0, 0, 0, {2, 2, 1}, 1};
    CHECK(packet(d, SVGA_3D_CMD_DEFINE_GB_SURFACE_V3, typelessDepth) == SVGA3_VLKN_SUCCESS);
    const uint16_t depth16Texels[] = {0, 0, 0, UINT16_MAX};
    CHECK(svga3_vlkn_surface_dma_upload(d, 34, 0, nullptr, depth16Texels, 4) == SVGA3_VLKN_SUCCESS);
    const uint32_t sampleDepth16[] = {
        1150, 8, 4, 2,
        1185, 32, 3, 34, SVGA3D_R16_UNORM, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
        1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0, 1151, 12, 0, 2, 2,
        1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, sampleDepth16, sizeof(sampleDepth16), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    CHECK(packet(d, 1098, Svga3GbSid{34}) == SVGA3_VLKN_SUCCESS);
    const uint32_t psStencilRead[] = {
        0x40, 27, 0x03000065, 0x001020f2, 0,
        0x04001858, 0x00107000, 0, 0x4444, 0x02000068, 1,
        0x0a00002d, 0x001000f2, 0, 0x00004002, 0, 0, 0, 0, 0x00107e46, 0,
        0x05000056, 0x001020f2, 0, 0x00100006, 0, 0x0100003e,
    };
    memcpy(page(ppnOf(60)) + 2800, psStencilRead, sizeof(psStencilRead));
    for (const bool wideDepth : {false, true}) {
        const auto format = wideDepth ? SVGA3D_D32_FLOAT_S8X24_UINT : SVGA3D_D24_UNORM_S8_UINT;
        const auto alias = wideDepth ? SVGA3D_X32_G8X24_UINT : SVGA3D_X24_G8_UINT;
        const Svga3GbDefineSurface sampledStencil{34, SVGA3D_SURFACE_HINT_DEPTHSTENCIL,
                                                  format, 1, 0, 0, {2, 2, 1}};
        CHECK(packet(d, 1097, sampledStencil) == SVGA3_VLKN_SUCCESS);
        const uint32_t depth24StencilTexels[] = {0x01000000, 0, 0, 0};
        const uint32_t depth32StencilTexels[] = {0, 1, 0, 0, 0, 0, 0x3f400000, 0};
        CHECK(svga3_vlkn_surface_dma_upload(d, 34, 0, nullptr,
                  wideDepth ? depth32StencilTexels : depth24StencilTexels, wideDepth ? 16 : 8) ==
              SVGA3_VLKN_SUCCESS);
        const uint32_t readStencil[] = {
            1201, 12, 11, 2, sizeof(psStencilRead), 1203, 16, 4, 11, 18, 2800, 1150, 8, 11, 2,
            1185, 32, 3, 34, alias, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
            1152, 8, 3, 0, 1186, 4, 3, 1202, 4, 11,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, readStencil, sizeof(readStencil), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFFFFFFFFu);
        if (wideDepth) {
            auto destination = sampledStencil;
            destination.sid = 35;
            CHECK(packet(d, 1097, destination) == SVGA3_VLKN_SUCCESS);
            const uint32_t samplePackedDepth[] = {
                1178, 52, 35, 0, 34, 0, 0, 0, 0, 2, 2, 1, 0, 0, 0,
                1150, 8, 4, 2,
                1185, 32, 3, 35, SVGA3D_R32_FLOAT_X8X24, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
                1199, 44, 2, 0, 0x00030303, 0, 0, 0, 0, 0, 0, 0, 0, 1151, 12, 0, 2, 2,
                1152, 8, 3, 0, 1200, 4, 2, 1186, 4, 3,
            };
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, samplePackedDepth, sizeof(samplePackedDepth), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
            CHECK(host1[8 * 16 + 8] == 0xFFBF0000u);
            CHECK(packet(d, 1098, Svga3GbSid{35}) == SVGA3_VLKN_SUCCESS);
        }
        // Mesa uploads to a rendered depth surface through a buffer. Fill the
        // left column from an offset, padded source; the right one must stay.
        const uint32_t words = wideDepth ? 2 : 1, texelSize = words * 4;
        std::array<uint32_t, 8> before{}, after{};
        for (uint32_t i = 0; i < 4 * words; ++i)
            before[i] = !wideDepth ? 0x11000100u * (i + 1) : i % 2 ? i + 1 : 0x3e800000u + (i << 16);
        CHECK(svga3_vlkn_surface_dma_upload(d, 34, 0, nullptr, before.data(), 2 * texelSize) == SVGA3_VLKN_SUCCESS);
        const Svga3GbDefineSurface depthSource{36, 0, SVGA3D_BUFFER, 1, 0, 0, {64, 1, 1}};
        CHECK(packet(d, 1097, depthSource) == SVGA3_VLKN_SUCCESS);
        std::array<uint32_t, 16> source{};
        const std::array<uint32_t, 4> added = wideDepth ? std::array<uint32_t, 4>{0x3f000000, 0xab, 0x3f400000, 0xcd} :
                                                          std::array<uint32_t, 4>{0xab123456, 0xcd654321};
        for (uint32_t w = 0; w < words; ++w) {
            source[words + w] = added[w];
            source[4 * words + w] = added[words + w];
        }
        CHECK(svga3_vlkn_surface_dma_upload(d, 36, 0, nullptr, source.data(), 64) == SVGA3_VLKN_SUCCESS);
        const uint32_t depthTransfer[] = {
            1210, 48, 36, texelSize, 3 * texelSize, 6 * texelSize, 34, 0, 0, 0, 0, 1, 2, 1,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, depthTransfer, sizeof(depthTransfer), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 34, 0, nullptr, after.data(), 2 * texelSize) == SVGA3_VLKN_SUCCESS);
        for (uint32_t w = 0; w < words; ++w) {
            before[w] = added[w];
            before[2 * words + w] = added[words + w];
        }
        CHECK(after == before);
        CHECK(packet(d, 1098, Svga3GbSid{36}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1098, Svga3GbSid{34}) == SVGA3_VLKN_SUCCESS);
    }
    CHECK(packet(d, 1098, Svga3GbSid{29}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{29}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1098, Svga3GbSid{24}) == SVGA3_VLKN_SUCCESS);

    // Interpolated vertex output reaches the pixel shader as a varying.
    const uint32_t vsVarying[] = {
        0x10040, 26, 0x0300005f, 0x001010f2, 0,
        0x04000067, 0x001020f2, 0, 1, 0x03000065, 0x001020f2, 1,
        0x05000036, 0x001020f2, 0, 0x00101e46, 0,
        0x08000036, 0x001020f2, 1, 0x00004002, 0x3f800000, 0, 0x3f800000, 0x3f800000,
        0x0100003e,
        0x08a92d12, 1, 2, 0, 0, 0, 15, 3, 0, 0, 1, 15, 3, 0, 1, 0, 15, 3, 0,
    };
    const uint32_t psVarying[] = {
        0x40, 18, 0x03002062, 0x001010f2, 1, // noperspective
        0x04000863, 0x001010f2, 0, 9, // front facing
        0x03000065, 0x001020f2, 0, 0x05000036, 0x001020f2, 0, 0x00101e46, 1,
        0x0100003e,
        0x08a92d12, 2, 1, 0, 1, 0, 15, 3, 0, 0, 9, 1, 1, 0, 0, 0, 15, 3, 0,
    };
    memcpy(page(ppnOf(60)) + 1024, vsVarying, sizeof(vsVarying));
    memcpy(page(ppnOf(60)) + 1280, psVarying, sizeof(psVarying));
    const uint32_t varyingDraw[] = {
        1201, 12, 5, 1, sizeof(vsVarying), 1201, 12, 6, 2, sizeof(psVarying),
        1203, 16, 4, 5, 18, 1024, 1203, 16, 4, 6, 18, 1280,
        1150, 8, 5, 1, 1150, 8, 6, 2, 1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, varyingDraw, sizeof(varyingDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF00FFu);

    const uint32_t psFrontFace[] = {
        0x40, 25, 0x04000863, 0x001010f2, 2, 9, 0x03000065, 0x001020f2, 0,
        0x0f000037, 0x001020f2, 0, 0x0010100a, 2,
        0x00004002, 0, 0x3f800000, 0, 0x3f800000, // green front face
        0x00004002, 0, 0, 0x3f800000, 0x3f800000, // blue back face
        0x0100003e,
    };
    memcpy(page(ppnOf(60)) + 2800, psFrontFace, sizeof(psFrontFace));
    const uint32_t faceShaderSetup[] = {
        1201, 12, 12, 2, sizeof(psFrontFace), 1203, 16, 4, 12, 18, 2800, 1150, 8, 12, 2,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, faceShaderSetup, sizeof(faceShaderSetup), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    for (uint32_t counterClockwise : {1u, 0u}) {
        const uint32_t faceDraw[] = {
            1197, 32, 3, 0x00000103 | (counterClockwise << 16), 0, 0, 0, 1, 0x3f800000, 0,
            1164, 4, 3, 1152, 8, 3, 0, 1198, 4, 3,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, faceDraw, sizeof(faceDraw), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == (counterClockwise ? 0xFF00FF00u : 0xFF0000FFu));
    }
    const uint32_t releaseFaceShader[] = {1150, 8, 6, 2, 1202, 4, 12};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, releaseFaceShader, sizeof(releaseFaceShader), &badOffset) ==
          SVGA3_VLKN_SUCCESS);

    // The guest saves and reloads its object tables when they grow or a context
    // is evicted. Use more objects than the first table page holds.
    {
        constexpr uint32_t cid = 21, objects = 300, first = 60, last = first + objects - 1;
        CHECK(packet(d, 1143, cid) == SVGA3_VLKN_SUCCESS);
        const auto run = [&](const auto &words) {
            return svga3_vlkn_command_buffer_execute(d, cid, words.data(), words.size() * 4, &badOffset);
        };
        CHECK(packet(d, 1135, Svga3GbDefineMob64{60, SVGA3D_MOBFMT_RANGE, ppnOf(130), 1u << 16}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1135, Svga3GbDefineMob64{61, SVGA3D_MOBFMT_RANGE, ppnOf(129), 4096}) == SVGA3_VLKN_SUCCESS);
        const auto &context = d->dxContexts.at(cid);
        for (const uint32_t type : {4u, 5u, 6u, 9u})
            CHECK(run(std::array<uint32_t, 6>{1207, 16, cid, 61, type, 0}) == SVGA3_VLKN_SUCCESS);
        for (uint32_t id = first; id <= last; ++id) {
            std::array<uint32_t, 28> blend{1193, 104, id, 0};
            blend[4] = 1u | (id % 10 + 1) << 8 | 2u << 16 | 1u << 24;
            blend[5] = 2u | 1u << 8 | 1u << 16 | 15u << 24;
            if (id == first) blend[4] = blend[5] = 0; // nothing enabled, nothing written
            CHECK(run(blend) == SVGA3_VLKN_SUCCESS);
            const uint32_t compare = id % 8 + 1;
            CHECK(run(std::array<uint32_t, 7>{1195, 20, id, id == first ? 0 : 1u | 1u << 8 | compare << 16,
                                              0, 0, 0}) == SVGA3_VLKN_SUCCESS);
            CHECK(run(std::array<uint32_t, 10>{1197, 32, id, 0x00000103u | (id & 1) << 16, id, 0, 0, 1,
                                               0x3f800000, 0}) == SVGA3_VLKN_SUCCESS);
            CHECK(run(std::array<uint32_t, 5>{1165, 12, id, 4, 1}) == SVGA3_VLKN_SUCCESS);
        }
        CHECK(run(std::array<uint32_t, 8>{1162, 24, last, 0, 0, 0, 0, UINT32_MAX}) == SVGA3_VLKN_SUCCESS);
        for (const uint32_t type : {4u, 5u, 6u, 9u}) {
            const auto blends = context.blendStates;
            const uint32_t active = context.blendState;
            const std::array<uint32_t, 6> bind{1207, 16, cid, 60, type, 0};
            CHECK(packet(d, 1208, std::array<uint32_t, 2>{cid, type}) == SVGA3_VLKN_ERROR_INVALID_PARAM); // too small
            const uint32_t entry = type == 4 ? 128 : type == 6 ? 32 : 16, bytes = (last + 1) * entry;
            const uint32_t grow[] = {cid, 60, type, 0};
            CHECK(packet(d, 1237, grow) == SVGA3_VLKN_SUCCESS);
            CHECK(packet(d, 1208, std::array<uint32_t, 2>{cid, type}) == SVGA3_VLKN_SUCCESS);
            CHECK(run(bind) == SVGA3_VLKN_SUCCESS); // discard
            CHECK(context.blendStates.size() == (type == 4 ? 0 : objects));
            auto restore = bind;
            restore[5] = bytes;
            CHECK(run(restore) == SVGA3_VLKN_SUCCESS);
            CHECK(context.blendStates.size() == objects);
            for (const auto &[id, state] : blends)
                CHECK(!memcmp(&state.targets, &context.blendStates.at(id).targets, sizeof(state.targets)));
            CHECK(run(std::array<uint32_t, 8>{1162, 24, active, 0, 0, 0, 0, UINT32_MAX}) == SVGA3_VLKN_SUCCESS);
        }
        CHECK(context.depthStencilStates.size() == objects && context.rasterizerStates.size() == objects &&
              context.queries.size() == objects);
        CHECK(!context.depthStencilStates.at(first).depthTestEnable);
        CHECK(context.depthStencilStates.at(last).depthCompareOp == VkCompareOp(last % 8));
        CHECK(context.rasterizerStates.at(last).state.depthBiasConstantFactor == float(last));
        CHECK(context.queries.at(last).type == 4);
        CHECK(packet(d, 1144, cid) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1094, Svga3GbMobId{60}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1094, Svga3GbMobId{61}) == SVGA3_VLKN_SUCCESS);
    }

    // Mesa's signed division: VMware opcode 107, sub-opcode 0, null second result.
    // -7 / 2, 7 / -2, INT_MIN / -1 and 5 / 0 give -3, -3, INT_MIN and -1.
    std::array<uint32_t, 47> psSignedDivide = {
        0x40, 47, 0x03000065, 0x001020f2, 0, 0x02000068, 1,
        0x0e00006b, 0x001000f2, 0, 0x0000d000,
        0x00004002, 0xfffffff9, 7, 0x80000000, 5, 0x00004002, 2, 0xfffffffe, 0xffffffff, 0,
        0x0a000020, 0x001000f2, 0, 0x00100e46, 0, // ieq
        0x00004002, 0xfffffffd, 0xfffffffd, 0x80000000, 0xffffffff,
        0x0a000001, 0x001000f2, 0, 0x00100e46, 0, // and: 1.0 where equal
        0x00004002, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
        0x05000036, 0x001020f2, 0, 0x00100e46, 0, 0x0100003e,
    };
    const auto drawSignedDivide = [&] {
        memcpy(page(ppnOf(60)) + 2800, psSignedDivide.data(), sizeof(psSignedDivide));
        const uint32_t draw[] = {
            1201, 12, 12, 2, sizeof(psSignedDivide), 1203, 16, 4, 12, 18, 2800, 1150, 8, 12, 2,
            1152, 8, 3, 0,
        };
        const int result = svga3_vlkn_command_buffer_execute(d, 4, draw, sizeof(draw), &badOffset);
        const uint32_t release[] = {1150, 8, 6, 2, 1202, 4, 12};
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, release, sizeof(release), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        return result;
    };
    CHECK(drawSignedDivide() == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFFFFFFu);
    psSignedDivide[7] |= 1u << 11; // DFRC shares the opcode but is not a division
    CHECK(drawSignedDivide() != SVGA3_VLKN_SUCCESS);
    psSignedDivide[7] &= ~(1u << 11);
    psSignedDivide[8] = 0x0000d000; // null quotient, remainder in r0
    psSignedDivide[9] = 0x001000f2;
    psSignedDivide[10] = 0;
    CHECK(drawSignedDivide() != SVGA3_VLKN_SUCCESS);

    if (d->backend->hasTransformFeedback()) {
        const Svga3GbDefineSurface feedback{25, svga3_vlkn::VlknSurface::streamOutputFlag, SVGA3D_BUFFER,
                                            1, 0, 0, {128, 1, 1}};
        CHECK(packet(d, 1097, feedback) == SVGA3_VLKN_SUCCESS);
        std::array<uint32_t, 265> define{};
        define[0] = 1204;
        define[1] = uint32_t((define.size() - 2) * 4);
        define[2] = 1; // stream output ID
        define[3] = 1; // number of declarations
        define[5] = 0; // position output register
        define[6] = 15; // write all four components
        define[260] = 16; // stride of buffer 0
        define.back() = UINT32_MAX; // capture without rasterizing
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, define.data(), sizeof(define), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        const uint32_t capture[] = {
            1165, 12, 8, 5, 0, 1165, 12, 9, 6, 1, 1213, 8, 4, 18,
            1168, 8, 8, 2300, 1168, 8, 9, 2320,
            1169, 4, 8, 1169, 4, 9,
            1150, 8, SVGA3D_INVALID_ID, 2, 1161, 4, SVGA3D_INVALID_ID,
            1206, 4, 1, 1173, 16, 0, 25, 16, 112,
            1152, 8, 3, 0, 1173, 4, 0,
            1173, 16, 0, 25, UINT32_MAX, 112,
            1152, 8, 3, 0, 1152, 8, 3, 0,
            1170, 4, 8, 1170, 4, 9, 1166, 4, 8, 1166, 4, 9,
            1173, 4, 0, 1205, 4, 1,
            1150, 8, 6, 2, 1161, 8, SVGA3D_INVALID_ID, 5,
            1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
            1158, 16, 0, 25, 16, 16, 1156, 4, 0,
            1158, 16, 0, 19, 16, 0,
        };
        // Index bounds cached before a GPU write must not survive it.
        const auto feedbackBounds = [&](uint32_t count) {
            svga3_vlkn::VlknSurface::IndexBounds bounds{};
            CHECK(d->surfaceMgr->getSurface(25)->indexBounds(0, count, 4, false, bounds) == SVGA3_VLKN_SUCCESS);
            return bounds;
        };
        CHECK(feedbackBounds(32).maximum == 0);
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, capture, sizeof(capture), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(feedbackBounds(32).maximum == 0xbf800000u); // -1.0f is the largest captured word
        uint32_t statistics[5]{}, overflow[2]{};
        memcpy(statistics, page(ppnOf(60)) + 2300, sizeof(statistics));
        memcpy(overflow, page(ppnOf(60)) + 2320, sizeof(overflow));
        CHECK(statistics[0] == SVGA3D_QUERYSTATE_SUCCEEDED &&
              statistics[1] == 2 && statistics[2] == 0 && statistics[3] == 3 && statistics[4] == 0);
        CHECK(overflow[0] == SVGA3D_QUERYSTATE_SUCCEEDED && overflow[1] == 1);
        std::array<float, 32> captured{};
        CHECK(svga3_vlkn_surface_dma_download(d, 25, 0, nullptr, captured.data(), 128) == SVGA3_VLKN_SUCCESS);
        for (size_t i = 0; i < captured.size(); ++i)
            CHECK(captured[i] == (i >= 4 && i < 28 ? triangle[(i - 4) % 12] : 0.0f));
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFFFF00FFu);
        const uint32_t declaration[] = {0, 1, 15, 0};
        memcpy(page(ppnOf(60)) + 2600, declaration, sizeof(declaration));
        const uint32_t defineMobOutput[] = {1273, 32, 2, 1, 1, 16, 0, 0, 0, 0};
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, defineMobOutput, sizeof(defineMobOutput), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        const uint32_t invalidDeclaration[] = {1275, 16, 2, 18, 4092, sizeof(declaration)};
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, invalidDeclaration, sizeof(invalidDeclaration), &badOffset) ==
              SVGA3_VLKN_ERROR_INVALID_PARAM);
        CHECK(feedbackBounds(12).maximum == 0xbf800000u);
        // Save and reload both ways of declaring an output before drawing with one.
        define[2] = 1;
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, define.data(), sizeof(define), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1135, Svga3GbDefineMob64{61, SVGA3D_MOBFMT_RANGE, ppnOf(129), 8192}) == SVGA3_VLKN_SUCCESS);
        d->dxContexts.at(4).cotableMobs[8] = 61;
        const uint32_t reloadOutputs[] = {
            1275, 16, 2, 18, 2600, sizeof(declaration),
            1208, 8, 4, 8, 1207, 16, 4, 61, 8, 0, 1207, 16, 4, 61, 8, 8192,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, reloadOutputs, sizeof(reloadOutputs), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        const auto &outputs = d->dxContexts.at(4).streamOutputs;
        CHECK(outputs.size() == 2 && outputs.at(1).entries.size() == 1 && !outputs.at(1).rasterize &&
              outputs.at(1).strides[0] == 16 && outputs.at(2).entries.size() == 1 && outputs.at(2).rasterize);
        CHECK(packet(d, 1094, Svga3GbMobId{61}) == SVGA3_VLKN_SUCCESS);
        const uint32_t captureMobOutput[] = {
            1205, 4, 1, 1206, 4, 2,
            1173, 16, 0, 25, 0, 48, 1152, 8, 3, 0, 1173, 4, 0, 1205, 4, 2,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, captureMobOutput, sizeof(captureMobOutput), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(feedbackBounds(12).maximum == 0x3f800000u);
        CHECK(svga3_vlkn_surface_dma_download(d, 25, 0, nullptr, captured.data(), 128) == SVGA3_VLKN_SUCCESS);
        for (size_t i = 0; i < 12; ++i) CHECK(captured[i] == (i % 4 == 1 ? 0.0f : 1.0f));
        CHECK(packet(d, 1098, Svga3GbSid{25}) == SVGA3_VLKN_SUCCESS);
    }

    if (d->backend->hasGeometryShaders()) {
        const uint32_t gsTriangle[] = {
            0x20040, 65,
            0x0100185d, 0x0100285c, 0x0200005e, 3, // triangle input, triangle strip output, max 3
            0x05000061, 0x002010f2, 3, 0, 1, // vertex position array
            0x04000067, 0x001020f2, 0, 1, 0x03000065, 0x001020f2, 1,
            0x06000036, 0x001020f2, 0, 0x00201e46, 0, 0,
            0x08000036, 0x001020f2, 1, 0x00004002, 0, 0x3f800000, 0x3f800000, 0x3f800000,
            0x01000013,
            0x06000036, 0x001020f2, 0, 0x00201e46, 1, 0,
            0x08000036, 0x001020f2, 1, 0x00004002, 0, 0x3f800000, 0x3f800000, 0x3f800000,
            0x01000013,
            0x06000036, 0x001020f2, 0, 0x00201e46, 2, 0,
            0x08000036, 0x001020f2, 1, 0x00004002, 0, 0x3f800000, 0x3f800000, 0x3f800000,
            0x01000013, 0x01000009, 0x0100003e,
            0x08a92d12, 1, 2, 0, 0, 1, 15, 3, 0, 0, 1, 15, 3, 0, 1, 0, 15, 3, 0,
        };
        memcpy(page(ppnOf(60)) + 1728, gsTriangle, sizeof(gsTriangle));
        const uint32_t geometryDraw[] = {
            1201, 12, 8, 3, sizeof(gsTriangle), 1203, 16, 4, 8, 18, 1728,
            1150, 8, 8, 3, 1152, 8, 3, 0,
            1150, 8, SVGA3D_INVALID_ID, 3, 1202, 4, 8,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, geometryDraw, sizeof(geometryDraw), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFF00FFFFu);
        if (d->backend->features().pipelineStatisticsQuery) {
            const uint32_t geometryStatistics[] = {
                1165, 12, 7, 3, 0, 1168, 8, 7, 2340, 1169, 4, 7,
            };
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, geometryStatistics, sizeof(geometryStatistics), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, geometryDraw, sizeof(geometryDraw), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            const uint32_t finish[] = {1170, 4, 7, 1166, 4, 7};
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, finish, sizeof(finish), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            uint64_t counts[11]{};
            memcpy(counts, page(ppnOf(60)) + 2344, sizeof(counts));
            CHECK(counts[3] == 1 && counts[4] == 1);
        }
        if (d->backend->hasTransformFeedback()) {
            const Svga3GbDefineSurface feedback{25, svga3_vlkn::VlknSurface::streamOutputFlag, SVGA3D_BUFFER,
                                                1, 0, 0, {64, 1, 1}};
            CHECK(packet(d, 1097, feedback) == SVGA3_VLKN_SUCCESS);
            const uint32_t declaration[] = {0, 1, 15, 0};
            memcpy(page(ppnOf(60)) + 2600, declaration, sizeof(declaration));
            const uint32_t captureGeometry[] = {
                1201, 12, 8, 3, sizeof(gsTriangle), 1203, 16, 4, 8, 18, 1728, 1150, 8, 8, 3,
                1273, 32, 2, 1, 1, 16, 0, 0, 0, 0,
                1275, 16, 2, 18, 2600, sizeof(declaration), 1206, 4, 2,
                1173, 16, 0, 25, 0, 48, 1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
                1152, 8, 3, 0,
                1173, 4, 0, 1205, 4, 2, 1150, 8, SVGA3D_INVALID_ID, 3, 1202, 4, 8,
            };
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, captureGeometry, sizeof(captureGeometry), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            std::array<float, 16> captured{};
            CHECK(svga3_vlkn_surface_dma_download(d, 25, 0, nullptr, captured.data(), sizeof(captured)) ==
                  SVGA3_VLKN_SUCCESS);
            for (size_t i = 0; i < 12; ++i) CHECK(captured[i] == (i % 4 == 0 ? 0.0f : 1.0f));
            CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
            CHECK(host1[8 * 16 + 8] == 0xFF00FFFFu);
            if (d->backend->transformFeedbackProperties.transformFeedbackQueries) {
                auto variable = std::vector<uint32_t>(std::begin(gsTriangle), std::end(gsTriangle));
                const auto firstMove = std::find(variable.begin(), variable.end(), 0x06000036);
                variable.insert(firstMove, {0x0304001f, 0x00004001, 1}); // if_nz 1
                variable.insert(variable.begin() + gsTriangle[1] + 2, 0x01000015); // endif
                variable[1] += 4;
                const auto bytes = uint32_t(variable.size() * sizeof(uint32_t));
                memcpy(page(ppnOf(60)) + 1728, variable.data(), bytes);
                const uint32_t captureVariable[] = {
                    1201, 12, 8, 3, bytes, 1203, 16, 4, 8, 18, 1728, 1150, 8, 8, 3,
                    1273, 32, 2, 1, 1, 16, 0, 0, 0, 0,
                    1275, 16, 2, 18, 2600, sizeof(declaration), 1206, 4, 2,
                    1173, 16, 0, 25, 0, 48, 1152, 8, 3, 0, 1152, 8, 3, 0,
                    1173, 4, 0, 1205, 4, 2, 1150, 8, SVGA3D_INVALID_ID, 3, 1202, 4, 8,
                };
                captured.fill(-1.0f);
                CHECK(svga3_vlkn_surface_dma_upload(d, 25, 0, nullptr, captured.data(), sizeof(captured)) ==
                      SVGA3_VLKN_SUCCESS);
                CHECK(svga3_vlkn_command_buffer_execute(d, 4, captureVariable, sizeof(captureVariable), &badOffset) ==
                      SVGA3_VLKN_SUCCESS);
                CHECK(svga3_vlkn_surface_dma_download(d, 25, 0, nullptr, captured.data(), sizeof(captured)) ==
                      SVGA3_VLKN_SUCCESS);
                for (size_t i = 0; i < 12; ++i) CHECK(captured[i] == (i % 4 == 0 ? 0.0f : 1.0f));
                for (size_t i = 12; i < captured.size(); ++i) CHECK(captured[i] == -1.0f);
                const auto &range = d->surfaceMgr->getSurface(25)->streamOutputRange();
                CHECK(range.first == 0 && range.end == 48 && range.stride == 16);
            }
            CHECK(packet(d, 1098, Svga3GbSid{25}) == SVGA3_VLKN_SUCCESS);
        }
    }

    if (d->backend->properties().limits.maxColorAttachments >= 3) {
        const Svga3GbDefineSurface extraColor{26, SVGA3D_SURFACE_HINT_RENDERTARGET,
                                               SVGA3D_B8G8R8A8_TYPELESS, 1, 0, 0, {16, 16, 1}};
        CHECK(packet(d, 1097, extraColor) == SVGA3_VLKN_SUCCESS);
        const uint32_t psTargets[] = {
            0x40, 25,
            0x03000065, 0x001020f2, 0, 0x03000065, 0x001020f2, 2,
            0x08000036, 0x001020f2, 0, 0x00004002, 0, 0x3f800000, 0, 0x3f800000,
            0x08000036, 0x001020f2, 2, 0x00004002, 0, 0, 0x3e800000, 0x3f800000,
            0x0100003e,
            0x08a92d12, 0, 2, 0, 0, 0, 15, 3, 0, 2, 0, 15, 3, 0,
        };
        memcpy(page(ppnOf(60)) + 1728, psTargets, sizeof(psTargets));
        const uint32_t mrtDraw[] = {
            1201, 12, 9, 2, sizeof(psTargets), 1203, 16, 4, 9, 18, 1728, 1150, 8, 9, 2,
            1187, 28, 7, 26, SVGA3D_B8G8R8A8_UNORM_SRGB, 3, 0, 0, 1,
            1176, 20, 7, 0x3e800000, 0, 0, 0x3f800000,
            1161, 16, SVGA3D_INVALID_ID, 5, SVGA3D_INVALID_ID, 7,
            1152, 8, 3, 0,
            1161, 8, SVGA3D_INVALID_ID, 5,
            1188, 4, 7, 1202, 4, 9,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, mrtDraw, sizeof(mrtDraw), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);
        CHECK(svga3_vlkn_surface_dma_download(d, 26, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        const uint32_t blue = host1[8 * 16 + 8] - 0xFF000000u;
        const uint32_t red = (host1[0] - 0xFF000000u) >> 16;
        CHECK(blue >= 136 && blue <= 138);
        CHECK(red >= 136 && red <= 138);
        CHECK(packet(d, 1098, Svga3GbSid{26}) == SVGA3_VLKN_SUCCESS);
    }

    const Svga3GbDefineSurface instanceColors{27, 0, SVGA3D_BUFFER, 1, 0, 0, {8, 1, 1}};
    CHECK(packet(d, 1097, instanceColors) == SVGA3_VLKN_SUCCESS);
    const uint8_t colors[] = {255, 0, 0, 255, 0, 255, 0, 255};
    CHECK(svga3_vlkn_surface_dma_upload(d, 27, 0, nullptr, colors, sizeof(colors)) == SVGA3_VLKN_SUCCESS);
    const uint32_t vsInstance[] = {
        0x10040, 26, 0x0300005f, 0x001010f2, 0, 0x0300005f, 0x001010f2, 1,
        0x04000067, 0x001020f2, 0, 1, 0x03000065, 0x001020f2, 1,
        0x05000036, 0x001020f2, 0, 0x00101e46, 0, 0x05000036, 0x001020f2, 1, 0x00101e46, 1,
        0x0100003e,
        0x08a92d12, 2, 2, 0, 0, 0, 15, 3, 0, 1, 0, 15, 3, 0, 0, 1, 15, 3, 0, 1, 0, 15, 3, 0,
    };
    memcpy(page(ppnOf(60)) + 1728, vsInstance, sizeof(vsInstance));
    const uint32_t instanceDraw[] = {
        1201, 12, 10, 1, sizeof(vsInstance), 1203, 16, 4, 10, 18, 1728,
        1150, 8, 10, 1, 1150, 8, 6, 2,
        1191, 52, 2, 0, 0, 122, 0, 0, 0, 1, 0, SVGA3D_R8G8B8A8_UNORM, 1, 1, 1,
        1157, 4, 2, 1158, 16, 1, 27, 4, 0,
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1154, 16, 3, 1, 0, 1,
        1157, 4, 1, 1192, 4, 2, 1150, 8, 5, 1, 1202, 4, 10,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, instanceDraw, sizeof(instanceDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);
    if (d->backend->maxInstanceDivisor() > 1) {
        // Two instances per colour: instance 1 still reads the first one, the
        // third reads the second, and both fit the two-element buffer.
        for (uint32_t instances : {2u, 4u}) {
            std::vector<uint32_t> steppedDraw(std::begin(instanceDraw), std::end(instanceDraw));
            const auto layout = std::find(steppedDraw.begin(), steppedDraw.end(), 1191u) - steppedDraw.begin();
            steppedDraw[layout + 13] = 2; // step rate
            const auto drawAt = std::find(steppedDraw.begin(), steppedDraw.end(), 1154u) - steppedDraw.begin();
            steppedDraw[drawAt + 3] = instances;
            steppedDraw[drawAt + 5] = 0;
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, steppedDraw.data(), steppedDraw.size() * 4, &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
            CHECK(host1[8 * 16 + 8] == (instances == 2 ? 0xFFFF0000u : 0xFF00FF00u));
        }
    }
    if (d->backend->shaderDrawParameters()) {
        const uint8_t integerColors[] = {1, 0, 0, 1, 0, 1, 0, 1};
        CHECK(svga3_vlkn_surface_dma_upload(d, 27, 0, nullptr, integerColors, sizeof(integerColors)) ==
              SVGA3_VLKN_SUCCESS);
        const uint32_t vsInstanceId[] = {
            0x10040, 43, 0x0300005f, 0x001010f2, 0, 0x0300005f, 0x001010f2, 1,
            0x04000060, 0x00101012, 2, 8, // SV_InstanceID
            0x04000067, 0x001020f2, 0, 1, 0x03000065, 0x001020f2, 1,
            0x05000036, 0x001020f2, 0, 0x00101e46, 0,
            0x0304001f, 0x0010100a, 2, // if InstanceID is nonzero
            0x08000036, 0x001020f2, 1, 0x00004002, 0x3f800000, 0, 0, 0x3f800000,
            0x01000012, // else, convert the unsigned input color
            0x05000056, 0x001020f2, 1, 0x00101e46, 1,
            0x01000015,
            0x0100003e,
            0x08a92d12, 3, 2, 0, 0, 0, 15, 3, 0, 1, 0, 15, 1, 0, 2, 8, 1, 1, 0,
            0, 1, 15, 3, 0, 1, 0, 15, 3, 0,
        };
        const uint32_t instanceIdDraw[] = {
            1201, 12, 10, 1, sizeof(vsInstanceId), 1203, 16, 4, 10, 18, 1728,
            1150, 8, 10, 1, 1150, 8, 6, 2,
            1191, 52, 2, 0, 0, 122, 0, 0, 0, 1, 0, 70, 1, 1, 1, // R8G8B8A8_UINT
            1157, 4, 2, 1158, 16, 1, 27, 4, 0,
            1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
            1154, 16, 3, 1, 0, 1,
            1157, 4, 1, 1192, 4, 2, 1150, 8, 5, 1, 1202, 4, 10,
        };
        for (uint32_t signatureType : {1u, 3u}) {
            auto shader = std::vector<uint32_t>(std::begin(vsInstanceId), std::end(vsInstanceId));
            shader[shader[1] + 4 + 5 + 3] = signatureType;
            memcpy(page(ppnOf(60)) + 1728, shader.data(), sizeof(vsInstanceId));
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, instanceIdDraw, sizeof(instanceIdDraw), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
            CHECK(host1[8 * 16 + 8] == 0xFF00FF00u);
        }
    }
    CHECK(packet(d, 1098, Svga3GbSid{27}) == SVGA3_VLKN_SUCCESS);

    if (d->backend->provokingVertexLast()) {
        const Svga3GbDefineSurface vertexColors{37, 0, SVGA3D_BUFFER, 1, 0, 0, {12, 1, 1}};
        CHECK(packet(d, 1097, vertexColors) == SVGA3_VLKN_SUCCESS);
        const uint8_t flatColors[] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255};
        CHECK(svga3_vlkn_surface_dma_upload(d, 37, 0, nullptr, flatColors, sizeof(flatColors)) ==
              SVGA3_VLKN_SUCCESS);
        const uint32_t psFlat[] = {
            0x40, 14, 0x03000862, 0x001010f2, 1,
            0x03000065, 0x001020f2, 0, 0x05000036, 0x001020f2, 0, 0x00101e46, 1, 0x0100003e,
            0x08a92d12, 1, 1, 0, 1, 0, 15, 3, 0, 0, 0, 15, 3, 0,
        };
        memcpy(page(ppnOf(60)) + 1728, vsInstance, sizeof(vsInstance));
        memcpy(page(ppnOf(60)) + 2800, psFlat, sizeof(psFlat));
        const uint32_t drawFlat[] = {
            1201, 12, 10, 1, sizeof(vsInstance), 1203, 16, 4, 10, 18, 1728,
            1201, 12, 11, 2, sizeof(psFlat), 1203, 16, 4, 11, 18, 2800, 1150, 8, 10, 1, 1150, 8, 11, 2,
            1191, 52, 2, 0, 0, 122, 0, 0, 0, 1, 0, SVGA3D_R8G8B8A8_UNORM, 0, 0, 1,
            1157, 4, 2, 1158, 16, 1, 37, 4, 0,
            1197, 32, 2, 0x01000103, 0, 0, 0, 1, 0x3f800000, 0, 1164, 4, 2,
            1152, 8, 3, 0,
            1198, 4, 2, 1157, 4, 1, 1192, 4, 2, 1150, 8, 5, 1, 1202, 4, 10, 1202, 4, 11,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawFlat, sizeof(drawFlat), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
        CHECK(packet(d, 1098, Svga3GbSid{37}) == SVGA3_VLKN_SUCCESS);
    }

    VkFormatProperties integerColor{};
    d->backend->dispatch().vkGetPhysicalDeviceFormatProperties(d->backend->physicalDevice(),
        VK_FORMAT_A2B10G10R10_UINT_PACK32, &integerColor);
    if ((integerColor.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
        (integerColor.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        const Svga3GbDefineSurface integerTarget{32, SVGA3D_SURFACE_HINT_RENDERTARGET,
                                                 SVGA3D_R10G10B10A2_UINT, 1, 0, 0, {16, 16, 1}};
        CHECK(packet(d, 1097, integerTarget) == SVGA3_VLKN_SUCCESS);
        const Svga3GbDefineSurface integerTexture{33, 0, SVGA3D_R10G10B10A2_UINT, 1, 0, 0, {2, 2, 1}};
        CHECK(packet(d, 1097, integerTexture) == SVGA3_VLKN_SUCCESS);
        constexpr uint32_t packed = (2u << 30) | (3u << 20) | (2u << 10) | 1u;
        const uint32_t packedTexels[] = {packed, 0, 0, 0};
        CHECK(svga3_vlkn_surface_dma_upload(d, 33, 0, nullptr, packedTexels, 8) == SVGA3_VLKN_SUCCESS);
        const uint32_t psUint[] = {
            0x40, 20, 0x03000065, 0x001020f2, 0,
            0x04001858, 0x00107000, 0, 0x4444,
            0x0a00002d, 0x001020f2, 0, 0x00004002, 0, 0, 0, 0, 0x00107e46, 0, 0x0100003e,
            0x08a92d12, 0, 1, 0, 0, 0, 15, 1, 0,
        };
        memcpy(page(ppnOf(60)) + 3000, psUint, sizeof(psUint));
        const uint32_t drawInteger[] = {
            1201, 12, 12, 2, sizeof(psUint), 1203, 16, 4, 12, 18, 3000,
            1150, 8, 12, 2,
            1185, 32, 3, 33, SVGA3D_R10G10B10A2_UINT, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
            1187, 28, 7, 32, SVGA3D_R10G10B10A2_UINT, 3, 0, 0, 1,
            1161, 8, SVGA3D_INVALID_ID, 7,
            1176, 20, 7, 0x40000000, 0, 0, 0,
            1152, 8, 3, 0,
            1161, 8, SVGA3D_INVALID_ID, 5, 1188, 4, 7, 1186, 4, 3, 1202, 4, 12,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawInteger, sizeof(drawInteger), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 32, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
        CHECK(host1[8 * 16 + 8] == packed);
        CHECK(host1[0] == 2);
        CHECK(packet(d, 1098, Svga3GbSid{32}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1098, Svga3GbSid{33}) == SVGA3_VLKN_SUCCESS);
    }

    // Integer textures and targets keep exact bits. Mesa sends no shader signature
    // here, so the bound target decides the pixel shader's output type.
    struct IntegerFormat {
        SVGA3dSurfaceFormat format;
        uint32_t bytes;
        bool isSigned;
        std::array<uint32_t, 4> clear; // float bits sent by the guest
        std::array<uint32_t, 4> cleared;
    };
    const IntegerFormat integerFormats[] = {
        {SVGA3D_R32G32B32A32_UINT, 16, false, {0xbf800000, 0x40000000, 0, 0x3f800000}, {UINT32_MAX, 2, 0, 1}},
        {SVGA3D_R32G32B32A32_SINT, 16, true, {0xbf800000, 0x40000000, 0, 0x3f800000}, {UINT32_MAX, 2, 0, 1}},
        {SVGA3D_R16G16B16A16_SINT, 8, true, {0xc7c35000, 0x40000000, 0, 0x3f800000}, {0x00028000, 0x00010000}},
        {SVGA3D_R32G32_UINT, 8, false, {0x4f800000, 0x40000000, 0, 0}, {UINT32_MAX, 2}},
        {SVGA3D_R8G8B8A8_UINT, 4, false, {0x43960000, 0x40000000, 0xbf800000, 0x3f800000}, {0x01ff02ff}},
        {SVGA3D_R8G8B8A8_SINT, 4, true, {0x43960000, 0x40000000, 0xbf800000, 0x3f800000}, {0x01ff027f}},
        {SVGA3D_R32_UINT, 4, false, {0x40000000, 0, 0, 0}, {2}},
        {SVGA3D_R16G16_UINT, 4, false, {0x40000000, 0x3f800000, 0, 0}, {0x00010002}},
    };
    for (const auto &integer : integerFormats) {
        VkFormatProperties properties{};
        d->backend->dispatch().vkGetPhysicalDeviceFormatProperties(d->backend->physicalDevice(),
            svga3_format_to_vk(integer.format), &properties);
        constexpr auto needed = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        const bool usable = (properties.optimalTilingFeatures & needed) == needed;
        uint32_t cap = 0;
        svga3_vlkn_query_cap(d, uint32_t(integer.format) + 99, &cap);
        CHECK(((cap & 7) == 7) == usable);
        if (!usable) continue;
        CHECK(packet(d, 1097, Svga3GbDefineSurface{32, SVGA3D_SURFACE_HINT_RENDERTARGET, integer.format,
                                                   1, 0, 0, {16, 16, 1}}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1097, Svga3GbDefineSurface{33, 0, integer.format, 1, 0, 0, {2, 2, 1}}) ==
              SVGA3_VLKN_SUCCESS);
        std::array<uint32_t, 16> texels{0x80fe7f01, 0xfffffffe, 0x7fc00001, 0x00000003};
        CHECK(svga3_vlkn_surface_dma_upload(d, 33, 0, nullptr, texels.data(), 2 * integer.bytes) ==
              SVGA3_VLKN_SUCCESS);
        for (uint32_t outputType : {0u, 1u, 2u, 3u}) { // 0: no signature
            const uint32_t psInteger[] = {
                0x40, 20, 0x03000065, 0x001020f2, 0,
                0x04001858, 0x00107000, 0, integer.isSigned ? 0x3333u : 0x4444u,
                0x0a00002d, 0x001020f2, 0, 0x00004002, 0, 0, 0, 0, 0x00107e46, 0, 0x0100003e,
                0x08a92d12, 0, 1, 0, 0, 0, 15, outputType, 0,
            };
            const uint32_t shaderSize = outputType ? uint32_t(sizeof(psInteger)) : psInteger[1] * 4;
            memcpy(page(ppnOf(60)) + 3000, psInteger, sizeof(psInteger));
            const uint32_t format = integer.format;
            const auto &clear = integer.clear;
            const uint32_t drawInteger[] = {
                1201, 12, 12, 2, shaderSize, 1203, 16, 4, 12, 18, 3000,
                1150, 8, 12, 2,
                1185, 32, 3, 33, format, 3, 0, 0, 1, 1, 1149, 12, 0, 2, 3,
                1187, 28, 7, 32, format, 3, 0, 0, 1,
                1161, 8, SVGA3D_INVALID_ID, 7,
                1176, 20, 7, clear[0], clear[1], clear[2], clear[3],
                1152, 8, 3, 0,
                1161, 8, SVGA3D_INVALID_ID, 5, 1188, 4, 7, 1186, 4, 3, 1202, 4, 12,
            };
            CHECK(svga3_vlkn_command_buffer_execute(d, 4, drawInteger, sizeof(drawInteger), &badOffset) ==
                  SVGA3_VLKN_SUCCESS);
            std::vector<uint8_t> result(16 * 16 * integer.bytes);
            CHECK(svga3_vlkn_surface_dma_download(d, 32, 0, nullptr, result.data(), 16 * integer.bytes) ==
                  SVGA3_VLKN_SUCCESS);
            CHECK(!memcmp(result.data() + (8 * 16 + 8) * integer.bytes, texels.data(), integer.bytes));
            CHECK(!memcmp(result.data(), integer.cleared.data(), integer.bytes));
        }
        CHECK(packet(d, 1098, Svga3GbSid{32}) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1098, Svga3GbSid{33}) == SVGA3_VLKN_SUCCESS);
    }

    const uint32_t psArithmetic[] = {
        0x40, 140, 0x0100086a, 0x03001062, 0x001010f2, 1,
        0x04001063, 0x001010f2, 0, 1, // rasterized position
        0x03000065, 0x001020f2, 0, 0x02000068, 2,
        0x00001835, 22, // five immediate vectors, including the divisor below
        0xbf800000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x0a000038, 0x001000f2, 0, 0x00004002, 0, 0, 0, 0x3f800000,
        0x00101e46, 1,
        0x0304001f, 0x00004001, 1, // if_nz l(1)
        // dp3_sat r0.z, -v1.x, icb[0]
        0x08002010, 0x00100042, 0, 0x80101fca, 0x41, 1, 0x00109e46, 0,
        0x01000012, // else
        0x08000036, 0x001000f2, 0, 0x00004002, 0x3f800000, 0, 0, 0x3f800000,
        0x01000015, // endif
        0x0304000d, 0x00004001, 0, // discard_nz l(0)
        0x0500001b, 0x00100042, 0, 0x0010002a, 0, // ftoi r0.z, r0.z
        0x0500002b, 0x00100042, 0, 0x0010002a, 0, // itof r0.z, r0.z
        0x01000030, // loop
        0x0700001e, 0x00100012, 0, 0x0010000a, 0, 0x00004001, 1, // increment
        0x03040003, 0x0010000a, 0, // breakc_nz
        0x01000016, // endloop
        0x0600004d, 0x0000d000, 0x00100082, 0, 0x00004001, 0, // cosine to alpha
        0x0800004e, 0x0000d000, 0x00100042, 1, 0x00004001, 5, 0x00004001, 2, // r1.z = 5 % 2
        0x08000051, 0x00100022, 1, 0x0000d000, 0x00004001, 0x80000000, 0x00004001, 2, // high product
        0x07000001, 0x00100042, 1, 0x0010002a, 1, 0x0010001a, 1, // and r1.z, r1.z, r1.y
        0x05000056, 0x00100042, 1, 0x0010002a, 1, // utof r1.z, r1.z
        0x07000038, 0x00100042, 0, 0x0010002a, 0, 0x0010002a, 1, // mul r0.z, r0.z, r1.z
        0x05000036, 0x001020f2, 0, 0x00100e46, 0, 0x0100003e,
        0x08a92d12, 2, 1, 0, 1, 0, 15, 3, 0, 0, 1, 15, 3, 0, 0, 0, 15, 3, 0,
    };
    auto largeShader = std::vector<uint32_t>(std::begin(psArithmetic), std::end(psArithmetic));
    constexpr size_t extraInstructions = 1024;
    largeShader.insert(largeShader.begin() + largeShader[1] - 1, extraInstructions, 0x0100003a); // nop
    largeShader[1] += extraInstructions;
    const auto shaderBytes = uint32_t(largeShader.size() * sizeof(uint32_t));
    memcpy(page(ppnOf(100)), largeShader.data(), shaderBytes);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{30, SVGA3D_MOBFMT_RANGE, ppnOf(100), 8192}) ==
          SVGA3_VLKN_SUCCESS);
    const uint32_t arithmeticDraw[] = {
        1201, 12, 7, 2, shaderBytes,
        1203, 16, 4, 7, 30, 0,
        1150, 8, 7, 2,
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, arithmeticDraw, sizeof(arithmeticDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);
    CHECK(packet(d, 1094, Svga3GbMobId{30}) == SVGA3_VLKN_SUCCESS);

    // Mesa can gather the sample count and an occlusion predicate together.
    const uint32_t queryDraw[] = {
        1165, 12, 1, 0, 0, 1165, 12, 2, 4, 1,
        1213, 8, 4, 18,
        1168, 8, 1, 2048, 1168, 8, 2, 2060,
        1169, 4, 1, 1169, 4, 2,
        1152, 8, 3, 0,
        1170, 4, 1, 1170, 4, 2,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, queryDraw, sizeof(queryDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    uint32_t sampleCount[2]{}, predicate[2]{};
    memcpy(sampleCount, page(ppnOf(60)) + 2048, sizeof(sampleCount));
    memcpy(predicate, page(ppnOf(60)) + 2060, sizeof(predicate));
    CHECK(sampleCount[0] == SVGA3D_QUERYSTATE_SUCCEEDED && sampleCount[1] > 0);
    CHECK(predicate[0] == SVGA3D_QUERYSTATE_SUCCEEDED && predicate[1] == 1);
    const uint32_t skipDraw[] = {
        1176, 20, 5, 0x3f800000, 0, 0, 0x3f800000,
        1172, 8, 2, 1,
        1152, 8, 3, 0,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, skipDraw, sizeof(skipDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFFFF0000u);
    const uint32_t allowDraw[] = {
        1172, 8, 2, 0,
        1152, 8, 3, 0,
        1172, 8, SVGA3D_INVALID_ID, 0,
        1166, 4, 1, 1166, 4, 2,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, allowDraw, sizeof(allowDraw), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 18, 0, nullptr, host1.data(), 16 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host1[8 * 16 + 8] == 0xFF0000FFu);

    if (d->backend->features().pipelineStatisticsQuery) {
        const uint32_t statisticsQueries[] = {
            1165, 12, 1, 0, 0, 1165, 12, 6, 3, 0,
            1168, 8, 1, 2048, 1168, 8, 6, 2112,
            1169, 4, 6, 1152, 8, 3, 0,
            1169, 4, 1, 1152, 8, 3, 0,
            1170, 4, 6, 1152, 8, 3, 0, 1170, 4, 1,
            1166, 4, 1, 1166, 4, 6,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, statisticsQueries, sizeof(statisticsQueries), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        uint32_t state = 0;
        uint64_t counts[11]{};
        memcpy(&state, page(ppnOf(60)) + 2112, sizeof(state));
        memcpy(counts, page(ppnOf(60)) + 2116, sizeof(counts));
        CHECK(state == SVGA3D_QUERYSTATE_SUCCEEDED);
        CHECK(counts[0] == 6 && counts[1] == 2 && counts[2] == 6 && counts[7] > 0);
        CHECK(counts[3] == 0 && counts[4] == 0 && counts[8] == 0 && counts[9] == 0 && counts[10] == 0);
    }

    // The same counts must arrive when the host collects them after the GPU has
    // finished. Statistics queries still finish at END, and may overlap.
    CHECK(svga3_vlkn_device_set_deferred_queries(d, [](void *, uint64_t, uint32_t, uint32_t) { return false; },
                                                 nullptr) == SVGA3_VLKN_SUCCESS);
    const bool statistics = d->backend->features().pipelineStatisticsQuery;
    std::vector<uint32_t> deferredDraw = {
        1165, 12, 1, 0, 0, 1165, 12, 2, 4, 1, 1168, 8, 1, 2048, 1168, 8, 2, 2060,
        1169, 4, 1, 1152, 8, 3, 0, 1169, 4, 2,
    };
    if (statistics)
        deferredDraw.insert(deferredDraw.end(), {1165, 12, 6, 3, 0, 1168, 8, 6, 2112, 1169, 4, 6});
    deferredDraw.insert(deferredDraw.end(), {1152, 8, 3, 0});
    if (statistics) deferredDraw.insert(deferredDraw.end(), {1170, 4, 6});
    deferredDraw.insert(deferredDraw.end(), {1170, 4, 2, 1170, 4, 1});
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, deferredDraw.data(), deferredDraw.size() * 4, &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    const auto resultWord = [&](size_t offset) {
        uint32_t value = 0;
        memcpy(&value, page(ppnOf(60)) + offset, sizeof(value));
        return value;
    };
    CHECK(resultWord(2048) == SVGA3D_QUERYSTATE_PENDING && resultWord(2060) == SVGA3D_QUERYSTATE_PENDING);
    if (statistics) CHECK(resultWord(2112) == SVGA3D_QUERYSTATE_SUCCEEDED && resultWord(2116) == 3);
    CHECK(svga3_vlkn_device_submit(d) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_complete_queries(d, svga3_vlkn_device_pending_query_serial(d)) == SVGA3_VLKN_SUCCESS);
    CHECK(resultWord(2048) == SVGA3D_QUERYSTATE_SUCCEEDED && resultWord(2052) == 2 * sampleCount[1]);
    CHECK(resultWord(2060) == SVGA3D_QUERYSTATE_SUCCEEDED && resultWord(2064) == 1);
    CHECK(svga3_vlkn_device_set_deferred_queries(d, nullptr, nullptr) == SVGA3_VLKN_SUCCESS);
    const uint32_t forgetQueries[] = {1166, 4, 1, 1166, 4, 2, 1166, 4, 6};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, forgetQueries, statistics ? 36 : 24, &badOffset) ==
          SVGA3_VLKN_SUCCESS);

    if (d->backend->timestampValidBits()) {
        const uint32_t timestampQueries[] = {
            1165, 12, 3, 1, 0, 1165, 12, 4, 2, 0, 1165, 12, 5, 1, 0,
            1168, 8, 3, 2072, 1168, 8, 4, 2084, 1168, 8, 5, 2100,
            1169, 4, 4, 1170, 4, 3, 1170, 4, 5, 1170, 4, 4,
            1166, 4, 3, 1166, 4, 4, 1166, 4, 5,
        };
        CHECK(svga3_vlkn_command_buffer_execute(d, 4, timestampQueries, sizeof(timestampQueries), &badOffset) ==
              SVGA3_VLKN_SUCCESS);
        uint32_t first[3]{}, disjoint[4]{}, last[3]{};
        memcpy(first, page(ppnOf(60)) + 2072, sizeof(first));
        memcpy(disjoint, page(ppnOf(60)) + 2084, sizeof(disjoint));
        memcpy(last, page(ppnOf(60)) + 2100, sizeof(last));
        CHECK(first[0] == SVGA3D_QUERYSTATE_SUCCEEDED && last[0] == SVGA3D_QUERYSTATE_SUCCEEDED);
        const uint64_t start = (uint64_t(first[2]) << 32) | first[1];
        const uint64_t end = (uint64_t(last[2]) << 32) | last[1];
        CHECK(start > 0 && end >= start);
        CHECK(disjoint[0] == SVGA3D_QUERYSTATE_SUCCEEDED &&
              disjoint[1] == 1000000000 && disjoint[2] == 0 && disjoint[3] == 0);
    }

    CHECK(packet(d, 1098, Svga3GbSid{19}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{18}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{19}) == SVGA3_VLKN_SUCCESS);

    CHECK(packet(d, 1097, copyTarget) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, colorCommands + 13, 28, &badOffset) ==
          SVGA3_VLKN_ERROR_NOT_FOUND);
    const uint32_t destroyView[] = {1188, 4, 5};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, destroyView, sizeof(destroyView), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).renderTargets[0] == SVGA3D_INVALID_ID);
    // A depth view with the same ID belongs to a distinct object table.
    const Svga3GbDefineSurface dxDepth{20, SVGA3D_SURFACE_HINT_DEPTHSTENCIL,
                                     SVGA3D_Z_D24S8, 1, 0, 0, {4, 4, 1}};
    CHECK(packet(d, 1097, dxDepth) == SVGA3_VLKN_SUCCESS);
    const uint32_t depthCommands[] = {
        1189, 32, 5, 20, SVGA3D_Z_D24S8, 3, 0, 0, 1, 0,
        1161, 4, 5,
        1177, 12, (0x79 << 16) | SVGA3D_CLEAR_STENCIL, 5, 0,
        1177, 12, SVGA3D_CLEAR_COLOR | SVGA3D_CLEAR_DEPTH, 5, 0x3f800000,
        1190, 4, 5,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, depthCommands, sizeof(depthCommands), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).depthStencilTarget == SVGA3D_INVALID_ID);
    uint32_t depthPixels[16]{};
    CHECK(svga3_vlkn_surface_dma_download(d, 20, 0, nullptr, depthPixels, 16) == SVGA3_VLKN_SUCCESS);
    for (auto pixel : depthPixels) CHECK(pixel == 0xffffff79u);
    CHECK(packet(d, 1098, Svga3GbSid{20}) == SVGA3_VLKN_SUCCESS);

    CHECK(packet(d, 1144, uint32_t{4}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1098, Svga3GbSid{18}) == SVGA3_VLKN_SUCCESS);

    // GenMips takes its base level from the shader resource view.
    const Svga3GbDefineSurface mipSurface{22, 0, SVGA3D_A8R8G8B8, 3, 0, 0, {8, 8, 1}};
    CHECK(packet(d, 1097, mipSurface) == SVGA3_VLKN_SUCCESS);
    const std::vector<uint32_t> mipBase(8 * 8, 0xFFFF0000u), mipSource(4 * 4, 0xFF0000FFu);
    CHECK(svga3_vlkn_surface_dma_upload(d, 22, 0, nullptr, mipBase.data(), 8 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_upload(d, 22, 1, nullptr, mipSource.data(), 4 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1143, uint32_t{4}) == SVGA3_VLKN_SUCCESS);
    const uint32_t mipsCommands[] = {
        1185, 32, 3, 22, SVGA3D_A8R8G8B8, 3, 1, 0, 2, 1,
        1149, 12, 0, 2, 3,
        1181, 4, 3,
    };
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, mipsCommands, sizeof(mipsCommands), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).shaderResources[1][0] == 3);
    std::vector<uint32_t> mipDest(2 * 2);
    CHECK(svga3_vlkn_surface_dma_download(d, 22, 2, nullptr, mipDest.data(), 2 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(mipDest == std::vector<uint32_t>(4, 0xFF0000FFu));
    mipDest.resize(8 * 8);
    CHECK(svga3_vlkn_surface_dma_download(d, 22, 0, nullptr, mipDest.data(), 8 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(mipDest == mipBase);
    const uint32_t destroySrv[] = {1186, 4, 3};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, destroySrv, sizeof(destroySrv), &badOffset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(4).shaderResources[1][0] == SVGA3D_INVALID_ID);
    CHECK(packet(d, 1144, uint32_t{4}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1098, Svga3GbSid{22}) == SVGA3_VLKN_SUCCESS);

    /* Partial UPDATE_GB_IMAGE: only the 4x4 box at (8,8) changes. */
    for (uint32_t y = 8; y < 12; ++y)
        for (uint32_t x = 8; x < 12; ++x) {
            const uint32_t v = 0xFF123456u;
            memcpy(page(ppnOf(50)) + (y * 32 + x) * 4, &v, 4);
            mip0[y * 32 + x] = v;
        }
    page(ppnOf(50))[0] = 0x77;   /* outside the box: must not be uploaded */
    CHECK(packet(d, 1101, Svga3GbImageBox{{10, 0, 0}, {8, 8, 0, 4, 4, 1}}) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_surface_dma_download(d, 10, 0, nullptr, host.data(), 32 * 4) == SVGA3_VLKN_SUCCESS);
    CHECK(host == mip0);

    /* READBACK_GB_IMAGE writes the host image back into the MOB. */
    memset(page(ppnOf(50)), 0, 4096);
    CHECK(packet(d, 1103, Svga3GbImage{10, 0, 0}) == SVGA3_VLKN_SUCCESS);
    svga3_vlkn_device_wait_idle(d);
    CHECK(memcmp(page(ppnOf(50)), mip0.data(), 4096) == 0);

    /* DX_BUFFER_COPY uses byte offsets into buffers and preserves adjacent data. */
    constexpr uint32_t bufferSize = 64;
    auto *srcBytes = page(ppnOf(70));
    auto *dstBytes = page(ppnOf(71));
    for (uint32_t i = 0; i < bufferSize; ++i) srcBytes[i] = uint8_t(i);
    memset(dstBytes, 0xFF, bufferSize);
    const Svga3GbDefineSurface srcBuffer{16, 0, SVGA3D_BUFFER, 1, 0, 0, {bufferSize, 1, 1}};
    const Svga3GbDefineSurface dstBuffer{17, 0, SVGA3D_BUFFER, 1, 0, 0, {bufferSize, 1, 1}};
    CHECK(packet(d, 1097, srcBuffer) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1097, dstBuffer) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{16, SVGA3D_MOBFMT_PT64_0, ppnOf(70), bufferSize}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{17, SVGA3D_MOBFMT_PT64_0, ppnOf(71), bufferSize}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{16, 16}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1099, Svga3GbBindSurface{17, 17}) == SVGA3_VLKN_SUCCESS);
    const uint32_t copy[] = {17, 16, 11, 3, 19};
    const uint32_t outOfBounds[] = {17, 16, 60, 3, 19};
    const uint32_t textureDestination[] = {10, 16, 11, 3, 19};
    CHECK(packet(d, 1209, copy) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1209, outOfBounds) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(packet(d, 1209, textureDestination) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(packet(d, 1103, Svga3GbImage{17, 0, 0}) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS);
    for (uint32_t i = 0; i < bufferSize; ++i) {
        const uint8_t expected = i >= 11 && i < 30 ? srcBytes[i - 11 + 3] : 0xFF;
        CHECK(dstBytes[i] == expected);
    }
    CHECK(packet(d, 1143, uint32_t{4}) == SVGA3_VLKN_SUCCESS);
    const uint32_t copyBufferResource[] = {1179, 8, 17, 16};
    CHECK(svga3_vlkn_command_buffer_execute(d, 4, copyBufferResource, sizeof(copyBufferResource), &badOffset)
          == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1103, Svga3GbImage{17, 0, 0}) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS);
    CHECK(memcmp(dstBytes, srcBytes, bufferSize) == 0);
    CHECK(packet(d, 1144, uint32_t{4}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1098, Svga3GbSid{16}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1098, Svga3GbSid{17}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{16}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, Svga3GbMobId{17}) == SVGA3_VLKN_SUCCESS);

    for (const auto format : {SVGA3D_D32_FLOAT_S8X24_UINT, SVGA3D_D24_UNORM_S8_UINT, SVGA3D_R24G8_TYPELESS}) {
        VkFormatProperties properties{};
        d->backend->dispatch().vkGetPhysicalDeviceFormatProperties(
            d->backend->physicalDevice(), svga3_format_to_vk(format), &properties);
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
            !(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) continue;
        const Svga3GbDefineSurface depthFormat{31, SVGA3D_SURFACE_HINT_DEPTHSTENCIL, uint32_t(format),
                                              1, 0, 0, {2, 2, 1}};
        CHECK(packet(d, 1097, depthFormat) == SVGA3_VLKN_SUCCESS);
        const bool floatDepth = format == SVGA3D_D32_FLOAT_S8X24_UINT;
        const std::array<uint32_t, 8> input = floatDepth ?
            std::array<uint32_t, 8>{0x3e800000u, 0x35, 0x3f000000u, 0x71, 0x3f400000u, 0x93, 0x3f800000u, 0x01} :
            std::array<uint32_t, 8>{0x35200000u, 0x71400000u, 0x93600000u, 0x01ffffffu};
        std::array<uint32_t, 8> output{};
        const uint32_t pitch = floatDepth ? 16 : 8;
        CHECK(svga3_vlkn_surface_dma_upload(d, 31, 0, nullptr, input.data(), pitch) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_surface_dma_download(d, 31, 0, nullptr, output.data(), pitch) == SVGA3_VLKN_SUCCESS);
        CHECK(output == input);
        CHECK(packet(d, 1098, Svga3GbSid{31}) == SVGA3_VLKN_SUCCESS);
    }

    /* GB context + shader: SET_SHADER defines the MOB bytecode in the context
     * and picks up a rebind. ps_3_0: mov oC0, c0. */
    const uint32_t ps[] = {0xFFFF0300, 0x02000001, 0x800F0800, 0xA0E40000, 0x0000FFFF};
    memcpy(page(ppnOf(20)) + 256, ps, sizeof(ps));   /* MOB 1 offset 256 */
    CHECK(packet(d, 1107, Svga3GbCid{4}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1112, Svga3GbDefineShader{9, SVGA3D_SHADERTYPE_PS, uint32_t(sizeof(ps))}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1114, Svga3GbBindShader{9, 1, 256}) == SVGA3_VLKN_SUCCESS);
    SVGA3dCmdSetShader set{};
    set.cid = 4; set.type = SVGA3D_SHADERTYPE_PS; set.shid = 9;
    CHECK(packet(d, SVGA_3D_CMD_SET_SHADER, set) == SVGA3_VLKN_SUCCESS);
    auto *ctx = d->contextMgr->getContext(4);
    CHECK(ctx && ctx->hasShader(9, SVGA3D_SHADERTYPE_PS));
    const uint64_t generation = d->gbShaders[9].generation;
    CHECK(packet(d, 1114, Svga3GbBindShader{9, 1, 256}) == SVGA3_VLKN_SUCCESS);
    CHECK(d->gbShaders[9].generation != generation);
    CHECK(!ctx->hasShader(9, SVGA3D_SHADERTYPE_PS));     /* stale copy dropped */
    CHECK(packet(d, SVGA_3D_CMD_SET_SHADER, set) == SVGA3_VLKN_SUCCESS);
    CHECK(ctx->hasShader(9, SVGA3D_SHADERTYPE_PS));

    /* Inline constants share SET_SHADER_CONST's layout. */
    struct { Svga3GbShaderConsts head; float v[4]; } consts{{4, 0, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT}, {1, 0, 0, 1}};
    CHECK(packet(d, 1130, consts) == SVGA3_VLKN_SUCCESS);

    /* Occlusion query results land in the MOB. */
    CHECK(packet(d, 1116, Svga3GbBeginQuery{4, SVGA3D_QUERYTYPE_OCCLUSION}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1117, Svga3GbQueryResultAt{4, SVGA3D_QUERYTYPE_OCCLUSION, 1, 512}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1118, Svga3GbQueryResultAt{4, SVGA3D_QUERYTYPE_OCCLUSION, 1, 512}) == SVGA3_VLKN_SUCCESS);
    SVGA3dQueryResult result{};
    memcpy(&result, page(ppnOf(20)) + 512, sizeof(result));
    CHECK(result.totalSize == sizeof(result) && result.state == SVGA3D_QUERYSTATE_SUCCEEDED);

    /* Screen target 0 bound to the surface presents into the framebuffer. */
    std::vector<uint32_t> fb(32 * 32, 0);
    CHECK(svga3_vlkn_device_set_framebuffer(d, fb.data(), 0xE0000000ull, fb.size() * 4, 32, 32, 32 * 4, 32) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1124, Svga3GbDefineScreenTarget{0, 32, 32, 0, 0, 0, 0}) == SVGA3_VLKN_SUCCESS);
    /* Only the primary target exists: a second one would share the console. */
    CHECK(packet(d, 1124, Svga3GbDefineScreenTarget{1, 32, 32, 0, 0, 0, 0}) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
    CHECK(packet(d, 1124, Svga3GbDefineScreenTarget{0, 32, 32, 32, 0, 0, 0}) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
    CHECK(d->screenTargets.size() == 1);
    CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {10, 0, 0}}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1127, Svga3GbUpdateScreenTarget{0, 0, 0, 32, 32}) == SVGA3_VLKN_SUCCESS);
    svga3_vlkn_device_wait_idle(d);
    CHECK((fb[9 * 32 + 9] & 0x00FFFFFF) == 0x123456);
    CHECK((fb[31 * 32 + 31] & 0x00FFFFFF) == (mip0[31 * 32 + 31] & 0x00FFFFFF));
    const Svga3GbDefineSurface screenCopy{28, 0, SVGA3D_B8G8R8X8_UNORM, 1, 0, 0, {32, 32, 1}};
    CHECK(packet(d, 1097, screenCopy) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {28, 0, 0}}) == SVGA3_VLKN_SUCCESS);
    struct {
        SVGA3dCmdSurfaceCopy header;
        SVGA3dCopyBox box;
    } copyToScreen{{{10, 0, 0}, {28, 0, 0}}, {0, 0, 0, 32, 32, 1, 0, 0, 0}};
    CHECK(svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS);
    d->backend->enablePerformanceCounters(true);
    d->backend->resetPerformanceCounters();
    std::fill(fb.begin(), fb.end(), 0);
    CHECK(packet(d, SVGA_3D_CMD_SURFACE_COPY, copyToScreen) == SVGA3_VLKN_SUCCESS);
    CHECK(d->backend->performanceCounters()->queueSubmissions == 0);
    CHECK(packet(d, 1127, Svga3GbUpdateScreenTarget{0, 0, 0, 32, 32}) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS);
    CHECK(d->backend->performanceCounters()->queueSubmissions == 1);
    d->backend->enablePerformanceCounters(false);
    CHECK((fb[9 * 32 + 9] & 0x00FFFFFF) == 0x123456);
    CHECK(packet(d, 1098, Svga3GbSid{28}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {10, 0, 0}}) == SVGA3_VLKN_SUCCESS);

    /* Unbinding and updating blanks the target (vmwgfx plane disable). */
    CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {SVGA3D_INVALID_ID, 0, 0}}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1127, Svga3GbUpdateScreenTarget{0, 0, 0, 32, 32}) == SVGA3_VLKN_SUCCESS);
    CHECK(fb[9 * 32 + 9] == 0 && fb[31 * 32 + 31] == 0);
    CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {10, 0, 0}}) == SVGA3_VLKN_SUCCESS);

    /* Issue #202: an RGBA screen target cannot alias or be copied raw into
     * the XRGB8888 scanout, even when a BGRA one could be. */
    {
        constexpr size_t bytes = 65536;
        std::unique_ptr<uint32_t, decltype(&std::free)> scanout(
            static_cast<uint32_t *>(std::aligned_alloc(bytes, bytes)), &std::free);
        CHECK(d->backend->enableFramebufferImport(true) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_set_framebuffer(d, scanout.get(), 0, bytes, 32, 32, 32 * 4, 32) == SVGA3_VLKN_SUCCESS);
        const uint32_t expected[4] = {0x00ff0000, 0x0000ff00, 0x000000ff, 0x00ffffff};
        const struct { uint32_t format; uint32_t texels[4]; } targets[] = {
            {SVGA3D_B8G8R8A8_UNORM, {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff}},
            {SVGA3D_R8G8B8A8_UNORM, {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff}},
            {SVGA3D_R8G8B8A8_UNORM_SRGB, {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff}},
        };
        for (const auto &target : targets) {
            const bool bgra = target.format == SVGA3D_B8G8R8A8_UNORM;
            const Svga3GbDefineSurface define{28, uint32_t(SVGA3D_SURFACE_SCREENTARGET), target.format, 1, 0, 0, {32, 32, 1}};
            CHECK(packet(d, 1097, define) == SVGA3_VLKN_SUCCESS);
            std::vector<uint32_t> pixels(32 * 32);
            for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = target.texels[(i / 32 / 16) * 2 + i % 32 / 16];
            CHECK(svga3_vlkn_surface_dma_upload(d, 28, 0, nullptr, pixels.data(), 32 * 4) == SVGA3_VLKN_SUCCESS);
            memset(scanout.get(), 0, bytes);
            CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {28, 0, 0}}) == SVGA3_VLKN_SUCCESS);
            const bool aliased = d->surfaceMgr->getSurface(28)->isScanoutImage();
            printf("screen target format %u: %s\n", target.format, aliased ? "direct scanout image" : "presented by copy");
            CHECK(bgra || !aliased);
            CHECK(packet(d, 1127, Svga3GbUpdateScreenTarget{0, 0, 0, 32, 32}) == SVGA3_VLKN_SUCCESS);
            CHECK(svga3_vlkn_device_finish_presents(d) == SVGA3_VLKN_SUCCESS);
            bool matches = true;
            for (size_t i = 0; i < pixels.size(); ++i)
                matches &= (scanout.get()[i] & 0xffffff) == expected[(i / 32 / 16) * 2 + i % 32 / 16];
            CHECK(matches);
            CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {SVGA3D_INVALID_ID, 0, 0}}) == SVGA3_VLKN_SUCCESS);
            CHECK(packet(d, 1098, Svga3GbSid{28}) == SVGA3_VLKN_SUCCESS);
        }
        CHECK(svga3_vlkn_device_set_framebuffer(d, fb.data(), 0xE0000000ull, fb.size() * 4, 32, 32, 32 * 4, 32) == SVGA3_VLKN_SUCCESS);
        CHECK(d->backend->enableFramebufferImport(false) == SVGA3_VLKN_SUCCESS);
        CHECK(packet(d, 1126, Svga3GbBindScreenTarget{0, {10, 0, 0}}) == SVGA3_VLKN_SUCCESS);
    }

    /* MOB accesses stop at the declared size, not the end of the last page. */
    Svga3GbDefineMob64 odd{5, SVGA3D_MOBFMT_PT64_0, ppnOf(60), 100};
    CHECK(packet(d, 1135, odd) == SVGA3_VLKN_SUCCESS);
    CHECK(d->guestMem->readGuest(svga3_vlkn::GuestMemoryManager::mobPtr(5, 96), &got, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(d->guestMem->readGuest(svga3_vlkn::GuestMemoryManager::mobPtr(5, 98), &got, 4) != SVGA3_VLKN_SUCCESS);
    /* A wire MOB ID carrying the internal tag bit must not alias MOB 1. */
    CHECK(packet(d, 1114, Svga3GbBindShader{9, 0x40000001u, 256}) == SVGA3_VLKN_ERROR_NOT_FOUND);
    CHECK(packet(d, 1135, Svga3GbDefineMob64{6, SVGA3D_MOBFMT_PT64_0, ppnOf(61), (1u << 30) + 1}) == SVGA3_VLKN_ERROR_INVALID_PARAM);

    /* COND_BIND with READBACK saves the rendered contents into the old MOB. */
    memset(page(ppnOf(50)), 0, 4096);
    CHECK(packet(d, 1100, Svga3GbCondBindSurface{10, 3, SVGA3D_MOBID_INVALID,
                                                 SVGA3D_COND_BIND_GB_SURFACE_FLAG_READBACK}) == SVGA3_VLKN_SUCCESS);
    svga3_vlkn_device_wait_idle(d);
    CHECK(memcmp(page(ppnOf(50)), mip0.data(), 4096) == 0);
    CHECK(d->gbSurfaces[10].mobid == SVGA3D_MOBID_INVALID);
    CHECK(packet(d, 1100, Svga3GbCondBindSurface{10, 7, 3, 0}) == SVGA3_VLKN_SUCCESS);   /* test fails: no-op */
    CHECK(d->gbSurfaces[10].mobid == SVGA3D_MOBID_INVALID);
    CHECK(packet(d, 1099, Svga3GbBindSurface{10, 3}) == SVGA3_VLKN_SUCCESS);

    /* A rejected redefinition keeps the surface's MOB and screen binding. */
    SVGA3dCmdDefineSurface badDefine{};
    badDefine.sid = 10; badDefine.format = SVGA3D_A8R8G8B8; badDefine.face[0].numMipLevels = 1;
    CHECK(packet(d, SVGA_3D_CMD_SURFACE_DEFINE, badDefine) != SVGA3_VLKN_SUCCESS);   /* no mip sizes */
    CHECK(d->gbSurfaces.count(10) && d->gbSurfaces[10].mobid == 3 && d->screenTargets[0].bound);
    /* Legacy context destruction drops the per-context shader record. */
    CHECK(packet(d, 1107, Svga3GbCid{8}) == SVGA3_VLKN_SUCCESS);
    SVGA3dCmdSetShader set8{}; set8.cid = 8; set8.type = SVGA3D_SHADERTYPE_PS; set8.shid = 9;
    CHECK(packet(d, SVGA_3D_CMD_SET_SHADER, set8) == SVGA3_VLKN_SUCCESS);
    CHECK(d->gbShadersLoaded.count((uint64_t(8) << 32) | 9));
    SVGA3dCmdDestroyContext destroy8{}; destroy8.cid = 8;
    CHECK(packet(d, SVGA_3D_CMD_CONTEXT_DESTROY, destroy8) == SVGA3_VLKN_SUCCESS);
    CHECK(!d->gbShadersLoaded.count((uint64_t(8) << 32) | 9));
    /* Inverted partial readback leaves the excluded box untouched in the MOB. */
    const uint32_t guestPixel = 0xDEADBEEF;
    memcpy(page(ppnOf(50)) + (16 * 32 + 16) * 4, &guestPixel, 4);
    memset(page(ppnOf(50)), 0, 4);
    CHECK(packet(d, 1128, Svga3GbImageBoxInvert{{10, 0, 0}, {12, 12, 0, 8, 8, 1}, 1}) == SVGA3_VLKN_SUCCESS);
    svga3_vlkn_device_wait_idle(d);
    uint32_t inside = 0, outside = 0;
    memcpy(&inside, page(ppnOf(50)) + (16 * 32 + 16) * 4, 4);
    memcpy(&outside, page(ppnOf(50)), 4);
    CHECK(inside == guestPixel && outside == mip0[0]);

    /* A MOB too small for the surface is refused without changing the bind. */
    CHECK(packet(d, 1099, Svga3GbBindSurface{10, 5}) == SVGA3_VLKN_ERROR_INVALID_PARAM);   /* MOB 5 holds 100 bytes */
    CHECK(d->gbSurfaces[10].mobid == 3);
    CHECK(packet(d, 1100, Svga3GbCondBindSurface{10, 3, 5, SVGA3D_COND_BIND_GB_SURFACE_FLAG_UPDATE}) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(d->gbSurfaces[10].mobid == 3);

    /* Context eviction: READBACK saves the state into the context MOB, the
     * host context is destroyed, and a new ID binding the (moved) MOB with
     * valid contents gets the state back by replay. */
    CHECK(packet(d, 1135, Svga3GbDefineMob64{8, SVGA3D_MOBFMT_RANGE, ppnOf(80), 16384}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1107, Svga3GbCid{12}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1109, Svga3GbBindContext{12, 8, 0}) == SVGA3_VLKN_SUCCESS);
    auto *c12 = d->contextMgr->getContext(12);
    CHECK(c12->setRenderState(SVGA3D_RS_STENCILREF, 77) == SVGA3_VLKN_SUCCESS);
    const uint32_t constant[4] = {0x3f800000, 0x40000000, 0x40400000, 0x40800000};
    CHECK(c12->setShaderConst(5, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT, constant) == SVGA3_VLKN_SUCCESS);
    CHECK(c12->setTextureStageState(0, SVGA3D_TS_ADDRESSU, SVGA3D_TEX_ADDRESS_CLAMP) == SVGA3_VLKN_SUCCESS);
    /* A lone non-binding texture state must not be taken for a surface ID. */
    CHECK(c12->setTextureStageState(1, SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL, 4) == SVGA3_VLKN_SUCCESS);
    for (uint32_t junk = 1000; junk < 1600; ++junk)   /* ignored names must not bloat the save */
        c12->setTextureStageState(0, static_cast<SVGA3dTextureStateName>(junk), 1);
    CHECK(c12->defineShader(33, SVGA3D_SHADERTYPE_PS, ps, sizeof(ps) / 4) == SVGA3_VLKN_SUCCESS);   /* legacy */
    CHECK(c12->defineShader(34, SVGA3D_SHADERTYPE_PS, ps, sizeof(ps) / 4) == SVGA3_VLKN_SUCCESS);   /* not selected */
    CHECK(c12->setShader(SVGA3D_SHADERTYPE_PS, 33) == SVGA3_VLKN_SUCCESS);
    /* Render target 16 is destroyed while the context is evicted. */
    Svga3GbDefineSurface rt16{16, 0, SVGA3D_A8R8G8B8, 1, 0, 0, {8, 8, 1}};
    CHECK(packet(d, 1097, rt16) == SVGA3_VLKN_SUCCESS);
    CHECK(c12->setRenderTarget(SVGA3D_RT_COLOR0, 16, 0, 0) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1110, Svga3GbCid{12}) == SVGA3_VLKN_SUCCESS);                 /* READBACK */
    CHECK(packet(d, 1109, Svga3GbBindContext{12, SVGA3D_MOBID_INVALID, 0}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1108, Svga3GbCid{12}) == SVGA3_VLKN_SUCCESS);
    CHECK(!d->contextMgr->getContext(12));
    CHECK(packet(d, 1098, Svga3GbSid{16}) == SVGA3_VLKN_SUCCESS);
    memcpy(page(ppnOf(90)), page(ppnOf(80)), 4 * 4096);                         /* kernel moves the MOB */
    CHECK(packet(d, 1135, Svga3GbDefineMob64{9, SVGA3D_MOBFMT_RANGE, ppnOf(90), 16384}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1107, Svga3GbCid{13}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1109, Svga3GbBindContext{13, 9, 1}) == SVGA3_VLKN_SUCCESS);
    auto *c13 = d->contextMgr->getContext(13);
    uint32_t stencilRef = 0, restored[4] = {};
    CHECK(c13 && c13->getRenderState(SVGA3D_RS_STENCILREF, &stencilRef) == SVGA3_VLKN_SUCCESS && stencilRef == 77);
    CHECK(c13 && c13->getShaderConst(5, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT, restored) == SVGA3_VLKN_SUCCESS &&
          memcmp(restored, constant, sizeof(constant)) == 0);
    CHECK(c13 && c13->hasShader(33, SVGA3D_SHADERTYPE_PS) && c13->getBoundShader(SVGA3D_SHADERTYPE_PS) == 33);
    CHECK(c13 && c13->hasShader(34, SVGA3D_SHADERTYPE_PS));
    {   /* the lone anisotropy state survived the restore unchanged */
        std::vector<uint32_t> saved;
        c13->exportStateCommands(saved, nullptr);
        bool found = false;
        for (size_t at = 0; at + 2 <= saved.size(); at += 2 + saved[at + 1] / 4)
            if (saved[at] == SVGA_3D_CMD_SETTEXTURESTATE)
                for (size_t k = at + 3; k + 2 < at + 2 + saved[at + 1] / 4; k += 3)
                    found |= saved[k] == 1 && saved[k + 1] == SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL && saved[k + 2] == 4;
        CHECK(found);
    }
    CHECK(c13 && c13->getRenderTarget(SVGA3D_RT_COLOR0)->sid == SVGA3D_INVALID_ID);   /* gone: unbound, rest kept */
    /* A context with its own state gets exactly the saved state, nothing mixed. */
    CHECK(packet(d, 1107, Svga3GbCid{15}) == SVGA3_VLKN_SUCCESS);
    CHECK(d->contextMgr->getContext(15)->setRenderState(SVGA3D_RS_STENCILMASK, 0x0F) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1109, Svga3GbBindContext{15, 9, 1}) == SVGA3_VLKN_SUCCESS);
    uint32_t mask = 0;
    CHECK(d->contextMgr->getContext(15)->getRenderState(SVGA3D_RS_STENCILMASK, &mask) == SVGA3_VLKN_SUCCESS && mask == 0xFFFFFFFF);
    /* A blob that fails partway restores nothing: the context starts fresh. */
    const uint32_t partial[] = {SVGA_3D_CMD_SETRENDERSTATE, 12, 0, SVGA3D_RS_STENCILREF, 5,
                                SVGA_3D_CMD_SETRENDERSTATE, 12, 0, SVGA3D_RS_LIGHTINGENABLE, 1};   /* unsupported */
    const uint64_t partialHeader[2] = {0x31585443584E4B4CULL, sizeof(partial)};
    memcpy(page(ppnOf(90)), partialHeader, 16);
    memcpy(page(ppnOf(90)) + 16, partial, sizeof(partial));
    CHECK(packet(d, 1109, Svga3GbBindContext{15, 9, 1}) == SVGA3_VLKN_SUCCESS);
    CHECK(d->contextMgr->getContext(15)->getRenderState(SVGA3D_RS_STENCILREF, &stencilRef) == SVGA3_VLKN_SUCCESS && stencilRef == 0);
    CHECK(packet(d, 1108, Svga3GbCid{15}) == SVGA3_VLKN_SUCCESS);
    /* Garbage in a MOB with validContents set restores nothing and fails nothing. */
    memset(page(ppnOf(90)), 0xAB, 64);
    CHECK(packet(d, 1107, Svga3GbCid{14}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1109, Svga3GbBindContext{14, 9, 1}) == SVGA3_VLKN_SUCCESS);
    /* Destroying a context's MOB drops the binding, so a later READBACK
     * cannot write into a reused MOB ID. */
    CHECK(packet(d, 1094, Svga3GbMobId{9}) == SVGA3_VLKN_SUCCESS);
    CHECK(!d->gbContextMob.count(13) && !d->gbContextMob.count(14));
    CHECK(packet(d, 1108, Svga3GbCid{13}) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1108, Svga3GbCid{14}) == SVGA3_VLKN_SUCCESS);

    /* Teardown: destroying the MOB unbinds the surface; a stale bind fails. */
    CHECK(packet(d, 1094, Svga3GbMobId{3}) == SVGA3_VLKN_SUCCESS);
    CHECK(d->gbSurfaces[10].mobid == SVGA3D_MOBID_INVALID);
    CHECK(packet(d, 1099, Svga3GbBindSurface{10, 3}) == SVGA3_VLKN_ERROR_NOT_FOUND);
    CHECK(d->screenTargets[0].bound);
    CHECK(packet(d, 1098, Svga3GbSid{10}) == SVGA3_VLKN_SUCCESS);
    CHECK(!d->surfaceMgr->getSurface(10));
    CHECK(!d->screenTargets[0].bound && !d->gbSurfaces.count(10));   /* ID reuse cannot revive them */
    CHECK(packet(d, 1113, Svga3GbShid{9}) == SVGA3_VLKN_SUCCESS);
    CHECK(!ctx->hasShader(9, SVGA3D_SHADERTYPE_PS));
    CHECK(packet(d, 1108, Svga3GbCid{4}) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_reset(d) == SVGA3_VLKN_SUCCESS);
    CHECK(!d->guestMem->hasMob(1) && d->gbShaders.empty() && d->screenTargets.empty());

    CHECK(finishValidation(d));
    svga3_vlkn_device_destroy(d);
    printf("guest-backed objects: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
