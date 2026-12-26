#include "svga3_device.h"
#include "svga3_dx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
    if (id >= maxDxTableIds) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    return states.emplace(id, state).second ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_ALREADY_EXISTS;
}

Svga3VlknStatus defineRasterizer(DxContext &context, const uint8_t *payload, size_t size, bool v2)
{
    RasterizerWire wire{};
    if (size != (v2 ? sizeof(wire) : sizeof(wire) - sizeof(wire.forceSamples)))
        return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&wire, payload, size);
    if (wire.fill < 1 || wire.fill > 3 || wire.cull < 1 || wire.cull > 3 ||
        wire.counterClockwise > 1 || wire.provokingLast > 1 || wire.depthClip > 1 || wire.scissor > 1 ||
        !std::isfinite(wire.biasClamp) || !std::isfinite(wire.slopeBias) ||
        !std::isfinite(wire.lineWidth) || wire.lineWidth < 0)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (wire.forceSamples || wire.smoothLine || wire.lineStipple)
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
    raster.provokingVertexLast = wire.provokingLast;
    static const bool traceShader = [] {
        const char *mode = std::getenv("SVGA3_VLKN_TRACE_FIFO");
        return mode && std::strcmp(mode, "dxbc") == 0;
    }();
    if (traceShader)
        std::fprintf(stderr, "[DX rasterizer] id=%u ccw=%u cull=%u fill=%u\n",
                     wire.id, wire.counterClockwise, wire.cull, wire.fill);
    return defineState(context.rasterizerStates, wire.id, raster);
}

Svga3VlknStatus defineSampler(const VlknBackend &backend, DxContext &context, const uint8_t *payload, size_t size)
{
    struct Wire {
        uint32_t id, filter;
        uint8_t u, v, w, pad;
        float lodBias;
        uint8_t anisotropy, comparison;
        uint16_t pad1;
        std::array<float, 4> border;
        float minLod, maxLod;
    } wire;
    static_assert(sizeof(Wire) == 44);
    if (size != sizeof(wire)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&wire, payload, size);
    constexpr uint32_t mipLinear = 1, magLinear = 4, minLinear = 16, aniso = 64, compare = 128;
    if ((wire.filter & ~(mipLinear | magLinear | minLinear | aniso | compare)) ||
        !std::isfinite(wire.lodBias) || !std::isfinite(wire.minLod) ||
        !std::isfinite(wire.maxLod) || wire.minLod > wire.maxLod)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if ((wire.filter & compare) && (wire.comparison < 1 || wire.comparison > 8))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const std::array address = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
        backend.mirrorOnceAddressMode()};
    const auto valid = [&](uint8_t mode) { return mode >= 1 && mode <= address.size(); };
    if (!valid(wire.u) || !valid(wire.v) || !valid(wire.w))
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;

    VkSamplerCreateInfo sampler{};
    sampler.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler.magFilter = wire.filter & magLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sampler.minFilter = wire.filter & minLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sampler.mipmapMode = wire.filter & mipLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = address[wire.u - 1];
    sampler.addressModeV = address[wire.v - 1];
    sampler.addressModeW = address[wire.w - 1];
    sampler.mipLodBias = wire.lodBias;
    sampler.anisotropyEnable = (wire.filter & aniso) != 0;
    sampler.maxAnisotropy = wire.anisotropy;
    sampler.compareEnable = (wire.filter & compare) != 0;
    sampler.compareOp = sampler.compareEnable ? VkCompareOp(wire.comparison - 1) : VK_COMPARE_OP_ALWAYS;
    sampler.minLod = wire.minLod;
    sampler.maxLod = wire.maxLod;
    if (wire.u == 4 || wire.v == 4 || wire.w == 4) {
        if (wire.border == std::array<float, 4>{0, 0, 0, 0})
            sampler.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (wire.border == std::array<float, 4>{0, 0, 0, 1})
            sampler.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (wire.border == std::array<float, 4>{1, 1, 1, 1})
            sampler.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (backend.customBorderColors()) {
            // Integer textures pass raw integers here, which need not be finite floats.
            sampler.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        } else {
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        }
    }
    if (wire.id >= maxDxTableIds) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    DxSampler state{sampler, wire.border};
    memcpy(state.cotableEntry.data(), payload + sizeof(wire.id), state.cotableEntry.size());
    return context.samplers.emplace(wire.id, std::move(state)).second ?
        SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_ALREADY_EXISTS;
}

static VkBlendFactor dxBlendFactor(uint8_t factor)
{
    switch (factor) {
    case SVGA3D_BLENDOP_SRC1COLOR: return VK_BLEND_FACTOR_SRC1_COLOR;
    case SVGA3D_BLENDOP_INVSRC1COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case SVGA3D_BLENDOP_SRC1ALPHA: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case SVGA3D_BLENDOP_INVSRC1ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default: return svga3_blend_factor_to_vk(SVGA3dBlendOp(factor));
    }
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
        dst.srcColorBlendFactor = dxBlendFactor(src.src);
        dst.dstColorBlendFactor = dxBlendFactor(src.dst);
        dst.srcAlphaBlendFactor = dxBlendFactor(src.srcAlpha);
        dst.dstAlphaBlendFactor = dxBlendFactor(src.dstAlpha);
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

void svga3_dx_release_samplers(::Svga3VlknDevice *dev, DxContext &context)
{
    if (dev->backend) {
        for (const auto *sampler : context.residentSamplers)
            dev->backend->retireDxSampler(sampler->handle, sampler->serial);
    }
    context.residentSamplers.clear();
    context.samplers.clear();
}

Svga3VlknStatus svga3_dx_sampler_cotable_transfer(::Svga3VlknDevice *dev, DxContext &context,
                                                   uint32_t mob, uint32_t bytes, bool readback)
{
    using Entry = std::array<uint8_t, 64>;
    if (bytes % sizeof(Entry) || bytes / sizeof(Entry) > UINT16_MAX + 1u)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::vector<Entry> entries(bytes / sizeof(Entry));
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    if (readback) {
        for (const auto &[id, sampler] : context.samplers) {
            if (id >= entries.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            memcpy(entries[id].data(), sampler.cotableEntry.data(), sampler.cotableEntry.size());
        }
        return dev->guestMem->writeGuest(ptr, entries.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, entries.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    for (uint32_t id = 0; id < entries.size(); ++id) {
        constexpr size_t samplerBytes = std::tuple_size_v<decltype(DxSampler::cotableEntry)>;
        const auto &entry = entries[id];
        if (std::all_of(entry.begin(), entry.begin() + samplerBytes, [](uint8_t b) { return b == 0; }))
            continue;
        std::array<uint8_t, sizeof(id) + samplerBytes> payload{};
        memcpy(payload.data(), &id, sizeof(id));
        memcpy(payload.data() + sizeof(id), entry.data(), samplerBytes);
        const auto status = defineSampler(*dev->backend, restored, payload.data(), payload.size());
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    svga3_dx_release_samplers(dev, context);
    context.samplers.swap(restored.samplers);
    for (auto &stage : context.activeSamplers) {
        for (auto &id : stage) {
            if (!context.samplers.count(id)) id = SVGA3D_INVALID_ID;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_dx_render_state(::Svga3VlknDevice *dev, DxContext &context, uint32_t cmd,
                                     const uint8_t *payload, size_t size)
{
    uint32_t id;
    if (size < sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    memcpy(&id, payload, sizeof(id));
    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_SAMPLER:
        return defineSampler(*dev->backend, context, payload, size);
    case SVGA_3D_CMD_DX_DESTROY_SAMPLER: {
        if (size != sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        const auto sampler = context.samplers.find(id);
        if (sampler == context.samplers.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (dev->backend) dev->backend->retireDxSampler(sampler->second.handle, sampler->second.serial);
        auto &resident = context.residentSamplers;
        resident.erase(std::remove(resident.begin(), resident.end(), &sampler->second), resident.end());
        context.samplers.erase(sampler);
        for (auto &stage : context.activeSamplers) {
            for (auto &active : stage) {
                if (active == id) active = SVGA3D_INVALID_ID;
            }
        }
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_SET_SAMPLERS: {
        if (size < 8 || size % sizeof(id)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        uint32_t type;
        memcpy(&type, payload + sizeof(id), sizeof(id));
        if (!type || type > context.activeSamplers.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto &slots = context.activeSamplers[type - 1];
        const size_t count = size / sizeof(id) - 2;
        if (id >= slots.size() || count > slots.size() - id) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto next = slots;
        memcpy(next.data() + id, payload + 2 * sizeof(id), count * sizeof(id));
        for (size_t i = id; i < id + count; ++i) {
            if (next[i] != SVGA3D_INVALID_ID && !context.samplers.count(next[i]))
                return SVGA3_VLKN_ERROR_NOT_FOUND;
        }
        slots = next;
        return SVGA3_VLKN_SUCCESS;
    }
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
