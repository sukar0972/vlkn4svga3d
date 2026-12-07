#include "svga3_dx.h"

#include <cmath>
#include <cstring>

VkBlendFactor svga3_blend_factor_to_vk(SVGA3dBlendOp);
VkBlendOp svga3_blend_eq_to_vk(SVGA3dBlendEquation);

namespace svga3_vlkn {
namespace {

struct RasterizerWire {
    uint32_t id;
    uint8_t fill, cull, counterClockwise, provokingLast;
    int32_t depthBias;
    float biasClamp, slopeBias;
    uint8_t depthClip, scissor, multisample, smoothLine;
    float lineWidth;
    uint8_t lineStipple, stippleFactor;
    uint16_t stipplePattern;
    uint32_t forceSamples;
};
static_assert(sizeof(RasterizerWire) == 36);

struct BlendTargetWire {
    uint8_t enabled, src, dst, op, srcAlpha, dstAlpha, opAlpha, writeMask, logicEnabled, logicOp;
    uint16_t pad;
};
static_assert(sizeof(BlendTargetWire) == 12);

struct BlendWire {
    uint32_t id;
    uint8_t alphaToCoverage, independent;
    uint16_t pad;
    BlendTargetWire targets[8];
};
static_assert(sizeof(BlendWire) == 104);

template <typename T>
Svga3VlknStatus defineState(std::unordered_map<uint32_t, T> &states, uint32_t id, const T &state)
{
    if (id == SVGA3D_INVALID_ID) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (states.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
    if (states.size() >= 256) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    states.emplace(id, state);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus defineRasterizer(DxContext &context, const uint8_t *payload, size_t size, bool v2)
{
    RasterizerWire wire{};
    if (size != (v2 ? sizeof(wire) : sizeof(wire) - sizeof(wire.forceSamples)))
        return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&wire, payload, size);
    if (wire.fill < 1 || wire.fill > 3 || wire.cull < 1 || wire.cull > 3 ||
        wire.counterClockwise > 1 || wire.depthClip > 1 || wire.scissor > 1 ||
        !std::isfinite(wire.biasClamp) || !std::isfinite(wire.slopeBias) ||
        !std::isfinite(wire.lineWidth) || wire.lineWidth < 0)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (wire.provokingLast || wire.forceSamples || wire.smoothLine || wire.lineStipple)
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;

    DxRasterizerState raster;
    auto &state = raster.state;
    state.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    state.depthClampEnable = !wire.depthClip;
    state.polygonMode = VkPolygonMode(3 - wire.fill);
    state.cullMode = wire.cull - 1;
    state.frontFace = wire.counterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    state.depthBiasEnable = wire.depthBias || wire.slopeBias;
    state.depthBiasConstantFactor = float(wire.depthBias);
    state.depthBiasClamp = wire.biasClamp;
    state.depthBiasSlopeFactor = wire.slopeBias;
    state.lineWidth = wire.lineWidth ? wire.lineWidth : 1.0f;
    raster.scissorEnabled = wire.scissor;
    return defineState(context.rasterizerStates, wire.id, raster);
}

Svga3VlknStatus defineBlend(DxContext &context, const uint8_t *payload, size_t size)
{
    BlendWire wire;
    if (size != sizeof(wire)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&wire, payload, size);
    if (wire.independent > 1 || wire.alphaToCoverage > 1) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    DxBlendState blend;
    blend.alphaToCoverage = wire.alphaToCoverage;
    for (size_t i = 0; i < blend.targets.size(); ++i) {
        const auto &src = wire.targets[wire.independent ? i : 0];
        auto &dst = blend.targets[i];
        if (src.enabled > 1 || src.writeMask > 15) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (src.logicEnabled) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        dst.colorWriteMask = src.writeMask;
        dst.blendEnable = src.enabled;
        if (!src.enabled) continue;
        constexpr uint8_t maxBlendFactor = 19;
        if (src.src > maxBlendFactor || src.dst > maxBlendFactor ||
            src.srcAlpha > maxBlendFactor || src.dstAlpha > maxBlendFactor)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        dst.srcColorBlendFactor = svga3_blend_factor_to_vk(SVGA3dBlendOp(src.src));
        dst.dstColorBlendFactor = svga3_blend_factor_to_vk(SVGA3dBlendOp(src.dst));
        dst.srcAlphaBlendFactor = svga3_blend_factor_to_vk(SVGA3dBlendOp(src.srcAlpha));
        dst.dstAlphaBlendFactor = svga3_blend_factor_to_vk(SVGA3dBlendOp(src.dstAlpha));
        if (dst.srcColorBlendFactor == VK_BLEND_FACTOR_MAX_ENUM || dst.dstColorBlendFactor == VK_BLEND_FACTOR_MAX_ENUM ||
            dst.srcAlphaBlendFactor == VK_BLEND_FACTOR_MAX_ENUM || dst.dstAlphaBlendFactor == VK_BLEND_FACTOR_MAX_ENUM ||
            !src.op || src.op > 5 || !src.opAlpha || src.opAlpha > 5)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        dst.colorBlendOp = svga3_blend_eq_to_vk(SVGA3dBlendEquation(src.op));
        dst.alphaBlendOp = svga3_blend_eq_to_vk(SVGA3dBlendEquation(src.opAlpha));
    }
    return defineState(context.blendStates, wire.id, blend);
}
}

Svga3VlknStatus svga3_dx_render_state(DxContext &context, uint32_t cmd,
                                     const uint8_t *payload, size_t size)
{
    uint32_t id;
    if (size < sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&id, payload, sizeof(id));
    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE:
    case SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE_V2:
        return defineRasterizer(context, payload, size, cmd == SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE_V2);
    case SVGA_3D_CMD_DX_DEFINE_BLEND_STATE:
        return defineBlend(context, payload, size);
    case SVGA_3D_CMD_DX_DESTROY_RASTERIZER_STATE:
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!context.rasterizerStates.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (context.rasterizerState == id) context.rasterizerState = SVGA3D_INVALID_ID;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_DESTROY_BLEND_STATE:
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (!context.blendStates.erase(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (context.blendState == id) context.blendState = SVGA3D_INVALID_ID;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_SET_RASTERIZER_STATE:
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (id != SVGA3D_INVALID_ID && !context.rasterizerStates.count(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        context.rasterizerState = id;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_SET_BLEND_STATE: {
        if (size != 24) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        if (id != SVGA3D_INVALID_ID && !context.blendStates.count(id)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        std::array<float, 4> factor;
        memcpy(factor.data(), payload + sizeof(id), sizeof(factor));
        for (float component : factor) {
            if (!std::isfinite(component)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        context.blendState = id;
        context.blendFactor = factor;
        memcpy(&context.sampleMask, payload + sizeof(id) + sizeof(factor), sizeof(uint32_t));
        return SVGA3_VLKN_SUCCESS;
    }
    default:
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}
}
