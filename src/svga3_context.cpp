/*
 * SVGA3=VLKN - SVGA3D Context & Vulkan Pipeline State Tracker Implementation
 */

#include "svga3_context.h"
#include "svga3_semantics.h"
#include "svga3_shader_translator.h"
#include "svga3_spirv_builder.h"
#include "../data/svga3d_reference.h"
#include <cstring>
#include <cmath>
#include <algorithm>
#include <iostream>
#include <cstdlib>
#include <cstdio>
#include <type_traits>

extern "C" void log_msg(const char *fmt, ...);

namespace {
static VkClearColorValue attachmentClearColor(uint32_t packed, SVGA3dSurfaceFormat format) {
    VkClearColorValue value{};
    value.float32[0] = float((packed >> 16) & 255) / 255;
    value.float32[1] = float((packed >> 8) & 255) / 255;
    value.float32[2] = float(packed & 255) / 255;
    value.float32[3] = float(packed >> 24) / 255;
    if (format == SVGA3D_ALPHA8) value.float32[0] = value.float32[3];
    // LUMINANCE8_ALPHA8 is backed by R8G8: native G holds logical alpha.
    if (format == SVGA3D_LUMINANCE8_ALPHA8) value.float32[1] = value.float32[3];
    return value;
}

// SVGA supplies a normalized depth offset; Vulkan multiplies the constant
// factor by the attachment's least representable depth increment. Floating
// depth has a primitive-dependent increment and cannot use this conversion.
static float normalizedDepthBiasFactor(float bias, VkFormat format) {
    switch (format) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_D16_UNORM_S8_UINT:
            return bias * 65536.0f;
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D24_UNORM_S8_UINT:
            return bias * 16777216.0f;
        default:
            return 0.0f;
    }
}

template <typename Handle>
static uint64_t descriptorHandleKey(Handle handle) {
    if constexpr (std::is_pointer<Handle>::value) {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
    } else {
        return static_cast<uint64_t>(handle);
    }
}
}

/* Extern "C" conversion functions from svga3_vlkn.h */
extern "C" {

VkFormat svga3_format_to_vk(SVGA3dSurfaceFormat svgaFormat) {
    switch (svgaFormat) {
    case SVGA3D_BC1_TYPELESS:
    case SVGA3D_BC1_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case SVGA3D_BC1_UNORM_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case SVGA3D_BC2_TYPELESS:
    case SVGA3D_BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
    case SVGA3D_BC2_UNORM_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
    case SVGA3D_BC3_TYPELESS:
    case SVGA3D_BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
    case SVGA3D_BC3_UNORM_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
    case SVGA3D_BC4_TYPELESS:
    case SVGA3D_DX_BC4_UNORM: return VK_FORMAT_BC4_UNORM_BLOCK;
    case SVGA3D_BC4_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
    case SVGA3D_BC5_TYPELESS:
    case SVGA3D_DX_BC5_UNORM: return VK_FORMAT_BC5_UNORM_BLOCK;
    case SVGA3D_BC5_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
    case SVGA3D_B5G6R5_UNORM: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case SVGA3D_B5G5R5A1_UNORM: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case SVGA3D_D32_FLOAT_S8X24_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case SVGA3D_D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
    case SVGA3D_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
    case SVGA3D_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
    case SVGA3D_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case SVGA3D_R16_UNORM: return VK_FORMAT_R16_UNORM;
    case SVGA3D_R16_SNORM: return VK_FORMAT_R16_SNORM;
    case SVGA3D_R8_SNORM: return VK_FORMAT_R8_SNORM;
    case SVGA3D_R9G9B9E5_SHAREDEXP: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case SVGA3D_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case SVGA3D_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
    case SVGA3D_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case SVGA3D_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
    case SVGA3D_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
    case SVGA3D_R8G8_SNORM: return VK_FORMAT_R8G8_SNORM;
    case SVGA3D_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
    case SVGA3D_D16_UNORM: return VK_FORMAT_D16_UNORM;
    case SVGA3D_R16G16_UNORM: return VK_FORMAT_R16G16_UNORM;
    case SVGA3D_R8G8B8A8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case SVGA3D_R24G8_TYPELESS:
    case SVGA3D_D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
    case SVGA3D_R10G10B10A2_UINT: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case SVGA3D_R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
    case SVGA3D_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
    case SVGA3D_R32G32B32_UINT: return VK_FORMAT_R32G32B32_UINT;
    case SVGA3D_R32G32B32_SINT: return VK_FORMAT_R32G32B32_SINT;
    case SVGA3D_R16G16B16A16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case SVGA3D_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case SVGA3D_R32G32_UINT: return VK_FORMAT_R32G32_UINT;
    case SVGA3D_R32G32_SINT: return VK_FORMAT_R32G32_SINT;
    case SVGA3D_R8G8B8A8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case SVGA3D_R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case SVGA3D_R16G16_UINT: return VK_FORMAT_R16G16_UINT;
    case SVGA3D_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
    case SVGA3D_R32_UINT: return VK_FORMAT_R32_UINT;
    case SVGA3D_R32_SINT: return VK_FORMAT_R32_SINT;
    case SVGA3D_R8G8_UINT: return VK_FORMAT_R8G8_UINT;
    case SVGA3D_R8G8_SINT: return VK_FORMAT_R8G8_SINT;
    case SVGA3D_R16_UINT: return VK_FORMAT_R16_UINT;
    case SVGA3D_R16_SINT: return VK_FORMAT_R16_SINT;
    case SVGA3D_R8_UINT: return VK_FORMAT_R8_UINT;
    case SVGA3D_R8_SINT: return VK_FORMAT_R8_SINT;
    case SVGA3D_R11G11B10_FLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case SVGA3D_A8_UNORM:
    case SVGA3D_R8_UNORM: return VK_FORMAT_R8_UNORM;
    case SVGA3D_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
    case SVGA3D_R8G8B8A8_TYPELESS: return VK_FORMAT_R8G8B8A8_UNORM;
    case SVGA3D_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case SVGA3D_B8G8R8A8_UNORM_SRGB:
    case SVGA3D_B8G8R8X8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case SVGA3D_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case SVGA3D_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case SVGA3D_B8G8R8A8_TYPELESS:
    case SVGA3D_B8G8R8X8_TYPELESS:
    case SVGA3D_B8G8R8A8_UNORM:
    case SVGA3D_B8G8R8X8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    default: return (VkFormat)svga3d_to_vk_format((uint32_t)svgaFormat);
    }
}

VkPrimitiveTopology svga3_primitive_to_vk(SVGA3dPrimitiveType svgaTopology) {
    return (VkPrimitiveTopology)svga3d_to_vk_primitive_topology((uint32_t)svgaTopology);
}

VkCompareOp svga3_cmp_func_to_vk(SVGA3dCmpFunc cmp) {
    switch (cmp) {
        case SVGA3D_CMP_NEVER:        return VK_COMPARE_OP_NEVER;
        case SVGA3D_CMP_LESS:         return VK_COMPARE_OP_LESS;
        case SVGA3D_CMP_EQUAL:        return VK_COMPARE_OP_EQUAL;
        case SVGA3D_CMP_LESSEQUAL:    return VK_COMPARE_OP_LESS_OR_EQUAL;
        case SVGA3D_CMP_GREATER:      return VK_COMPARE_OP_GREATER;
        case SVGA3D_CMP_NOTEQUAL:     return VK_COMPARE_OP_NOT_EQUAL;
        case SVGA3D_CMP_GREATEREQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case SVGA3D_CMP_ALWAYS:       return VK_COMPARE_OP_ALWAYS;
        default:                      return VK_COMPARE_OP_ALWAYS;
    }
}

VkBlendOp svga3_blend_eq_to_vk(SVGA3dBlendEquation eq) {
    switch (eq) {
        case SVGA3D_BLENDEQ_ADD:         return VK_BLEND_OP_ADD;
        case SVGA3D_BLENDEQ_SUBTRACT:    return VK_BLEND_OP_SUBTRACT;
        case SVGA3D_BLENDEQ_REVSUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case SVGA3D_BLENDEQ_MINIMUM:     return VK_BLEND_OP_MIN;
        case SVGA3D_BLENDEQ_MAXIMUM:     return VK_BLEND_OP_MAX;
        default:                         return VK_BLEND_OP_ADD;
    }
}

VkBlendFactor svga3_blend_factor_to_vk(SVGA3dBlendOp factor) {
    switch (factor) {
        case SVGA3D_BLENDOP_ZERO:            return VK_BLEND_FACTOR_ZERO;
        case SVGA3D_BLENDOP_ONE:             return VK_BLEND_FACTOR_ONE;
        case SVGA3D_BLENDOP_SRCCOLOR:        return VK_BLEND_FACTOR_SRC_COLOR;
        case SVGA3D_BLENDOP_INVSRCCOLOR:     return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case SVGA3D_BLENDOP_SRCALPHA:        return VK_BLEND_FACTOR_SRC_ALPHA;
        case SVGA3D_BLENDOP_INVSRCALPHA:     return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case SVGA3D_BLENDOP_DESTALPHA:       return VK_BLEND_FACTOR_DST_ALPHA;
        case SVGA3D_BLENDOP_INVDESTALPHA:    return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case SVGA3D_BLENDOP_DESTCOLOR:       return VK_BLEND_FACTOR_DST_COLOR;
        case SVGA3D_BLENDOP_INVDESTCOLOR:    return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case SVGA3D_BLENDOP_SRCALPHASAT:     return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case SVGA3D_BLENDOP_BLENDFACTOR:     return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case SVGA3D_BLENDOP_INVBLENDFACTOR:  return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case SVGA3D_BLENDOP_BLENDFACTORALPHA: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case SVGA3D_BLENDOP_INVBLENDFACTORALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default:                             return VK_BLEND_FACTOR_MAX_ENUM;
    }
}

VkStencilOp svga3_stencil_op_to_vk(SVGA3dStencilOp op) {
    switch (op) {
        case SVGA3D_STENCILOP_KEEP:    return VK_STENCIL_OP_KEEP;
        case SVGA3D_STENCILOP_ZERO:    return VK_STENCIL_OP_ZERO;
        case SVGA3D_STENCILOP_REPLACE: return VK_STENCIL_OP_REPLACE;
        case SVGA3D_STENCILOP_INCRSAT: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case SVGA3D_STENCILOP_DECRSAT: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case SVGA3D_STENCILOP_INVERT:  return VK_STENCIL_OP_INVERT;
        case SVGA3D_STENCILOP_INCR:    return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case SVGA3D_STENCILOP_DECR:    return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default:                       return VK_STENCIL_OP_KEEP;
    }
}

VkSamplerAddressMode svga3_texture_address_to_vk(SVGA3dTextureAddress addr) {
    switch (addr) {
        case SVGA3D_TEX_ADDRESS_WRAP:       return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case SVGA3D_TEX_ADDRESS_MIRROR:     return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case SVGA3D_TEX_ADDRESS_CLAMP:      return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case SVGA3D_TEX_ADDRESS_BORDER:     return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        /* Samplers use mirrorOnceAddressMode() where the device supports it. */
        case SVGA3D_TEX_ADDRESS_MIRRORONCE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case SVGA3D_TEX_ADDRESS_EDGE:       return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        default:                            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

} // extern "C"

namespace svga3_vlkn {

static VkFormat svga3_decl_type_to_vk(SVGA3dDeclType type) {
    switch (type) {
        case SVGA3D_DECLTYPE_FLOAT1:    return VK_FORMAT_R32_SFLOAT;
        case SVGA3D_DECLTYPE_FLOAT2:    return VK_FORMAT_R32G32_SFLOAT;
        case SVGA3D_DECLTYPE_FLOAT3:    return VK_FORMAT_R32G32B32_SFLOAT;
        case SVGA3D_DECLTYPE_FLOAT4:    return VK_FORMAT_R32G32B32A32_SFLOAT;
        case SVGA3D_DECLTYPE_D3DCOLOR:  return VK_FORMAT_B8G8R8A8_UNORM;
        case SVGA3D_DECLTYPE_UBYTE4:    return VK_FORMAT_R8G8B8A8_USCALED;
        case SVGA3D_DECLTYPE_SHORT2:    return VK_FORMAT_R16G16_SSCALED;
        case SVGA3D_DECLTYPE_SHORT4:    return VK_FORMAT_R16G16B16A16_SSCALED;
        case SVGA3D_DECLTYPE_UBYTE4N:   return VK_FORMAT_R8G8B8A8_UNORM;
        case SVGA3D_DECLTYPE_SHORT2N:   return VK_FORMAT_R16G16_SNORM;
        case SVGA3D_DECLTYPE_SHORT4N:   return VK_FORMAT_R16G16B16A16_SNORM;
        case SVGA3D_DECLTYPE_USHORT2N:  return VK_FORMAT_R16G16_UNORM;
        case SVGA3D_DECLTYPE_USHORT4N:  return VK_FORMAT_R16G16B16A16_UNORM;
        case SVGA3D_DECLTYPE_FLOAT16_2: return VK_FORMAT_R16G16_SFLOAT;
        case SVGA3D_DECLTYPE_FLOAT16_4: return VK_FORMAT_R16G16B16A16_SFLOAT;
        default:                        return VK_FORMAT_UNDEFINED;
    }
}

/* VlknContext implementation */

VlknContext::VlknContext(VlknBackend *backend, VlknSurfaceManager *surfaceMgr, uint32_t cid)
    : m_backend(backend)
    , m_surfaceMgr(surfaceMgr)
    , m_cid(cid)
    , m_activeFramebuffer(VK_NULL_HANDLE)
    , m_activeRenderPass(VK_NULL_HANDLE)
    , m_inRenderPass(false)
    , m_renderPassRecordingSerial(0)
    , m_defaultPipelineLayout(VK_NULL_HANDLE)
    , m_defaultVS(VK_NULL_HANDLE)
    , m_defaultPositionTVS(VK_NULL_HANDLE)
    , m_defaultFS(VK_NULL_HANDLE)
    , m_defaultFSTex(VK_NULL_HANDLE)
    , m_descriptorSet(VK_NULL_HANDLE)
    , m_descriptorSetInitialized(false)
    , m_descriptorSetDirty(true)
    , m_constantsDirty(true)
    , m_vsConstsUploadedForFf(false)
    , m_lastFfMvp{}
    , m_constantRingBuffer(VK_NULL_HANDLE)
    , m_constantRingMemory(VK_NULL_HANDLE)
    , m_constantRingMapped(nullptr)
    , m_constantRingSize(4 * 1024 * 1024)
    , m_constantRingCursor(0)
    , m_constantRingStride(0)
    , m_vsConstDynamicOffset(0)
    , m_psConstDynamicOffset(0)
    , m_constantRingSubmissionSerial(0)
    , m_dummyImage(VK_NULL_HANDLE)
    , m_dummyMemory(VK_NULL_HANDLE)
    , m_dummyView(VK_NULL_HANDLE)
    , m_whiteImage(VK_NULL_HANDLE)
    , m_whiteMemory(VK_NULL_HANDLE)
    , m_whiteView(VK_NULL_HANDLE)
    , m_dummySampler(VK_NULL_HANDLE)
    , m_drawCount(0)
    , m_vertexCount(0)
    , m_clearCount(0)
    , m_lastDrawnWindowSid(SVGA3D_INVALID_ID)
    , m_hasDrawnToWindow(false)
    , m_dummyVb(VK_NULL_HANDLE)
    , m_dummyVbMemory(VK_NULL_HANDLE)
    , m_defaultVsInputMask(0)
    , m_fbColorSid(SVGA3D_INVALID_ID)
    , m_fbColorMip(0)
    , m_fbColorFace(0)
    , m_fbColorView(VK_NULL_HANDLE)
    , m_fbDepthSid(SVGA3D_INVALID_ID)
    , m_fbDepthMip(0)
    , m_fbDepthFace(0)
    , m_fbDepthView(VK_NULL_HANDLE)
    , m_fbWidth(0)
    , m_fbHeight(0)
{
    memset(m_renderTargets, 0, sizeof(m_renderTargets));
    memset(&m_depthStencilTarget, 0, sizeof(m_depthStencilTarget));
    // Surface zero is a valid guest resource, not an unbound attachment.
    // In particular, Mesa's SVGA driver creates small helper textures at SID 0.
    for (auto &target : m_renderTargets) target.sid = SVGA3D_INVALID_ID;
    m_depthStencilTarget.sid = SVGA3D_INVALID_ID;
    memset(m_stages, 0, sizeof(m_stages));
    for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
        m_stages[i].sid = SVGA3D_INVALID_ID;
        m_stages[i].combinerEnabled = i==0;
        m_boundImageViews[i] = VK_NULL_HANDLE;
        m_boundSamplers[i] = VK_NULL_HANDLE;
    }

    m_viewport.x = 0.0f;
    m_viewport.y = 0.0f;
    m_viewport.width = 1.0f;
    m_viewport.height = 1.0f;
    m_viewport.minDepth = 0.0f;
    m_viewport.maxDepth = 1.0f;

    m_scissor.offset.x = 0;
    m_scissor.offset.y = 0;
    m_scissor.extent.width = 1;
    m_scissor.extent.height = 1;

    m_zRange.min = 0.0f;
    m_zRange.max = 1.0f;
    memset(m_clipPlanes, 0, sizeof(m_clipPlanes));
    memset(m_materials, 0, sizeof(m_materials));
    memset(m_lights, 0, sizeof(m_lights));

    m_boundVS = SVGA3D_INVALID_ID;
    m_boundPS = SVGA3D_INVALID_ID;
    memset(&m_vsConsts, 0, sizeof(m_vsConsts));
    memset(&m_psConsts, 0, sizeof(m_psConsts));

    m_queryPool = VK_NULL_HANDLE;
    m_queryActive = false;
    m_queryEnded = false;
    m_lastQueryResult = 0;

    initDefaultRenderStates();

    /* Identity MVP matrix in VS constant c0..c3 */
    m_vsConsts.floatConsts[0][0] = 1.0f;
    m_vsConsts.floatConsts[1][1] = 1.0f;
    m_vsConsts.floatConsts[2][2] = 1.0f;
    m_vsConsts.floatConsts[3][3] = 1.0f;

    /* Create descriptor set layout for UBOs (bindings 0, 1) and samplers (bindings 2..17) */
    VkDescriptorSetLayoutBinding descBindings[2 + SVGA3_MAX_TEXTURE_STAGES] = {};
    descBindings[0].binding = 0;
    descBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    descBindings[0].descriptorCount = 1;
    descBindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

    descBindings[1].binding = 1;
    descBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    descBindings[1].descriptorCount = 1;
    descBindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
        descBindings[2 + i].binding = 2 + i;
        descBindings[2 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        descBindings[2 + i].descriptorCount = 1;
        descBindings[2 + i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }

    VkDescriptorSetLayoutCreateInfo dslInfo = {};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 2 + SVGA3_MAX_TEXTURE_STAGES;
    dslInfo.pBindings = descBindings;
    m_backend->dispatch().vkCreateDescriptorSetLayout(m_backend->device(), &dslInfo, nullptr, &m_descriptorSetLayout);

    /* Create pipeline layout */
    VkPipelineLayoutCreateInfo layoutInfo = {};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &m_descriptorSetLayout;
    m_backend->dispatch().vkCreatePipelineLayout(m_backend->device(), &layoutInfo, nullptr, &m_defaultPipelineLayout);

    /* Dynamic UBO slices let each draw keep its constants without waiting for
     * the GPU before the next update. Retire and wrap the ring only after a
     * completed queue submission. */
    VkDeviceSize alignment = m_backend->properties().limits.minUniformBufferOffsetAlignment;
    if (alignment == 0) alignment = 1;
    m_constantRingStride = (kShaderConstantBytes + alignment - 1) / alignment * alignment;
    m_constantRingSize -= m_constantRingSize % (m_constantRingStride * 2);
    m_backend->createBuffer(
        m_constantRingSize,
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        &m_constantRingBuffer,
        &m_constantRingMemory
    );
    if (m_constantRingMemory) {
        m_backend->dispatch().vkMapMemory(m_backend->device(), m_constantRingMemory, 0,
                                          m_constantRingSize, 0, &m_constantRingMapped);
    }
    m_constantRingSubmissionSerial = m_backend->completedSubmissionSerial();

    /* Create 1x1 dummy texture and sampler for unbound sampler stages */
    VkImageCreateInfo imgInfo = {};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imgInfo.extent.width = 1;
    imgInfo.extent.height = 1;
    imgInfo.extent.depth = 1;
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    /* Create one 1x1 sampled image with every step checked. Any failure —
     * no suitable memory type, allocation, bind, or view creation —
     * releases whatever was created and nulls all three handles, so the
     * caller can skip layout initialization for that image and the
     * destructor (which null-checks every handle) stays safe. Previously
     * these results were unchecked: a failed bind or a missing memory
     * type left an image with no bound memory that layout barriers and
     * buffer copies were then recorded against. */
    auto createUnitImage = [&](VkImage *outImage, VkDeviceMemory *outMemory, VkImageView *outView,
                               VkImageType imageType = VK_IMAGE_TYPE_2D,
                               VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D,
                               uint32_t arrayLayers = 1,
                               VkImageCreateFlags createFlags = 0) -> bool {
        VlknDispatchTable &disp = m_backend->dispatch();
        VkDevice device = m_backend->device();
        VkImageCreateInfo localImgInfo = imgInfo;
        localImgInfo.imageType = imageType;
        localImgInfo.arrayLayers = arrayLayers;
        localImgInfo.flags = createFlags;
        if (disp.vkCreateImage(device, &localImgInfo, nullptr, outImage) != VK_SUCCESS) {
            *outImage = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements reqs;
        disp.vkGetImageMemoryRequirements(device, *outImage, &reqs);
        int type = m_backend->findMemoryType(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        bool ok = type >= 0
            && m_backend->allocateMemory(reqs.size, (uint32_t)type, outMemory) == SVGA3_VLKN_SUCCESS
            && disp.vkBindImageMemory(device, *outImage, *outMemory, 0) == VK_SUCCESS;
        if (ok) {
            VkImageViewCreateInfo unitViewInfo = {};
            unitViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            unitViewInfo.image = *outImage;
            unitViewInfo.viewType = viewType;
            unitViewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
            unitViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            unitViewInfo.subresourceRange.levelCount = 1;
            unitViewInfo.subresourceRange.layerCount = arrayLayers;
            ok = disp.vkCreateImageView(device, &unitViewInfo, nullptr, outView) == VK_SUCCESS;
        }
        if (!ok) {
            if (*outView) {
                disp.vkDestroyImageView(device, *outView, nullptr);
                *outView = VK_NULL_HANDLE;
            }
            if (*outImage) {
                disp.vkDestroyImage(device, *outImage, nullptr);
                *outImage = VK_NULL_HANDLE;
            }
            if (*outMemory) {
                m_backend->freeMemory(*outMemory);
                *outMemory = VK_NULL_HANDLE;
            }
        }
        return ok;
    };

    bool dummyOk = createUnitImage(&m_dummyImage, &m_dummyMemory, &m_dummyView);
    if (!dummyOk) {
        log_msg("[libqemu_svga3d] context init: dummy image creation failed; unbound-stage sampling fallback unavailable\n");
    }

    VkSamplerCreateInfo sampInfo = {};
    sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter = VK_FILTER_LINEAR;
    sampInfo.minFilter = VK_FILTER_LINEAR;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (m_backend->dispatch().vkCreateSampler(m_backend->device(), &sampInfo, nullptr, &m_dummySampler) != VK_SUCCESS) {
        log_msg("[libqemu_svga3d] context init: vkCreateSampler failed for dummy sampler\n");
        m_dummySampler = VK_NULL_HANDLE;
    }

    /* Initialize m_dummyImage to SHADER_READ_ONLY_OPTIMAL layout with a cleared white pixel.
     * Skipped entirely when creation failed above: recording barriers or
     * copies against an image with no bound memory is invalid usage. */
    VkCommandBuffer initCb = m_backend->getActiveCommandBuffer();
    if (!initCb) return;
    VkImageMemoryBarrier dummyBarrier = {};
    dummyBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    dummyBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    dummyBarrier.subresourceRange.levelCount = 1;
    dummyBarrier.subresourceRange.layerCount = 1;
    auto initWhiteImage = [&](VkImage img, uint32_t layers) {
        dummyBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        dummyBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        dummyBarrier.srcAccessMask = 0;
        dummyBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dummyBarrier.image = img;
        dummyBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        dummyBarrier.subresourceRange.baseMipLevel = 0;
        dummyBarrier.subresourceRange.levelCount = 1;
        dummyBarrier.subresourceRange.baseArrayLayer = 0;
        dummyBarrier.subresourceRange.layerCount = layers;

        m_backend->dispatch().vkCmdPipelineBarrier(
            initCb,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &dummyBarrier
        );

        const VkClearColorValue white = {{1.0f, 1.0f, 1.0f, 1.0f}};
        m_backend->dispatch().vkCmdClearColorImage(
            initCb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            &white, 1, &dummyBarrier.subresourceRange);

        dummyBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        dummyBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dummyBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dummyBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        m_backend->dispatch().vkCmdPipelineBarrier(
            initCb,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &dummyBarrier
        );
    };
    if (dummyOk) {
        initWhiteImage(m_dummyImage, 1);
    }

    /* White 1x1 for a stage the guest bound before its image view exists. */
    bool whiteOk = createUnitImage(&m_whiteImage, &m_whiteMemory, &m_whiteView);
    if (!whiteOk) {
        log_msg("[libqemu_svga3d] context init: white image creation failed; unbound-stage sampling fallback unavailable\n");
    }
    if (whiteOk) {
        initWhiteImage(m_whiteImage, 1);
        /* Also create cube and 3D white fallback views so unbound samplerCube
         * and sampler3D stages receive a dimension-compatible image view. */
        if (createUnitImage(&m_whiteCubeImage, &m_whiteCubeMemory, &m_whiteCubeView,
                            VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) {
            initWhiteImage(m_whiteCubeImage, 6);
        }
        if (createUnitImage(&m_white3DImage, &m_white3DMemory, &m_white3DView,
                            VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D, 1, 0)) {
            initWhiteImage(m_white3DImage, 1);
        }
    }

    if (m_backend->flushCommandBuffer() != SVGA3_VLKN_SUCCESS) return;

    /* Create occlusion query pool */
    VkQueryPoolCreateInfo qpInfo = {};
    qpInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpInfo.queryType = VK_QUERY_TYPE_OCCLUSION;
    qpInfo.queryCount = 16;
    if (m_backend->dispatch().vkCreateQueryPool(m_backend->device(), &qpInfo, nullptr, &m_queryPool) != VK_SUCCESS) {
        m_queryPool = VK_NULL_HANDLE;
        m_queryFailure = SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    /* Create dummy vertex buffer initialized to (1.0, 1.0, 1.0, 1.0) for missing vertex attributes */
    m_backend->createBuffer(
        256,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        &m_dummyVb,
        &m_dummyVbMemory
    );
    if (m_dummyVb && m_dummyVbMemory) {
        void *mapped = nullptr;
        if (m_backend->dispatch().vkMapMemory(m_backend->device(), m_dummyVbMemory, 0, 256, 0, &mapped) == VK_SUCCESS) {
            float dummyVal[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
            memcpy(mapped, dummyVal, sizeof(dummyVal));
            m_backend->dispatch().vkUnmapMemory(m_backend->device(), m_dummyVbMemory);
        }
    }

    /* Create valid default VS & FS using D3D9 translator into standard SPIR-V */
#define D3D9_REG(regType, regNum) \
    (0x80000000u | (((regType) & 0x7) << 28) | ((((regType) >> 3) & 0x3) << 11) | ((regNum) & 0x7FF))
#define D3D9_DST(regType, regNum, mask) \
    (D3D9_REG(regType, regNum) | (((mask) & 0xF) << 16))
#define D3D9_SRC(regType, regNum, swiz) \
    (D3D9_REG(regType, regNum) | (((swiz) & 0xFF) << 16))

    static const uint32_t defVsTokens[] = {
        0xFFFE0300, /* vs_3_0 */
        (31) | (2 << 24), 0x80000000 | 0,  D3D9_DST(1, 0, 0xF), /* dcl_position v0 */
        (31) | (2 << 24), 0x80000000 | 10, D3D9_DST(1, 1, 0xF), /* dcl_color v1 */
        (31) | (2 << 24), 0x80000000 | 5,  D3D9_DST(1, 2, 0xF), /* dcl_texcoord0 v2 */
        (31) | (2 << 24), 0x80000000 | (1 << 16) | 5, D3D9_DST(1, 3, 0xF), /* dcl_texcoord1 v3 */
        (20) | (3 << 24), D3D9_DST(4, 0, 0xF), D3D9_SRC(1, 0, 0xE4), D3D9_SRC(2, 0, 0xE4), /* m4x4 oPos, v0, c0 */
        (1)  | (2 << 24), D3D9_DST(5, 0, 0xF), D3D9_SRC(1, 1, 0xE4), /* mov oD0, v1 */
        (1)  | (2 << 24), D3D9_DST(6, 0, 0xF), D3D9_SRC(1, 2, 0xE4), /* mov oT0, v2 */
        (1)  | (2 << 24), D3D9_DST(6, 1, 0xF), D3D9_SRC(1, 3, 0xE4), /* mov oT1, v3 */
        0x0000FFFF
    };
    std::vector<uint32_t> defVsSpirv;
    std::string defErr;
    svga3_translate_shader_d3d9(SVGA3D_SHADERTYPE_VS, defVsTokens, sizeof(defVsTokens)/sizeof(uint32_t), defVsSpirv, defErr, &m_defaultVsInputMask);
    VkShaderModuleCreateInfo smInfo = {};
    smInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smInfo.codeSize = defVsSpirv.size() * sizeof(uint32_t);
    smInfo.pCode = defVsSpirv.data();
    m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &smInfo, nullptr, &m_defaultVS);

    // POSITIONT vertices have already passed guest transformation and lighting.
    // Convert window XYZ/RHW back to homogeneous clip coordinates using c4/c5.
    std::vector<uint32_t> positionTokens(std::begin(defVsTokens), std::end(defVsTokens));
    const uint32_t positionOps[] = {
        1 | (2<<24), D3D9_DST(0,0,7), D3D9_SRC(1,0,0xE4),
        1 | (2<<24), D3D9_DST(0,0,8), D3D9_SRC(2,5,0xFF),
        4 | (4<<24), D3D9_DST(0,0,7), D3D9_SRC(0,0,0xE4), D3D9_SRC(2,4,0xE4), D3D9_SRC(2,5,0xE4),
        6 | (2<<24), D3D9_DST(0,1,15), D3D9_SRC(1,0,0xFF),
        5 | (3<<24), D3D9_DST(4,0,15), D3D9_SRC(0,0,0xE4), D3D9_SRC(0,1,0xE4)
    };
    positionTokens.erase(positionTokens.begin()+13, positionTokens.begin()+17);
    positionTokens.insert(positionTokens.begin()+13, std::begin(positionOps), std::end(positionOps));
    std::vector<uint32_t> positionSpirv;
    const auto positionStatus = svga3_translate_shader_d3d9(SVGA3D_SHADERTYPE_VS,
        positionTokens.data(), positionTokens.size(), positionSpirv, defErr);
    if (positionStatus == SVGA3_VLKN_SUCCESS) {
        smInfo.codeSize = positionSpirv.size()*sizeof(uint32_t);
        smInfo.pCode = positionSpirv.data();
        m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &smInfo, nullptr, &m_defaultPositionTVS);
    } else log_msg("[libqemu_svga3d] POSITIONT shader failed: %s\n", defErr.c_str());

    static const uint32_t defPsTokens[] = {
        0xFFFF0300, /* ps_3_0 */
        (31) | (2 << 24), 0x80000000 | 10, D3D9_DST(1, 0, 0xF), /* dcl_color v0 */
        (1)  | (2 << 24), D3D9_DST(8, 0, 0xF), D3D9_SRC(1, 0, 0xE4), /* mov oC0, v0 */
        0x0000FFFF
    };
    m_defaultPsTokens[0].assign(std::begin(defPsTokens), std::end(defPsTokens));
    std::vector<uint32_t> defPsSpirv;
    svga3_translate_shader_d3d9(SVGA3D_SHADERTYPE_PS, defPsTokens, sizeof(defPsTokens)/sizeof(uint32_t), defPsSpirv, defErr);
    smInfo.codeSize = defPsSpirv.size() * sizeof(uint32_t);
    smInfo.pCode = defPsSpirv.data();
    m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &smInfo, nullptr, &m_defaultFS);

    /* Create textured default FS: samples texture stage 0 and modulates with vertex color */
    static const uint32_t defPsTexTokens[] = {
        0xFFFF0300, /* ps_3_0 */
        (31) | (2 << 24), 0x80000000 | 10, D3D9_DST(1, 0, 0xF), /* dcl_color v0 */
        (31) | (2 << 24), 0x80000000 | 5,  D3D9_DST(1, 1, 0xF), /* dcl_texcoord v1 */
        (31) | (2 << 24), 0x80000000 | (2 << 27), D3D9_DST(10, 0, 0xF), /* dcl_2d s0 */
        (66) | (3 << 24), D3D9_DST(0, 0, 0xF), D3D9_SRC(1, 1, 0xE4), D3D9_SRC(10, 0, 0xE4), /* texld r0, v1, s0 */
        (5)  | (3 << 24), D3D9_DST(8, 0, 0xF), D3D9_SRC(0, 0, 0xE4), D3D9_SRC(1, 0, 0xE4), /* mul oC0, r0, v0 */
        0x0000FFFF
    };
    m_defaultPsTokens[1].assign(std::begin(defPsTexTokens), std::end(defPsTexTokens));
    std::vector<uint32_t> defPsTexSpirv;
    svga3_translate_shader_d3d9(SVGA3D_SHADERTYPE_PS, defPsTexTokens, sizeof(defPsTexTokens)/sizeof(uint32_t), defPsTexSpirv, defErr);
    smInfo.codeSize = defPsTexSpirv.size() * sizeof(uint32_t);
    smInfo.pCode = defPsTexSpirv.data();
    m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &smInfo, nullptr, &m_defaultFSTex);

    /* Create pure textured default FS: samples texture stage 0 directly without vertex color */
    static const uint32_t defPsTexPureTokens[] = {
        0xFFFF0300, /* ps_3_0 */
        (31) | (2 << 24), 0x80000000 | 5,  D3D9_DST(1, 0, 0xF), /* dcl_texcoord v0 */
        (31) | (2 << 24), 0x80000000 | (2 << 27), D3D9_DST(10, 0, 0xF), /* dcl_2d s0 */
        (66) | (3 << 24), D3D9_DST(0, 0, 0xF), D3D9_SRC(1, 0, 0xE4), D3D9_SRC(10, 0, 0xE4), /* texld r0, v0, s0 */
        (1)  | (2 << 24), D3D9_DST(8, 0, 0xF), D3D9_SRC(0, 0, 0xE4), /* mov oC0, r0 */
        0x0000FFFF
    };
    m_defaultPsTokens[2].assign(std::begin(defPsTexPureTokens), std::end(defPsTexPureTokens));
    std::vector<uint32_t> defPsTexPureSpirv;
    svga3_translate_shader_d3d9(SVGA3D_SHADERTYPE_PS, defPsTexPureTokens, sizeof(defPsTexPureTokens)/sizeof(uint32_t), defPsTexPureSpirv, defErr);
    smInfo.codeSize = defPsTexPureSpirv.size() * sizeof(uint32_t);
    smInfo.pCode = defPsTexPureSpirv.data();
    m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &smInfo, nullptr, &m_defaultFSTexPure);
    m_initValid = (m_descriptorSetLayout != VK_NULL_HANDLE &&
                   m_defaultPipelineLayout != VK_NULL_HANDLE &&
                   m_constantRingBuffer != VK_NULL_HANDLE &&
                   m_constantRingMapped != nullptr &&
                   m_defaultVS != VK_NULL_HANDLE &&
                   m_defaultPositionTVS != VK_NULL_HANDLE &&
                   m_defaultFS != VK_NULL_HANDLE &&
                   m_defaultFSTex != VK_NULL_HANDLE &&
                   m_defaultFSTexPure != VK_NULL_HANDLE);
#undef D3D9_REG
#undef D3D9_DST
#undef D3D9_SRC
}

/* Aggregate budget accounting for one shader-table entry: the stored D3D9
 * bytecode bytes, plus one VkShaderModule per owned module (the base module
 * plus any depth variants that own a distinct module; failed variants
 * borrow the base module and own nothing). */
static uint64_t shaderBudgetBytes(const Svga3Shader &shader) {
    return (uint64_t)shader.bytecode.size() * sizeof(uint32_t);
}
static uint64_t shaderBudgetModules(const Svga3Shader &shader) {
    uint64_t n = 1; /* base module */
    for (const auto &variant : shader.depthVariants) {
        if (variant.second && variant.second != shader.module) ++n;
    }
    return n;
}

VlknContext::~VlknContext() {
    // Retain driver objects until process exit when GPU completion is unknown.
    if (m_backend && m_backend->isDeviceLost()) return;
    endRenderPassIfActive();
    if (m_backend) {
        if (m_backend->flushCommandBuffer() != SVGA3_VLKN_SUCCESS) return;
        clearDescriptorSetCache();
        m_feedbackSnapshots.clear();
    }

    for (auto &pair : m_pipelineCache) {
        if (pair.second) {
            m_backend->dispatch().vkDestroyPipeline(m_backend->device(), pair.second, nullptr);
        }
    }
    m_pipelineCache.clear();

    for (const auto &entry : m_samplerCache)
        m_backend->dispatch().vkDestroySampler(m_backend->device(), entry.second, nullptr);
    m_samplerCache.clear();

    for (auto &pair : m_vertexShaders) {
        if (pair.second.module && pair.second.module != m_defaultVS) {
            m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), pair.second.module, nullptr);
        }
        m_backend->resourceBudgets().releaseShaderBytes(shaderBudgetBytes(pair.second));
        m_backend->resourceBudgets().releaseShaderModules(shaderBudgetModules(pair.second));
    }
    m_vertexShaders.clear();

    for (auto &pair : m_pixelShaders) {
        if (pair.second.module && pair.second.module != m_defaultFS && pair.second.module != m_defaultFSTex && pair.second.module != m_defaultFSTexPure) {
            m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), pair.second.module, nullptr);
        }
        for (auto &variant : pair.second.depthVariants) {
            if (variant.second && variant.second != pair.second.module) {
                m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), variant.second, nullptr);
            }
        }
        m_backend->resourceBudgets().releaseShaderBytes(shaderBudgetBytes(pair.second));
        m_backend->resourceBudgets().releaseShaderModules(shaderBudgetModules(pair.second));
    }
    m_pixelShaders.clear();

    if (m_defaultPositionTVS) {
        m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), m_defaultPositionTVS, nullptr);
        m_defaultPositionTVS = VK_NULL_HANDLE;
    }
    if (m_defaultVS) {
        m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), m_defaultVS, nullptr);
        m_defaultVS = VK_NULL_HANDLE;
    }
    // Variants may borrow a base module after a failed translation; free
    // only their own modules, before the base handles are cleared.
    for (const auto &variant : m_defaultFsVariants) {
        if (variant.second && variant.second != m_defaultFS && variant.second != m_defaultFSTex &&
            variant.second != m_defaultFSTexPure)
            m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), variant.second, nullptr);
    }
    m_defaultFsVariants.clear();
    if (m_defaultFS) {
        m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), m_defaultFS, nullptr);
        m_defaultFS = VK_NULL_HANDLE;
    }
    if (m_defaultFSTex) {
        m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), m_defaultFSTex, nullptr);
        m_defaultFSTex = VK_NULL_HANDLE;
    }
    if (m_defaultFSTexPure) {
        m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), m_defaultFSTexPure, nullptr);
        m_defaultFSTexPure = VK_NULL_HANDLE;
    }
    if (m_dummySampler) {
        m_backend->dispatch().vkDestroySampler(m_backend->device(), m_dummySampler, nullptr);
        m_dummySampler = VK_NULL_HANDLE;
    }
    if (m_whiteCubeView) {
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), m_whiteCubeView, nullptr);
        m_whiteCubeView = VK_NULL_HANDLE;
    }
    if (m_whiteCubeImage) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_whiteCubeImage, nullptr);
        m_whiteCubeImage = VK_NULL_HANDLE;
    }
    if (m_whiteCubeMemory) {
        m_backend->freeMemory(m_whiteCubeMemory);
        m_whiteCubeMemory = VK_NULL_HANDLE;
    }
    if (m_white3DView) {
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), m_white3DView, nullptr);
        m_white3DView = VK_NULL_HANDLE;
    }
    if (m_white3DImage) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_white3DImage, nullptr);
        m_white3DImage = VK_NULL_HANDLE;
    }
    if (m_white3DMemory) {
        m_backend->freeMemory(m_white3DMemory);
        m_white3DMemory = VK_NULL_HANDLE;
    }
    if (m_whiteView) {
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), m_whiteView, nullptr);
        m_whiteView = VK_NULL_HANDLE;
    }
    if (m_whiteImage) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_whiteImage, nullptr);
        m_whiteImage = VK_NULL_HANDLE;
    }
    if (m_whiteMemory) {
        m_backend->freeMemory(m_whiteMemory);
        m_whiteMemory = VK_NULL_HANDLE;
    }
    if (m_dummyView) {
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), m_dummyView, nullptr);
        m_dummyView = VK_NULL_HANDLE;
    }
    if (m_dummyImage) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_dummyImage, nullptr);
        m_dummyImage = VK_NULL_HANDLE;
    }
    if (m_dummyMemory) {
        m_backend->freeMemory(m_dummyMemory);
        m_dummyMemory = VK_NULL_HANDLE;
    }
    if (m_dummyVb) {
        m_backend->dispatch().vkDestroyBuffer(m_backend->device(), m_dummyVb, nullptr);
        m_dummyVb = VK_NULL_HANDLE;
    }
    if (m_dummyVbMemory) {
        m_backend->freeMemory(m_dummyVbMemory);
        m_dummyVbMemory = VK_NULL_HANDLE;
    }
    if (m_constantRingMemory && m_constantRingMapped) {
        m_backend->dispatch().vkUnmapMemory(m_backend->device(), m_constantRingMemory);
        m_constantRingMapped = nullptr;
    }
    if (m_constantRingBuffer) {
        m_backend->dispatch().vkDestroyBuffer(m_backend->device(), m_constantRingBuffer, nullptr);
        m_constantRingBuffer = VK_NULL_HANDLE;
    }
    if (m_constantRingMemory) {
        m_backend->freeMemory(m_constantRingMemory);
        m_constantRingMemory = VK_NULL_HANDLE;
    }
    if (m_defaultPipelineLayout) {
        m_backend->dispatch().vkDestroyPipelineLayout(m_backend->device(), m_defaultPipelineLayout, nullptr);
        m_defaultPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_descriptorSetLayout) {
        m_backend->dispatch().vkDestroyDescriptorSetLayout(m_backend->device(), m_descriptorSetLayout, nullptr);
        m_descriptorSetLayout = VK_NULL_HANDLE;
    }

    for (auto &pair : m_framebufferCache) {
        if (pair.second != VK_NULL_HANDLE) {
            m_backend->dispatch().vkDestroyFramebuffer(m_backend->device(), pair.second, nullptr);
        }
    }
    m_framebufferCache.clear();
    m_activeFramebuffer = VK_NULL_HANDLE;

    if (m_queryPool != VK_NULL_HANDLE) {
        m_backend->clearActiveQuery(m_queryPool);
        m_backend->dispatch().vkDestroyQueryPool(m_backend->device(), m_queryPool, nullptr);
        m_queryPool = VK_NULL_HANDLE;
    }
}

void VlknContext::initDefaultRenderStates() {
    renderState(SVGA3D_RS_ZENABLE) = 1;
    renderState(SVGA3D_RS_ZWRITEENABLE) = 1;
    renderState(SVGA3D_RS_ZFUNC) = SVGA3D_CMP_LESSEQUAL;
    renderState(SVGA3D_RS_ALPHATESTENABLE) = 0;
    renderState(SVGA3D_RS_ALPHAFUNC) = SVGA3D_CMP_ALWAYS;
    renderState(SVGA3D_RS_ALPHAREF) = 0;
    renderState(SVGA3D_RS_SRCBLEND) = SVGA3D_BLENDOP_ONE;
    renderState(SVGA3D_RS_DSTBLEND) = SVGA3D_BLENDOP_ZERO;
    renderState(SVGA3D_RS_CULLMODE) = SVGA3D_FACE_BACK;
    renderState(SVGA3D_RS_DITHERENABLE) = 0;
    renderState(SVGA3D_RS_BLENDENABLE) = 0;
    renderState(SVGA3D_RS_BLENDCOLOR) = 0xFFFFFFFF;
    renderState(SVGA3D_RS_FOGENABLE) = 0;
    renderState(SVGA3D_RS_SPECULARENABLE) = 0;
    renderState(SVGA3D_RS_STENCILENABLE) = 0;
    renderState(SVGA3D_RS_STENCILFAIL) = SVGA3D_STENCILOP_KEEP;
    renderState(SVGA3D_RS_STENCILZFAIL) = SVGA3D_STENCILOP_KEEP;
    renderState(SVGA3D_RS_STENCILPASS) = SVGA3D_STENCILOP_KEEP;
    renderState(SVGA3D_RS_STENCILFUNC) = SVGA3D_CMP_ALWAYS;
    renderState(SVGA3D_RS_STENCILREF) = 0;
    renderState(SVGA3D_RS_STENCILMASK) = 0xFFFFFFFF;
    renderState(SVGA3D_RS_STENCILWRITEMASK) = 0xFFFFFFFF;
    renderState(SVGA3D_RS_STENCILENABLE2SIDED) = 0;
    renderState(SVGA3D_RS_CCWSTENCILFUNC) = SVGA3D_CMP_ALWAYS;
    renderState(SVGA3D_RS_CCWSTENCILFAIL) = SVGA3D_STENCILOP_KEEP;
    renderState(SVGA3D_RS_CCWSTENCILZFAIL) = SVGA3D_STENCILOP_KEEP;
    renderState(SVGA3D_RS_CCWSTENCILPASS) = SVGA3D_STENCILOP_KEEP;
    renderState(SVGA3D_RS_TEXTUREFACTOR) = 0xFFFFFFFF;
    renderState(SVGA3D_RS_CLIPPING) = 1;
    renderState(SVGA3D_RS_LINEWIDTH) = 0x3f800000;
    renderState(SVGA3D_RS_LIGHTINGENABLE) = 0;
    renderState(SVGA3D_RS_AMBIENT) = 0;
    renderState(SVGA3D_RS_COLORWRITEENABLE) = 0xF; /* RGBA */
    renderState(SVGA3D_RS_BLENDEQUATION) = SVGA3D_BLENDEQ_ADD;
    renderState(SVGA3D_RS_SCISSORTESTENABLE) = 0;
    renderState(SVGA3D_RS_POINTSIZE) = 0x3f800000;
    renderState(SVGA3D_RS_POINTSIZEMIN) = 0x3f800000;
    renderState(SVGA3D_RS_POINTSIZEMAX) = 0x42800000; /* D3D9 default 64, clamped to the device */
    renderState(SVGA3D_RS_POINTSPRITEENABLE) = 0;
    renderState(SVGA3D_RS_OUTPUTGAMMA) = 0x3f800000;
    renderState(SVGA3D_RS_SLOPESCALEDEPTHBIAS) = 0;
    renderState(SVGA3D_RS_DEPTHBIAS) = 0;
    renderState(SVGA3D_RS_SEPARATEALPHABLENDENABLE) = 0;
    renderState(SVGA3D_RS_SRCBLENDALPHA) = SVGA3D_BLENDOP_ONE;
    renderState(SVGA3D_RS_DSTBLENDALPHA) = SVGA3D_BLENDOP_ZERO;
    renderState(SVGA3D_RS_BLENDEQUATIONALPHA) = SVGA3D_BLENDEQ_ADD;

    SVGA3dFillMode fm = {};
    fm.s.mode = SVGA3D_FILLMODE_FILL;
    fm.s.face = SVGA3D_FACE_FRONT_BACK;
    renderState(SVGA3D_RS_FILLMODE) = fm.uintValue;
}

Svga3VlknStatus VlknContext::setRenderState(SVGA3dRenderStateName state, uint32_t value) {
    if ((uint32_t)state >= SVGA3D_RS_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if ((state == SVGA3D_RS_VERTEXBLEND || state == SVGA3D_RS_INDEXEDVERTEXBLENDENABLE) && value) {
        log_msg("[libqemu_svga3d] Fixed-function vertex blending is unsupported\n");
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
    if ((state == SVGA3D_RS_SRCBLEND || state == SVGA3D_RS_DSTBLEND ||
         state == SVGA3D_RS_SRCBLENDALPHA || state == SVGA3D_RS_DSTBLENDALPHA) &&
        ::svga3_blend_factor_to_vk(static_cast<SVGA3dBlendOp>(value)) == VK_BLEND_FACTOR_MAX_ENUM) {
        log_msg("[libqemu_svga3d] Unsupported blend factor %u\n", value);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    if (state == SVGA3D_RS_FILLMODE && !m_backend->features().fillModeNonSolid) {
        SVGA3dFillMode fill{}; fill.uintValue = value;
        if (fill.s.mode != SVGA3D_FILLMODE_FILL) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    if (state == SVGA3D_RS_CLIPPING && !value && !m_backend->features().depthClamp)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (state == SVGA3D_RS_DEPTHBIAS || state == SVGA3D_RS_SLOPESCALEDEPTHBIAS) {
        float bias; memcpy(&bias, &value, sizeof(bias));
        if (!std::isfinite(bias)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    if (state == SVGA3D_RS_LINEWIDTH) {
        float width; memcpy(&width,&value,sizeof(width));
        if (!std::isfinite(width) || width <= 0) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto &limits=m_backend->properties().limits;
        width=m_backend->features().wideLines ? std::clamp(width,limits.lineWidthRange[0],limits.lineWidthRange[1]) : 1.0f;
        memcpy(&value,&width,sizeof(value));
    }
    if ((state==SVGA3D_RS_LIGHTINGENABLE || state==SVGA3D_RS_CLIPPLANEENABLE) && value) {
        log_msg("[libqemu_svga3d] Fixed-function lighting and user clip planes are unsupported\n");
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    if (state == SVGA3D_RS_POINTSIZE || state == SVGA3D_RS_POINTSIZEMIN || state == SVGA3D_RS_POINTSIZEMAX) {
        float size; memcpy(&size, &value, sizeof(size));
        if (!std::isfinite(size) || size < 0.0f) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        /* Point sizes reach the vertex shader through its constant bank. */
        if (renderState(state) != value) m_constantsDirty = true;
    }
    if (state == SVGA3D_RS_OUTPUTGAMMA) {
        float gamma; memcpy(&gamma, &value, sizeof(gamma));
        if (!std::isfinite(gamma) || (gamma != 1.0f && std::fabs(gamma - 2.2f) > 0.001f)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (renderState(state) != value) endRenderPassIfActive();
    }
    renderState((uint32_t)state) = value;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::getRenderState(SVGA3dRenderStateName state, uint32_t *outValue) const {
    if (!outValue) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (uint32_t(state) < SVGA3D_RS_MAX && m_renderStatesPresent.test(uint32_t(state))) {
        *outValue = m_renderStates[uint32_t(state)];
        return SVGA3_VLKN_SUCCESS;
    }
    return SVGA3_VLKN_ERROR_NOT_FOUND;
}

Svga3VlknStatus VlknContext::setRenderTarget(SVGA3dRenderTargetType type, uint32_t sid, uint32_t face, uint32_t mipmap) {
    if (type>=SVGA3D_RT_COLOR0 && type<=SVGA3D_RT_COLOR3) {
        auto *surface = (sid != SVGA3D_INVALID_ID) ? m_surfaceMgr->getSurface(sid) : nullptr;
        if (surface) {
            if (!surface->image() || surface->isDepthStencil())
                return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
            if (face >= surface->arrayLayers() || mipmap >= surface->mipLevels())
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            VkFormatProperties properties{};
            m_backend->dispatch().vkGetPhysicalDeviceFormatProperties(m_backend->physicalDevice(),surface->vkFormat(),&properties);
            if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
                return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
        }
    } else if (type == SVGA3D_RT_DEPTH || type == SVGA3D_RT_STENCIL) {
        auto *surface = (sid != SVGA3D_INVALID_ID) ? m_surfaceMgr->getSurface(sid) : nullptr;
        if (surface) {
            if (!surface->image() || !surface->isDepthStencil())
                return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
            if (face >= surface->arrayLayers() || mipmap >= surface->mipLevels())
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
    }
    if (type > SVGA3D_RT_COLOR0 && type <= SVGA3D_RT_COLOR3 && !m_backend->features().independentBlend &&
        sid != SVGA3D_INVALID_ID && sid != 0) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    endRenderPassIfActive();

    if (type >= SVGA3D_RT_COLOR0 && type <= SVGA3D_RT_COLOR3) {
        uint32_t idx = type - SVGA3D_RT_COLOR0;
        m_renderTargets[idx].sid = sid;
        m_renderTargets[idx].face = face;
        m_renderTargets[idx].mipmap = mipmap;

        if (type == SVGA3D_RT_COLOR0 && sid != SVGA3D_INVALID_ID) {
            if (!m_viewportExplicit) {
                VlknSurface *surf = m_surfaceMgr->getSurface(sid);
                if (surf && surf->width() > 1 && surf->height() > 1) {
                    m_viewport.x = 0.0f;
                    m_viewport.y = 0.0f;
                    m_viewport.width = static_cast<float>(surf->width());
                    m_viewport.height = static_cast<float>(surf->height());
                    if (!m_scissorExplicit) {
                        m_scissor.offset.x = 0;
                        m_scissor.offset.y = 0;
                        m_scissor.extent.width = surf->width();
                        m_scissor.extent.height = surf->height();
                    }
                }
            }
        }
    } else if (type == SVGA3D_RT_DEPTH) {
        m_depthStencilTarget.sid = sid;
        m_depthStencilTarget.face = face;
        m_depthStencilTarget.mipmap = mipmap;
        if (sid != SVGA3D_INVALID_ID) {
            VlknSurface *surf = m_surfaceMgr ? m_surfaceMgr->getSurface(sid) : nullptr;
            if (surf) {
                surf->addFlags(SVGA3D_SURFACE_HINT_DEPTHSTENCIL);
            }
        }
    } else if (type == SVGA3D_RT_STENCIL) {
        /* Depth and stencil share one attachment. Mesa binds a depth-only
         * shadow map and then sets the stencil target to INVALID, which must
         * not drop the depth surface. */
        bool unbound = (sid == SVGA3D_INVALID_ID || (sid == 0 && (!m_surfaceMgr || !m_surfaceMgr->getSurface(0))));
        bool depthBound = (m_depthStencilTarget.sid != SVGA3D_INVALID_ID && m_surfaceMgr && m_surfaceMgr->getSurface(m_depthStencilTarget.sid) != nullptr);
        if (!unbound && !depthBound) {
            m_depthStencilTarget.sid = sid;
            m_depthStencilTarget.face = face;
            m_depthStencilTarget.mipmap = mipmap;
        }
    } else {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    return SVGA3_VLKN_SUCCESS;
}

const RenderTargetBinding* VlknContext::getRenderTarget(SVGA3dRenderTargetType type) const {
    if (type >= SVGA3D_RT_COLOR0 && type <= SVGA3D_RT_COLOR3) {
        return &m_renderTargets[type - SVGA3D_RT_COLOR0];
    } else if (type == SVGA3D_RT_DEPTH || type == SVGA3D_RT_STENCIL) {
        return &m_depthStencilTarget;
    }
    return nullptr;
}

Svga3VlknStatus VlknContext::setTexture(uint32_t stage, uint32_t sid) {
    Svga3VlknStatus st = setTextureImpl(stage, sid);
    if (st == SVGA3_VLKN_SUCCESS) m_textureStateLog[stage][SVGA3D_TS_BIND_TEXTURE] = sid;
    return st;
}

Svga3VlknStatus VlknContext::setTextureStageState(uint32_t stage, SVGA3dTextureStateName name, uint32_t value) {
    Svga3VlknStatus st = setTextureStageStateImpl(stage, name, value);
    /* Only real state names are kept, so the log stays bounded. */
    if (st == SVGA3_VLKN_SUCCESS && stage < SVGA3_MAX_TEXTURE_STAGES && name > SVGA3D_TS_INVALID && name < SVGA3D_TS_MAX)
        m_textureStateLog[stage][name] = value;
    return st;
}

Svga3VlknStatus VlknContext::setViewport(const SVGA3dRect *rect) {
    Svga3VlknStatus st = setViewportImpl(rect);
    if (st == SVGA3_VLKN_SUCCESS) { m_viewportRect = *rect; m_viewportRectSet = true; }
    return st;
}

Svga3VlknStatus VlknContext::setScissorRect(const SVGA3dRect *rect) {
    Svga3VlknStatus st = setScissorRectImpl(rect);
    if (st == SVGA3_VLKN_SUCCESS) { m_scissorRect = *rect; m_scissorRectSet = true; }
    return st;
}

void VlknContext::exportStateCommands(std::vector<uint32_t> &w,
                                      const std::function<bool(uint32_t, SVGA3dShaderType)> &isGlobalShader) const {
    auto packet = [&](uint32_t id, std::initializer_list<uint32_t> body) {
        w.push_back(id); w.push_back(uint32_t(body.size() * 4));
        w.insert(w.end(), body);
    };
    /* Render states, all in one SETRENDERSTATE. */
    std::vector<uint32_t> rs;
    for (uint32_t i = 0; i < SVGA3D_RS_MAX; ++i)
        if (m_renderStatesPresent.test(i)) { rs.push_back(i); rs.push_back(m_renderStates[i]); }
    if (!rs.empty()) {
        w.push_back(SVGA_3D_CMD_SETRENDERSTATE); w.push_back(uint32_t(4 + rs.size() * 4));
        w.push_back(0); w.insert(w.end(), rs.begin(), rs.end());
    }
    /* Texture stage states, raw guest values including bound textures. */
    /* Texture bindings go in their own packets so a texture destroyed while
     * the context was evicted can be restored as unbound on its own. */
    std::vector<uint32_t> ts;
    for (uint32_t s = 0; s < SVGA3_MAX_TEXTURE_STAGES; ++s)
        for (const auto &[name, value] : m_textureStateLog[s]) {
            if (name == SVGA3D_TS_BIND_TEXTURE) packet(SVGA_3D_CMD_SETTEXTURESTATE, {0, s, name, value});
            else { ts.push_back(s); ts.push_back(name); ts.push_back(value); }
        }
    if (!ts.empty()) {
        w.push_back(SVGA_3D_CMD_SETTEXTURESTATE); w.push_back(uint32_t(4 + ts.size() * 4));
        w.push_back(0); w.insert(w.end(), ts.begin(), ts.end());
    }
    for (uint32_t i = 0; i < SVGA3_MAX_RENDER_TARGETS; ++i)
        if (m_renderTargets[i].sid != SVGA3D_INVALID_ID)
            packet(SVGA_3D_CMD_SETRENDERTARGET, {0, uint32_t(SVGA3D_RT_COLOR0 + i), m_renderTargets[i].sid,
                                                 m_renderTargets[i].face, m_renderTargets[i].mipmap});
    if (m_depthStencilTarget.sid != SVGA3D_INVALID_ID)
        packet(SVGA_3D_CMD_SETRENDERTARGET, {0, uint32_t(SVGA3D_RT_DEPTH), m_depthStencilTarget.sid,
                                             m_depthStencilTarget.face, m_depthStencilTarget.mipmap});
    if (m_viewportRectSet)
        packet(SVGA_3D_CMD_SETVIEWPORT, {0, m_viewportRect.x, m_viewportRect.y, m_viewportRect.w, m_viewportRect.h});
    if (m_scissorRectSet)
        packet(SVGA_3D_CMD_SETSCISSORRECT, {0, m_scissorRect.x, m_scissorRect.y, m_scissorRect.w, m_scissorRect.h});
    uint32_t zr[2]; memcpy(zr, &m_zRange, sizeof(zr));
    packet(SVGA_3D_CMD_SETZRANGE, {0, zr[0], zr[1]});
    for (const auto &[type, m] : m_transforms) {
        w.push_back(SVGA_3D_CMD_SETTRANSFORM); w.push_back(4 + 4 + 64);
        w.push_back(0); w.push_back(type);
        uint32_t bits[16]; memcpy(bits, m.data(), sizeof(bits)); w.insert(w.end(), bits, bits + 16);
    }
    /* Shader constants: only runs that differ from a fresh context (zero,
     * except the identity matrix in VS c0..c3), batched per run. */
    auto bank = [&](SVGA3dShaderType type, const ShaderConstantBank &b) {
        auto fresh = [&](uint32_t reg, uint32_t i) {
            return type == SVGA3D_SHADERTYPE_VS && reg < 4 && reg == i ? 1.0f : 0.0f;
        };
        auto differs = [&](uint32_t reg) {   /* bitwise, so -0.0 survives */
            for (uint32_t i = 0; i < 4; ++i) {
                const float want = fresh(reg, i);
                if (memcmp(&b.floatConsts[reg][i], &want, sizeof(want)) != 0) return true;
            }
            return false;
        };
        for (uint32_t reg = 0; reg < 256;) {
            if (!differs(reg)) { ++reg; continue; }
            uint32_t end = reg;
            while (end < 256 && differs(end)) ++end;
            w.push_back(SVGA_3D_CMD_SET_SHADER_CONST); w.push_back(16 + (end - reg) * 16);
            w.push_back(0); w.push_back(reg); w.push_back(type); w.push_back(SVGA3D_CONST_TYPE_FLOAT);
            const uint32_t *f = reinterpret_cast<const uint32_t *>(b.floatConsts[reg]);
            w.insert(w.end(), f, f + (end - reg) * 4);
            reg = end;
        }
        static const int32_t zeroInts[16][4] = {};
        if (memcmp(b.intConsts, zeroInts, sizeof(zeroInts)) != 0) {
            w.push_back(SVGA_3D_CMD_SET_SHADER_CONST); w.push_back(16 + 16 * 16);
            w.push_back(0); w.push_back(0); w.push_back(type); w.push_back(SVGA3D_CONST_TYPE_INT);
            const uint32_t *n = reinterpret_cast<const uint32_t *>(b.intConsts); w.insert(w.end(), n, n + 16 * 4);
        }
        if (b.boolConsts) {
            w.push_back(SVGA_3D_CMD_SET_SHADER_CONST); w.push_back(16 + 16 * 16);
            w.push_back(0); w.push_back(0); w.push_back(type); w.push_back(SVGA3D_CONST_TYPE_BOOL);
            for (uint32_t r = 0; r < 16; ++r) { const uint32_t v = (b.boolConsts >> r) & 1; w.insert(w.end(), {v, v, v, v}); }
        }
    };
    bank(SVGA3D_SHADERTYPE_VS, m_vsConsts);
    bank(SVGA3D_SHADERTYPE_PS, m_psConsts);
    /* Every context-local shader travels with its bytecode: those
     * definitions are gone once the host context is destroyed. Guest-backed
     * shaders are device-wide and saved by ID only. */
    auto defineAll = [&](SVGA3dShaderType type, const std::unordered_map<uint32_t, Svga3Shader> &defined) {
        for (const auto &[shid, sh] : defined) {
            if (sh.bytecode.empty() || (isGlobalShader && isGlobalShader(shid, type))) continue;
            w.push_back(SVGA_3D_CMD_SHADER_DEFINE); w.push_back(uint32_t(12 + sh.bytecode.size() * 4));
            w.push_back(0); w.push_back(shid); w.push_back(type);
            w.insert(w.end(), sh.bytecode.begin(), sh.bytecode.end());
        }
    };
    defineAll(SVGA3D_SHADERTYPE_VS, m_vertexShaders);
    defineAll(SVGA3D_SHADERTYPE_PS, m_pixelShaders);
    packet(SVGA_3D_CMD_SET_SHADER, {0, uint32_t(SVGA3D_SHADERTYPE_VS), m_boundVS});
    packet(SVGA_3D_CMD_SET_SHADER, {0, uint32_t(SVGA3D_SHADERTYPE_PS), m_boundPS});
}

Svga3VlknStatus VlknContext::setTextureImpl(uint32_t stage, uint32_t sid) {
    if (stage >= SVGA3_MAX_TEXTURE_STAGES) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (m_stages[stage].sid != sid) {
        if (m_inRenderPass && sid != SVGA3D_INVALID_ID) {
            VlknSurface *s = m_surfaceMgr ? m_surfaceMgr->getSurface(sid) : nullptr;
            if (s && s->image() && s->currentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                endRenderPassIfActive();
            }
        }
        m_stages[stage].sid = sid;
        m_stages[stage].samplerDirty = true;
    }
    m_descriptorSetDirty = true;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setTextureStageStateImpl(uint32_t stage, SVGA3dTextureStateName name, uint32_t value) {
    if (stage >= SVGA3_MAX_TEXTURE_STAGES) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    TextureStageState &s = m_stages[stage];
    m_descriptorSetDirty = true;
    switch (name) {
        case SVGA3D_TS_COLOROP:
            if (value==SVGA3D_TC_DISABLE || (stage==0 && value==SVGA3D_TC_MODULATE)) {
                s.combinerEnabled=value!=SVGA3D_TC_DISABLE;
                break;
            }
            log_msg("[libqemu_svga3d] Unsupported fixed-function texture combiner stage=%u op=%u\n",stage,value);
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        case SVGA3D_TS_ALPHAOP:
            if ((stage==0 && value==SVGA3D_TC_MODULATE) || (stage>0 && value==SVGA3D_TC_DISABLE)) break;
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        case SVGA3D_TS_COLORARG1: case SVGA3D_TS_ALPHAARG1:
            if (value!=SVGA3D_TA_TEXTURE) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            break;
        case SVGA3D_TS_COLORARG2: case SVGA3D_TS_ALPHAARG2:
            if (value!=SVGA3D_TA_DIFFUSE) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            break;
        case SVGA3D_TS_TEXCOORDINDEX:
            if (stage==0 && value) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            break;
        case SVGA3D_TS_TEXTURETRANSFORMFLAGS:
            if (value) {
                log_msg("[libqemu_svga3d] Fixed-function texture transforms are unsupported\n");
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            break;
        case SVGA3D_TS_GAMMA: {
            float gamma; memcpy(&gamma, &value, sizeof(gamma));
            if (gamma != 1.0f && (!std::isfinite(gamma) || std::fabs(gamma - 2.2f) > 0.001f))
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            s.srgb = gamma != 1.0f;
            break;
        }
        case SVGA3D_TS_BORDERCOLOR:
            s.borderColor = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_ADDRESSU:
            s.addressU = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_ADDRESSV:
            s.addressV = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_ADDRESSW:
            s.addressW = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_MINFILTER:
            s.minFilter = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_MAGFILTER:
            s.magFilter = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_MIPFILTER:
            s.mipFilter = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_TEXTURE_MIPMAP_LEVEL:
            s.minMipLevel = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_TEXTURE_ANISOTROPIC_LEVEL:
            s.maxAnisotropy = value;
            s.samplerDirty = true;
            break;
        case SVGA3D_TS_TEXTURE_LOD_BIAS: {
            union { uint32_t u; float f; } u;
            u.u = value;
            s.mipLodBias = u.f;
            s.samplerDirty = true;
            break;
        }
        default:
            break;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setViewportImpl(const SVGA3dRect *rect) {
    if (!rect) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const auto &limits = m_backend->properties().limits;
    const float x = (float)(int32_t)rect->x;
    const float y = (float)(int32_t)rect->y;
    const float w = (float)rect->w;
    const float h = (float)rect->h;
    if (rect->w > limits.maxViewportDimensions[0] ||
        rect->h > limits.maxViewportDimensions[1] ||
        x + 0.5f < limits.viewportBoundsRange[0] ||
        y + 0.5f < limits.viewportBoundsRange[0] ||
        x + 0.5f + w > limits.viewportBoundsRange[1] ||
        y + 0.5f + h > limits.viewportBoundsRange[1]) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    m_viewportExplicit = true;
    m_viewport.x = x;
    m_viewport.y = y;
    m_viewport.width = w;
    m_viewport.height = h;
    m_viewport.minDepth = m_zRange.min;
    m_viewport.maxDepth = m_zRange.max;
    if (!m_scissorExplicit && !renderState(SVGA3D_RS_SCISSORTESTENABLE)) {
        m_scissor.offset.x = rect->x;
        m_scissor.offset.y = rect->y;
        m_scissor.extent.width = rect->w;
        m_scissor.extent.height = rect->h;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setScissorRectImpl(const SVGA3dRect *rect) {
    if (!rect) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    m_scissorExplicit = true;
    m_scissor.offset.x = (int32_t)rect->x;
    m_scissor.offset.y = (int32_t)rect->y;
    m_scissor.extent.width = rect->w;
    m_scissor.extent.height = rect->h;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setTransform(SVGA3dTransformType type, const float matrix[16]) {
    if (!matrix || (uint32_t)type >= SVGA3D_TRANSFORM_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (type>=SVGA3D_TRANSFORM_TEXTURE0 && type<=SVGA3D_TRANSFORM_TEXTURE7)
        log_msg("[libqemu_svga3d] Texture matrix stored inactive; enabling FF texture transforms is unsupported\n");
    std::array<float, 16> mat;
    std::copy(matrix, matrix + 16, mat.begin());
    m_transforms[(uint32_t)type] = mat;
    if (m_boundVS == SVGA3D_INVALID_ID) {
        m_constantsDirty = true;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::getTransform(SVGA3dTransformType type, float outMatrix[16]) const {
    if (!outMatrix) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    auto it = m_transforms.find((uint32_t)type);
    if (it == m_transforms.end()) {
        memset(outMatrix, 0, sizeof(float) * 16);
        outMatrix[0] = outMatrix[5] = outMatrix[10] = outMatrix[15] = 1.0f;
        return SVGA3_VLKN_SUCCESS;
    }
    std::copy(it->second.begin(), it->second.end(), outMatrix);
    return SVGA3_VLKN_SUCCESS;
}

std::array<float, 16> VlknContext::getTransformOrDefault(SVGA3dTransformType type) const {
    auto it = m_transforms.find((uint32_t)type);
    if (it != m_transforms.end()) {
        return it->second;
    }
    std::array<float, 16> identity = {};
    identity[0] = identity[5] = identity[10] = identity[15] = 1.0f;
    return identity;
}

static std::array<float, 16> multiplyMatrix4x4(const std::array<float, 16> &a, const std::array<float, 16> &b) {
    std::array<float, 16> r = {};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a[i * 4 + k] * b[k * 4 + j];
            }
            r[i * 4 + j] = sum;
        }
    }
    return r;
}

Svga3VlknStatus VlknContext::setZRange(const SVGA3dZRange *zRange) {
    if (!zRange || !std::isfinite(zRange->min) || !std::isfinite(zRange->max)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    m_zRange = {std::clamp(zRange->min,0.0f,1.0f), std::clamp(zRange->max,0.0f,1.0f)};
    m_viewport.minDepth = m_zRange.min;
    m_viewport.maxDepth = m_zRange.max;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setClipPlane(uint32_t index, const float plane[4]) {
    if (index >= 6 || !plane) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    memcpy(m_clipPlanes[index].plane, plane, sizeof(float) * 4);
    m_clipPlanes[index].enabled = true;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::getClipPlane(uint32_t index, float outPlane[4]) const {
    if (index >= 6 || !outPlane) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    memcpy(outPlane, m_clipPlanes[index].plane, sizeof(float) * 4);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setMaterial(SVGA3dFace face, const SVGA3dMaterial *mat) {
    if (!mat) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (face == SVGA3D_FACE_FRONT || face == SVGA3D_FACE_FRONT_BACK) {
        m_materials[0] = *mat;
    }
    if (face == SVGA3D_FACE_BACK || face == SVGA3D_FACE_FRONT_BACK) {
        m_materials[1] = *mat;
    }
    return SVGA3_VLKN_SUCCESS;
}

const SVGA3dMaterial* VlknContext::getMaterial(SVGA3dFace face) const {
    if (face == SVGA3D_FACE_BACK) return &m_materials[1];
    return &m_materials[0];
}

Svga3VlknStatus VlknContext::setLightData(uint32_t index, const SVGA3dLightData *data) {
    if (index >= 8 || !data) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    m_lights[index].data = *data;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setLightEnabled(uint32_t index, uint32_t enabled) {
    if (index >= 8) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (enabled) {
        log_msg("[libqemu_svga3d] Fixed-function lights are unsupported\n");
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    m_lights[index].enabled = (enabled != 0);
    return SVGA3_VLKN_SUCCESS;
}

bool VlknContext::isLightEnabled(uint32_t index) const {
    if (index >= 8) return false;
    return m_lights[index].enabled;
}

Svga3VlknStatus VlknContext::defineShader(uint32_t shid, SVGA3dShaderType type, const uint32_t *bytecode, uint32_t numDwords) {
    if (!bytecode || numDwords == 0) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    /* Reject unknown shader types instead of silently treating them as PS. */
    if (type != SVGA3D_SHADERTYPE_VS && type != SVGA3D_SHADERTYPE_PS) {
        log_msg("[libqemu_svga3d] defineShader error: bad shader type %u\n", (unsigned)type);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    auto &table = (type == SVGA3D_SHADERTYPE_VS) ? m_vertexShaders : m_pixelShaders;
    auto it = table.find(shid);
    /* Cap the shader table: without a limit a guest can define an
     * unbounded number of shaders and exhaust host memory. */
    if (it == table.end() && table.size() >= SVGA3_MAX_SHADERS_PER_CONTEXT) {
        log_msg("[libqemu_svga3d] defineShader error: shader table full (%zu)\n", table.size());
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    // Identical redefinitions retain the translated module, depth variants,
    // and dependent pipelines. Byte-for-byte equality avoids hash collisions.
    // Failed depth variants borrow the base module: retain redefinition's retry
    // behavior rather than permanently caching a transient allocation failure.
    if (it != table.end() && it->second.bytecode.size() == numDwords &&
        std::equal(it->second.bytecode.begin(), it->second.bytecode.end(), bytecode) &&
        std::none_of(it->second.depthVariants.begin(), it->second.depthVariants.end(),
                     [&](const auto &entry) { return entry.second == it->second.module; })) {
        if (auto *c = m_backend->performanceCounters()) ++c->identicalShaderDefinitions;
        return SVGA3_VLKN_SUCCESS;
    }
    if (it != table.end()) {
        /* Only flush if cached pipelines actually reference this shader.
         * A redefine with no dependent pipelines needs no queue drain;
         * flushing unconditionally would stall the draw/shader-creation
         * path on every redefine. */
        bool hasDependentPipelines = false;
        for (const auto &entry : m_pipelineCache) {
            bool usesShader = (type == SVGA3D_SHADERTYPE_VS) ? (entry.first.boundVS == shid)
                                                             : (entry.first.boundPS == shid);
            if (usesShader) {
                hasDependentPipelines = true;
                break;
            }
        }
        if (hasDependentPipelines) {
            /* Pipelines can remain referenced by recorded draw commands.
             * Complete those commands before evicting their cached pipelines. */
            endRenderPassIfActive();
            Svga3VlknStatus flushStatus = m_backend->flushCommandBuffer();
            if (flushStatus != SVGA3_VLKN_SUCCESS) return flushStatus;
            /* Evict before destroying the module so a later draw cannot hit a
             * pipeline cache entry built from the old shader. */
            for (auto pcIt = m_pipelineCache.begin(); pcIt != m_pipelineCache.end(); ) {
                bool usesShader = (type == SVGA3D_SHADERTYPE_VS) ? (pcIt->first.boundVS == shid)
                                                                 : (pcIt->first.boundPS == shid);
                if (usesShader) {
                    if (pcIt->second) {
                        m_backend->dispatch().vkDestroyPipeline(m_backend->device(), pcIt->second, nullptr);
                    }
                    pcIt = m_pipelineCache.erase(pcIt);
                } else {
                    ++pcIt;
                }
            }
        }
        if (it->second.module && it->second.module != m_defaultVS && it->second.module != m_defaultFS) {
            m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), it->second.module, nullptr);
        }
        for (auto &variant : it->second.depthVariants) {
            /* Failed variants borrow the base module; they do not own it. */
            if (variant.second && variant.second != it->second.module) {
                m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), variant.second, nullptr);
            }
        }
        /* Redefine replaces the old shader: release its aggregate budget
         * first so the new reservation is not charged on top of it. */
        m_backend->resourceBudgets().releaseShaderBytes(shaderBudgetBytes(it->second));
        m_backend->resourceBudgets().releaseShaderModules(shaderBudgetModules(it->second));
        table.erase(it);
    }

    /* Aggregate device budget: reject before translating or creating the
     * module, so a guest cannot exhaust host memory with many
     * per-object-legal shaders. */
    uint64_t newBytecodeBytes = (uint64_t)numDwords * sizeof(uint32_t);
    if (!m_backend->resourceBudgets().tryReserveShaderBytes(newBytecodeBytes)) {
        log_msg("[libqemu_svga3d] defineShader error: aggregate shader bytecode budget exhausted (shid=%u)\n",
                shid);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    if (!m_backend->resourceBudgets().tryReserveShaderModules(1)) {
        m_backend->resourceBudgets().releaseShaderBytes(newBytecodeBytes);
        log_msg("[libqemu_svga3d] defineShader error: aggregate shader module budget exhausted (shid=%u)\n",
                shid);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    /* Exception-safe release of the reservation on every failure path
     * below; committed once the shader lands in the table. */
    struct ShaderBudgetGuard {
        VlknBackend *backend;
        uint64_t bytes;
        bool active = true;
        ~ShaderBudgetGuard() {
            if (active && backend) {
                backend->resourceBudgets().releaseShaderBytes(bytes);
                backend->resourceBudgets().releaseShaderModules(1);
            }
        }
    } budgetGuard{m_backend, newBytecodeBytes};

    Svga3Shader shader;
    shader.shid = shid;
    shader.type = type;
    shader.bytecode.assign(bytecode, bytecode + numDwords);
    shader.inputLocationMask = 0;

    static const uint32_t SPIRV_MAGIC = 0x07230203;
    /* Raw guest SPIR-V passthrough: the D3D9 translator is bypassed
     * entirely and guest bytes go straight into vkCreateShaderModule,
     * exposing the host Vulkan driver's SPIR-V parser to the guest.
     * Rejected unconditionally in production builds. To enable for local
     * development only, compile with -DSVGA3_VLKN_DEV_ALLOW_GUEST_SPIRV.
     * There is intentionally no runtime (environment variable) escape:
     * a guest that can set host environment variables has already won. */
#ifdef SVGA3_VLKN_DEV_ALLOW_GUEST_SPIRV
    static const bool allowGuestSpirv = true;
#else
    static const bool allowGuestSpirv = false;
#endif
    if (bytecode[0] == SPIRV_MAGIC) {
        if (!allowGuestSpirv) {
            log_msg("[libqemu_svga3d] defineShader error: raw guest SPIR-V rejected (dev-only gate)\n");
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        VkShaderModuleCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = numDwords * sizeof(uint32_t);
        info.pCode = bytecode;
        VkResult res = m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &info, nullptr, &shader.module);
        if (res != VK_SUCCESS) {
            return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
        }
    } else {
        std::vector<uint32_t> spirv;
        std::string err;
        uint32_t inMask = 0;
        Svga3VlknStatus st = svga3_translate_shader_d3d9(type, bytecode, numDwords, spirv, err, &inMask, 0, &shader.hasBytecodeKill, &shader.writesDepth);
        if (st != SVGA3_VLKN_SUCCESS) {
            log_msg("[libqemu_svga3d] shader translation failed cid=%u shid=%u type=%u: %s\n", m_cid, shid, type, err.c_str());
            return st;
        }
        // Walk validated SM2/3 instruction boundaries to retain sampler types.
        for (uint32_t pc = 1; pc < numDwords;) {
            const uint32_t token = bytecode[pc], op = token & 0xFFFF;
            if (op == 0xFFFF) break;
            if (op == 0xFFFE) { pc += 1 + ((token >> 16) & 0x7FFF); continue; }
            uint32_t length = (token >> 24) & 15;
            if (op == 31 && length == 2 && pc + 2 < numDwords) {
                const uint32_t reg = bytecode[pc+2];
                const uint32_t type = ((reg >> 28) & 7) | ((reg >> 8) & 0x18);
                if (type == 10 && (reg & 0x7FF) < 16)
                {
                    /* Type 0 (SVGA3DSAMP_UNKNOWN) is translated as 2D; record
                     * it as 2D so draw-time checks see the same dimension. */
                    const uint32_t dimension = (bytecode[pc+1] >> 27) & 15;
                    shader.samplerDimensions[reg & 0x7FF] = dimension ? dimension : 2;
                }
            }
            if (!length) break;
            pc += 1 + length;
        }
        uint32_t maxAttributes=std::min(32u,m_backend->properties().limits.maxVertexInputAttributes);
        if (type==SVGA3D_SHADERTYPE_VS && maxAttributes<32 && (inMask>>maxAttributes)) {
            log_msg("[libqemu_svga3d] Shader input locations exceed the host vertex attribute limit\n");
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        shader.inputLocationMask = inMask;
        shader.hasFragmentSideEffects = shader.hasBytecodeKill || shader.writesDepth;

        VkShaderModuleCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = spirv.size() * sizeof(uint32_t);
        info.pCode = spirv.data();
        VkResult res = m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &info, nullptr, &shader.module);
        if (res != VK_SUCCESS) {
            return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
        }
    }

    table[shid] = std::move(shader);
    budgetGuard.active = false;

    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::destroyShader(uint32_t shid, SVGA3dShaderType type) {
    auto &table = (type == SVGA3D_SHADERTYPE_VS) ? m_vertexShaders : m_pixelShaders;
    auto it = table.find(shid);
    if (it == table.end()) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }
    /* Only flush if cached pipelines actually reference this shader.
     * A destroy with no dependent pipelines needs no queue drain. */
    bool hasDependentPipelines = false;
    for (const auto &entry : m_pipelineCache) {
        bool usesShader = (type == SVGA3D_SHADERTYPE_VS) ? (entry.first.boundVS == shid)
                                                         : (entry.first.boundPS == shid);
        if (usesShader) {
            hasDependentPipelines = true;
            break;
        }
    }
    if (hasDependentPipelines) {
        /* Wait for recorded users before evicting the cached pipeline. */
        endRenderPassIfActive();
        Svga3VlknStatus flushStatus = m_backend->flushCommandBuffer();
        if (flushStatus != SVGA3_VLKN_SUCCESS) return flushStatus;
        for (auto pcIt = m_pipelineCache.begin(); pcIt != m_pipelineCache.end(); ) {
            bool usesShader = (type == SVGA3D_SHADERTYPE_VS) ? (pcIt->first.boundVS == shid)
                                                             : (pcIt->first.boundPS == shid);
            if (usesShader) {
                if (pcIt->second) {
                    m_backend->dispatch().vkDestroyPipeline(m_backend->device(), pcIt->second, nullptr);
                }
                pcIt = m_pipelineCache.erase(pcIt);
            } else {
                ++pcIt;
            }
        }
    }
    if (it->second.module && it->second.module != m_defaultVS && it->second.module != m_defaultFS) {
        m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), it->second.module, nullptr);
    }
    for (auto &variant : it->second.depthVariants) {
        /* Failed variants borrow the base module; they do not own it. */
        if (variant.second && variant.second != it->second.module) {
            m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), variant.second, nullptr);
        }
    }
    m_backend->resourceBudgets().releaseShaderBytes(shaderBudgetBytes(it->second));
    m_backend->resourceBudgets().releaseShaderModules(shaderBudgetModules(it->second));
    table.erase(it);
    if (type == SVGA3D_SHADERTYPE_VS && m_boundVS == shid) {
        m_boundVS = SVGA3D_INVALID_ID;
        m_constantsDirty = true;
    }
    if (type == SVGA3D_SHADERTYPE_PS && m_boundPS == shid) m_boundPS = SVGA3D_INVALID_ID;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setShader(SVGA3dShaderType type, uint32_t shid) {
    if (shid == SVGA3D_INVALID_ID) {
        if (type == SVGA3D_SHADERTYPE_VS) {
            if (m_boundVS != SVGA3D_INVALID_ID) m_constantsDirty = true;
            m_boundVS = SVGA3D_INVALID_ID;
        } else {
            m_boundPS = SVGA3D_INVALID_ID;
        }
        return SVGA3_VLKN_SUCCESS;
    }
    const auto &table = (type == SVGA3D_SHADERTYPE_VS) ? m_vertexShaders : m_pixelShaders;
    if (table.find(shid) == table.end()) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }
    if (type == SVGA3D_SHADERTYPE_VS) {
        if (m_boundVS != shid) m_constantsDirty = true;
        m_boundVS = shid;
    } else {
        m_boundPS = shid;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::setShaderConst(uint32_t reg, SVGA3dShaderType type, SVGA3dShaderConstType ctype, const uint32_t values[4]) {
    if (!values) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    ShaderConstantBank &bank = (type == SVGA3D_SHADERTYPE_VS) ? m_vsConsts : m_psConsts;

    if (ctype == SVGA3D_CONST_TYPE_FLOAT) {
        if (reg >= 256) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (memcmp(bank.floatConsts[reg], values, sizeof(bank.floatConsts[reg])) == 0)
            return SVGA3_VLKN_SUCCESS;
        const float *f = reinterpret_cast<const float*>(values);
        bank.floatConsts[reg][0] = f[0];
        bank.floatConsts[reg][1] = f[1];
        bank.floatConsts[reg][2] = f[2];
        bank.floatConsts[reg][3] = f[3];
    } else if (ctype == SVGA3D_CONST_TYPE_INT) {
        if (reg >= 16) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (memcmp(bank.intConsts[reg], values, sizeof(bank.intConsts[reg])) == 0)
            return SVGA3_VLKN_SUCCESS;
        const int32_t *i = reinterpret_cast<const int32_t*>(values);
        bank.intConsts[reg][0] = i[0];
        bank.intConsts[reg][1] = i[1];
        bank.intConsts[reg][2] = i[2];
        bank.intConsts[reg][3] = i[3];
    } else if (ctype == SVGA3D_CONST_TYPE_BOOL) {
        if (reg >= 16) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (((bank.boolConsts >> reg) & 1u) == (values[0] != 0))
            return SVGA3_VLKN_SUCCESS;
        if (values[0]) {
            bank.boolConsts |= (1u << reg);
        } else {
            bank.boolConsts &= ~(1u << reg);
        }
    } else {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    m_constantsDirty = true;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::getShaderConst(uint32_t reg, SVGA3dShaderType type, SVGA3dShaderConstType ctype, uint32_t outValues[4]) const {
    if (!outValues) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const ShaderConstantBank &bank = (type == SVGA3D_SHADERTYPE_VS) ? m_vsConsts : m_psConsts;

    if (ctype == SVGA3D_CONST_TYPE_FLOAT) {
        if (reg >= 256) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        memcpy(outValues, bank.floatConsts[reg], sizeof(float) * 4);
    } else if (ctype == SVGA3D_CONST_TYPE_INT) {
        if (reg >= 16) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        memcpy(outValues, bank.intConsts[reg], sizeof(int32_t) * 4);
    } else if (ctype == SVGA3D_CONST_TYPE_BOOL) {
        if (reg >= 16) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        outValues[0] = (bank.boolConsts & (1u << reg)) ? 1 : 0;
        outValues[1] = outValues[2] = outValues[3] = 0;
    } else {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    return SVGA3_VLKN_SUCCESS;
}

uint32_t VlknContext::getBoundShader(SVGA3dShaderType type) const {
    return (type == SVGA3D_SHADERTYPE_VS) ? m_boundVS : m_boundPS;
}

bool VlknContext::hasShader(uint32_t shid, SVGA3dShaderType type) const {
    const auto &table = (type == SVGA3D_SHADERTYPE_VS) ? m_vertexShaders : m_pixelShaders;
    return table.find(shid) != table.end();
}

VkSampler VlknContext::getOrCreateSampler(uint32_t stage) {
    TextureStageState &s = m_stages[stage];
    VlknSurface *surf = m_surfaceMgr ? m_surfaceMgr->getSurface(s.sid) : nullptr;
    const float maxLodBias = m_backend->properties().limits.maxSamplerLodBias > 0.0f
        ? m_backend->properties().limits.maxSamplerLodBias : 16.0f;
    const float clampedLodBias = std::isfinite(s.mipLodBias)
        ? std::clamp(s.mipLodBias, -maxLodBias, maxLodBias) : 0.0f;
    uint32_t lodBits;
    memcpy(&lodBits, &clampedLodBias, sizeof(lodBits));
    const std::array<uint32_t, 11> key{{s.addressU, s.addressV, s.addressW,
        s.minFilter, s.magFilter, s.mipFilter, s.maxAnisotropy, lodBits,
        surf ? surf->mipLevels() : 0, s.borderColor, s.minMipLevel}};
    auto cached = m_samplerCache.find(key);
    if (cached != m_samplerCache.end()) {
        s.sampler = cached->second;
        s.samplerDirty = false;
        return s.sampler;
    }
    /* Recorded draws and immutable descriptors retain their samplers. */
    s.sampler = VK_NULL_HANDLE;

    VkSamplerCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = (s.magFilter >= SVGA3D_TEX_FILTER_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter = (s.minFilter >= SVGA3D_TEX_FILTER_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = (s.mipFilter >= SVGA3D_TEX_FILTER_LINEAR) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    const auto addressMode = [&](uint32_t mode) {
        return mode == SVGA3D_TEX_ADDRESS_MIRRORONCE ? m_backend->mirrorOnceAddressMode() :
            ::svga3_texture_address_to_vk((SVGA3dTextureAddress)mode);
    };
    info.addressModeU = addressMode(s.addressU);
    info.addressModeV = addressMode(s.addressV);
    info.addressModeW = addressMode(s.addressW);
    VkSamplerCustomBorderColorCreateInfoEXT border = {};
    border.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
    border.format = VK_FORMAT_UNDEFINED;
    border.customBorderColor.float32[0] = ((s.borderColor >> 16) & 255) / 255.0f;
    border.customBorderColor.float32[1] = ((s.borderColor >> 8) & 255) / 255.0f;
    border.customBorderColor.float32[2] = (s.borderColor & 255) / 255.0f;
    border.customBorderColor.float32[3] = ((s.borderColor >> 24) & 255) / 255.0f;
    if (s.borderColor == 0) info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    else if (s.borderColor == 0xFF000000) info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    else if (s.borderColor == 0xFFFFFFFF) info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    else if (m_backend->customBorderColors()) {
        info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        info.pNext = &border;
    }
    info.mipLodBias = clampedLodBias;
    info.anisotropyEnable = m_backend->features().samplerAnisotropy &&
        s.minFilter == SVGA3D_TEX_FILTER_ANISOTROPIC && s.maxAnisotropy > 1;
    info.maxAnisotropy = std::clamp(float(s.maxAnisotropy),1.0f,
        std::max(1.0f,m_backend->properties().limits.maxSamplerAnisotropy));
    info.minLod = float(std::min(s.minMipLevel, surf ? surf->mipLevels()-1 : 16u));
    /* Clamp maxLod to the image's own level count when mipmapping is in
     * use; the sampled view's current level count is timing-dependent
     * (it expands as levels are produced) and must not pin LOD to 0. */
    if (s.mipFilter == SVGA3D_TEX_FILTER_NONE || (surf && surf->mipLevels() <= 1)) {
        info.maxLod = info.minLod;
    } else if (surf && surf->mipLevels() > 1) {
        info.maxLod = (float)(surf->mipLevels() - 1);
    } else {
        info.maxLod = 16.0f;
    }

    auto result = m_backend->dispatch().vkCreateSampler(m_backend->device(), &info, nullptr, &s.sampler);
    if (result != VK_SUCCESS && info.anisotropyEnable) {
        s.sampler = VK_NULL_HANDLE;
        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        result = m_backend->dispatch().vkCreateSampler(m_backend->device(), &info, nullptr, &s.sampler);
    }
    if (result != VK_SUCCESS) s.sampler = VK_NULL_HANDLE;
    if (s.sampler) m_samplerCache.emplace(key, s.sampler);
    s.samplerDirty = !s.sampler;
    return s.sampler;
}

Svga3VlknStatus VlknContext::ensureRenderPassActive(uint32_t clearFlags, uint32_t clearColor,
                                                 float clearDepth, uint32_t clearStencil) {
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (m_inRenderPass) {
        if (m_backend && m_backend->isRenderPassActive() && m_backend->cmdBufferRecording() &&
            m_renderPassRecordingSerial == m_backend->recordingSerial()) {
            return SVGA3_VLKN_SUCCESS;
        }
        m_inRenderPass = false;
        m_renderPassRecordingSerial = 0;
    }

    VlknSurface *colorSurf = m_surfaceMgr->getSurface(m_renderTargets[0].sid);
    VlknSurface *depthSurf = m_surfaceMgr->getSurface(m_depthStencilTarget.sid);

    static uint32_t erp_count = 0;
    erp_count++;
    if (erp_count <= 5 || (erp_count % 500) == 0) {
        log_msg("[libqemu_svga3d] ensureRenderPassActive #%u: colorSid=%u (surf=%p), depthSid=%u (surf=%p)\n",
                erp_count, m_renderTargets[0].sid, colorSurf, m_depthStencilTarget.sid, depthSurf);
    }

    std::array<VlknSurface *, 4> colorSurfs = {};
    std::array<VkFormat, 4> colorFormats = {};
    std::array<VkImageView, 4> colorViews = {};
    std::array<uint32_t, 4> colorSids = {};
    bool anyColor = false;
    for (uint32_t i = 0; i < 4; ++i) {
        colorSids[i] = m_renderTargets[i].sid;
        colorSurfs[i] = m_surfaceMgr->getSurface(colorSids[i]);
        if (!colorSurfs[i]) continue;
        anyColor = true;
        float outputGamma = 1.0f;
        if (m_renderStatesPresent.test(SVGA3D_RS_OUTPUTGAMMA))
            memcpy(&outputGamma, &m_renderStates[SVGA3D_RS_OUTPUTGAMMA], sizeof(outputGamma));
        bool srgb = std::fabs(outputGamma - 2.2f) <= 0.001f;
        colorFormats[i] = colorSurfs[i]->viewFormat(srgb);
        colorViews[i] = colorSurfs[i]->getRenderTargetView(m_renderTargets[i].mipmap, m_renderTargets[i].face, srgb);
        if (!colorViews[i]) return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    }
    VkFormat depthFmt = depthSurf ? depthSurf->vkFormat() : VK_FORMAT_UNDEFINED;

    if (!anyColor && depthFmt == VK_FORMAT_UNDEFINED) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    m_activeRenderPass = m_backend->getOrCreateRenderPass(colorFormats, depthFmt, clearFlags);
    if (m_activeRenderPass == VK_NULL_HANDLE) {
        log_msg("[libqemu_svga3d] ensureRenderPassActive error: render pass creation failed\n");
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }

    /* Build Framebuffer */
    uint32_t fbWidth = 800;
    uint32_t fbHeight = 600;
    if (colorSurf) {
        /* The framebuffer extent must match the attached mip level, not
         * the base level: an oversized framebuffer/render area against a
         * smaller mip view misregisters rendering into that level. */
        if (const SurfaceMipLevel *mi = colorSurf->getMipInfo(m_renderTargets[0].mipmap)) {
            fbWidth = mi->width;
            fbHeight = mi->height;
        } else {
            fbWidth = colorSurf->width();
            fbHeight = colorSurf->height();
        }
    } else if (depthSurf) {
        if (const SurfaceMipLevel *mi = depthSurf->getMipInfo(m_depthStencilTarget.mipmap)) {
            fbWidth = mi->width;
            fbHeight = mi->height;
        } else {
            fbWidth = depthSurf->width();
            fbHeight = depthSurf->height();
        }
    }

    // Every attached view constrains the framebuffer extent, including holes at location 0.
    bool extentSet = colorSurf || depthSurf;
    for (uint32_t i = 0; i < 4; ++i) {
        if (!colorSurfs[i]) continue;
        const auto *mi = colorSurfs[i]->getMipInfo(m_renderTargets[i].mipmap);
        if (!mi) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        fbWidth = extentSet ? std::min(fbWidth, mi->width) : mi->width;
        fbHeight = extentSet ? std::min(fbHeight, mi->height) : mi->height;
        extentSet = true;
    }
    VkImageView colorView = colorSurf ? colorSurf->getRenderTargetView(m_renderTargets[0].mipmap, m_renderTargets[0].face) : VK_NULL_HANDLE;
    VkImageView depthView = depthSurf ? depthSurf->getRenderTargetView(m_depthStencilTarget.mipmap, m_depthStencilTarget.face) : VK_NULL_HANDLE;

    FramebufferKey fbKey = { colorSids, m_depthStencilTarget.sid,
                             m_activeRenderPass, colorViews, depthView, fbWidth, fbHeight };
    auto fbIt = m_framebufferCache.find(fbKey);
    if (fbIt != m_framebufferCache.end()) {
        m_activeFramebuffer = fbIt->second;
    } else {
        if (m_framebufferCache.size() >= 128) {
            endRenderPassIfActive();
            Svga3VlknStatus fst = m_backend->flushCommandBuffer();
            if (fst != SVGA3_VLKN_SUCCESS) return fst;
            for (auto &pair : m_framebufferCache) {
                if (pair.second != VK_NULL_HANDLE) {
                    m_backend->dispatch().vkDestroyFramebuffer(m_backend->device(), pair.second, nullptr);
                }
            }
            m_framebufferCache.clear();
        }

        VkImageView attachments[5];
        uint32_t attachCount = 0;
        for (auto view : colorViews) {
            if (view != VK_NULL_HANDLE) attachments[attachCount++] = view;
        }
        if (depthSurf && depthView != VK_NULL_HANDLE) {
            attachments[attachCount++] = depthView;
        }

        VkFramebufferCreateInfo fbInfo = {};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_activeRenderPass;
        fbInfo.attachmentCount = attachCount;
        fbInfo.pAttachments = attachments;
        fbInfo.width = fbWidth;
        fbInfo.height = fbHeight;
        fbInfo.layers = 1;

        VkFramebuffer newFb = VK_NULL_HANDLE;
        VkResult fbRes = m_backend->dispatch().vkCreateFramebuffer(m_backend->device(), &fbInfo, nullptr, &newFb);
        if (fbRes != VK_SUCCESS) {
            log_msg("[libqemu_svga3d] ERROR: vkCreateFramebuffer failed with %d\n", fbRes);
            return SVGA3_VLKN_ERROR_DEVICE_LOST;
        }

        m_framebufferCache[fbKey] = newFb;
        m_activeFramebuffer = newFb;
    }

    m_fbColorSid = m_renderTargets[0].sid;
    m_fbColorMip = m_renderTargets[0].mipmap;
    m_fbColorFace = m_renderTargets[0].face;
    m_fbColorView = colorView;
    m_fbDepthSid = m_depthStencilTarget.sid;
    m_fbDepthMip = m_depthStencilTarget.mipmap;
    m_fbDepthFace = m_depthStencilTarget.face;
    m_fbDepthView = depthView;
    m_fbWidth = fbWidth;
    m_fbHeight = fbHeight;

    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;

    for (auto surface : colorSurfs) {
        if (!surface) continue;
        if (surface->currentLayout() != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
            surface->transitionLayout(cb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        surface->markWritten();   /* also when the layout was already right */
    }

    if (depthSurf && depthSurf->currentLayout() != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
        depthSurf->transitionLayout(cb,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }

    for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
        if (m_stages[i].sid != SVGA3D_INVALID_ID) {
            VlknSurface *texSurf = m_surfaceMgr ? m_surfaceMgr->getSurface(m_stages[i].sid) : nullptr;
            if (texSurf && texSurf->image() && std::find(colorSurfs.begin(), colorSurfs.end(), texSurf) == colorSurfs.end() && texSurf != depthSurf) {
                if (texSurf->currentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    texSurf->transitionLayout(cb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
            }
        }
    }

    VkRenderPassBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    beginInfo.renderPass = m_activeRenderPass;
    beginInfo.framebuffer = m_activeFramebuffer;
    beginInfo.renderArea.offset.x = 0;
    beginInfo.renderArea.offset.y = 0;
    beginInfo.renderArea.extent.width = fbWidth;
    beginInfo.renderArea.extent.height = fbHeight;
    VkClearValue clearValues[5]{};
    if (clearFlags) {
        uint32_t count = 0;
        for (size_t i=0;i<colorViews.size();++i) if (colorViews[i] != VK_NULL_HANDLE)
            clearValues[count++].color = attachmentClearColor(clearColor, colorSurfs[i]->svgaFormat());
        if (depthSurf && depthView != VK_NULL_HANDLE)
            clearValues[count++].depthStencil = {clearDepth, clearStencil};
        beginInfo.clearValueCount = count;
        beginInfo.pClearValues = clearValues;
    }

    m_backend->cmdBeginRenderPass(cb, &beginInfo, VK_SUBPASS_CONTENTS_INLINE);
    m_inRenderPass = true;
    m_renderPassRecordingSerial = m_backend->recordingSerial();

    return SVGA3_VLKN_SUCCESS;
}

void VlknContext::endRenderPassIfActive() {
    if (m_inRenderPass) {
        /* A context may close only its own pass. Another context can have
         * started a pass after a backend flush made this state stale. */
        if (m_backend && m_backend->isRenderPassActive() && m_backend->cmdBufferRecording() &&
            m_renderPassRecordingSerial == m_backend->recordingSerial()) {
            VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
            if (!cb) { m_inRenderPass = false; return; }
            m_backend->cmdEndRenderPass(cb);
        }
        m_inRenderPass = false;
        m_renderPassRecordingSerial = 0;
    }
}

void VlknContext::retireDescriptorSetCache() {
    std::vector<VkDescriptorSet> sets;
    sets.reserve(m_descriptorSetCache.size());
    for (const auto &entry : m_descriptorSetCache) sets.push_back(entry.second);
    m_backend->retireDescriptorSets(std::move(sets));
    m_descriptorSetCache.clear();
    m_descriptorSet = VK_NULL_HANDLE;
    m_descriptorSetInitialized = false;
    m_descriptorSetDirty = true;
}

void VlknContext::clearDescriptorSetCache() {
    if (m_backend && m_backend->isDeviceLost()) return;
    if (!m_backend || m_descriptorSetCache.empty()) {
        m_descriptorSet = VK_NULL_HANDLE;
        m_descriptorSetInitialized = false;
        return;
    }

    std::vector<VkDescriptorSet> sets;
    sets.reserve(m_descriptorSetCache.size());
    for (const auto &entry : m_descriptorSetCache) {
        sets.push_back(entry.second);
    }
    if (m_backend->dispatch().vkFreeDescriptorSets) {
        m_backend->dispatch().vkFreeDescriptorSets(m_backend->device(), m_backend->descriptorPool(),
                                                    static_cast<uint32_t>(sets.size()), sets.data());
    }
    m_descriptorSetCache.clear();
    m_descriptorSet = VK_NULL_HANDLE;
    m_descriptorSetInitialized = false;
}

bool VlknContext::allocateConstantSlice(size_t size, size_t *offset) {
    const uint64_t completed = m_backend->completedSubmissionSerial();
    while (!m_constantRingMarks.empty() && m_constantRingMarks.front().first <= completed) {
        m_constantRingTail = m_constantRingMarks.front().second;
        m_constantRingMarks.pop_front();
    }
    if (m_constantRingMarks.empty()) m_constantRingCursor = m_constantRingTail = 0;
    if (size > m_constantRingSize) return false;
    /* Free space is [cursor, size) + [0, tail) when the cursor is ahead of
     * the tail, else [cursor, tail). Keep the cursor strictly behind the
     * tail so a full ring is never mistaken for an empty one. */
    size_t start = m_constantRingCursor;
    if (m_constantRingMarks.empty() || start >= m_constantRingTail) {
        if (start + size > m_constantRingSize) {
            if (!m_constantRingMarks.empty() && size >= m_constantRingTail) return false;
            start = 0;
        }
    } else if (start + size >= m_constantRingTail) {
        return false;
    }
    *offset = start;
    return true;
}

Svga3VlknStatus VlknContext::invalidateSurface(uint32_t sid) {
    endRenderPassIfActive();
    /* Recorded draws may still reference the surface through framebuffers
     * and descriptor sets. Retire those with the current command serial;
     * the surface's own image is retired the same way when destroyed. */
    retireDescriptorSetCache();
    m_descriptorSetDirty = true;

    /* A destroyed surface can belong to an inactive cached framebuffer.
     * Retire only its entries; unrelated targets remain reusable. */
    m_feedbackSnapshots.erase(sid);
    for (auto it = m_framebufferCache.begin(); it != m_framebufferCache.end();) {
        if (std::find(it->first.colorSid.begin(), it->first.colorSid.end(), sid) == it->first.colorSid.end() && it->first.depthSid != sid) {
            ++it;
            continue;
        }
        if (it->second == m_activeFramebuffer) {
            m_activeFramebuffer = VK_NULL_HANDLE;
            m_fbColorSid = SVGA3D_INVALID_ID;
            m_fbDepthSid = SVGA3D_INVALID_ID;
            m_fbColorView = VK_NULL_HANDLE;
            m_fbDepthView = VK_NULL_HANDLE;
        }
        m_backend->retireFramebuffer(it->second);
        it = m_framebufferCache.erase(it);
    }

    for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
        if (m_stages[i].sid == sid) {
            m_descriptorSetDirty = true;
            m_boundImageViews[i] = VK_NULL_HANDLE;
            m_boundSamplers[i] = VK_NULL_HANDLE;
        }
    }

    if (m_lastDrawnWindowSid == sid) {
        m_lastDrawnWindowSid = 0;
        m_hasDrawnToWindow = false;
    }
    return SVGA3_VLKN_SUCCESS;
}

static VkRect2D clipToFramebuffer(VkRect2D rect, uint32_t width, uint32_t height) {
    const int64_t x0 = std::clamp<int64_t>(rect.offset.x, 0, width);
    const int64_t y0 = std::clamp<int64_t>(rect.offset.y, 0, height);
    const int64_t x1 = std::clamp<int64_t>(int64_t(rect.offset.x) + rect.extent.width, 0, width);
    const int64_t y1 = std::clamp<int64_t>(int64_t(rect.offset.y) + rect.extent.height, 0, height);
    return {{int32_t(x0), int32_t(y0)}, {uint32_t(std::max<int64_t>(0, x1-x0)), uint32_t(std::max<int64_t>(0, y1-y0))}};
}

Svga3VlknStatus VlknContext::clear(SVGA3dClearFlag flags,
                                  uint32_t colorRGBA,
                                  float depth,
                                  uint32_t stencil,
                                  const SVGA3dRect *rects,
                                  uint32_t numRects)
{
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    bool wantColor = (flags & SVGA3D_CLEAR_COLOR) != 0;
    bool wantDepth = (flags & (SVGA3D_CLEAR_DEPTH | SVGA3D_CLEAR_STENCIL)) != 0;
    bool haveColor = false;
    for (auto &rt : m_renderTargets) {
        auto *surface = m_surfaceMgr->getSurface(rt.sid);
        haveColor |= surface && surface->image() && !surface->isDepthStencil();
    }
    auto *resolvedDepth = m_surfaceMgr->getSurface(m_depthStencilTarget.sid);
    bool haveDepth = resolvedDepth && resolvedDepth->image() && resolvedDepth->isDepthStencil();
    if (wantColor && !haveColor) flags = (SVGA3dClearFlag)(flags & ~SVGA3D_CLEAR_COLOR);
    if (wantDepth && !haveDepth) flags = (SVGA3dClearFlag)(flags & ~(SVGA3D_CLEAR_DEPTH | SVGA3D_CLEAR_STENCIL));
    auto *depthTarget = m_surfaceMgr->getSurface(m_depthStencilTarget.sid);
    if (!depthTarget || !(depthTarget->nativeAspectMask() & VK_IMAGE_ASPECT_STENCIL_BIT))
        flags = static_cast<SVGA3dClearFlag>(flags & ~SVGA3D_CLEAR_STENCIL);
    if (flags == 0) return SVGA3_VLKN_SUCCESS;

    // A full clear starting a pass can discard its old attachment contents.
    // Partial/scissored clears and clears inside an existing pass retain LOAD.
    const bool fullRect = !numRects || (numRects == 1 && rects &&
        rects[0].x == 0 && rects[0].y == 0 &&
        rects[0].w == m_viewport.width && rects[0].h == m_viewport.height);
    bool loadClear = !m_backend->isRenderPassActive() && fullRect &&
        m_viewport.x == 0 && m_viewport.y == 0 && m_viewport.width > 0 && m_viewport.height > 0;
    if (renderState(SVGA3D_RS_SCISSORTESTENABLE))
        loadClear &= m_scissor.offset.x == 0 && m_scissor.offset.y == 0 &&
            m_scissor.extent.width == m_viewport.width && m_scissor.extent.height == m_viewport.height;
    auto coversAttachment = [&](const RenderTargetBinding &target) {
        auto *surface = m_surfaceMgr->getSurface(target.sid);
        if (!surface) return true;
        const auto *mip = surface->getMipInfo(target.mipmap);
        return mip && mip->width == m_viewport.width && mip->height == m_viewport.height;
    };
    for (const auto &target : m_renderTargets) loadClear &= coversAttachment(target);
    loadClear &= coversAttachment(m_depthStencilTarget);
    Svga3VlknStatus rpStatus = ensureRenderPassActive(loadClear ? uint32_t(flags) : 0, colorRGBA, depth, stencil);
    if (rpStatus != SVGA3_VLKN_SUCCESS) return rpStatus;
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;

    VkClearAttachment attachments[5];
    uint32_t attachCount = 0;

    if (flags & SVGA3D_CLEAR_COLOR) for (uint32_t i = 0; i < 4; ++i) {
        if (!m_surfaceMgr->getSurface(m_renderTargets[i].sid)) continue;
        VkClearAttachment &a = attachments[attachCount++];
        a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        a.colorAttachment = i;
        const auto *target = m_surfaceMgr->getSurface(m_renderTargets[i].sid);
        a.clearValue.color = attachmentClearColor(colorRGBA, target->svgaFormat());
    }

    if ((flags & SVGA3D_CLEAR_DEPTH) || (flags & SVGA3D_CLEAR_STENCIL)) {
        VkClearAttachment &a = attachments[attachCount++];
        a.aspectMask = 0;
        if (flags & SVGA3D_CLEAR_DEPTH) a.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (flags & SVGA3D_CLEAR_STENCIL) a.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        a.colorAttachment = 0;
        a.clearValue.depthStencil.depth = depth;
        a.clearValue.depthStencil.stencil = stencil;
    }

    auto clippedClearRect = [&](VkRect2D rect) {
        rect = clipToFramebuffer(rect,m_fbWidth,m_fbHeight);
        if (!renderState(SVGA3D_RS_SCISSORTESTENABLE)) return rect;
        auto scissor = clipToFramebuffer(m_scissor,m_fbWidth,m_fbHeight);
        int64_t left = std::max(rect.offset.x, scissor.offset.x);
        int64_t top = std::max(rect.offset.y, scissor.offset.y);
        int64_t right = std::min(int64_t(rect.offset.x)+rect.extent.width,int64_t(scissor.offset.x)+scissor.extent.width);
        int64_t bottom = std::min(int64_t(rect.offset.y)+rect.extent.height,int64_t(scissor.offset.y)+scissor.extent.height);
        return VkRect2D{{int32_t(left),int32_t(top)},{uint32_t(std::max<int64_t>(0,right-left)),uint32_t(std::max<int64_t>(0,bottom-top))}};
    };
    std::vector<VkClearRect> clearRects;
    if (numRects > 0 && rects) {
        for (uint32_t i = 0; i < numRects; ++i) {
            VkClearRect r = {};
            r.rect.offset.x = (int32_t)rects[i].x;
            r.rect.offset.y = (int32_t)rects[i].y;
            r.rect.extent.width = rects[i].w;
            r.rect.extent.height = rects[i].h;
            r.baseArrayLayer = 0;
            r.layerCount = 1;
            r.rect = clippedClearRect(r.rect);
            if (r.rect.extent.width && r.rect.extent.height) clearRects.push_back(r);
        }
    } else {
        VkClearRect r = {};
        r.rect.offset.x = (int32_t)m_viewport.x;
        r.rect.offset.y = (int32_t)m_viewport.y;
        r.rect.extent.width = (uint32_t)m_viewport.width;
        r.rect.extent.height = (uint32_t)m_viewport.height;
        r.baseArrayLayer = 0;
        r.layerCount = 1;
        r.rect = clippedClearRect(r.rect);
        if (r.rect.extent.width && r.rect.extent.height) clearRects.push_back(r);
    }

    if (!loadClear && attachCount > 0 && !clearRects.empty()) {
        m_backend->dispatch().vkCmdClearAttachments(
            cb, attachCount, attachments, (uint32_t)clearRects.size(), clearRects.data()
        );
    }

    m_clearCount++;
    for (auto &rt : m_renderTargets) {
        if (m_surfaceMgr->getSurface(rt.sid)) {
            markWindowDrawn(rt.sid);
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

VkShaderModule VlknContext::defaultFragmentVariant(uint32_t kind, uint32_t remapMask) {
    VkShaderModule base = kind == 1 ? m_defaultFSTex : kind == 2 ? m_defaultFSTexPure : m_defaultFS;
    if (kind > 2) return base;
    const uint32_t variantKey = (kind << 8) | remapMask;
    auto found = m_defaultFsVariants.find(variantKey);
    if (found != m_defaultFsVariants.end()) return found->second;
    std::vector<uint32_t> spirv;
    std::string err;
    VkShaderModule module = VK_NULL_HANDLE;
    const auto &tokens = m_defaultPsTokens[kind];
    if (svga3_translate_shader_d3d9(SVGA3D_SHADERTYPE_PS, tokens.data(), uint32_t(tokens.size()), spirv, err,
            nullptr, 0, nullptr, nullptr, false, remapMask) == SVGA3_VLKN_SUCCESS) {
        VkShaderModuleCreateInfo info = {};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = spirv.size() * sizeof(uint32_t);
        info.pCode = spirv.data();
        if (m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &info, nullptr, &module) != VK_SUCCESS)
            module = VK_NULL_HANDLE;
    }
    if (module == VK_NULL_HANDLE) {
        log_msg("[libqemu_svga3d] built-in pixel shader variant %u/0x%x failed: %s\n", kind, remapMask, err.c_str());
        module = base;
    }
    /* At most three built-ins times two output remaps per context. */
    m_defaultFsVariants[variantKey] = module;
    return module;
}

VkPipeline VlknContext::getOrCreatePipeline(SVGA3dPrimitiveType primitiveType,
                                            const SVGA3dVertexDecl *decls,
                                            uint32_t numDecls,
                                            VkRenderPass renderPass)
{
    PipelineKey key = {};
    key.topology = (uint32_t)::svga3_primitive_to_vk(primitiveType);
    for (uint32_t i = 0; i < numDecls; ++i)
        key.pretransformed |= decls[i].identity.usage == SVGA3D_DECLUSAGE_POSITIONT;

    SVGA3dFillMode fm;
    fm.uintValue = renderState(SVGA3D_RS_FILLMODE);
    key.fillMode = m_backend->features().fillModeNonSolid ? fm.s.mode : uint32_t(SVGA3D_FILLMODE_FILL);

    VlknSurface *depthSurf = (m_depthStencilTarget.sid != SVGA3D_INVALID_ID && m_surfaceMgr)
        ? m_surfaceMgr->getSurface(m_depthStencilTarget.sid) : nullptr;
    bool hasDepthAttachment = (depthSurf != nullptr);
    key.cullMode = renderState(SVGA3D_RS_CULLMODE);
    key.depthClamp = !renderState(SVGA3D_RS_CLIPPING) && m_backend->features().depthClamp;
    key.lineWidthBits = renderState(SVGA3D_RS_LINEWIDTH);
    key.depthTestEnable = hasDepthAttachment ? renderState(SVGA3D_RS_ZENABLE) : 0;
    key.depthBiasEnable = hasDepthAttachment &&
        ((renderState(SVGA3D_RS_DEPTHBIAS) & 0x7fffffffu) ||
         (renderState(SVGA3D_RS_SLOPESCALEDEPTHBIAS) & 0x7fffffffu));
    key.depthWriteEnable = hasDepthAttachment ? renderState(SVGA3D_RS_ZWRITEENABLE) : 0;
    key.depthFunc = renderState(SVGA3D_RS_ZFUNC);
    key.blendEnable = renderState(SVGA3D_RS_BLENDENABLE);
    key.srcColorBlend = renderState(SVGA3D_RS_SRCBLEND);
    key.dstColorBlend = renderState(SVGA3D_RS_DSTBLEND);
    key.colorBlendEq = renderState(SVGA3D_RS_BLENDEQUATION);
    /* D3D9 semantics: when SEPARATEALPHABLENDENABLE is off, the alpha
     * blend uses the color factors/equation and the *ALPHA states are
     * ignored. Guests that drive non-separate blending (e.g. Mesa's
     * SVGA backend) only emit the *ALPHA states when separate blending
     * is on, so reading them unconditionally would blend alpha with
     * stale or default factors. */
    if (renderState(SVGA3D_RS_SEPARATEALPHABLENDENABLE)) {
        key.srcAlphaBlend = renderState(SVGA3D_RS_SRCBLENDALPHA);
        key.dstAlphaBlend = renderState(SVGA3D_RS_DSTBLENDALPHA);
        key.alphaBlendEq = renderState(SVGA3D_RS_BLENDEQUATIONALPHA);
    } else {
        key.srcAlphaBlend = key.srcColorBlend;
        key.dstAlphaBlend = key.dstColorBlend;
        key.alphaBlendEq = key.colorBlendEq;
    }
    bool depthHasStencil = depthSurf ? svga3_format_has_stencil(depthSurf->svgaFormat()) : false;
    key.stencilEnable = (hasDepthAttachment && depthHasStencil) ? renderState(SVGA3D_RS_STENCILENABLE) : 0;
    if (key.stencilEnable) {
        key.stencilFunc = renderState(SVGA3D_RS_STENCILFUNC);
        key.stencilFail = renderState(SVGA3D_RS_STENCILFAIL);
        key.stencilZFail = renderState(SVGA3D_RS_STENCILZFAIL);
        key.stencilPass = renderState(SVGA3D_RS_STENCILPASS);
        key.stencilRef = renderState(SVGA3D_RS_STENCILREF);
        key.stencilMask = renderState(SVGA3D_RS_STENCILMASK);
        key.stencilWriteMask = renderState(SVGA3D_RS_STENCILWRITEMASK);
        key.stencil2Sided = renderState(SVGA3D_RS_STENCILENABLE2SIDED);
        if (key.stencil2Sided) {
            key.ccwStencilFunc = renderState(SVGA3D_RS_CCWSTENCILFUNC);
            key.ccwStencilFail = renderState(SVGA3D_RS_CCWSTENCILFAIL);
            key.ccwStencilZFail = renderState(SVGA3D_RS_CCWSTENCILZFAIL);
            key.ccwStencilPass = renderState(SVGA3D_RS_CCWSTENCILPASS);
            key.ccwStencilRef = key.stencilRef;
            key.ccwStencilMask = key.stencilMask;
            key.ccwStencilWriteMask = key.stencilWriteMask;
            // Opt-in Mesa extension: tag + CW byte + CCW byte.
            auto unpack = [](uint32_t &cw, uint32_t &ccw) {
                if ((cw & 0xFFFF0000u) == 0x564C0000u) {
                    ccw = (cw >> 8) & 255;
                    cw &= 255;
                }
            };
            unpack(key.stencilRef, key.ccwStencilRef);
            unpack(key.stencilMask, key.ccwStencilMask);
            unpack(key.stencilWriteMask, key.ccwStencilWriteMask);
        }
    }
    key.colorWriteMask[0] = renderState(SVGA3D_RS_COLORWRITEENABLE);
    for (uint32_t i = 1; i < 4; ++i) {
        const uint32_t state = SVGA3D_RS_COLORWRITEENABLE1 + i - 1;
        // Legacy Mesa emits one mask for the whole framebuffer.
        key.colorWriteMask[i] = m_renderStatesPresent.test(state) ? m_renderStates[state] : key.colorWriteMask[0];
    }
    for (uint32_t i = 0; i < 4; ++i) {
        const auto *target = m_surfaceMgr->getSurface(m_renderTargets[i].sid);
        if ((key.colorWriteMask[i] & 0xFFFF0000u) == 0x564C0000u) {
            if (key.colorWriteMask[i] & 0x100) key.opaqueTargetMask |= 1u << i;
            key.colorWriteMask[i] &= 15;
        }
        if (target && target->svgaFormat() == SVGA3D_ALPHA8) key.alphaTargetMask |= 1u << i;
        if (target && target->svgaFormat() == SVGA3D_LUMINANCE8_ALPHA8) key.alphaTargetMask |= 1u << (4 + i);
        if (target && (target->svgaFormat() == SVGA3D_X8R8G8B8 || target->svgaFormat() == SVGA3D_X1R5G5B5))
            key.opaqueTargetMask |= 1u << i;
    }
    key.numVertexDecls = numDecls;
    key.renderPass = renderPass;

    /* Hash and record vertex decls into key */
    uint64_t h = 0;
    uint32_t keyDecls = std::min(numDecls, SVGA3_MAX_VERTEX_DECLS);
    key.numVertexDecls = keyDecls;
    if (keyDecls > 0 && decls) {
        for (uint32_t i = 0; i < keyDecls; ++i) {
            const uint64_t packed = (uint64_t(decls[i].identity.type & 0xFF) << 48) |
                                    (uint64_t(decls[i].identity.usage & 0xFF) << 40) |
                                    (uint64_t(decls[i].identity.usageIndex & 0xFF) << 32) |
                                    uint64_t(decls[i].array.stride);
            key.vertexDecls[i] = packed;
            h = (h ^ packed) * 0x100000001b3ULL;
        }
    }
    key.vertexDeclHash = h;

    key.boundVS = m_boundVS;
    key.boundPS = m_boundPS;
    key.depthSamplerMask = 0;
    if (m_boundPS != SVGA3D_INVALID_ID && m_surfaceMgr) {
        for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
            if (m_stages[i].sid == SVGA3D_INVALID_ID) continue;
            VlknSurface *stageSurf = m_surfaceMgr->getSurface(m_stages[i].sid);
            if (stageSurf && stageSurf->isDepthStencil()) {
                key.depthSamplerMask |= (1u << i);
            }
        }
    }
    bool useFfTex = (m_boundPS == SVGA3D_INVALID_ID && m_stages[0].combinerEnabled && m_stages[0].sid != SVGA3D_INVALID_ID && m_surfaceMgr->getSurface(m_stages[0].sid) != nullptr);
    bool hasVertexColor = false;
    if (useFfTex && numDecls > 0 && decls) {
        for (uint32_t i = 0; i < numDecls; ++i) {
            if (decls[i].identity.usage == SVGA3D_DECLUSAGE_COLOR) {
                hasVertexColor = true;
                break;
            }
        }
    }
    key.ffTextureStage0 = useFfTex ? (hasVertexColor ? 1 : 2) : 0;
    if (renderState(SVGA3D_RS_ALPHATESTENABLE)) {
        key.alphaTestEnable = 1;
        key.alphaFunc = renderState(SVGA3D_RS_ALPHAFUNC);
        key.alphaRef = renderState(SVGA3D_RS_ALPHAREF);
    } else {
        key.alphaTestEnable = 0;
        key.alphaFunc = SVGA3D_CMP_ALWAYS;
        key.alphaRef = 0;
    }
    // Stencil reference/masks are dynamic and never multiply cache keys.
    key.stencilRef = key.ccwStencilRef = 0;
    key.stencilMask = key.ccwStencilMask = 0;
    key.stencilWriteMask = key.ccwStencilWriteMask = 0;
    key.pointSprite = primitiveType == SVGA3D_PRIMITIVE_POINTLIST && renderState(SVGA3D_RS_POINTSPRITEENABLE);

    auto it = m_pipelineCache.find(key);
    if (it != m_pipelineCache.end()) {
        return it->second;
    }

    if (m_pipelineCache.size() >= 256) return VK_NULL_HANDLE;
    /* Create Graphics Pipeline */
    VkGraphicsPipelineCreateInfo pipeInfo = {};
    pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    /* Shader stages */
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = key.pretransformed ? m_defaultPositionTVS : m_defaultVS;
    if (!stages[0].module) return VK_NULL_HANDLE;
    stages[0].pName = "main";
    if (!key.pretransformed && m_boundVS != SVGA3D_INVALID_ID) {
        auto vit = m_vertexShaders.find(m_boundVS);
        if (vit != m_vertexShaders.end() && vit->second.module) {
            stages[0].module = vit->second.module;
        }
    }

    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    if (key.ffTextureStage0 == 1) {
        stages[1].module = m_defaultFSTex;
    } else if (key.ffTextureStage0 == 2) {
        stages[1].module = m_defaultFSTexPure;
    } else {
        stages[1].module = m_defaultFS;
    }
    /* Built-in shaders write only oC0; remap its storage for ALPHA8 and
     * LUMINANCE8_ALPHA8 targets like a guest shader variant. A bound guest
     * shader below replaces this module. */
    if (const uint32_t remap = key.alphaTargetMask & 0x11u)
        stages[1].module = defaultFragmentVariant(key.ffTextureStage0, remap);
    stages[1].pName = "main";
    if (m_boundPS != SVGA3D_INVALID_ID) {
        auto pit = m_pixelShaders.find(m_boundPS);
        if (pit != m_pixelShaders.end() && pit->second.module) {
            stages[1].module = pit->second.module;
            const bool depthOnly = hasDepthAttachment &&
                std::none_of(std::begin(m_renderTargets), std::end(m_renderTargets), [this](const auto &rt) { return m_surfaceMgr && m_surfaceMgr->getSurface(rt.sid) != nullptr; });
            const uint32_t variantKey = (key.pointSprite << 30) | key.depthSamplerMask | (key.alphaTargetMask << 16) | (depthOnly ? 0x80000000u : 0);
            if (variantKey != 0) {
                auto variant = pit->second.depthVariants.find(variantKey);
                if (variant == pit->second.depthVariants.end()) {
                    std::vector<uint32_t> spirv;
                    std::string err;
                    Svga3VlknStatus st = svga3_translate_shader_d3d9(
                        SVGA3D_SHADERTYPE_PS, pit->second.bytecode.data(),
                        (uint32_t)pit->second.bytecode.size(), spirv, err, nullptr,
                        key.depthSamplerMask, nullptr, nullptr, depthOnly, key.alphaTargetMask, key.pointSprite);
                    VkShaderModule depthModule = VK_NULL_HANDLE;
                    if (st == SVGA3_VLKN_SUCCESS) {
                        VkShaderModuleCreateInfo info = {};
                        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
                        info.codeSize = spirv.size() * sizeof(uint32_t);
                        info.pCode = spirv.data();
                        m_backend->dispatch().vkCreateShaderModule(m_backend->device(), &info, nullptr, &depthModule);
                    }
                    if (depthModule != VK_NULL_HANDLE) {
                        /* Aggregate module budget: a guest that forces many
                         * distinct depth-sampler masks must not mint
                         * unbounded shader modules. On exhaustion, borrow
                         * the base module like a failed variant. */
                        if (!m_backend->resourceBudgets().tryReserveShaderModules(1)) {
                            m_backend->dispatch().vkDestroyShaderModule(m_backend->device(), depthModule, nullptr);
                            depthModule = VK_NULL_HANDLE;
                        }
                    }
                    if (depthModule == VK_NULL_HANDLE) {
                        log_msg("[libqemu_svga3d] depth shader variant failed for ps %u mask 0x%x: %s\n",
                                m_boundPS, key.depthSamplerMask, err.c_str());
                        depthModule = pit->second.module;
                    }
                    pit->second.depthVariants[variantKey] = depthModule;
                    variant = pit->second.depthVariants.find(variantKey);
                }
                if (variant->second) {
                    stages[1].module = variant->second;
                }
            }
        }
    }

    struct AlphaSpecData {
        uint32_t alphaTestEnable;
        uint32_t alphaFunc;
        uint32_t alphaRef;
    } alphaSpecData;
    alphaSpecData.alphaTestEnable = key.alphaTestEnable;
    alphaSpecData.alphaFunc = key.alphaFunc;
    alphaSpecData.alphaRef = key.alphaRef;

    VkSpecializationMapEntry specEntries[3] = {
        { 0, (uint32_t)offsetof(AlphaSpecData, alphaTestEnable), sizeof(uint32_t) },
        { 1, (uint32_t)offsetof(AlphaSpecData, alphaFunc), sizeof(uint32_t) },
        { 2, (uint32_t)offsetof(AlphaSpecData, alphaRef), sizeof(uint32_t) }
    };
    VkSpecializationInfo specInfo = {};
    specInfo.mapEntryCount = 3;
    specInfo.pMapEntries = specEntries;
    specInfo.dataSize = sizeof(alphaSpecData);
    specInfo.pData = &alphaSpecData;

    stages[1].pSpecializationInfo = &specInfo;

    pipeInfo.stageCount = 2;
    pipeInfo.pStages = stages;

    /* Vertex Input State */
    /* Cap guest-controlled decl count: uncapped counts exceeded device
     * vertex-binding limits and wasted pipeline-cache entries. */
    uint32_t effNumDecls = std::min(numDecls, SVGA3_MAX_VERTEX_DECLS);

    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attrs;

    if (effNumDecls > 0 && decls) {
        for (uint32_t i = 0; i < effNumDecls; ++i) {
            VkVertexInputBindingDescription b = {};
            b.binding = i;
            b.stride = decls[i].array.stride;
            b.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
            bindings.push_back(b);

            VkVertexInputAttributeDescription a = {};
            a.binding = i;
            uint32_t loc = vertexSemanticLocation(decls[i].identity.usage,decls[i].identity.usageIndex);
            a.location = loc;
            a.format = svga3_decl_type_to_vk((SVGA3dDeclType)decls[i].identity.type);
            a.offset = 0;
            attrs.push_back(a);
        }
    }

    uint32_t providedInputMask = 0;
    for (const auto &a : attrs) {
        /* a.location is guest-derived; shifting by >= 32 is UB. */
        if (a.location < 32) {
            providedInputMask |= (1u << a.location);
        }
    }

    uint32_t requiredInputMask = (!key.pretransformed && m_boundVS != SVGA3D_INVALID_ID) ?
        m_vertexShaders[m_boundVS].inputLocationMask : m_defaultVsInputMask;

    uint32_t missingInputMask = requiredInputMask & ~providedInputMask;
    VkBuffer fallbackBuf = (m_backend && m_backend->fallbackBuffer()) ? m_backend->fallbackBuffer() : m_dummyVb;
    if (missingInputMask != 0 && fallbackBuf) {
        uint32_t dummyBindingIdx = (uint32_t)bindings.size();
        VkVertexInputBindingDescription dummyBinding = {};
        dummyBinding.binding = dummyBindingIdx;
        dummyBinding.stride = 0;
        dummyBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        bindings.push_back(dummyBinding);

        for (uint32_t loc = 0; loc < 16; ++loc) {
            if (missingInputMask & (1u << loc)) {
                VkVertexInputAttributeDescription dummyAttr = {};
                dummyAttr.binding = dummyBindingIdx;
                dummyAttr.location = loc;
                dummyAttr.format = VK_FORMAT_R32G32B32A32_SFLOAT;
                dummyAttr.offset = 0;
                attrs.push_back(dummyAttr);
            }
        }
    }

    VkPipelineVertexInputStateCreateInfo viInfo = {};
    viInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    viInfo.vertexBindingDescriptionCount = (uint32_t)bindings.size();
    viInfo.pVertexBindingDescriptions = bindings.data();
    viInfo.vertexAttributeDescriptionCount = (uint32_t)attrs.size();
    viInfo.pVertexAttributeDescriptions = attrs.data();
    pipeInfo.pVertexInputState = &viInfo;

    /* Input Assembly */
    VkPipelineInputAssemblyStateCreateInfo iaInfo = {};
    iaInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    iaInfo.topology = (VkPrimitiveTopology)key.topology;
    iaInfo.primitiveRestartEnable = VK_FALSE;
    pipeInfo.pInputAssemblyState = &iaInfo;

    /* Viewport / Scissor */
    VkViewport pipelineViewport = rasterViewport();
    VkPipelineViewportStateCreateInfo vpInfo = {};
    vpInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vpInfo.viewportCount = 1;
    vpInfo.pViewports = &pipelineViewport;
    vpInfo.scissorCount = 1;
    vpInfo.pScissors = &m_scissor;
    pipeInfo.pViewportState = &vpInfo;

    /* Rasterization */
    VkPipelineRasterizationStateCreateInfo rastInfo = {};
    rastInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rastInfo.polygonMode = (key.fillMode == SVGA3D_FILLMODE_LINE) ? VK_POLYGON_MODE_LINE :
                           (key.fillMode == SVGA3D_FILLMODE_POINT) ? VK_POLYGON_MODE_POINT : VK_POLYGON_MODE_FILL;

    /* SVGA defines clockwise framebuffer triangles as front-facing. This
     * convention drives vFace and the regular (rather than CCW) stencil
     * states, independently of which orientation is culled. */
    rastInfo.frontFace = VK_FRONT_FACE_CLOCKWISE;

    /* FACE_FRONT culls clockwise triangles; FACE_BACK culls CCW. */
    switch (key.cullMode) {
        case SVGA3D_FACE_FRONT:
            rastInfo.cullMode = (rastInfo.frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE) ?
                                VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
            break;
        case SVGA3D_FACE_BACK:
            rastInfo.cullMode = (rastInfo.frontFace == VK_FRONT_FACE_COUNTER_CLOCKWISE) ?
                                VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
            break;
        case SVGA3D_FACE_FRONT_BACK:
            rastInfo.cullMode = VK_CULL_MODE_FRONT_AND_BACK;
            break;
        case SVGA3D_FACE_NONE:
        default:
            rastInfo.cullMode = VK_CULL_MODE_NONE;
            break;
    }
    memcpy(&rastInfo.lineWidth,&key.lineWidthBits,sizeof(float));
    rastInfo.depthClampEnable = key.depthClamp;
    rastInfo.depthBiasEnable = key.depthBiasEnable;
    pipeInfo.pRasterizationState = &rastInfo;

    /* Multisample */
    VkPipelineMultisampleStateCreateInfo msInfo = {};
    msInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    msInfo.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    pipeInfo.pMultisampleState = &msInfo;

    /* Depth / Stencil */
    VkPipelineDepthStencilStateCreateInfo dsInfo = {};
    dsInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dsInfo.depthTestEnable = key.depthTestEnable ? VK_TRUE : VK_FALSE;
    dsInfo.depthWriteEnable = key.depthWriteEnable ? VK_TRUE : VK_FALSE;
    dsInfo.depthCompareOp = ::svga3_cmp_func_to_vk((SVGA3dCmpFunc)key.depthFunc);
    dsInfo.stencilTestEnable = key.stencilEnable ? VK_TRUE : VK_FALSE;
    if (key.stencilEnable) {
        dsInfo.front.failOp = ::svga3_stencil_op_to_vk((SVGA3dStencilOp)key.stencilFail);
        dsInfo.front.passOp = ::svga3_stencil_op_to_vk((SVGA3dStencilOp)key.stencilPass);
        dsInfo.front.depthFailOp = ::svga3_stencil_op_to_vk((SVGA3dStencilOp)key.stencilZFail);
        dsInfo.front.compareOp = ::svga3_cmp_func_to_vk((SVGA3dCmpFunc)key.stencilFunc);
        dsInfo.front.compareMask = key.stencilMask;
        dsInfo.front.writeMask = key.stencilWriteMask;
        dsInfo.front.reference = key.stencilRef;

        if (key.stencil2Sided) {
            dsInfo.back.failOp = ::svga3_stencil_op_to_vk((SVGA3dStencilOp)key.ccwStencilFail);
            dsInfo.back.passOp = ::svga3_stencil_op_to_vk((SVGA3dStencilOp)key.ccwStencilPass);
            dsInfo.back.depthFailOp = ::svga3_stencil_op_to_vk((SVGA3dStencilOp)key.ccwStencilZFail);
            dsInfo.back.compareOp = ::svga3_cmp_func_to_vk((SVGA3dCmpFunc)key.ccwStencilFunc);
            dsInfo.back.compareMask = key.ccwStencilMask;
            dsInfo.back.writeMask = key.ccwStencilWriteMask;
            dsInfo.back.reference = key.ccwStencilRef;
        } else {
            dsInfo.back = dsInfo.front;
        }
    } else {
        dsInfo.front.compareOp = VK_COMPARE_OP_ALWAYS;
        dsInfo.back.compareOp = VK_COMPARE_OP_ALWAYS;
    }
    pipeInfo.pDepthStencilState = &dsInfo;

    /* Color Blend */
    VkPipelineColorBlendAttachmentState cbAttach = {};
    cbAttach.blendEnable = key.blendEnable ? VK_TRUE : VK_FALSE;
    cbAttach.srcColorBlendFactor = ::svga3_blend_factor_to_vk((SVGA3dBlendOp)key.srcColorBlend);
    cbAttach.dstColorBlendFactor = ::svga3_blend_factor_to_vk((SVGA3dBlendOp)key.dstColorBlend);
    cbAttach.colorBlendOp = ::svga3_blend_eq_to_vk((SVGA3dBlendEquation)key.colorBlendEq);
    cbAttach.srcAlphaBlendFactor = ::svga3_blend_factor_to_vk((SVGA3dBlendOp)key.srcAlphaBlend);
    cbAttach.dstAlphaBlendFactor = ::svga3_blend_factor_to_vk((SVGA3dBlendOp)key.dstAlphaBlend);
    cbAttach.alphaBlendOp = ::svga3_blend_eq_to_vk((SVGA3dBlendEquation)key.alphaBlendEq);
    cbAttach.colorWriteMask = key.colorWriteMask[0] & 0xF;

    VkPipelineColorBlendStateCreateInfo blendInfo = {};
    blendInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    /* The blend attachment count must equal the subpass color attachment
     * count. Depth-only rendering (no color target bound, e.g. shadow /
     * depth-prepass draws) uses a depth-only render pass, so the pipeline
     * must declare zero blend attachments; declaring one anyway makes
     * vkCreateGraphicsPipelines invalid and the draw is lost. When
     * neither target is bound the render pass falls back to a default
     * color attachment (see ensureRenderPassActive), hence the depth
     * check in the fallback arm. */
    uint32_t colorCount = 0;
    VkPipelineColorBlendAttachmentState blendAttachments[4] = {};
    for (uint32_t i = 0; i < 4; ++i) {
        blendAttachments[i] = cbAttach;
        blendAttachments[i].colorWriteMask = key.colorWriteMask[i] & 0xF;
        const auto *target = m_surfaceMgr->getSurface(m_renderTargets[i].sid);
        if (target) colorCount = i + 1;
        if (target && target->svgaFormat() == SVGA3D_ALPHA8) {
            // Native R stores logical alpha, so use alpha blending and masking.
            auto alphaFactor = [](VkBlendFactor factor) {
                switch (factor) {
                    case VK_BLEND_FACTOR_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_COLOR;
                    case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
                    case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_COLOR;
                    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
                    case VK_BLEND_FACTOR_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
                    case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
                    default: return factor;
                }
            };
            blendAttachments[i].srcColorBlendFactor = alphaFactor(cbAttach.srcAlphaBlendFactor);
            blendAttachments[i].dstColorBlendFactor = alphaFactor(cbAttach.dstAlphaBlendFactor);
            blendAttachments[i].colorBlendOp = cbAttach.alphaBlendOp;
            blendAttachments[i].colorWriteMask = (key.colorWriteMask[i] & 8) ? VK_COLOR_COMPONENT_R_BIT : 0;
        } else if (target && target->svgaFormat() == SVGA3D_LUMINANCE8_ALPHA8) {
            // Native G stores logical alpha; logical G and B do not exist.
            // Blending cannot use separate factors for R and G, so the cap
            // advertises NOALPHABLEND for this format.
            blendAttachments[i].colorWriteMask =
                ((key.colorWriteMask[i] & 1) ? VK_COLOR_COMPONENT_R_BIT : 0) |
                ((key.colorWriteMask[i] & 8) ? VK_COLOR_COMPONENT_G_BIT : 0);
        } else if (key.opaqueTargetMask & (1u << i)) {
            // The unused alpha bits are logically one, including for blending.
            auto opaqueFactor = [](VkBlendFactor factor) {
                if (factor == VK_BLEND_FACTOR_DST_ALPHA) return VK_BLEND_FACTOR_ONE;
                if (factor == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA || factor == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE) return VK_BLEND_FACTOR_ZERO;
                return factor;
            };
            blendAttachments[i].srcColorBlendFactor = opaqueFactor(cbAttach.srcColorBlendFactor);
            blendAttachments[i].dstColorBlendFactor = opaqueFactor(cbAttach.dstColorBlendFactor);
        }
    }
    bool hasColorTarget = colorCount != 0;
    bool hasDepthTarget = hasDepthAttachment;
    bool hasColorAttachment = hasColorTarget || !hasDepthTarget;
    if (!hasColorAttachment) {
        auto ps = m_pixelShaders.find(m_boundPS);
        const bool fragmentSideEffects = (ps != m_pixelShaders.end() && ps->second.hasFragmentSideEffects) ||
                                         (key.alphaTestEnable != 0);
        /* Color-only shading has no effect in a depth-only subpass. Preserve
         * discard shaders, which can still affect depth coverage. */
        if (!fragmentSideEffects) pipeInfo.stageCount = 1;
    }

    blendInfo.attachmentCount = hasColorAttachment ? (colorCount ? colorCount : 1) : 0;
    blendInfo.pAttachments = hasColorAttachment ? blendAttachments : nullptr;
    pipeInfo.pColorBlendState = &blendInfo;

    /* Dynamic State */
    VkDynamicState dynStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS };
    VkPipelineDynamicStateCreateInfo dynInfo = {};
    dynInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynInfo.dynamicStateCount = sizeof(dynStates) / sizeof(dynStates[0]);
    dynInfo.pDynamicStates = dynStates;
    pipeInfo.pDynamicState = &dynInfo;

    pipeInfo.layout = m_defaultPipelineLayout;
    pipeInfo.renderPass = renderPass;

    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult pipeRes = m_backend->dispatch().vkCreateGraphicsPipelines(
        m_backend->device(), VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &pipeline
    );
    if (pipeRes != VK_SUCCESS) {
        log_msg("[libqemu_svga3d] ERROR: vkCreateGraphicsPipelines failed with VkResult=%d cid=%u vs=%u ps=%u depthMask=%u\n", pipeRes, m_cid, m_boundVS, m_boundPS, key.depthSamplerMask);
        return VK_NULL_HANDLE;
    }

    m_pipelineCache[key] = pipeline;
    return pipeline;
}

/* Overflow-safe vertex count: primCount is guest-controlled, and
 * primCount*3 wrapped in 32-bit. Clamp to a sane maximum. */
static uint32_t calcVertexCount(SVGA3dPrimitiveType type, uint32_t primCount) {
    if (primCount == 0) {
        return 0;
    }
    if (primCount > SVGA3_MAX_PRIMITIVES_PER_DRAW) {
        primCount = SVGA3_MAX_PRIMITIVES_PER_DRAW;
    }
    uint64_t count = 0;
    switch (type) {
        case SVGA3D_PRIMITIVE_POINTLIST:     count = primCount; break;
        case SVGA3D_PRIMITIVE_LINELIST:      count = (uint64_t)primCount * 2; break;
        case SVGA3D_PRIMITIVE_LINESTRIP:     count = (uint64_t)primCount + 1; break;
        case SVGA3D_PRIMITIVE_TRIANGLELIST:  count = (uint64_t)primCount * 3; break;
        case SVGA3D_PRIMITIVE_TRIANGLESTRIP: count = (uint64_t)primCount + 2; break;
        case SVGA3D_PRIMITIVE_TRIANGLEFAN:   count = (uint64_t)primCount + 2; break;
        default:                             count = (uint64_t)primCount * 3; break;
    }
    if (count > SVGA3_MAX_VERTICES_PER_DRAW) {
        count = SVGA3_MAX_VERTICES_PER_DRAW;
    }
    return (uint32_t)count;
}

Svga3VlknStatus VlknContext::draw(SVGA3dPrimitiveType primitiveType,
                                 const SVGA3dVertexDecl *decls,
                                 uint32_t numDecls,
                                 const SVGA3dPrimitiveRange *ranges,
                                 uint32_t numRanges)
{
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (!numRanges) return SVGA3_VLKN_SUCCESS;
    auto *depthBiasTarget = m_surfaceMgr ? m_surfaceMgr->getSurface(m_depthStencilTarget.sid) : nullptr;
    float normalizedBias, slopeBias;
    memcpy(&normalizedBias, &renderState(SVGA3D_RS_DEPTHBIAS), sizeof(normalizedBias));
    memcpy(&slopeBias, &renderState(SVGA3D_RS_SLOPESCALEDEPTHBIAS), sizeof(slopeBias));
    float constantBias = 0.0f;
    if (depthBiasTarget && normalizedBias != 0.0f) {
        if (normalizedDepthBiasFactor(1.0f, depthBiasTarget->vkFormat()) == 0.0f) {
            log_msg("[libqemu_svga3d] Normalized depth bias requires a D16 or D24 UNORM attachment\n");
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        constantBias = normalizedDepthBiasFactor(normalizedBias, depthBiasTarget->vkFormat());
        if (!std::isfinite(constantBias)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    // Tracing is configured when the process starts; avoid walking the
    // environment on every command/draw when tracing is disabled.
    static const bool traceFifo = std::getenv("SVGA3_VLKN_TRACE_FIFO") != nullptr;
    if (traceFifo) {
        fprintf(stderr, "[draw-state] cullMode=%u (1=NONE,2=FRONT,3=BACK)\n",
                renderState(SVGA3D_RS_CULLMODE));
        fprintf(stderr, "[draw-state] viewport=(%g,%g %gx%g) scissor=(%d,%d %ux%u) rt0=%u\n",
                m_viewport.x, m_viewport.y, m_viewport.width, m_viewport.height,
                m_scissor.offset.x, m_scissor.offset.y,
                m_scissor.extent.width, m_scissor.extent.height,
                m_renderTargets[0].sid);
    }
    // The guest can emit an empty viewport for a fully clipped draw.
    if (m_viewport.width <= 0 || m_viewport.height <= 0) return SVGA3_VLKN_SUCCESS;
    if ((numDecls && !decls) || (numRanges && !ranges) || numDecls > SVGA3_MAX_VERTEX_DECLS)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const auto &devLimits = m_backend->properties().limits;
    for (uint32_t i = 0; i < numDecls; ++i) {
        if (svga3_decl_type_to_vk(static_cast<SVGA3dDeclType>(decls[i].identity.type)) == VK_FORMAT_UNDEFINED)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (decls[i].array.stride > devLimits.maxVertexInputBindingStride)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    uint32_t semanticMask=0;
    for (uint32_t i=0;i<numDecls;++i) {
        uint32_t loc=vertexSemanticLocation(decls[i].identity.usage,decls[i].identity.usageIndex);
        if (loc>=std::min(32u,m_backend->properties().limits.maxVertexInputAttributes) || (semanticMask & (1u<<loc))) {
            log_msg("[libqemu_svga3d] Unsupported or colliding vertex semantic %u:%u\n",decls[i].identity.usage,decls[i].identity.usageIndex);
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        semanticMask|=1u<<loc;
    }
    /* Ensure buffer capacity for vertex declarations BEFORE starting render pass.
     * Size for the actual draw: offset + stride * maxVertexCount, in 64-bit
     * with overflow checks. The old code only covered 4096 vertices, so any
     * larger draw let the GPU read out of bounds. */
    struct BufferCapacity { VlknSurface *surface; size_t bytes; uint32_t flags; };
    std::vector<BufferCapacity> capacities;
    uint32_t maxVertexCount = 0;
    for (uint32_t i = 0; i < numRanges; ++i) {
        SVGA3dPrimitiveType ptype = (ranges[i].primType != SVGA3D_PRIMITIVE_INVALID)
            ? (SVGA3dPrimitiveType)ranges[i].primType : primitiveType;
        // Mesa enables point sprites for unrelated triangle draws too.
        if (ptype == SVGA3D_PRIMITIVE_POINTLIST && renderState(SVGA3D_RS_POINTSPRITEENABLE) && m_boundPS == SVGA3D_INVALID_ID)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        uint32_t c = calcVertexCount(ptype, ranges[i].primitiveCount);
        if (c > maxVertexCount) maxVertexCount = c;
    }
    if (numDecls > 0 && decls) {
        uint32_t cappedDecls = std::min(numDecls, SVGA3_MAX_VERTEX_DECLS);
        for (uint32_t i = 0; i < cappedDecls; ++i) {
            uint32_t sid = decls[i].array.surfaceId;
            VlknSurface *surf = m_surfaceMgr->getSurface(sid);
            if (surf) {
                uint64_t stride = decls[i].array.stride ? decls[i].array.stride : 1;
                uint64_t attrMax = 0;
                bool ov = __builtin_mul_overflow(stride, (uint64_t)maxVertexCount, &attrMax) ||
                          __builtin_add_overflow(attrMax, (uint64_t)decls[i].array.offset, &attrMax);
                if (ov || attrMax > SVGA3_MAX_DMA_BYTES) {
                    log_msg("[libqemu_svga3d] draw error: vertex range overflow (decl=%u)\n", i);
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                capacities.push_back({surf, size_t(attrMax), SVGA3D_SURFACE_HINT_VERTEXBUFFER});
            }
        }
    }

    /* Pre-check and ensure capacity for all index buffers BEFORE starting render pass */
    for (uint32_t i = 0; i < numRanges; ++i) {
        const SVGA3dPrimitiveRange &r = ranges[i];
        const bool isIndexed = r.indexArray.surfaceId != SVGA3D_INVALID_ID && (r.indexArray.stride > 0 || r.indexWidth > 0);
        if (isIndexed) {
            uint32_t idxStride = r.indexWidth ? r.indexWidth : r.indexArray.stride;
            if ((idxStride != 2 && idxStride != 4) ||
                (r.indexArray.stride && r.indexArray.stride != idxStride) ||
                (r.indexArray.offset % idxStride != 0)) {
                log_msg("[libqemu_svga3d] draw error: bad index stride/alignment (stride=%u offset=%u)\n",
                        idxStride, r.indexArray.offset);
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            SVGA3dPrimitiveType ptype = (r.primType != SVGA3D_PRIMITIVE_INVALID) ? (SVGA3dPrimitiveType)r.primType : primitiveType;
            uint32_t count = calcVertexCount(ptype, r.primitiveCount);
            uint64_t indexBytes = 0;
            if (__builtin_mul_overflow((uint64_t)count, (uint64_t)idxStride, &indexBytes)) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            VlknSurface *idxSurf = m_surfaceMgr->getSurface(r.indexArray.surfaceId);
            if (idxSurf) {
                if (idxSurf->height() <= 1 && idxSurf->depth() <= 1) {
                    idxSurf->addFlags(SVGA3D_SURFACE_HINT_INDEXBUFFER);
                }
                uint64_t neededIdxBytes = 0;
                bool ov = __builtin_add_overflow(indexBytes, (uint64_t)r.indexArray.offset, &neededIdxBytes);
                if (ov || neededIdxBytes > SVGA3_MAX_DMA_BYTES) {
                    log_msg("[libqemu_svga3d] draw error: index range overflow\n");
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                capacities.push_back({idxSurf, size_t(neededIdxBytes), SVGA3D_SURFACE_HINT_INDEXBUFFER});
            } else {
                const size_t fallbackCapacity = (m_backend && m_backend->fallbackBuffer()) ? (1024u * 1024u) : 256u;
                if (indexBytes > fallbackCapacity) {
                    log_msg("[libqemu_svga3d] draw error: missing index surface %u exceeds fallback capacity\n",
                            r.indexArray.surfaceId);
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
            }
        }
    }

    for (auto &capacity : capacities) {
        if (capacity.surface->height() <= 1 && capacity.surface->depth() <= 1)
            capacity.surface->addFlags(capacity.flags);
        if (capacity.bytes > capacity.surface->bufferSize()) {
            endRenderPassIfActive();
            auto status = capacity.surface->ensureBufferSize(capacity.bytes);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }

    if (m_pipelineCache.size() >= 256) {
        endRenderPassIfActive();
        auto status = m_backend->flushCommandBuffer();
        if (status != SVGA3_VLKN_SUCCESS) return status;
        for (const auto &entry : m_pipelineCache)
            m_backend->dispatch().vkDestroyPipeline(m_backend->device(), entry.second, nullptr);
        m_pipelineCache.clear();
    }
    /* Retire bounded caches only after all recorded references complete, and
     * before allocating this draw's constants or descriptor inputs. */
    if (m_samplerCache.size() >= 64 || m_descriptorSetCache.size() >= 2048) {
        endRenderPassIfActive();
        Svga3VlknStatus st = m_backend->flushCommandBuffer();
        if (st != SVGA3_VLKN_SUCCESS) return st;
        clearDescriptorSetCache();
        for (const auto &entry : m_samplerCache)
            m_backend->dispatch().vkDestroySampler(m_backend->device(), entry.second, nullptr);
        m_samplerCache.clear();
        for (auto &stage : m_stages) {
            stage.sampler = VK_NULL_HANDLE;
            stage.samplerDirty = true;
        }
    }
    bool pretransformed = false;
    for (uint32_t i = 0; i < numDecls; ++i)
        pretransformed |= decls[i].identity.usage == SVGA3D_DECLUSAGE_POSITIONT;
    /* Compute MVP = World * View * Projection when using fixed-function vertex shader */
    std::array<float, 16> ffMvp{};
    if (m_boundVS == SVGA3D_INVALID_ID) {
        std::array<float, 16> world = getTransformOrDefault(SVGA3D_TRANSFORM_WORLD);
        std::array<float, 16> view = getTransformOrDefault(SVGA3D_TRANSFORM_VIEW);
        std::array<float, 16> proj = getTransformOrDefault(SVGA3D_TRANSFORM_PROJECTION);
        std::array<float, 16> wv = multiplyMatrix4x4(world, view);
        ffMvp = multiplyMatrix4x4(wv, proj);
        if (!m_vsConstsUploadedForFf || ffMvp != m_lastFfMvp) {
            m_constantsDirty = true;
        }
    } else {
        if (m_vsConstsUploadedForFf) {
            m_constantsDirty = true;
        }
    }

    auto pixelShader = m_pixelShaders.find(m_boundPS);
    if (pixelShader != m_pixelShaders.end()) for (uint32_t stage = 0; stage < 16; ++stage) {
        if (pixelShader->second.samplerDimensions[stage] != 4) continue;
        auto *surface = m_surfaceMgr->getSurface(m_stages[stage].sid);
        if (surface && !surface->isVolumeImage()) {
            endRenderPassIfActive();
            auto status = m_surfaceMgr->ensureVolumeSurface(surface->sid());
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }

    // Legacy CopyPixels draws can sample the image they are updating. Copy
    // the source first rather than using one image simultaneously as sampled
    // input and attachment. This also preserves overlapping copies.
    std::unordered_map<uint32_t, VlknSurface*> feedbackSources;
    for (uint32_t stage = 0; stage < SVGA3_MAX_TEXTURE_STAGES; ++stage) {
        const uint32_t sid = m_stages[stage].sid;
        if (sid == SVGA3D_INVALID_ID) continue;
        const bool sampled = pixelShader != m_pixelShaders.end()
            ? pixelShader->second.samplerDimensions[stage] != 0
            : stage == 0 && m_boundPS == SVGA3D_INVALID_ID;
        if (!sampled) continue;
        bool attachment = m_depthStencilTarget.sid == sid;
        for (const auto& target : m_renderTargets) attachment |= target.sid == sid;
        auto* source = attachment ? m_surfaceMgr->getSurface(sid) : nullptr;
        if (source && source->image()) feedbackSources[sid] = source;
    }
    if (!feedbackSources.empty()) {
        endRenderPassIfActive();
        auto status = m_backend->flushCommandBuffer();
        if (status != SVGA3_VLKN_SUCCESS) return status;
        clearDescriptorSetCache();
        m_feedbackSnapshots.clear();
        for (const auto& entry : feedbackSources) {
            auto* source = entry.second;
            std::vector<SVGA3dSize> sizes;
            for (uint32_t face = 0; face < source->arrayLayers(); ++face)
                for (uint32_t mip = 0; mip < source->mipLevels(); ++mip) {
                    const auto* info = source->getMipInfo(mip);
                    sizes.push_back({info->width, info->height, info->depth});
                }
            auto copy = std::make_unique<VlknSurface>(m_backend, entry.first,
                source->flags(), source->svgaFormat(), sizes.data(), sizes.size(), source->multisampleCount());
            const size_t bytes = copy->budgetedBytes();
            if (!m_backend->resourceBudgets().tryReserveSurfaceBytes(bytes))
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            status = copy->allocate();
            if (status != SVGA3_VLKN_SUCCESS) {
                m_backend->resourceBudgets().releaseSurfaceBytes(bytes);
                return status;
            }
            auto snapshot = std::shared_ptr<VlknSurface>(copy.release(), [backend=m_backend](VlknSurface* surface) {
                backend->resourceBudgets().releaseSurfaceBytes(surface->budgetedBytes());
                delete surface;
            });
            if (source->isVolumeImage()) {
                status = snapshot->ensureVolumeImage();
                if (status != SVGA3_VLKN_SUCCESS) return status;
            }
            if (!snapshot->ensureViewMipLevels(source->viewMipLevels()))
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            VkCommandBuffer copyCommands = m_backend->getActiveCommandBuffer();
            if (!copyCommands) return SVGA3_VLKN_ERROR_DEVICE_LOST;
            source->transitionLayout(copyCommands, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            snapshot->transitionLayout(copyCommands, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            for (uint32_t mip = 0; mip < source->mipLevels(); ++mip) {
                const auto* info = source->getMipInfo(mip);
                for (VkImageAspectFlags aspect : {VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
                    if (!(source->nativeAspectMask() & aspect)) continue;
                    VkImageCopy region{};
                    region.srcSubresource = {aspect, mip, 0, source->arrayLayers()};
                    region.dstSubresource = region.srcSubresource;
                    region.extent = {info->width, info->height, info->depth};
                    m_backend->dispatch().vkCmdCopyImage(copyCommands, source->image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        snapshot->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
                }
            }
            snapshot->transitionLayout(copyCommands, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            m_feedbackSnapshots[entry.first] = std::move(snapshot);
        }
    }

    /* Descriptor sets are immutable once a recorded draw references them.
     * Cache one set per texture/sampler tuple so state changes never force a
     * queue-idle just to rewrite a shared set. */
    using DescriptorKey = std::array<uint64_t, SVGA3_MAX_TEXTURE_STAGES * 2>;
    DescriptorKey descriptorKey{};
    VkDescriptorImageInfo imageInfos[SVGA3_MAX_TEXTURE_STAGES] = {};
    for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
        imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        bool stageBound = (m_stages[i].sid != SVGA3D_INVALID_ID);
        VlknSurface *surf = stageBound ? m_surfaceMgr->getSurface(m_stages[i].sid) : nullptr;
        // Bind the preserved input for attachment copies; unused attachment
        // bindings use the dummy image to avoid incompatible image layouts.
        bool attachment = stageBound && m_depthStencilTarget.sid == m_stages[i].sid;
        for (const auto& target : m_renderTargets)
            attachment |= stageBound && target.sid == m_stages[i].sid;
        auto feedback = attachment ? m_feedbackSnapshots.find(m_stages[i].sid) : m_feedbackSnapshots.end();
        if (attachment && feedbackSources.count(m_stages[i].sid) && feedback != m_feedbackSnapshots.end())
            surf = feedback->second.get();
        else if (attachment)
            surf = nullptr;
        const uint32_t expectedDim = (pixelShader != m_pixelShaders.end())
            ? pixelShader->second.samplerDimensions[i] : 0;
        if (surf && surf->imageView() && expectedDim != 0) {
            const bool surfIsCube = surf->isCubeMap();
            const bool surfIs3D = !surfIsCube && surf->isVolumeImage();
            const bool dimMatch = (expectedDim == 3 && surfIsCube) ||
                                  (expectedDim == 4 && surfIs3D) ||
                                  ((expectedDim == 2 || expectedDim == 5) && !surfIsCube && !surfIs3D);
            if (!dimMatch) surf = nullptr;
        }
        if (surf && surf->imageView()) {
            /* A surface whose mip chain was produced by rendering (the
             * guest's GenerateMipmap path) starts with a sampled view of
             * level 0 only; uploads and the autogen blit are the other
             * expansion triggers and neither fires for that path. Expand
             * the view here so mip-filtered sampling can reach the chain. */
            if (m_stages[i].mipFilter != SVGA3D_TEX_FILTER_NONE || m_stages[i].minMipLevel) {
                if (!surf->ensureViewMipLevels(surf->mipLevels())) {
                    /* The helper logged the failure and the surface kept
                     * its previous view, so this stage samples the levels
                     * that view covers instead of a destroyed/null view. */
                }
            }
            imageInfos[i].imageView = surf->sampledView(m_stages[i].srgb);
            imageInfos[i].sampler = getOrCreateSampler(i);
        } else {
            if (expectedDim == 3)
                imageInfos[i].imageView = m_whiteCubeView;
            else if (expectedDim == 4)
                imageInfos[i].imageView = m_white3DView;
            else
                imageInfos[i].imageView = m_whiteView;
            imageInfos[i].sampler = m_dummySampler;
        }
        if (!imageInfos[i].imageView || !imageInfos[i].sampler) {
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }
        m_boundImageViews[i] = imageInfos[i].imageView;
        m_boundSamplers[i] = imageInfos[i].sampler;
        descriptorKey[i * 2] = descriptorHandleKey(imageInfos[i].imageView);
        descriptorKey[i * 2 + 1] = descriptorHandleKey(imageInfos[i].sampler);
    }

    auto descriptorIt = m_descriptorSetCache.find(descriptorKey);
    if (descriptorIt != m_descriptorSetCache.end()) {
        m_descriptorSet = descriptorIt->second;
    } else {
        VkDescriptorSet newSet = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dsAlloc = {};
        dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsAlloc.descriptorPool = m_backend->descriptorPool();
        dsAlloc.descriptorSetCount = 1;
        dsAlloc.pSetLayouts = &m_descriptorSetLayout;
        VkResult allocResult = m_backend->dispatch().vkAllocateDescriptorSets(
            m_backend->device(), &dsAlloc, &newSet);
        if (allocResult != VK_SUCCESS) {
            log_msg("[libqemu_svga3d] vkAllocateDescriptorSets failed: %d\n", allocResult);
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }

        VkDescriptorBufferInfo vsBufInfo = {};
        vsBufInfo.buffer = m_constantRingBuffer;
        vsBufInfo.offset = 0;
        vsBufInfo.range = kShaderConstantBytes;
        VkDescriptorBufferInfo psBufInfo = {};
        psBufInfo.buffer = m_constantRingBuffer;
        psBufInfo.offset = 0;
        psBufInfo.range = kShaderConstantBytes;

        VkWriteDescriptorSet writes[2 + SVGA3_MAX_TEXTURE_STAGES] = {};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = newSet;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        writes[0].pBufferInfo = &vsBufInfo;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = newSet;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        writes[1].pBufferInfo = &psBufInfo;
        for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
            writes[2 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[2 + i].dstSet = newSet;
            writes[2 + i].dstBinding = 2 + i;
            writes[2 + i].descriptorCount = 1;
            writes[2 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[2 + i].pImageInfo = &imageInfos[i];
        }
        m_backend->dispatch().vkUpdateDescriptorSets(m_backend->device(), 2 + SVGA3_MAX_TEXTURE_STAGES, writes, 0, nullptr);
        m_descriptorSetCache.emplace(descriptorKey, newSet);
        m_descriptorSet = newSet;
    }
    m_descriptorSetInitialized = true;
    m_descriptorSetDirty = false;

    /* Ensure all bound textures are transitioned to SHADER_READ_ONLY_OPTIMAL */
    for (uint32_t i = 0; i < SVGA3_MAX_TEXTURE_STAGES; ++i) {
        const uint32_t sid = m_stages[i].sid;
        if (sid != SVGA3D_INVALID_ID) {
            bool isCurrentAttachment = (m_depthStencilTarget.sid == sid);
            for (const auto &target : m_renderTargets) {
                isCurrentAttachment |= (target.sid == sid);
            }
            if (isCurrentAttachment) continue;
            VlknSurface *surf = m_surfaceMgr->getSurface(sid);
            if (surf && surf->image() && surf->currentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                endRenderPassIfActive();
                VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
                if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
                surf->transitionLayout(cb,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
    }

    Svga3VlknStatus rpStatus = ensureRenderPassActive();
    if (rpStatus != SVGA3_VLKN_SUCCESS) return rpStatus;
    /* Framebuffer/buffer changes above can submit previous work. Allocate
     * constants after those submissions, so the next draw cannot reset the
     * ring over a slot allocated before the submission but bound afterward. */
    /* Unchanged programmable constants may share an immutable ring slice
     * within one submission epoch. Completion invalidates that slice before
     * the cursor resets, so a queued draw cannot retain a slot that the next
     * update overwrites. Fixed-function/POSITIONT draws still upload their
     * derived matrix and viewport constants on every draw. */
    {
        if (m_constantRingMapped && m_constantRingBuffer) {
            /* A slice is protected only by the serial that allocated it, so a
             * draw in a newer command buffer must not reuse an older one. */
            if (m_constantRingSubmissionSerial != m_backend->nextCommandSerial())
                m_constantsDirty = true;
            if (m_constantsDirty || m_boundVS == SVGA3D_INVALID_ID || pretransformed) {
                const size_t slotSize = m_constantRingStride * 2;
                size_t sliceOffset = 0;
                if (!allocateConstantSlice(slotSize, &sliceOffset)) {
                    /* Every range is still in flight. Wait, then start over. */
                    endRenderPassIfActive();
                    Svga3VlknStatus fst = m_backend->flushCommandBuffer();
                    if (fst != SVGA3_VLKN_SUCCESS) return fst;
                    rpStatus = ensureRenderPassActive();
                    if (rpStatus != SVGA3_VLKN_SUCCESS) return rpStatus;
                    if (!allocateConstantSlice(slotSize, &sliceOffset))
                        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
                }
                const uint64_t sliceSerial = m_backend->nextCommandSerial();
                if (!m_constantRingMarks.empty() && m_constantRingMarks.back().first == sliceSerial)
                    m_constantRingMarks.back().second = sliceOffset + slotSize;
                else
                    m_constantRingMarks.emplace_back(sliceSerial, sliceOffset + slotSize);
                m_constantRingSubmissionSerial = sliceSerial;
                m_constantRingCursor = sliceOffset;

                const size_t vsOffset = m_constantRingCursor;
                const size_t psOffset = vsOffset + m_constantRingStride;
                uint8_t *mapped = static_cast<uint8_t*>(m_constantRingMapped);
                if (m_boundVS == SVGA3D_INVALID_ID || pretransformed) {
                    float tempConsts[256][4];
                    memcpy(tempConsts, m_vsConsts.floatConsts, sizeof(tempConsts));
                    for (int col = 0; col < 4; ++col) {
                        for (int row = 0; row < 4; ++row) {
                            tempConsts[col][row] = ffMvp[row * 4 + col];
                        }
                    }
                    if (pretransformed) {
                        const float sx = 2.0f/m_viewport.width, sy = -2.0f/m_viewport.height;
                        const float range = m_viewport.maxDepth - m_viewport.minDepth;
                        const float sz = range != 0 ? 1.0f/range : 0.0f;
                        const float scale[4] = {sx,sy,sz,0};
                        const float bias[4] = {(.5f-m_viewport.x)*sx-1,
                            (.5f-m_viewport.y)*sy+1,-m_viewport.minDepth*sz,1};
                        memcpy(tempConsts[4],scale,sizeof(scale)); memcpy(tempConsts[5],bias,sizeof(bias));
                    }
                    memcpy(mapped + vsOffset, tempConsts, sizeof(tempConsts));
                    m_lastFfMvp = ffMvp;
                    m_vsConstsUploadedForFf = true;
                } else {
                    memcpy(mapped + vsOffset, m_vsConsts.floatConsts, sizeof(m_vsConsts.floatConsts));
                    m_vsConstsUploadedForFf = false;
                }
                memcpy(mapped + psOffset, m_psConsts.floatConsts, sizeof(m_psConsts.floatConsts));
                auto uploadIntegerBanks=[&](size_t offset,const ShaderConstantBank &bank) {
                    memcpy(mapped+offset+kShaderIntOffset*16,bank.intConsts,sizeof(bank.intConsts));
                    for (unsigned reg=0;reg<16;++reg) {
                        uint32_t enabled=(bank.boolConsts>>reg)&1;
                        uint32_t vector[4]{enabled,enabled,enabled,enabled};
                        memcpy(mapped+offset+(kShaderBoolOffset+reg)*16,vector,sizeof(vector));
                    }
                };
                uploadIntegerBanks(vsOffset,m_vsConsts); uploadIntegerBanks(psOffset,m_psConsts);
                {
                    float point[4] = {1.0f, 1.0f, 1.0f, 0.0f};
                    const uint32_t states[3] = {SVGA3D_RS_POINTSIZE, SVGA3D_RS_POINTSIZEMIN, SVGA3D_RS_POINTSIZEMAX};
                    for (unsigned i = 0; i < 3; ++i) { uint32_t v = renderState(states[i]); memcpy(&point[i], &v, 4); }
                    /* Vulkan needs a size inside the device's range (exactly 1
                     * without largePoints), so clamp the bounds before the shader
                     * clamps the chosen size to them. */
                    const float deviceMin = m_backend->minPointSize(), deviceMax = m_backend->maxPointSize();
                    point[1] = std::clamp(point[1], deviceMin, deviceMax);
                    point[2] = std::clamp(point[2], point[1], deviceMax);
                    memcpy(mapped + vsOffset + kShaderPointOffset * 16, point, sizeof(point));
                }
                m_vsConstDynamicOffset = static_cast<uint32_t>(vsOffset);
                m_psConstDynamicOffset = static_cast<uint32_t>(psOffset);
                m_constantRingCursor += slotSize;
            }
        }
        m_constantsDirty = false;
    }

    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;

    /* Draw tracing inspects and maps vertex buffers. Keep it opt-in so normal
     * rendering avoids per-draw log I/O and host-memory map/unmap calls. */
    static const bool traceDraws = []() {
        const char *value = std::getenv("SVGA3D_TRACE_DRAWS");
        return value && value[0] != '\0' && value[0] != '0';
    }();
    bool shouldLogDraw = traceDraws && (m_drawCount<20 || (m_drawCount%300)==0);
    if (shouldLogDraw) {
        bool useFfTex = (m_boundPS == SVGA3D_INVALID_ID && m_stages[0].combinerEnabled && m_stages[0].sid != SVGA3D_INVALID_ID && m_stages[0].sid != 0 && m_surfaceMgr->getSurface(m_stages[0].sid) != nullptr);
        log_msg("[libqemu_svga3d] ctx::draw #%u (cid=%u): boundVS=%u, boundPS=%u, useFfTex=%d, stage0.sid=%u, rtSid=%u, cull=%u, vp=(%.1f,%.1f %.1fx%.1f)\n",
                m_drawCount + 1, m_cid, m_boundVS, m_boundPS, (int)useFfTex, m_stages[0].sid, m_renderTargets[0].sid, renderState(SVGA3D_RS_CULLMODE),
                m_viewport.x, m_viewport.y, m_viewport.width, m_viewport.height);
        float activeMvp[4][4];
        if (m_boundVS == SVGA3D_INVALID_ID) {
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    activeMvp[col][row] = ffMvp[row * 4 + col];
                }
            }
        } else {
            for (int col = 0; col < 4; ++col) {
                for (int row = 0; row < 4; ++row) {
                    activeMvp[col][row] = m_vsConsts.floatConsts[col][row];
                }
            }
        }
        log_msg("[libqemu_svga3d]   mvp: [%g, %g, %g, %g] [%g, %g, %g, %g] [%g, %g, %g, %g] [%g, %g, %g, %g]\n",
                activeMvp[0][0], activeMvp[0][1], activeMvp[0][2], activeMvp[0][3],
                activeMvp[1][0], activeMvp[1][1], activeMvp[1][2], activeMvp[1][3],
                activeMvp[2][0], activeMvp[2][1], activeMvp[2][2], activeMvp[2][3],
                activeMvp[3][0], activeMvp[3][1], activeMvp[3][2], activeMvp[3][3]);
        for (uint32_t s = 0; s < 4; ++s) {
            uint32_t sid = m_stages[s].sid;
            VlknSurface *surf = (sid != SVGA3D_INVALID_ID && sid != 0) ? m_surfaceMgr->getSurface(sid) : nullptr;
            log_msg("   stage[%u]: sid=%u, surf=%p, dim=(%ux%u), fmt=%u, isWhite=%d\n",
                    s, sid, (void*)surf, surf ? surf->width() : 0, surf ? surf->height() : 0,
                    surf ? surf->svgaFormat() : 0, (int)(m_boundImageViews[s] == m_whiteView));
        }
        for (uint32_t d = 0; d < numDecls; ++d) {
            log_msg("   decl[%u]: sid=%u, off=%u, stride=%u, usage=%u, usageIdx=%u, type=%u\n",
                    d, decls[d].array.surfaceId, decls[d].array.offset, decls[d].array.stride,
                    decls[d].identity.usage, decls[d].identity.usageIndex, decls[d].identity.type);
        }
        for (uint32_t r_i = 0; r_i < numRanges; ++r_i) {
            const SVGA3dPrimitiveRange &r = ranges[r_i];
            log_msg("   range[%u]: primType=%u, primCount=%u, idxSid=%u, idxStride=%u, idxOff=%u, idxBias=%d\n",
                    r_i, r.primType, r.primitiveCount, r.indexArray.surfaceId, r.indexArray.stride, r.indexArray.offset, r.indexBias);
        }
        log_msg("   psConsts c0=[%g,%g,%g,%g] c1=[%g,%g,%g,%g]\n",
                m_psConsts.floatConsts[0][0], m_psConsts.floatConsts[0][1], m_psConsts.floatConsts[0][2], m_psConsts.floatConsts[0][3],
                m_psConsts.floatConsts[1][0], m_psConsts.floatConsts[1][1], m_psConsts.floatConsts[1][2], m_psConsts.floatConsts[1][3]);
        if (numDecls > 0 && decls) {
            for (uint32_t d = 0; d < numDecls; ++d) {
                VlknSurface *vsurf = m_surfaceMgr->getSurface(decls[d].array.surfaceId);
                if (vsurf && vsurf->bufferMemory() && decls[d].array.offset + decls[d].array.stride <= vsurf->bufferSize()) {
                    void *mapped = vsurf->bufferMapped();
                    bool needUnmap = false;
                    if (!mapped) {
                        if (m_backend->dispatch().vkMapMemory(m_backend->device(), vsurf->bufferMemory(), 0, vsurf->bufferSize(), 0, &mapped) == VK_SUCCESS) {
                            needUnmap = true;
                        }
                    }
                    if (mapped) {
                        const uint8_t *vptr = (const uint8_t*)mapped + decls[d].array.offset;
                        const float *f = (const float*)vptr;
                        const uint32_t *u = (const uint32_t*)vptr;
                        log_msg("   decl[%u] v0 raw: [%08x %08x %08x %08x] (float: %g %g %g %g)\n",
                                d, u[0], u[1], u[2], u[3], f[0], f[1], f[2], f[3]);
                        if (decls[d].array.stride >= 8 && decls[d].array.offset + decls[d].array.stride * 2 <= vsurf->bufferSize()) {
                            const float *f1 = (const float*)(vptr + decls[d].array.stride);
                            const uint32_t *u1 = (const uint32_t*)(vptr + decls[d].array.stride);
                            log_msg("   decl[%u] v1 raw: [%08x %08x %08x %08x] (float: %g %g %g %g)\n",
                                    d, u1[0], u1[1], u1[2], u1[3], f1[0], f1[1], f1[2], f1[3]);
                        }
                        if (needUnmap) {
                            m_backend->dispatch().vkUnmapMemory(m_backend->device(), vsurf->bufferMemory());
                        }
                    }
                }
            }
        }
    }

    /* 3. Bind Pipeline and Descriptor Sets */
    VkPipeline pipeline = getOrCreatePipeline(primitiveType, decls, numDecls, m_activeRenderPass);
    if (pipeline == VK_NULL_HANDLE) {
        endRenderPassIfActive();
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }
    m_backend->bindGraphicsPipeline(cb, pipeline);

    /* BLENDCOLOR is packed ARGB. Record it per draw so queued draws retain
     * their own constants without creating a pipeline for every color. */
    GraphicsDrawState drawState{};
    const uint32_t blendColor = renderState(SVGA3D_RS_BLENDCOLOR);
    drawState.blendConstants = {float((blendColor >> 16) & 255) / 255, float((blendColor >> 8) & 255) / 255,
                                float(blendColor & 255) / 255, float(blendColor >> 24) / 255};
    drawState.constantBias = constantBias;
    drawState.slopeBias = slopeBias;

    auto stencilValues = [&](SVGA3dRenderStateName state) {
        uint32_t front = renderState(state), back = front;
        if (renderState(SVGA3D_RS_STENCILENABLE2SIDED) && (front & 0xffff0000u) == 0x564c0000u) {
            back = (front >> 8) & 255; front &= 255;
        }
        return std::array<uint32_t, 2>{front, back};
    };
    drawState.stencil[0] = stencilValues(SVGA3D_RS_STENCILREF);
    drawState.stencil[1] = stencilValues(SVGA3D_RS_STENCILMASK);
    drawState.stencil[2] = stencilValues(SVGA3D_RS_STENCILWRITEMASK);

    if (m_descriptorSet) {
        uint32_t dynamicOffsets[2] = {m_vsConstDynamicOffset, m_psConstDynamicOffset};
        m_backend->dispatch().vkCmdBindDescriptorSets(
            cb, VK_PIPELINE_BIND_POINT_GRAPHICS, m_defaultPipelineLayout, 0, 1, &m_descriptorSet, 2, dynamicOffsets
        );
    }

    drawState.viewport = rasterViewport();
    VkRect2D activeScissor = m_scissor;
    if (!renderState(SVGA3D_RS_SCISSORTESTENABLE)) {
        activeScissor.offset.x = (int32_t)m_viewport.x;
        activeScissor.offset.y = (int32_t)m_viewport.y;
        activeScissor.extent.width = (uint32_t)m_viewport.width;
        activeScissor.extent.height = (uint32_t)m_viewport.height;
    }
    activeScissor = clipToFramebuffer(activeScissor, m_fbWidth, m_fbHeight);
    drawState.scissor = activeScissor;
    m_backend->setGraphicsDrawState(cb, drawState);

    /* 4. Bind Vertex Buffers */
    VkBuffer fallbackBuf = (m_backend && m_backend->fallbackBuffer()) ? m_backend->fallbackBuffer() : m_dummyVb;

    if (numDecls > 0 && decls) {
        VkBuffer vbufs[SVGA3_MAX_VERTEX_DECLS];
        VkDeviceSize offsets[SVGA3_MAX_VERTEX_DECLS];
        uint32_t bindCount = std::min(numDecls, SVGA3_MAX_VERTEX_DECLS);
        for (uint32_t i = 0; i < bindCount; ++i) {
            uint32_t sid = decls[i].array.surfaceId;
            VlknSurface *surf = m_surfaceMgr->getSurface(sid);
            if (surf && surf->buffer() && decls[i].array.offset < surf->bufferSize()) {
                vbufs[i] = surf->buffer();
                offsets[i] = decls[i].array.offset;
                surf->markBoundForDraw(m_backend->recordingSerial());
            } else if (fallbackBuf) {
                vbufs[i] = fallbackBuf;
                offsets[i] = 0;
            } else {
                vbufs[i] = VK_NULL_HANDLE;
                offsets[i] = 0;
            }
        }
        m_backend->dispatch().vkCmdBindVertexBuffers(cb, 0, bindCount, vbufs, offsets);
    }

    /* Bind dummy vertex buffer if any required shader inputs were missing from decls */
    uint32_t requiredInputMask = (!pretransformed && m_boundVS != SVGA3D_INVALID_ID) ?
        m_vertexShaders[m_boundVS].inputLocationMask : m_defaultVsInputMask;
    uint32_t providedInputMask = 0;
    for (uint32_t i = 0; i < std::min(numDecls, SVGA3_MAX_VERTEX_DECLS); ++i) {
        uint32_t loc = vertexSemanticLocation(decls[i].identity.usage,decls[i].identity.usageIndex);
        /* loc is guest-derived (usageIndex); shifting by >= 32 is UB. */
        if (loc < 32) {
            providedInputMask |= (1u << loc);
        }
    }
    if (shouldLogDraw) {
        log_msg("   inputMasks: required=0x%x, provided=0x%x, missing=0x%x\n",
                requiredInputMask, providedInputMask, requiredInputMask & ~providedInputMask);
    }
    if ((requiredInputMask & ~providedInputMask) != 0 && fallbackBuf) {
        VkDeviceSize offset = 0;
        uint32_t dummyBindingIdx = std::min(numDecls, SVGA3_MAX_VERTEX_DECLS);
        m_backend->dispatch().vkCmdBindVertexBuffers(cb, dummyBindingIdx, 1, &fallbackBuf, &offset);
    }

    /* 5. Draw Primitive Ranges */
    SVGA3dPrimitiveType currentBoundType = primitiveType;
    for (uint32_t i = 0; i < numRanges; ++i) {
        const SVGA3dPrimitiveRange &r = ranges[i];
        SVGA3dPrimitiveType ptype = (r.primType != SVGA3D_PRIMITIVE_INVALID) ? (SVGA3dPrimitiveType)r.primType : primitiveType;
        // The draw's default topology was already looked up and bound above.
        // Only ranges overriding that topology need another pipeline lookup.
        if (ptype != currentBoundType) {
            VkPipeline pipe = getOrCreatePipeline(ptype, decls, numDecls, m_activeRenderPass);
            if (pipe == VK_NULL_HANDLE) {
                endRenderPassIfActive();
                return SVGA3_VLKN_ERROR_DEVICE_LOST;
            }
            m_backend->bindGraphicsPipeline(cb, pipe);
            currentBoundType = ptype;
        }
        uint32_t count = calcVertexCount(ptype, r.primitiveCount);
        if (r.indexArray.surfaceId != SVGA3D_INVALID_ID && (r.indexArray.stride > 0 || r.indexWidth > 0)) {
            /* Indexed draw */
            VlknSurface *idxSurf = m_surfaceMgr->getSurface(r.indexArray.surfaceId);
            if (idxSurf) {
                idxSurf->markBoundForDraw(m_backend->recordingSerial());
            }
            VkBuffer idxBuf = (idxSurf && idxSurf->buffer()) ? idxSurf->buffer() : fallbackBuf;
            if (idxBuf) {
                VkIndexType idxType = ((r.indexWidth ? r.indexWidth : r.indexArray.stride) == 2) ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
                VkDeviceSize idxOffset = (idxSurf && idxSurf->buffer() && r.indexArray.offset < idxSurf->bufferSize()) ? r.indexArray.offset : 0;
                m_backend->dispatch().vkCmdBindIndexBuffer(cb, idxBuf, idxOffset, idxType);
                m_backend->dispatch().vkCmdDrawIndexed(
                    cb, count, 1, 0, r.indexBias, 0
                );
            }
        } else {
            /* Non-indexed draw */
            uint32_t firstVertex = (r.indexBias > 0) ? (uint32_t)r.indexBias : 0;
            m_backend->dispatch().vkCmdDraw(
                cb, count, 1, firstVertex, 0
            );
        }
        m_vertexCount += count;
    }

    m_drawCount += numRanges;
    for (auto &rt : m_renderTargets) {
        if (m_surfaceMgr->getSurface(rt.sid)) {
            markWindowDrawn(rt.sid);
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::beginQuery(SVGA3dQueryType type) {
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (type >= SVGA3D_QUERYTYPE_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (m_queryActive) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (!m_queryPool) return m_queryFailure;
    m_queryFailure = SVGA3_VLKN_SUCCESS;

    if (m_queryPool != VK_NULL_HANDLE) {
        endRenderPassIfActive();
        VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
        if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        m_backend->dispatch().vkCmdResetQueryPool(cb, m_queryPool, 0, 1);
        m_backend->dispatch().vkCmdBeginQuery(cb, m_queryPool, 0, 0);
        m_backend->setActiveQuery(m_queryPool, 0);
        m_querySlotCount = 1;
        m_queryAccumulated = 0;
    }
    m_queryActive = true;
    m_queryEnded = false;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::endQuery(SVGA3dQueryType type) {
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (type >= SVGA3D_QUERYTYPE_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (!m_queryPool) return m_queryFailure;
    if (!m_queryActive) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    if (m_queryPool != VK_NULL_HANDLE) {
        endRenderPassIfActive();
        if (m_backend->activeQueryPool() == m_queryPool) {
            if (m_backend->activeQueryFailed()) {
                m_backend->clearActiveQuery(m_queryPool);
                m_queryActive = false;
                m_queryEnded = false;
                m_queryFailure = SVGA3_VLKN_ERROR_DEVICE_LOST;
                return SVGA3_VLKN_ERROR_DEVICE_LOST;
            }
            const uint32_t slot = m_backend->activeQuerySlot();
            m_querySlotCount = (slot == UINT32_MAX) ? 0 : (slot + 1);
            m_queryAccumulated = m_backend->activeQueryAccumulated();
            if (m_backend->cmdBufferRecording() && slot != UINT32_MAX) {
                VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
                if (!cb) {
                    m_backend->clearActiveQuery(m_queryPool);
                    m_queryActive = false;
                    m_queryEnded = false;
                    m_queryFailure = SVGA3_VLKN_ERROR_DEVICE_LOST;
                    return SVGA3_VLKN_ERROR_DEVICE_LOST;
                }
                m_backend->dispatch().vkCmdEndQuery(cb, m_queryPool, slot);
            }
            m_backend->clearActiveQuery(m_queryPool);
        }
        Svga3VlknStatus fst = m_backend->flushCommandBuffer();
        if (fst != SVGA3_VLKN_SUCCESS) {
            m_queryActive = false;
            m_queryEnded = false;
            m_queryFailure = fst;
            return fst;
        }
    }
    m_queryActive = false;
    m_queryEnded = true;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContext::waitForQuery(SVGA3dQueryType type, uint32_t *outResult) {
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (type >= SVGA3D_QUERYTYPE_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (m_queryFailure != SVGA3_VLKN_SUCCESS) return m_queryFailure;
    if (!m_queryPool || !m_queryEnded || m_queryActive) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    const Svga3VlknStatus completed = m_backend->waitIdle();
    if (completed != SVGA3_VLKN_SUCCESS) return completed;
    uint64_t totalPixels = m_queryAccumulated;
    if (m_queryPool != VK_NULL_HANDLE) {
        const uint32_t slots = std::min(m_querySlotCount, 16u);
        if (slots > 0) {
            uint64_t slotResults[16] = {};
            VkResult res = m_backend->dispatch().vkGetQueryPoolResults(
                m_backend->device(),
                m_queryPool,
                0, slots,
                slots * sizeof(uint64_t),
                slotResults,
                sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT |
                    (m_backend->usesBoundedWaits() ? 0 : VK_QUERY_RESULT_WAIT_BIT)
            );
            if (res == VK_SUCCESS) {
                for (uint32_t i = 0; i < slots; ++i) {
                    totalPixels += slotResults[i];
                }
            } else {
                return SVGA3_VLKN_ERROR_DEVICE_LOST;
            }
        }
        m_lastQueryResult = static_cast<uint32_t>(std::min<uint64_t>(totalPixels, UINT32_MAX));
    }

    if (outResult) {
        *outResult = m_lastQueryResult;
    }
    m_queryEnded = false;
    m_queryActive = false;
    m_querySlotCount = 0;
    m_queryAccumulated = 0;
    return SVGA3_VLKN_SUCCESS;
}

bool VlknContext::isQueryActive(SVGA3dQueryType type) const {
    (void)type;
    return m_queryActive;
}

/* Context Manager */

VlknContextManager::VlknContextManager(VlknBackend *backend, VlknSurfaceManager *surfaceMgr, uint32_t capacity)
    : m_backend(backend)
    , m_surfaceMgr(surfaceMgr)
    , m_capacity(std::min(capacity, SVGA3_MAX_CONTEXTS))
{}

VlknContextManager::~VlknContextManager() {
    clear();
}

Svga3VlknStatus VlknContextManager::createContext(uint32_t cid) {
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (m_contexts.find(cid) != m_contexts.end()) {
        return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
    }
    /* Cap contexts: each holds pipelines, shaders and buffers, so an
     * unbounded count exhausts host memory. */
    if (m_contexts.size() >= m_capacity) {
        log_msg("[libqemu_svga3d] createContext error: context limit %u reached\n",
                m_capacity);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    // A new context initializes fallback textures on the shared command
    // buffer, so finish any other context's pass before those transfers.
    endAllRenderPasses();
    auto context = std::make_unique<VlknContext>(m_backend, m_surfaceMgr, cid);
    if (m_backend->isDeviceLost()) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (!context->isValid()) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    m_contexts[cid] = std::move(context);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknContextManager::destroyContext(uint32_t cid) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    auto it = m_contexts.find(cid);
    if (it == m_contexts.end()) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    m_contexts.erase(it);
    return SVGA3_VLKN_SUCCESS;
}

VlknContext* VlknContextManager::getContext(uint32_t cid) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    auto it = m_contexts.find(cid);
    if (it != m_contexts.end()) {
        return it->second.get();
    }
    return nullptr;
}

bool VlknContextManager::exists(uint32_t cid) const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_contexts.find(cid) != m_contexts.end();
}

void VlknContextManager::clear() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    m_contexts.clear();
}

size_t VlknContextManager::count() const {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    return m_contexts.size();
}

void VlknContextManager::endAllRenderPasses() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    for (auto &pair : m_contexts) {
        if (pair.second) {
            pair.second->endRenderPassIfActive();
        }
    }
}

void VlknContextManager::endAllRenderPassesExcept(uint32_t cid) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    for (auto &pair : m_contexts) {
        if (pair.first != cid && pair.second) {
            pair.second->endRenderPassIfActive();
        }
    }
}

void VlknContextManager::clearPendingWindowPresents() {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    for (auto &pair:m_contexts) if (pair.second) pair.second->resetDrawnToWindow();
}

Svga3VlknStatus VlknContextManager::invalidateSurface(uint32_t sid) {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    for (auto &pair : m_contexts) {
        if (pair.second) {
            const auto status = pair.second->invalidateSurface(sid);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

} // namespace svga3_vlkn
