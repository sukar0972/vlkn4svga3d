/* Real wire numbers, namespace isolation, malformed packets and reset. */
#include "svga3_device.h"
#include "svga3_dx.h"
#include "svga3_dx_shader.h"
#include <cstdio>
#include <cstring>
#include <vector>
static unsigned failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
static Svga3VlknStatus packet(Svga3VlknDevice *d, uint32_t cmd,
                             const void *data, uint32_t size) {
    std::vector<uint8_t> wire((8 + size + 3) & ~3u);
    memcpy(wire.data(), &cmd, 4);
    memcpy(wire.data() + 4, &size, 4);
    if (size) memcpy(wire.data() + 8, data, size);
    size_t consumed = 0;
    auto st = svga3_vlkn_fifo_execute(d, wire.data(), wire.size(), &consumed);
    CHECK(consumed == wire.size());
    return st;
}
int main() {
    // ps_4_0: dcl_output o0.xyzw; mov o0.xyzw, l(1, 0, 0, 1); ret.
    const uint32_t pixelShader[] = {
        0x40, 14, 0x03000065, 0x001020f2, 0,
        0x08000036, 0x001020f2, 0, 0x00004002, 0x3f800000, 0, 0, 0x3f800000,
        0x0100003e,
        0x08a92d12, 0, 1, 0, 0, 0, 15, 3, 0,
    };
    svga3_vlkn::DxShaderCode shader;
    const size_t shaderWords = sizeof(pixelShader) / sizeof(*pixelShader);
    CHECK(svga3_vlkn::compileDxShader(pixelShader, shaderWords, 2, shader) == SVGA3_VLKN_SUCCESS);
    CHECK(shader.stage == VK_SHADER_STAGE_FRAGMENT_BIT);
    CHECK(shader.outputMask == 1);
    // A depth-only pass still runs the shader, but has no color interface.
    const auto hasOutput = [](const std::vector<uint32_t> &words) {
        for (size_t i = 5; i < words.size();) {
            const size_t length = words[i] >> 16;
            if (!length || length > words.size() - i) return false;
            // SPIR-V OpVariable (59), StorageClass Output (3).
            if ((words[i] & 0xffff) == 59 && length >= 4 && words[i + 3] == 3) return true;
            i += length;
        }
        return false;
    };
    CHECK(hasOutput(shader.spirv));

    // A secondary blend source must map o1 to location 0, index 1.
    std::vector<uint32_t> secondary(pixelShader, pixelShader + shaderWords);
    secondary[4] = secondary[7] = secondary[18] = 1;
    svga3_vlkn::DxShaderVariant dual;
    dual.dualSourceBlend = true;
    svga3_vlkn::DxShaderCode secondaryCode;
    CHECK(svga3_vlkn::compileDxShader(secondary.data(), secondary.size(), 2, secondaryCode, dual)
          == SVGA3_VLKN_SUCCESS);
    uint32_t locationId = 0, indexId = 0;
    const auto &words = secondaryCode.spirv;
    for (size_t i = 5; i < words.size();) {
        const size_t length = words[i] >> 16;
        if (!length || length > words.size() - i) break;
        // OpDecorate (71), Location (30) and Index (32).
        if (length == 4 && (words[i] & 0xffff) == 71) {
            if (words[i + 2] == 30 && words[i + 3] == 0) locationId = words[i + 1];
            if (words[i + 2] == 32 && words[i + 3] == 1) indexId = words[i + 1];
        }
        i += length;
    }
    CHECK(locationId && locationId == indexId);
    svga3_vlkn::DxShaderVariant depthOnly;
    depthOnly.unboundPixelOutputs = 1;
    svga3_vlkn::DxShaderCode linked;
    CHECK(svga3_vlkn::compileDxShader(pixelShader, shaderWords, 2, linked, depthOnly) == SVGA3_VLKN_SUCCESS);
    CHECK(!linked.spirv.empty() && !hasOutput(linked.spirv));
    CHECK(!shader.spirv.empty() && shader.spirv.front() == 0x07230203);
    CHECK(svga3_vlkn::compileDxShader(pixelShader, shaderWords, 1, shader) == SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER);
    CHECK(svga3_vlkn::compileDxShader(pixelShader, shaderWords - 1, 2, shader) == SVGA3_VLKN_ERROR_SHADER_TRANSLATION);
    CHECK(shader.stage == VK_SHADER_STAGE_FRAGMENT_BIT);

    // mov o0.xyzw, x4096[0].xyzw, with no matching declaration.
    const uint32_t invalidTemp[] = {
        0x40, 12, 0x03000065, 0x001020f2, 0,
        0x06000036, 0x001020f2, 0, 0x00203e46, 4096, 0,
        0x0100003e,
    };
    CHECK(svga3_vlkn::compileDxShader(invalidTemp, std::size(invalidTemp), 2, shader) ==
          SVGA3_VLKN_ERROR_SHADER_TRANSLATION);

    Svga3VlknConfig cfg{};
    cfg.forceMockBackend = true;
    cfg.maxContexts = 2;
    auto *d = svga3_vlkn_device_create(&cfg);
    if (!d) return 1;
    uint32_t cid = 7;
    CHECK(svga3_vlkn_context_create(d, cid) == SVGA3_VLKN_SUCCESS);
    // Literal wire opcodes ensure the fixtures do not mirror invented constants.
    CHECK(packet(d, 1143, &cid, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.empty());
    struct {
        SVGA3dCmdDefineSurface command;
        SVGA3dSize mip;
    } surface{};
    surface.command.sid = 1;
    surface.command.format = SVGA3D_R32G32B32A32_FLOAT;
    surface.command.face[0].numMipLevels = 1;
    surface.mip = {4, 4, 1};
    CHECK(packet(d, SVGA_3D_CMD_SURFACE_DEFINE, &surface, sizeof(surface)) ==
          SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT);
    CHECK(svga3_vlkn_device_set_guest_backed(d, true) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, SVGA_3D_CMD_SURFACE_DEFINE, &surface, sizeof(surface)) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1143, &cid, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.count(cid) == 1);
    CHECK(d->contextMgr->getContext(cid) != nullptr);
    CHECK(packet(d, 1143, &cid, 4) == SVGA3_VLKN_ERROR_ALREADY_EXISTS);
    uint32_t second = 8, third = 9;
    CHECK(packet(d, 1143, &second, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1143, &third, 4) == SVGA3_VLKN_ERROR_OUT_OF_MEMORY);
    uint32_t bind[] = {cid, 3, 0};
    CHECK(packet(d, 1145, bind, 8) == SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER);
    CHECK(packet(d, 1145, bind, sizeof(bind)) == SVGA3_VLKN_ERROR_NOT_FOUND);
    const uint32_t mob[] = {3, 7, 0, 0};
    CHECK(packet(d, 1093, mob, sizeof(mob)) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1145, bind, sizeof(bind)) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(cid).mobid == 3);
    const uint32_t restore[] = {second, 3, 1};
    size_t read = 123;
    CHECK(svga3_vlkn::svga3_dx_dispatch(d, 1145, (const uint8_t*)restore,
                                       sizeof(restore), &read) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
    CHECK(read == 0);
    CHECK(d->dxContexts.at(second).mobid == SVGA3D_INVALID_ID);
    bind[1] = SVGA3D_INVALID_ID;
    CHECK(packet(d, 1145, bind, sizeof(bind)) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(cid).mobid == SVGA3D_INVALID_ID);
    bind[1] = 3;
    CHECK(packet(d, 1145, bind, sizeof(bind)) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1094, &mob[0], 4) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(cid).mobid == SVGA3D_INVALID_ID);
    uint32_t batch[] = {1160, 4, 5, 1160, 4, 99, 1160, 4, 3};
    size_t offset = 0;
    CHECK(svga3_vlkn_command_buffer_execute(d, cid, batch, sizeof(batch), &offset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(offset == 12);
    CHECK(d->dxContexts.at(cid).topology == 5);
    CHECK(d->dxContexts.at(second).topology == 0);
    CHECK(svga3_vlkn_command_buffer_execute(d, second, batch + 6, 12, &offset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(offset == 12);
    CHECK(d->dxContexts.at(second).topology == 3);
    CHECK(svga3_vlkn_command_buffer_execute(d, third, batch, sizeof(batch), &offset) ==
          SVGA3_VLKN_ERROR_NOT_FOUND);
    CHECK(offset == 0);
    const svga3_vlkn::DxViewport viewports[] = {
        {-2, 3, 640, 480, 1, 0}, {0, 0, 64, 64, 0, 1},
    };
    uint32_t viewportPacket[3 + sizeof(viewports) / 4] = {1174, 4 + sizeof(viewports), 0};
    memcpy(viewportPacket + 3, viewports, sizeof(viewports));
    CHECK(svga3_vlkn_command_buffer_execute(d, cid, viewportPacket, sizeof(viewportPacket), &offset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(cid).viewportCount == 2);
    CHECK(d->dxContexts.at(cid).viewports[0].minDepth == 1);
    CHECK(d->dxContexts.at(cid).viewports[1].width == 64);
    CHECK(d->dxContexts.at(second).viewportCount == 0);
    viewportPacket[3 + 6 + 2] = 0x7fc00000; // NaN width in the second viewport
    CHECK(svga3_vlkn_command_buffer_execute(d, cid, viewportPacket, sizeof(viewportPacket), &offset) ==
          SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(offset == 0);
    CHECK(d->dxContexts.at(cid).viewports[1].width == 64);

    uint32_t scissorPacket[] = {1175, 20, 0, 0, 1, 80, 60};
    CHECK(svga3_vlkn_command_buffer_execute(d, second, scissorPacket, sizeof(scissorPacket), &offset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(second).scissorCount == 1);
    CHECK(d->dxContexts.at(second).scissors[0].right == 80);
    const uint32_t scissorEmpty[] = {1175, 4, 0};
    CHECK(svga3_vlkn_command_buffer_execute(d, second, scissorEmpty, sizeof(scissorEmpty), &offset) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.at(second).scissorCount == 0);
    CHECK(packet(d, 1144, &cid, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(d->contextMgr->getContext(cid) != nullptr);
    CHECK(packet(d, 1144, &cid, 4) == SVGA3_VLKN_ERROR_NOT_FOUND);
    CHECK(packet(d, 1143, &cid, 3) == SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER);
    const uint32_t extra[] = {7, 0};
    CHECK(packet(d, 1143, extra, 8) == SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER);
    CHECK(packet(d, 1143, nullptr, 0) == SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER);
    uint32_t invalid = SVGA3D_INVALID_ID;
    CHECK(packet(d, 1143, &invalid, 4) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    // Unimplemented opcodes reject.
    for (auto cmd : {1180u, 1291u}) {
        CHECK(svga3_vlkn::processFifoPacket(d, cmd, (const uint8_t*)extra,
                                           sizeof(extra), &read) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
        CHECK(d->contextMgr->getContext(cid) != nullptr);
    }
    CHECK(svga3_vlkn::svga3_dx_dispatch(d, 1500, (const uint8_t*)extra,
                                       sizeof(extra), &read) == SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND);
    CHECK(packet(d, 1500, extra, 8) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.count(cid) == 0);
    // FIFO skips unsupported packets but must preserve framing for the next command.
    CHECK(packet(d, 1180, extra, 8) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1143, &cid, 4) == SVGA3_VLKN_SUCCESS);
    // Unaligned payload is valid wire data; dispatch must copy rather than dereference.
    uint8_t unaligned[5]; memcpy(unaligned + 1, &cid, 4);
    CHECK(svga3_vlkn::svga3_dx_dispatch(d, 1144, unaligned + 1, 4, &read) == SVGA3_VLKN_SUCCESS);
    CHECK(read == 4);
    CHECK(svga3_vlkn_device_reset(d) == SVGA3_VLKN_SUCCESS);
    CHECK(d->dxContexts.empty());
    CHECK(packet(d, 1143, &second, 4) == SVGA3_VLKN_SUCCESS);
    CHECK(packet(d, 1144, &second, 4) == SVGA3_VLKN_SUCCESS);
    svga3_vlkn_device_destroy(d);
    printf("DX wire lifecycle and isolation: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
