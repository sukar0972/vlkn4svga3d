// Exercise DX wire commands and check the resulting Vulkan image via guest DMA.
#include "svga3_device.h"
#include "svga3_dx.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <filesystem>
#include <fstream>
#include <string>

#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "DX pixels line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

int main() {
    Svga3VlknConfig cfg{};
    cfg.enableValidationLayers = true;
    std::unique_ptr<Svga3VlknDevice, decltype(&svga3_vlkn_device_destroy)> device(
        svga3_vlkn_device_create(&cfg), svga3_vlkn_device_destroy);
    auto *dev = device.get();
    REQUIRE(dev && !dev->backend->dispatch().isMock);
    REQUIRE(svga3_vlkn_device_set_guest_backed(dev, true) == SVGA3_VLKN_SUCCESS);
    constexpr uint32_t cid = 7;
    uint32_t context[] = {1143, 4, cid};
    size_t consumed = 0;
    REQUIRE(svga3_vlkn_fifo_execute(dev, context, sizeof(context), &consumed) == SVGA3_VLKN_SUCCESS);
    REQUIRE(consumed == sizeof(context));
    auto execute = [&](auto &packet) {
        size_t offset = 0;
        return svga3_vlkn_command_buffer_execute(dev, cid, &packet, sizeof(packet), &offset)
            == SVGA3_VLKN_SUCCESS && offset == sizeof(packet);
    };
    constexpr unsigned width = 37, height = 19;
    SVGA3dSize extent{width, height, 1};
    for (uint32_t id : {1u, 2u}) {
        const auto format = id == 1 ? SVGA3D_R8G8B8A8_UNORM : SVGA3D_R8G8B8A8_UINT;
        REQUIRE(svga3_vlkn_surface_define(dev, id, SVGA3D_SURFACE_HINT_RENDERTARGET,
                                         format, &extent, 1) == SVGA3_VLKN_SUCCESS);
        uint32_t view[] = {SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW, 28,
                           id, id, uint32_t(format), 3, 0, 0, 1};
        REQUIRE(execute(view));
    }
    struct Clear { uint32_t opcode, size, id; float rgba[4]; };
    Clear normalized{SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW, 20, 1, {1, 0, 0, 1}};
    Clear integer{SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW, 20, 2, {13, 91, 255, 37}};
    REQUIRE(execute(normalized));
    REQUIRE(execute(integer));
    // Save RGBA (including alpha-only failures) in portable arbitrary map format.
    auto verify = [&](uint32_t id, const unsigned char (&expected)[4]) {
        unsigned char pixels[height][width][4]{};
        if (svga3_vlkn_surface_dma_download(dev, id, 0, nullptr, pixels, width * 4)
            != SVGA3_VLKN_SUCCESS) return false;
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x) {
                auto &p = pixels[y][x];
                if (memcmp(p, expected, 4)) {
                    fprintf(stderr, "Surface %u (%u,%u) got RGBA %u %u %u %u\n",
                            id, x, y, p[0], p[1], p[2], p[3]);
                    const auto dir = std::filesystem::path("artifacts") / "dx-pixels";
                    std::filesystem::create_directories(dir);
                    for (const std::string kind : {"actual", "expected", "difference"}) {
                        const auto path = dir / (std::to_string(id) + "-" + kind + ".pam");
                        std::ofstream out(path, std::ios::binary);
                        out << "P7\nWIDTH " << width << "\nHEIGHT " << height
                            << "\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n";
                        for (const auto &row : pixels) {
                            for (const auto &pixel : row) {
                                if (kind == "difference") {
                                    const char *mask = memcmp(pixel, expected, 4)
                                        ? "\xff\x00\xff\xff" : "\x00\x00\x00\xff";
                                    out.write(mask, 4);
                                } else {
                                    const auto *rgba = kind == "actual" ? pixel : expected;
                                    out.write(reinterpret_cast<const char *>(rgba), 4);
                                }
                            }
                        }
                        out.close();
                        fprintf(stderr, "%s %s\n", out ? "Saved" : "Failed to save", path.c_str());
                    }
                    return false;
                }
            }
        return true;
    };
    REQUIRE(verify(1, {255, 0, 0, 255}));
    normalized = {SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW, 20, 1, {0, 1, 1, 0}};
    REQUIRE(execute(normalized));
    REQUIRE(verify(1, {0, 255, 255, 0}));
    REQUIRE(verify(2, {13, 91, 255, 37}));
    REQUIRE(!dev->backend->validationErrors() && !dev->backend->validationWarnings());
    puts("DX normalized and integer targets, repeated clear and isolation: PASS");
}
