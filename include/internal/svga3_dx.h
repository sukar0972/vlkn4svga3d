/* DX wire dispatch. No DX rendering or capabilities are advertised.
 * IDs follow VMware's svga3d_cmd.h; context payloads follow svga3d_dx.h:
 * https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vmwgfx/device_include
 * Context IDs have separate bookkeeping from legacy D3D9 contexts.
 * Resource views, shaders, drawing and presentation are unsupported.
 */
#ifndef SVGA3_DX_H
#define SVGA3_DX_H
#include "svga3_vlkn.h"
#include <array>
#define SVGA_3D_CMD_DX_BASE 1143
#define SVGA_3D_CMD_DX_DEFINE_CONTEXT 1143
#define SVGA_3D_CMD_DX_DESTROY_CONTEXT 1144
#define SVGA_3D_CMD_DX_BIND_CONTEXT 1145
#define SVGA_3D_CMD_DX_SET_TOPOLOGY 1160
#define SVGA_3D_CMD_DX_SET_VIEWPORTS 1174
#define SVGA_3D_CMD_DX_SET_SCISSOR_RECTS 1175
#define SVGA_3D_CMD_DX_PRED_COPY_REGION 1178
#define SVGA_3D_CMD_DX_BUFFER_COPY 1209
// Upper bound covers the current extended protocol, including later DX opcodes.
#define SVGA_3D_CMD_DX_MAX 1304
struct SVGA3dCmdDXDefineContext { uint32_t cid; };
struct SVGA3dCmdDXDestroyContext { uint32_t cid; };
struct SVGA3dCmdDXBindContext { uint32_t cid, mobid, validContents; };
struct SVGA3dCmdDXPredCopyRegion {
    uint32_t dstSid, dstSubresource, srcSid, srcSubresource;
    SVGA3dCopyBox box;
};
struct SVGA3dCmdDXBufferCopy { uint32_t dstSid, srcSid, dstOffset, srcOffset, width; };
namespace svga3_vlkn {
struct DxViewport {
    float x, y, width, height, minDepth, maxDepth;
};

struct DxScissorRect {
    int32_t left, top, right, bottom;
};

struct DxContext {
    uint32_t mobid = SVGA3D_INVALID_ID;
    uint32_t topology = SVGA3D_PRIMITIVE_INVALID;
    std::array<DxViewport, 16> viewports{};
    std::array<DxScissorRect, 16> scissors{};
    size_t viewportCount = 0;
    size_t scissorCount = 0;
};

static_assert(sizeof(DxViewport) == 24);
static_assert(sizeof(DxScissorRect) == 16);


Svga3VlknStatus svga3_dx_dispatch(::Svga3VlknDevice *dev, uint32_t cmd,
                                const uint8_t *payload, size_t payloadSize,
                                size_t *bytesRead, uint32_t dxContext = SVGA3D_INVALID_ID);
}
#endif
