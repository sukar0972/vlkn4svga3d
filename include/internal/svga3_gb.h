/* Guest-backed object protocol (MOBs, GB surfaces/contexts/shaders, queries,
 * screen targets). IDs and layouts follow VMware's svga3d_cmd.h and
 * svga3d_types.h (dual GPL-2.0 OR MIT), as shipped in Linux
 * drivers/gpu/drm/vmwgfx/device_include. Only what this renderer handles is
 * declared here.
 */
#ifndef SVGA3_GB_H
#define SVGA3_GB_H
#include "svga3_vlkn.h"
#include <cstdint>
#include <cstddef>

#define SVGA_3D_CMD_SET_OTABLE_BASE          1091
#define SVGA_3D_CMD_DEFINE_GB_MOB            1093
#define SVGA_3D_CMD_DESTROY_GB_MOB           1094
#define SVGA_3D_CMD_DEFINE_GB_SURFACE        1097
#define SVGA_3D_CMD_DESTROY_GB_SURFACE       1098
#define SVGA_3D_CMD_BIND_GB_SURFACE          1099
#define SVGA_3D_CMD_COND_BIND_GB_SURFACE     1100
#define SVGA_3D_CMD_UPDATE_GB_IMAGE          1101
#define SVGA_3D_CMD_UPDATE_GB_SURFACE        1102
#define SVGA_3D_CMD_READBACK_GB_IMAGE        1103
#define SVGA_3D_CMD_READBACK_GB_SURFACE      1104
#define SVGA_3D_CMD_INVALIDATE_GB_IMAGE      1105
#define SVGA_3D_CMD_INVALIDATE_GB_SURFACE    1106
#define SVGA_3D_CMD_DEFINE_GB_CONTEXT        1107
#define SVGA_3D_CMD_DESTROY_GB_CONTEXT       1108
#define SVGA_3D_CMD_BIND_GB_CONTEXT          1109
#define SVGA_3D_CMD_READBACK_GB_CONTEXT      1110
#define SVGA_3D_CMD_INVALIDATE_GB_CONTEXT    1111
#define SVGA_3D_CMD_DEFINE_GB_SHADER         1112
#define SVGA_3D_CMD_DESTROY_GB_SHADER        1113
#define SVGA_3D_CMD_BIND_GB_SHADER           1114
#define SVGA_3D_CMD_SET_OTABLE_BASE64        1115
#define SVGA_3D_CMD_BEGIN_GB_QUERY           1116
#define SVGA_3D_CMD_END_GB_QUERY             1117
#define SVGA_3D_CMD_WAIT_FOR_GB_QUERY        1118
#define SVGA_3D_CMD_NOP                      1119
#define SVGA_3D_CMD_DEFINE_GB_SCREENTARGET   1124
#define SVGA_3D_CMD_DESTROY_GB_SCREENTARGET  1125
#define SVGA_3D_CMD_BIND_GB_SCREENTARGET     1126
#define SVGA_3D_CMD_UPDATE_GB_SCREENTARGET   1127
#define SVGA_3D_CMD_READBACK_GB_IMAGE_PARTIAL   1128
#define SVGA_3D_CMD_INVALIDATE_GB_IMAGE_PARTIAL 1129
#define SVGA_3D_CMD_SET_GB_SHADERCONSTS_INLINE  1130
#define SVGA_3D_CMD_DEFINE_GB_SURFACE_V2     1134
#define SVGA_3D_CMD_DEFINE_GB_MOB64          1135
#define SVGA_3D_CMD_NOP_ERROR                1137
#define SVGA_3D_CMD_GROW_OTABLE              1236
#define SVGA_3D_CMD_DEFINE_GB_SURFACE_V3     1239
#define SVGA_3D_CMD_DEFINE_GB_SURFACE_V4     1267

/* SVGAMobFormat */
#define SVGA3D_MOBFMT_PT_0     0u
#define SVGA3D_MOBFMT_PT_1     1u
#define SVGA3D_MOBFMT_PT_2     2u
#define SVGA3D_MOBFMT_RANGE    3u
#define SVGA3D_MOBFMT_PT64_0   4u
#define SVGA3D_MOBFMT_PT64_1   5u
#define SVGA3D_MOBFMT_PT64_2   6u
#define SVGA3D_MOBFMT_EMPTY    7u

#define SVGA3D_MOBID_INVALID   0xFFFFFFFFu

#pragma pack(push, 4)
struct Svga3GbDefineMob     { uint32_t mobid, ptDepth, base, sizeInBytes; };
struct Svga3GbDefineMob64   { uint32_t mobid, ptDepth; uint64_t base; uint32_t sizeInBytes; };
struct Svga3GbMobId         { uint32_t mobid; };
struct Svga3GbSize          { uint32_t width, height, depth; };
struct Svga3GbDefineSurface {
    uint32_t sid, surfaceFlags, format, numMipLevels, multisampleCount, autogenFilter;
    Svga3GbSize size;
};
struct Svga3GbDefineSurfaceV2 {
    uint32_t sid, surfaceFlags, format, numMipLevels, multisampleCount, autogenFilter;
    Svga3GbSize size;
    uint32_t arraySize, pad;
};
/* v3 and v4 widen surfaceFlags to 64 bits and add MS pattern/quality. */
struct Svga3GbDefineSurfaceV3 {
    uint32_t sid; uint64_t surfaceFlags; uint32_t format, numMipLevels, multisampleCount;
    uint32_t multisamplePattern, qualityLevel, autogenFilter;
    Svga3GbSize size;
    uint32_t arraySize;
};
struct Svga3GbSid           { uint32_t sid; };
struct Svga3GbCondBindSurface { uint32_t sid, testMobid, mobid, flags; };
#define SVGA3D_COND_BIND_GB_SURFACE_FLAG_READBACK (1u << 0)
#define SVGA3D_COND_BIND_GB_SURFACE_FLAG_UPDATE   (1u << 1)
struct Svga3GbBindSurface   { uint32_t sid, mobid; };
struct Svga3GbImage         { uint32_t sid, face, mipmap; };
struct Svga3GbBox           { uint32_t x, y, z, w, h, d; };
struct Svga3GbImageBox      { Svga3GbImage image; Svga3GbBox box; };
struct Svga3GbImageBoxInvert{ Svga3GbImage image; Svga3GbBox box; uint32_t invertBox; };
struct Svga3GbCid           { uint32_t cid; };
struct Svga3GbBindContext   { uint32_t cid, mobid, validContents; };
struct Svga3GbDefineShader  { uint32_t shid, type, sizeInBytes; };
struct Svga3GbBindShader    { uint32_t shid, mobid, offsetInBytes; };
struct Svga3GbShid          { uint32_t shid; };
struct Svga3GbShaderConsts  { uint32_t cid, regStart, shaderType, constType; };
struct Svga3GbBeginQuery    { uint32_t cid, type; };
struct Svga3GbQueryResultAt { uint32_t cid, type, mobid, offset; };
struct Svga3GbDefineScreenTarget { uint32_t stid, width, height; int32_t xRoot, yRoot; uint32_t flags, dpi; };
struct Svga3GbStid          { uint32_t stid; };
struct Svga3GbBindScreenTarget   { uint32_t stid; Svga3GbImage image; };
struct Svga3GbUpdateScreenTarget { uint32_t stid; int32_t x, y; uint32_t w, h; };
#pragma pack(pop)

static_assert(sizeof(Svga3GbDefineMob64) == 20, "DefineGBMob64 is packed to 4 bytes");
static_assert(sizeof(Svga3GbDefineSurfaceV2) == 44, "DefineGBSurface_v2 layout");
static_assert(sizeof(Svga3GbDefineSurfaceV3) == 52, "DefineGBSurface_v3 layout");

namespace svga3_vlkn {
/* Returns SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND for commands it does not own. */
Svga3VlknStatus svga3_gb_dispatch(::Svga3VlknDevice *dev, uint32_t cmd,
                                const uint8_t *payload, size_t payloadSize,
                                size_t *bytesRead, bool commandBuffer = false);
/* Defines a guest-backed shader in a context before SET_SHADER uses it. */
Svga3VlknStatus svga3_gb_prepare_shader(::Svga3VlknDevice *dev, uint32_t cid,
                                      uint32_t type, uint32_t shid);
bool svga3_gb_is_command(uint32_t cmd);
/* Drop GB metadata and screen-target bindings for a surface ID that is being
 * destroyed or redefined by any path. */
Svga3VlknStatus svga3_gb_detach_scanout(::Svga3VlknDevice *dev);
void svga3_gb_forget_surface(::Svga3VlknDevice *dev, uint32_t sid);
/* Binding a render target adopts its MOB's contents, but guests nearly always
 * clear or copy over them next. So the upload waits for the next command that
 * could observe it. It never waits past a fence, any other access to a
 * surface, or a change to the MOB: until the fence the guest may not touch the
 * pages, so the upload still reads what was there at the bind.
 *
 * processFifoPacket finishes every pending upload unless the command is one
 * for which svga3_gb_allows_pending_uploads is true. Those either do not
 * depend on surface contents or finish the surfaces they name themselves. */
bool svga3_gb_allows_pending_uploads(uint32_t cmd);
Svga3VlknStatus svga3_gb_finish_uploads(::Svga3VlknDevice *dev);
Svga3VlknStatus svga3_gb_finish_upload(::Svga3VlknDevice *dev, uint32_t sid);
bool svga3_gb_upload_pending(const ::Svga3VlknDevice *dev, uint32_t sid);
/* A recorded command has overwritten this area of the surface: upload only
 * what lies outside it. */
Svga3VlknStatus svga3_gb_finish_upload_outside(::Svga3VlknDevice *dev, uint32_t sid,
                                             uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Drop per-context shader bookkeeping when a context is destroyed. */
void svga3_gb_forget_context(::Svga3VlknDevice *dev, uint32_t cid);
}
#endif
