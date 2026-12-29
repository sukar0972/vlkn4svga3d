/*
 * SVGA3=VLKN - SVGA3D Surface & Resource Manager Implementation
 */

#include "svga3_surface.h"
#include "svga3_context.h"
#include "svga3_guest_mem.h"
#include "../data/svga3d_reference.h"
#include <cstring>
#include <algorithm>
#include <limits>
#include <cmath>

extern "C" void log_msg(const char *fmt, ...);

namespace svga3_vlkn {

static VkComponentMapping sampleComponents(SVGA3dSurfaceFormat format) {
    VkComponentMapping identity = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    switch (format) {
        case SVGA3D_X8R8G8B8: case SVGA3D_X1R5G5B5: case SVGA3D_B8G8R8X8_UNORM:
        case SVGA3D_B8G8R8X8_TYPELESS: case SVGA3D_B8G8R8X8_UNORM_SRGB:
            identity.a = VK_COMPONENT_SWIZZLE_ONE; return identity;
        case SVGA3D_LUMINANCE8: case SVGA3D_LUMINANCE16:
            return {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
        case SVGA3D_LUMINANCE8_ALPHA8:
            return {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G};
        case SVGA3D_A8_UNORM:
        case SVGA3D_ALPHA8:
            return {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
        default: return identity;
    }
}

size_t svga3_format_bytes_per_pixel(SVGA3dSurfaceFormat format) {
    switch (format) {
        case SVGA3D_BUFFER:
        case SVGA3D_LUMINANCE8:
        case SVGA3D_A8_UNORM:
        case SVGA3D_ALPHA8:
        case SVGA3D_R8_UNORM:
        case SVGA3D_R8_SNORM:
        case SVGA3D_R8_UINT:
        case SVGA3D_R8_SINT:
            return 1;

        case SVGA3D_R5G6B5:
        case SVGA3D_B5G6R5_UNORM:
        case SVGA3D_B5G5R5A1_UNORM:
        case SVGA3D_X1R5G5B5:
        case SVGA3D_A1R5G5B5:
        case SVGA3D_A4R4G4B4:
        case SVGA3D_Z_D16:
        case SVGA3D_Z_D15S1:
        case SVGA3D_Z_DF16:
        case SVGA3D_LUMINANCE16:
        case SVGA3D_LUMINANCE8_ALPHA8:
        case SVGA3D_BUMPU8V8:
        case SVGA3D_V8U8:
        case SVGA3D_CxV8U8:
        case SVGA3D_R_S10E5:
        case SVGA3D_R8G8_UNORM:
        case SVGA3D_R16_UNORM:
        case SVGA3D_R16_SNORM:
        case SVGA3D_R8G8_SNORM:
        case SVGA3D_R8G8_UINT:
        case SVGA3D_R8G8_SINT:
        case SVGA3D_R16_UINT:
        case SVGA3D_R16_SINT:
        case SVGA3D_R16_FLOAT:
        case SVGA3D_D16_UNORM:
            return 2;

        case SVGA3D_X8R8G8B8:
        case SVGA3D_A8R8G8B8:
        case SVGA3D_B8G8R8A8_TYPELESS:
        case SVGA3D_B8G8R8X8_TYPELESS:
        case SVGA3D_B8G8R8A8_UNORM_SRGB:
        case SVGA3D_B8G8R8X8_UNORM_SRGB:
        case SVGA3D_B8G8R8A8_UNORM:
        case SVGA3D_B8G8R8X8_UNORM:
        case SVGA3D_R24G8_TYPELESS:
        case SVGA3D_D24_UNORM_S8_UINT:
        case SVGA3D_D32_FLOAT:
        case SVGA3D_R32_FLOAT:
        case SVGA3D_R10G10B10A2_UINT:
        case SVGA3D_R11G11B10_FLOAT:
        case SVGA3D_Z_D32:
        case SVGA3D_Z_D24S8:
        case SVGA3D_Z_D24X8:
        case SVGA3D_Z_DF24:
        case SVGA3D_Z_D24S8_INT:
        case SVGA3D_A2R10G10B10:
        case SVGA3D_A2W10V10U10:
        case SVGA3D_BUMPX8L8V8U8:
        case SVGA3D_X8L8V8U8:
        case SVGA3D_Q8W8V8U8:
        case SVGA3D_R8G8B8A8_TYPELESS:
        case SVGA3D_R8G8B8A8_UNORM_SRGB:
        case SVGA3D_R8G8B8A8_UNORM:
        case SVGA3D_R_S23E8:
        case SVGA3D_RG_S10E5:
        case SVGA3D_V16U16:
        case SVGA3D_G16R16:
        case SVGA3D_R9G9B9E5_SHAREDEXP:
        case SVGA3D_R10G10B10A2_UNORM:
        case SVGA3D_R16G16_FLOAT:
        case SVGA3D_R16G16_SNORM:
        case SVGA3D_R8G8B8A8_UINT:
        case SVGA3D_R8G8B8A8_SINT:
        case SVGA3D_R16G16_UINT:
        case SVGA3D_R16G16_SINT:
        case SVGA3D_R32_UINT:
        case SVGA3D_R32_SINT:
        case SVGA3D_R16G16_UNORM:
        case SVGA3D_R8G8B8A8_SNORM:
            return 4;

        case SVGA3D_ARGB_S10E5:
        case SVGA3D_RG_S23E8:
        case SVGA3D_A16B16G16R16:
        case SVGA3D_R16G16B16A16_FLOAT:
        case SVGA3D_D32_FLOAT_S8X24_UINT:
        case SVGA3D_R16G16B16A16_SNORM:
        case SVGA3D_R16G16B16A16_UINT:
        case SVGA3D_R16G16B16A16_SINT:
        case SVGA3D_R32G32_UINT:
        case SVGA3D_R32G32_SINT:
        case SVGA3D_R16G16B16A16_UNORM:
        case SVGA3D_R32G32_FLOAT:
            return 8;

        case SVGA3D_R32G32B32_FLOAT:
        case SVGA3D_R32G32B32_UINT:
        case SVGA3D_R32G32B32_SINT:
            return 12;

        case SVGA3D_ARGB_S23E8:
        case SVGA3D_R32G32B32A32_FLOAT:
        case SVGA3D_R32G32B32A32_UINT:
        case SVGA3D_R32G32B32A32_SINT:
            return 16;

        case SVGA3D_DXT1:
        case SVGA3D_BC1_TYPELESS:
        case SVGA3D_BC1_UNORM:
        case SVGA3D_BC1_UNORM_SRGB:
        case SVGA3D_BC4_TYPELESS:
        case SVGA3D_BC4_UNORM:
        case SVGA3D_DX_BC4_UNORM:
        case SVGA3D_BC4_SNORM:
            return 8; /* 8 bytes per 4x4 block */

        case SVGA3D_DXT2:
        case SVGA3D_DXT3:
        case SVGA3D_DXT4:
        case SVGA3D_DXT5:
        case SVGA3D_BC2_TYPELESS:
        case SVGA3D_BC2_UNORM:
        case SVGA3D_BC2_UNORM_SRGB:
        case SVGA3D_BC3_TYPELESS:
        case SVGA3D_BC3_UNORM:
        case SVGA3D_BC3_UNORM_SRGB:
        case SVGA3D_BC5_TYPELESS:
        case SVGA3D_BC5_UNORM:
        case SVGA3D_DX_BC5_UNORM:
        case SVGA3D_BC5_SNORM:
            return 16; /* 16 bytes per 4x4 block */

        default:
            return 4;
    }
}

bool svga3_format_has_stencil(SVGA3dSurfaceFormat format) {
    switch (format) {
        case SVGA3D_Z_D24S8:
        case SVGA3D_Z_D24S8_INT:
        case SVGA3D_R24G8_TYPELESS:
        case SVGA3D_D24_UNORM_S8_UINT:
        case SVGA3D_D32_FLOAT_S8X24_UINT:
            return true;
        default:
            return false;
    }
}

bool svga3_format_is_depth_stencil(SVGA3dSurfaceFormat format) {
    switch (format) {
        case SVGA3D_D32_FLOAT:
        case SVGA3D_Z_D32:
        case SVGA3D_D16_UNORM:
        case SVGA3D_Z_D16:
        case SVGA3D_Z_D24S8:
        case SVGA3D_Z_D15S1:
        case SVGA3D_Z_D24X8:
        case SVGA3D_Z_DF16:
        case SVGA3D_Z_DF24:
        case SVGA3D_Z_D24S8_INT:
        case SVGA3D_R24G8_TYPELESS:
        case SVGA3D_D24_UNORM_S8_UINT:
        case SVGA3D_D32_FLOAT_S8X24_UINT:
            return true;
        default:
            return false;
    }
}

bool svga3_format_is_compressed(SVGA3dSurfaceFormat format) {
    switch (format) {
        case SVGA3D_DXT1:
        case SVGA3D_DXT2:
        case SVGA3D_DXT3:
        case SVGA3D_DXT4:
        case SVGA3D_DXT5:
        case SVGA3D_BC1_TYPELESS:
        case SVGA3D_BC1_UNORM:
        case SVGA3D_BC1_UNORM_SRGB:
        case SVGA3D_BC2_TYPELESS:
        case SVGA3D_BC2_UNORM:
        case SVGA3D_BC2_UNORM_SRGB:
        case SVGA3D_BC3_TYPELESS:
        case SVGA3D_BC3_UNORM:
        case SVGA3D_BC3_UNORM_SRGB:
        case SVGA3D_BC4_TYPELESS:
        case SVGA3D_BC4_UNORM:
        case SVGA3D_DX_BC4_UNORM:
        case SVGA3D_BC4_SNORM:
        case SVGA3D_BC5_TYPELESS:
        case SVGA3D_BC5_UNORM:
        case SVGA3D_DX_BC5_UNORM:
        case SVGA3D_BC5_SNORM:
            return true;
        default:
            return false;
    }
}

VlknSurface::VlknSurface(VlknBackend *backend,
                         uint32_t sid,
                         uint32_t surfaceFlags,
                         SVGA3dSurfaceFormat format,
                         const SVGA3dSize *sizes,
                         uint32_t numSizes,
                         uint32_t multisampleCount,
                         SVGA3dTextureFilter autogenFilter,
                         uint32_t arrayLayers)
    : m_backend(backend)
    , m_sid(sid)
    , m_flags(surfaceFlags)
    , m_svgaFormat(format)
    , m_vkFormat(VK_FORMAT_UNDEFINED)
    , m_width(0)
    , m_height(0)
    , m_depth(1)
    , m_volumeImage((surfaceFlags & SVGA3D_SURFACE_VOLUME) != 0)
    , m_mipLevels(1)
    , m_arrayLayers(1)
    , m_multisampleCount(multisampleCount ? multisampleCount : 1)
    , m_autogenFilter(autogenFilter)
    , m_isDepthStencil(false)
    , m_isCubeMap(false)
    , m_active(true)
    , m_image(VK_NULL_HANDLE)
    , m_memory(VK_NULL_HANDLE)
    , m_imageView(VK_NULL_HANDLE)
    , m_viewMipLevels(1)
    , m_currentLayout(VK_IMAGE_LAYOUT_UNDEFINED)
    , m_buffer(VK_NULL_HANDLE)
    , m_bufferMemory(VK_NULL_HANDLE)
    , m_bufferSize(0)
{
    m_vkFormat = svga3_format_to_vk(format);

    m_isDepthStencil = svga3_format_is_depth_stencil(format);
    m_isCubeMap = (surfaceFlags & SVGA3D_SURFACE_CUBEMAP) != 0;

    if (numSizes > 0 && sizes) {
        /* Cap guest-controlled dimensions: uncapped 32-bit dimensions
         * overflowed the pitch arithmetic below (wrapping to small values)
         * and could request absurd Vulkan images.
         * Note: 1D surfaces (h<=1, d<=1) with large width are legitimate
         * linear buffers (e.g. 32768x1x1 vertex data); they take the
         * pureBuffer path in allocate(), which has its own size cap. */
        uint32_t w0 = sizes[0].width ? sizes[0].width : 1;
        uint32_t h0 = sizes[0].height ? sizes[0].height : 1;
        uint32_t d0 = sizes[0].depth ? sizes[0].depth : 1;
        bool is1D = (h0 <= 1 && d0 <= 1);
        if ((w0 > SVGA3_MAX_SURFACE_DIM && !is1D) || h0 > SVGA3_MAX_SURFACE_DIM ||
            d0 > SVGA3_MAX_SURFACE_DIM) {
            log_msg("[libqemu_svga3d] defineSurface error: dimensions %ux%ux%u exceed max %u (sid=%u)\n",
                    w0, h0, d0, SVGA3_MAX_SURFACE_DIM, sid);
            m_width = 1; m_height = 1; m_depth = 1;
            m_mipLevels = 1; m_arrayLayers = 1;
            m_mips.push_back(SurfaceMipLevel{1, 1, 1, 4, 4, 4});
            m_allocFailed = true;
            m_budgetedBytes = estimatedBytes();
            return;
        }
        m_width = w0;
        m_height = h0;
        m_depth = d0;

        if (m_isCubeMap) {
            m_arrayLayers = 6;
            m_mipLevels = numSizes / 6;
            if (m_mipLevels == 0) m_mipLevels = 1;
        } else {
            m_arrayLayers = arrayLayers;
            m_mipLevels = numSizes;
        }
        if (m_mipLevels == 0 || m_mipLevels > SVGA3_MAX_MIP_LEVELS) {
            log_msg("[libqemu_svga3d] defineSurface error: mip levels %u exceeds max %u (sid=%u)\n",
                    m_mipLevels, SVGA3_MAX_MIP_LEVELS, sid);
            m_width = 1; m_height = 1; m_depth = 1;
            m_mipLevels = 1; m_arrayLayers = 1;
            m_mips.push_back(SurfaceMipLevel{1, 1, 1, 4, 4, 4});
            m_allocFailed = true;
            m_budgetedBytes = estimatedBytes();
            return;
        }

        size_t bpp = svga3_format_bytes_per_pixel(format);
        bool compressed = svga3_format_is_compressed(format);

        for (uint32_t i = 0; i < m_mipLevels; ++i) {
            SurfaceMipLevel mip = {};
            mip.width = std::max(1u, m_width >> i);
            mip.height = std::max(1u, m_height >> i);
            mip.depth = std::max(1u, m_depth >> i);

            /* Overflow-checked: guest dimensions are capped above, but
             * belt-and-braces against future changes. */
            size_t rowPitch = 0, slicePitch = 0, totalBytes = 0;
            bool overflow = false;
            if (compressed) {
                uint32_t blocksW = (mip.width + 3) / 4;
                uint32_t blocksH = (mip.height + 3) / 4;
                overflow = __builtin_mul_overflow((size_t)blocksW, bpp, &rowPitch) ||
                           __builtin_mul_overflow(rowPitch, (size_t)blocksH, &slicePitch) ||
                           __builtin_mul_overflow(slicePitch, (size_t)mip.depth, &totalBytes);
            } else {
                overflow = __builtin_mul_overflow((size_t)mip.width, bpp, &rowPitch) ||
                           __builtin_mul_overflow(rowPitch, (size_t)mip.height, &slicePitch) ||
                           __builtin_mul_overflow(slicePitch, (size_t)mip.depth, &totalBytes);
            }
            if (overflow) {
                log_msg("[libqemu_svga3d] defineSurface error: mip pitch overflow (sid=%u)\n", sid);
                m_allocFailed = true;
                m_budgetedBytes = estimatedBytes();
                return;
            }
            mip.rowPitch = rowPitch;
            mip.slicePitch = slicePitch;
            mip.totalBytes = totalBytes;
            m_mips.push_back(mip);
        }
    } else {
        m_width = 1;
        m_height = 1;
        m_depth = 1;
        m_mipLevels = 1;
        m_arrayLayers = 1;
        SurfaceMipLevel mip = { 1, 1, 1, 4, 4, 4 };
        m_mips.push_back(mip);
    }
    m_budgetedBytes = estimatedBytes();
}

VlknSurface::~VlknSurface() {
    destroy();
}

/* Upper bound on the host/device memory this surface will consume, used
 * for the device-wide aggregate budget. Mirrors the pureBuffer decision in
 * allocate(): 1D/buffer surfaces allocate a host-visible buffer of at
 * least 4 KiB; image surfaces allocate one image covering all mips,
 * array layers, and MSAA samples. */
static size_t initialBufferCapacity(size_t bytes) {
    if (bytes > SIZE_MAX - 4095) return SIZE_MAX;
    return std::max(size_t(4096), (bytes + 4095) & ~size_t(4095));
}

size_t VlknSurface::estimatedBytes() const {
    bool pureBuffer = (m_svgaFormat == SVGA3D_BUFFER) ||
                      ((m_flags & (SVGA3D_SURFACE_HINT_VERTEXBUFFER | SVGA3D_SURFACE_HINT_INDEXBUFFER)) != 0 && m_height <= 1 && m_depth <= 1) ||
                      (m_height <= 1 && m_depth <= 1 && m_width > 16384);
    if (pureBuffer) {
        size_t mip0Bytes = m_mips.empty() ? (size_t)m_width : m_mips[0].totalBytes;
        return initialBufferCapacity(mip0Bytes);
    }
    /* Clamp the sample factor the way allocate() does: it maps the guest
     * count to a VkSampleCountFlagBits, so charging the same factor keeps
     * the estimate aligned with the real image. */
    uint64_t samples = 1;
    if (m_multisampleCount >= 16) samples = 16;
    else if (m_multisampleCount >= 8) samples = 8;
    else if (m_multisampleCount >= 4) samples = 4;
    else if (m_multisampleCount >= 2) samples = 2;
    uint64_t total = 0;
    for (const auto &mip : m_mips) {
        total += (uint64_t)mip.totalBytes;
    }
    total *= (uint64_t)m_arrayLayers * samples;
    return total > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)total;
}

Svga3VlknStatus VlknSurface::allocate() {
    if (m_svgaFormat != SVGA3D_BUFFER && m_vkFormat == VK_FORMAT_UNDEFINED) {
        log_msg("[libqemu_svga3d] Unsupported surface format %u for sid=%u\n", m_svgaFormat, m_sid);
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    }
    if (m_multisampleCount > 1) {
        log_msg("[libqemu_svga3d] Multisample surfaces are unsupported (sid=%u samples=%u)\n",m_sid,m_multisampleCount);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    const bool compressed = svga3_format_is_compressed(m_svgaFormat);
    if (compressed && (m_flags & SVGA3D_SURFACE_HINT_RENDERTARGET))
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    if (m_allocFailed) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    bool pureBuffer = (m_svgaFormat == SVGA3D_BUFFER) ||
                      ((m_flags & (SVGA3D_SURFACE_HINT_VERTEXBUFFER | SVGA3D_SURFACE_HINT_INDEXBUFFER)) != 0 && m_height <= 1 && m_depth <= 1) ||
                      (m_height <= 1 && m_depth <= 1 && m_width > 16384);
    if (pureBuffer) {
        m_image = VK_NULL_HANDLE;
        m_memory = VK_NULL_HANDLE;
        m_imageView = VK_NULL_HANDLE;
        setLayout(VK_IMAGE_LAYOUT_UNDEFINED);
        size_t mip0Bytes = m_mips.empty() ? m_width : m_mips[0].totalBytes;
        /* Cap buffer size: a 1D surface with width 2^30 would otherwise
         * allocate 1GB+ of host memory (H3). 256MB is generous for
         * vertex/index/constant buffers. */
        static const size_t MAX_BUFFER_BYTES = 256 * 1024 * 1024;
        if (mip0Bytes > MAX_BUFFER_BYTES) {
            log_msg("[libqemu_svga3d] allocate error: buffer size %zu exceeds max %zu (sid=%u)\n",
                    mip0Bytes, MAX_BUFFER_BYTES, m_sid);
            m_allocFailed = true;
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        m_bufferSize = initialBufferCapacity(mip0Bytes);
        Svga3VlknStatus st = m_backend->createBuffer(
            m_bufferSize,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            (m_svgaFormat == SVGA3D_BUFFER ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0) |
            (supportsStreamOutput() ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0),
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &m_buffer, &m_bufferMemory
        );
        if (st == SVGA3_VLKN_SUCCESS && m_bufferMemory) {
            void *p = nullptr;
            if (m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0, m_bufferSize, 0, &p) == VK_SUCCESS) {
                memset(p, 0, m_bufferSize);
                m_bufferMapped = p;
            }
        }
        return st;
    }

    if ((m_isCubeMap && (m_width != m_height || isVolumeImage())) ||
        (isVolumeImage() && (m_arrayLayers != 1 || m_multisampleCount > 1)) ||
        (is1DImage() && (m_height != 1 || isVolumeImage() || m_isCubeMap || m_multisampleCount > 1)))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const auto &limits = m_backend->properties().limits;
    const uint32_t maxDim = m_isCubeMap ? limits.maxImageDimensionCube :
        isVolumeImage() ? limits.maxImageDimension3D :
        is1DImage() ? limits.maxImageDimension1D : limits.maxImageDimension2D;
    if (m_width > maxDim || m_height > maxDim || m_depth > maxDim) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    const uint32_t maxExtent = std::max({m_width, m_height, m_depth});
    const uint32_t maxValidMips = maxExtent ? (32u - static_cast<uint32_t>(__builtin_clz(maxExtent))) : 1u;
    if (m_mipLevels > maxValidMips) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    VkFormatProperties formatProperties{};
    m_backend->dispatch().vkGetPhysicalDeviceFormatProperties(m_backend->physicalDevice(),m_vkFormat,&formatProperties);
    if (!(formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    if (!m_isDepthStencil && (m_flags & SVGA3D_SURFACE_HINT_RENDERTARGET) &&
        !(formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    VkImageCreateInfo imgInfo = {};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = isVolumeImage() ? VK_IMAGE_TYPE_3D :
        is1DImage() ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    imgInfo.format = m_vkFormat;
    const VkFormat viewFormats[]{m_vkFormat, viewFormat(true)};
    VkImageFormatListCreateInfo formatList{};
    if (viewFormats[1] != m_vkFormat) {
        imgInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        // Enumerate both supported views so drivers can retain format-specific
        // tiling/compression while linear and sRGB views share the same pixels.
        if (m_backend->imageFormatList()) {
            formatList.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
            formatList.viewFormatCount = 2;
            formatList.pViewFormats = viewFormats;
            imgInfo.pNext = &formatList;
        }
    }
    imgInfo.extent.width = m_width;
    imgInfo.extent.height = m_height;
    imgInfo.extent.depth = m_depth;
    imgInfo.mipLevels = m_mipLevels;
    imgInfo.arrayLayers = m_arrayLayers;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    if (m_multisampleCount >= 16) samples = (VkSampleCountFlagBits)0x00000010;
    else if (m_multisampleCount >= 8) samples = (VkSampleCountFlagBits)0x00000008;
    else if (m_multisampleCount >= 4) samples = (VkSampleCountFlagBits)0x00000004;
    else if (m_multisampleCount >= 2) samples = (VkSampleCountFlagBits)0x00000002;
    imgInfo.samples = samples;
    if (imgInfo.imageType == VK_IMAGE_TYPE_3D) imgInfo.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;

    if (m_isDepthStencil) {
        imgInfo.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    } else if (!compressed && (formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        imgInfo.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }

    if (m_isCubeMap) {
        imgInfo.flags |= 0x00000010; /* VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT */
    }

    VkResult res = m_backend->dispatch().vkCreateImage(m_backend->device(), &imgInfo, nullptr, &m_image);
    if (res != VK_SUCCESS) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    VkMemoryRequirements memReqs;
    m_backend->dispatch().vkGetImageMemoryRequirements(m_backend->device(), m_image, &memReqs);

    int memType = m_backend->findMemoryType(memReqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memType < 0) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_image, nullptr);
        m_image = VK_NULL_HANDLE;
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    Svga3VlknStatus st = m_backend->allocateMemory(memReqs.size, memType, &m_memory);
    if (st != SVGA3_VLKN_SUCCESS) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_image, nullptr);
        m_image = VK_NULL_HANDLE;
        return st;
    }

    VkResult bindRes = m_backend->dispatch().vkBindImageMemory(m_backend->device(), m_image, m_memory, 0);
    if (bindRes != VK_SUCCESS) {
        /* Without bound memory the image is unusable: fail the allocation
         * and release both resources instead of building a view on top of
         * an unbound image. */
        log_msg("[libqemu_svga3d] allocate: vkBindImageMemory failed (%d)\n", bindRes);
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_image, nullptr);
        m_image = VK_NULL_HANDLE;
        m_backend->freeMemory(m_memory);
        m_memory = VK_NULL_HANDLE;
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    /* Create default ImageView for full resource sampling */
    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = m_image;
    viewInfo.viewType = defaultSampledViewType();
    viewInfo.format = m_vkFormat;
    viewInfo.components = sampleComponents(m_svgaFormat);
    /* Sample only depth; attachment views retain both depth and stencil. */
    viewInfo.subresourceRange.aspectMask = m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.baseMipLevel = 0;
    m_viewMipLevels = (m_autogenFilter != SVGA3D_TEX_FILTER_NONE) ? m_mipLevels : 1;
    viewInfo.subresourceRange.levelCount = m_viewMipLevels;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = m_arrayLayers;

    res = m_backend->dispatch().vkCreateImageView(m_backend->device(), &viewInfo, nullptr, &m_imageView);
    if (res != VK_SUCCESS) {
        /* Release the image and its memory: returning with them still
         * attached leaked both on every view-creation failure. */
        log_msg("[libqemu_svga3d] allocate: vkCreateImageView failed (%d)\n", res);
        m_imageView = VK_NULL_HANDLE;
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_image, nullptr);
        m_image = VK_NULL_HANDLE;
        m_backend->freeMemory(m_memory);
        m_memory = VK_NULL_HANDLE;
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    setLayout(VK_IMAGE_LAYOUT_UNDEFINED);

    /* Images only need a second buffer when used as vertex/index data.
     * Linear DMA can allocate it lazily through ensureBufferSize(). */
    if (m_flags & (SVGA3D_SURFACE_HINT_VERTEXBUFFER | SVGA3D_SURFACE_HINT_INDEXBUFFER)) {
        size_t mip0Bytes = m_mips.empty() ? 4096 : m_mips[0].totalBytes;
        m_bufferSize = initialBufferCapacity(mip0Bytes);
        Svga3VlknStatus bufferSt = m_backend->createBuffer(
            m_bufferSize,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &m_buffer,
            &m_bufferMemory
        );
        if (bufferSt != SVGA3_VLKN_SUCCESS) return bufferSt;

        if (m_bufferMemory) {
            void *p = nullptr;
            if (m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0, m_bufferSize, 0, &p) == VK_SUCCESS) {
                memset(p, 0, m_bufferSize);
                m_bufferMapped = p;
            }
        }

    }
    return SVGA3_VLKN_SUCCESS;
}

// SVGA's old surface definition has no volume flag when depth is one.
// Promote it once the shader's sampler declaration supplies that information.
Svga3VlknStatus VlknSurface::ensureVolumeImage() {
    if (m_depth > 1 || m_volumeImage) return SVGA3_VLKN_SUCCESS;
    if (!m_image || is1DImage() || m_arrayLayers != 1 || m_isCubeMap || m_buffer) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    VkCommandBuffer preCb = m_backend->getActiveCommandBuffer();
    if (!preCb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    transitionLayout(preCb,VK_IMAGE_LAYOUT_GENERAL);
    auto status = m_backend->flushCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;
    VkImage oldImage = m_image;
    VkDeviceMemory oldMemory = m_memory;
    VkImageView oldView = m_imageView;
    VkImageLayout oldLayout = m_currentLayout;
    uint32_t oldLevels = m_viewMipLevels;
    m_image = VK_NULL_HANDLE; m_memory = VK_NULL_HANDLE; m_imageView = VK_NULL_HANDLE;
    m_volumeImage = true;
    status = allocate();
    if (status != SVGA3_VLKN_SUCCESS) {
        m_volumeImage = false;
        m_image = oldImage; m_memory = oldMemory; m_imageView = oldView;
        m_currentLayout = oldLayout; m_viewMipLevels = oldLevels;
        return status;
    }
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) {
        std::vector<VkImageView> views{oldView};
        for (auto &view : m_rtViews) views.push_back(view.second);
        for (const auto &entry : m_sampledViews) views.push_back(entry.second);
        views.insert(views.end(), m_previousSampledViews.begin(), m_previousSampledViews.end());
        m_rtViews.clear(); m_sampledViews.clear(); m_previousSampledViews.clear();
        m_backend->retireImage(oldImage, oldMemory, std::move(views));
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = oldLayout; barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = oldImage;
    barrier.subresourceRange.aspectMask = nativeAspectMask();
    barrier.subresourceRange.levelCount = m_mipLevels; barrier.subresourceRange.layerCount = 1;
    m_backend->dispatch().vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (uint32_t level = 0; level < m_mipLevels; ++level) {
        VkImageCopy region = {};
        region.srcSubresource.aspectMask = m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        region.srcSubresource.mipLevel = level; region.srcSubresource.layerCount = 1;
        region.dstSubresource = region.srcSubresource;
        region.extent = {m_mips[level].width, m_mips[level].height, 1};
        m_backend->dispatch().vkCmdCopyImage(cb, oldImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        if (svga3_format_has_stencil(m_svgaFormat)) {
            region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            m_backend->dispatch().vkCmdCopyImage(cb, oldImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }
    }
    status = m_backend->flushCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) {
        std::vector<VkImageView> views{oldView};
        for (auto &view:m_rtViews) views.push_back(view.second);
        for (const auto &entry : m_sampledViews) views.push_back(entry.second);
        views.insert(views.end(),m_previousSampledViews.begin(),m_previousSampledViews.end());
        m_rtViews.clear(); m_sampledViews.clear(); m_previousSampledViews.clear();
        m_backend->retireImage(oldImage,oldMemory,std::move(views));

        return status;
    }
    std::vector<VkImageView> views{oldView};
    for (const auto &entry : m_rtViews) views.push_back(entry.second);
    for (const auto &entry : m_sampledViews) views.push_back(entry.second);
    views.insert(views.end(), m_previousSampledViews.begin(), m_previousSampledViews.end());
    m_rtViews.clear();
    m_sampledViews.clear();
    m_previousSampledViews.clear();
    m_backend->retireImage(oldImage, oldMemory, std::move(views));

    return status;
}

// Uniform images use one barrier; mixed layouts transition each mip/face
// from its tracked layout before publishing a uniform layout to consumers.
void VlknSurface::transitionLayout(VkCommandBuffer cb, VkImageLayout layout) {
    auto transition=[&](VkImageLayout old,uint32_t mip,uint32_t levels,uint32_t face,uint32_t layers) {
        VkImageMemoryBarrier barrier{};
        barrier.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout=old; barrier.newLayout=layout;
        barrier.srcAccessMask=old==VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        barrier.image=m_image;
        barrier.subresourceRange={nativeAspectMask(),mip,levels,face,
            isVolumeImage() ? VK_REMAINING_ARRAY_LAYERS : layers};
        m_backend->dispatch().vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&barrier);
    };
    if (m_subresourceLayouts.empty()) transition(m_currentLayout,0,m_mipLevels,0,m_arrayLayers);
    else for (uint32_t face=0;face<m_arrayLayers;++face) for (uint32_t mip=0;mip<m_mipLevels;++mip)
        transition(subresourceLayout(mip,face),mip,1,face,1);
    setLayout(layout);
}

Svga3VlknStatus VlknSurface::ensureBufferSize(size_t requiredSize) {
    if (requiredSize <= m_bufferSize) {
        return SVGA3_VLKN_SUCCESS;
    }
    /* Cap growth: a single guest command must not be able to demand
     * gigabytes of host memory. */
    if (requiredSize > SVGA3_MAX_DMA_BYTES) {
        log_msg("[libqemu_svga3d] ensureBufferSize error: %zu exceeds max %zu (sid=%u)\n",
                requiredSize, SVGA3_MAX_DMA_BYTES, m_sid);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    size_t newSize = m_bufferSize ? m_bufferSize : 4096;
    while (newSize < requiredSize) {
        /* Overflow-checked growth: newSize*3 used to wrap past SIZE_MAX
         * for huge requiredSize, spinning forever. */
        size_t grown = 0;
        if (__builtin_mul_overflow(newSize, 3, &grown)) {
            grown = requiredSize;
        } else {
            grown = grown / 2;
        }
        if (grown <= newSize) {
            grown = requiredSize;
        }
        newSize = grown;
    }
    newSize = (newSize + 4095) & ~((size_t)4095);

    /* Aggregate budget: buffer growth is guest-triggered host memory.
     * Reserve the delta before allocating; release it if creation fails. */
    size_t growthDelta = 0;
    if (newSize > m_budgetedBytes) {
        growthDelta = newSize - m_budgetedBytes;
        if (!m_backend->resourceBudgets().tryReserveSurfaceBytes(growthDelta)) {
            log_msg("[libqemu_svga3d] ensureBufferSize error: aggregate surface budget exhausted (sid=%u)\n",
                    m_sid);
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }
    }

    /* The old allocation can be in flight, and its contents must be stable
     * while copied into the replacement buffer. */
    Svga3VlknStatus flushSt = m_backend->flushCommandBuffer();
    if (flushSt != SVGA3_VLKN_SUCCESS) {
        if (growthDelta > 0) {
            m_backend->resourceBudgets().releaseSurfaceBytes(growthDelta);
        }
        return flushSt;
    }

    VkBuffer newBuffer = VK_NULL_HANDLE;
    VkDeviceMemory newMemory = VK_NULL_HANDLE;

    Svga3VlknStatus st = m_backend->createBuffer(
        newSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        (m_svgaFormat == SVGA3D_BUFFER ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0) |
        (supportsStreamOutput() ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0),
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        &newBuffer,
        &newMemory
    );
    if (st != SVGA3_VLKN_SUCCESS) {
        if (growthDelta > 0) {
            m_backend->resourceBudgets().releaseSurfaceBytes(growthDelta);
        }
        log_msg("[libqemu_svga3d] ERROR: Failed to expand buffer for sid=%u to %zu bytes\n", m_sid, newSize);
        return st;
    }

    void *newMapped = nullptr;
    if (m_backend->dispatch().vkMapMemory(m_backend->device(), newMemory, 0, newSize, 0, &newMapped) == VK_SUCCESS) {
        memset(newMapped, 0, newSize);
        if (m_bufferMapped && m_bufferSize > 0) {
            memcpy(newMapped, m_bufferMapped, m_bufferSize);
        } else if (m_bufferMemory && m_bufferSize > 0) {
            void *oldMapped = nullptr;
            if (m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0, m_bufferSize, 0, &oldMapped) == VK_SUCCESS) {
                memcpy(newMapped, oldMapped, m_bufferSize);
                m_backend->dispatch().vkUnmapMemory(m_backend->device(), m_bufferMemory);
            } else {
                m_backend->dispatch().vkUnmapMemory(m_backend->device(), newMemory);
                m_backend->destroyBuffer(newBuffer, newMemory);
                if (growthDelta) m_backend->resourceBudgets().releaseSurfaceBytes(growthDelta);
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            }
        }
    } else {
        m_backend->destroyBuffer(newBuffer, newMemory);
        if (growthDelta) m_backend->resourceBudgets().releaseSurfaceBytes(growthDelta);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    if (m_bufferMapped && m_bufferMemory) {
        m_backend->dispatch().vkUnmapMemory(m_backend->device(), m_bufferMemory);
        m_bufferMapped = nullptr;
    }
    if (m_buffer) {
        m_backend->dispatch().vkDestroyBuffer(m_backend->device(), m_buffer, nullptr);
    }
    if (m_bufferMemory) {
        m_backend->freeMemory(m_bufferMemory);
    }

    m_buffer = newBuffer;
    m_bufferMemory = newMemory;
    m_bufferMapped = newMapped;
    m_bufferSize = newSize;
    invalidateIndexBounds();
    if (growthDelta > 0) {
        m_budgetedBytes = newSize;
    }

    log_msg("[libqemu_svga3d] Expanded buffer for sid=%u to %zu bytes\n", m_sid, m_bufferSize);
    return SVGA3_VLKN_SUCCESS;
}

bool VlknSurface::ensureViewMipLevels(uint32_t levels) {
    uint32_t targetLevels = std::min(levels, m_mipLevels);
    if (m_image == VK_NULL_HANDLE) {
        return false;
    }
    if (targetLevels <= m_viewMipLevels) {
        return true;
    }
    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = m_image;
    viewInfo.viewType = defaultSampledViewType();
    viewInfo.format = m_vkFormat;
    viewInfo.components = sampleComponents(m_svgaFormat);
    /* Sample only depth; attachment views retain both depth and stencil. */
    viewInfo.subresourceRange.aspectMask = m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = targetLevels;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = m_arrayLayers;

    /* Create the wider view before dropping the old one: on failure the
     * surface keeps its previous view and level count, so a mip-filtered
     * draw degrades to the levels that view covers instead of binding a
     * destroyed or null view. */
    VkImageView newView = VK_NULL_HANDLE;
    VkResult result = m_backend->dispatch().vkCreateImageView(
        m_backend->device(), &viewInfo, nullptr, &newView);
    if (result != VK_SUCCESS || newView == VK_NULL_HANDLE) {
        log_msg("[libqemu_svga3d] ensureViewMipLevels: vkCreateImageView failed (%d) for sid=%u; keeping %u-level view\n",
                result, m_sid, m_viewMipLevels);
        return false;
    }
    if (m_imageView != VK_NULL_HANDLE) {
        m_previousSampledViews.push_back(m_imageView);
    }
    m_imageView = newView;
    m_viewMipLevels = targetLevels;
    return true;
}

void VlknSurface::attachScanout(const FramebufferInfo &fb)
{
    if (isScanoutImage() || !(m_flags & SVGA3D_SURFACE_SCREENTARGET) || (!m_image || m_buffer) ||
        m_vkFormat != VK_FORMAT_B8G8R8A8_UNORM || fb.bpp != 4 || fb.scanoutOffset ||
        m_width != fb.width || m_height != fb.height || m_mipLevels != 1 ||
        m_arrayLayers != 1 || m_multisampleCount != 1 || isVolumeImage() || is1DImage() ||
        !m_rtViews.empty() || !m_previousSampledViews.empty() || !m_sampledViews.empty())
        return;

    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (!m_backend->importScanoutImage(fb.hva, fb.size, m_width, m_height, fb.pitch, image, memory)) return;
    const auto &vk = m_backend->dispatch();
    const auto device = m_backend->device();
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = m_vkFormat;
    info.components = sampleComponents(m_svgaFormat);
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    const VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb || vk.vkCreateImageView(device, &info, nullptr, &view) != VK_SUCCESS) {
        vk.vkDestroyImage(device, image, nullptr);
        m_backend->freeMemory(memory);
        m_backend->releaseScanoutImage();
        return;
    }

    const bool hasPixels = currentLayout() != VK_IMAGE_LAYOUT_UNDEFINED;
    if (hasPixels) transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    m_scanoutBackup = {m_image, m_memory, m_imageView, currentLayout()};
    m_image = image;
    m_memory = memory;
    m_imageView = view;
    setLayout(VK_IMAGE_LAYOUT_UNDEFINED);
    if (hasPixels) {
        transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {m_width, m_height, 1};
        vk.vkCmdCopyImage(cb, m_scanoutBackup.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    log_msg("[libqemu_svga3d] Screen target %u renders directly into mapped scanout\n", m_sid);
}

Svga3VlknStatus VlknSurface::detachScanout()
{
    if (!isScanoutImage()) return SVGA3_VLKN_SUCCESS;
    const VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImage image = m_image;
    VkDeviceMemory memory = m_memory;
    std::vector<VkImageView> views{m_imageView};
    for (const auto &entry : m_rtViews) views.push_back(entry.second);
    for (const auto &entry : m_sampledViews) views.push_back(entry.second);
    views.insert(views.end(), m_previousSampledViews.begin(), m_previousSampledViews.end());
    m_rtViews.clear();
    m_sampledViews.clear();
    m_previousSampledViews.clear();
    m_image = m_scanoutBackup.image;
    m_memory = m_scanoutBackup.memory;
    m_imageView = m_scanoutBackup.view;
    setLayout(m_scanoutBackup.layout);
    m_scanoutBackup = {};
    transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {m_width, m_height, 1};
    m_backend->dispatch().vkCmdCopyImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    m_backend->retireImage(image, memory, std::move(views));
    m_backend->releaseScanoutImage();
    return m_backend->flushCommandBuffer();
}

void VlknSurface::destroy() {
    /* Recorded or in-flight commands may still use these objects. Retire them
     * to the current command serial instead of waiting for the GPU. */
    if (m_backend && m_backend->device()) {
        std::vector<VkImageView> views;
        if (m_imageView) views.push_back(m_imageView);
        for (auto &view:m_rtViews) views.push_back(view.second);
        for (const auto &entry : m_sampledViews) views.push_back(entry.second);
        views.insert(views.end(),m_previousSampledViews.begin(),m_previousSampledViews.end());
        /* The surface budget was released by its owner; keep its bytes
         * charged until the retired allocations are actually freed. */
        const bool hasImage = m_image || m_memory || !views.empty();
        const bool hasBuffer = m_buffer || m_bufferMemory;
        const size_t charge = (hasImage || hasBuffer) ? m_budgetedBytes : 0;
        if (hasBuffer) {
            if (charge) m_backend->resourceBudgets().chargeSurfaceBytes(hasImage ? 0 : charge);
            m_backend->retireBuffer(m_buffer,m_bufferMemory,m_bufferMapped,m_backend->recordingSerial(),
                                    hasImage ? 0 : charge);
        }
        if (hasImage) m_backend->retireImage(m_image,m_memory,std::move(views),charge);
        if (isScanoutImage()) {
            m_backend->retireImage(m_scanoutBackup.image, m_scanoutBackup.memory, {m_scanoutBackup.view});
            m_scanoutBackup = {};
            m_backend->releaseScanoutImage();
        }
        m_rtViews.clear(); m_sampledViews.clear(); m_previousSampledViews.clear();
        m_image=VK_NULL_HANDLE; m_imageView=VK_NULL_HANDLE; m_memory=VK_NULL_HANDLE;
        m_buffer=VK_NULL_HANDLE; m_bufferMemory=VK_NULL_HANDLE; m_bufferMapped=nullptr; m_bufferSize=0;
        return;
    }

    if (m_bufferMapped && m_bufferMemory) {
        m_backend->dispatch().vkUnmapMemory(m_backend->device(), m_bufferMemory);
        m_bufferMapped = nullptr;
    }
    if (m_buffer) {
        m_backend->dispatch().vkDestroyBuffer(m_backend->device(), m_buffer, nullptr);
        m_buffer = VK_NULL_HANDLE;
    }
    if (m_bufferMemory) {
        m_backend->freeMemory(m_bufferMemory);
        m_bufferMemory = VK_NULL_HANDLE;
    }
    m_bufferSize = 0;

    for (auto &pair : m_rtViews) {
        if (pair.second) {
            m_backend->dispatch().vkDestroyImageView(m_backend->device(), pair.second, nullptr);
        }
    }
    m_rtViews.clear();
    for (const auto &entry : m_sampledViews)
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), entry.second, nullptr);
    m_sampledViews.clear();

    for (VkImageView view : m_previousSampledViews) {
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), view, nullptr);
    }
    m_previousSampledViews.clear();

    if (m_imageView) {
        m_backend->dispatch().vkDestroyImageView(m_backend->device(), m_imageView, nullptr);
        m_imageView = VK_NULL_HANDLE;
    }

    if (m_image) {
        m_backend->dispatch().vkDestroyImage(m_backend->device(), m_image, nullptr);
        m_image = VK_NULL_HANDLE;
    }

    if (m_memory) {
        m_backend->freeMemory(m_memory);
        m_memory = VK_NULL_HANDLE;
    }
}

VkFormat VlknSurface::viewFormat(bool srgb) const {
    if (!srgb) return m_vkFormat;
    switch (m_vkFormat) {
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
        case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
        default: return m_vkFormat; // Gamma applies only to formats with an sRGB twin.
    }
}

bool VlknSurface::copyCompatibleFormat(const VlknSurface &destination) const
{
    return nativeAspectMask() == destination.nativeAspectMask() &&
           (m_vkFormat == destination.m_vkFormat ||
            viewFormat(true) == destination.m_vkFormat ||
            destination.viewFormat(true) == m_vkFormat);
}

VkImageViewType VlknSurface::defaultSampledViewType() const
{
    if (m_isCubeMap) return VK_IMAGE_VIEW_TYPE_CUBE;
    if (isVolumeImage()) return VK_IMAGE_VIEW_TYPE_3D;
    if (is1DImage()) return m_arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    return m_arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
}

VkImageView VlknSurface::sampledView(bool srgb) {
    if (!srgb || viewFormat(true) == m_vkFormat) return m_imageView;
    // Share the bounded view cache; sampled entries use the otherwise unused high bit.
    uint64_t key = (uint64_t(1) << 63) | m_viewMipLevels;
    auto found = m_rtViews.find(key);
    if (found != m_rtViews.end()) return found->second;
    if (m_rtViews.size() >= SVGA3_MAX_RT_VIEWS) return VK_NULL_HANDLE;
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = m_image;
    info.viewType = defaultSampledViewType();
    info.format = viewFormat(true);
    info.components = sampleComponents(m_svgaFormat);
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, m_viewMipLevels, 0, m_arrayLayers};
    VkImageView view = VK_NULL_HANDLE;
    if (m_backend->dispatch().vkCreateImageView(m_backend->device(), &info, nullptr, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    m_rtViews[key] = view;
    return view;
}

VkImageView VlknSurface::sampledView(VkImageViewType type, uint32_t baseMip, uint32_t mipCount,
                                      uint32_t baseLayer, uint32_t layerCount, bool srgb, bool stencil)
{
    if (!m_image || (stencil && !(nativeAspectMask() & VK_IMAGE_ASPECT_STENCIL_BIT)) || !mipCount || uint64_t(baseMip) + mipCount > m_mipLevels ||
        !layerCount || uint64_t(baseLayer) + layerCount > m_arrayLayers)
        return VK_NULL_HANDLE;

    const bool volume = isVolumeImage();
    switch (type) {
    case VK_IMAGE_VIEW_TYPE_3D:
        if (!volume) return VK_NULL_HANDLE;
        break;
    case VK_IMAGE_VIEW_TYPE_CUBE:
        if (!m_isCubeMap || baseLayer % 6 || layerCount != 6) return VK_NULL_HANDLE;
        break;
    case VK_IMAGE_VIEW_TYPE_1D:
        if (!is1DImage() || layerCount != 1) return VK_NULL_HANDLE;
        break;
    case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
        if (!is1DImage()) return VK_NULL_HANDLE;
        break;
    case VK_IMAGE_VIEW_TYPE_2D:
        if (volume || is1DImage() || layerCount != 1) return VK_NULL_HANDLE;
        break;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
        if (volume || is1DImage()) return VK_NULL_HANDLE;
        break;
    default:
        return VK_NULL_HANDLE;
    }

    if (!stencil && type == defaultSampledViewType() && !baseMip && mipCount == m_viewMipLevels && !baseLayer && layerCount == m_arrayLayers)
        return sampledView(srgb);

    const uint32_t viewFlags = uint32_t(srgb) | (uint32_t(stencil) << 1);
    const std::array<uint32_t, 6> key{uint32_t(type), baseMip, mipCount, baseLayer, layerCount, viewFlags};
    auto found = m_sampledViews.find(key);
    if (found != m_sampledViews.end()) return found->second;
    if (m_sampledViews.size() >= SVGA3_MAX_RT_VIEWS) return VK_NULL_HANDLE;
    VkImageViewCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = m_image;
    info.viewType = type;
    info.format = viewFormat(srgb);
    info.components = sampleComponents(m_svgaFormat);
    const VkImageAspectFlags aspect = stencil ? VK_IMAGE_ASPECT_STENCIL_BIT :
                                     m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    info.subresourceRange = {aspect, baseMip, mipCount, baseLayer, layerCount};
    VkImageView view = VK_NULL_HANDLE;
    if (m_backend->dispatch().vkCreateImageView(m_backend->device(), &info, nullptr, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    m_sampledViews.emplace(key, view);
    return view;
}

VkImageView VlknSurface::getRenderTargetView(uint32_t mip, uint32_t face, bool srgb) {
    /* Validate against the surface: out-of-range levels/faces make
     * vkCreateImageView fail or misbehave, and each unique (mip,face)
     * caches a view — unbounded without this check. */
    if (mip >= m_mipLevels || face >= (isVolumeImage() ? m_mips[mip].depth : m_arrayLayers)) {
        return VK_NULL_HANDLE;
    }
    uint64_t key = ((uint64_t)mip << 32) | (uint64_t)face | (uint64_t(srgb) << 62);
    auto it = m_rtViews.find(key);
    if (it != m_rtViews.end()) {
        return it->second;
    }
    /* Bound the view cache: each entry holds a driver-side VkImageView. Only
     * a new view counts against the cap; cached ones stay usable at it. */
    if (m_rtViews.size() >= SVGA3_MAX_RT_VIEWS) {
        return VK_NULL_HANDLE;
    }

    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = m_image;
    viewInfo.viewType = is1DImage() ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = viewFormat(srgb);
    viewInfo.subresourceRange.aspectMask = nativeAspectMask();
    viewInfo.subresourceRange.baseMipLevel = mip;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.baseArrayLayer = face;
    viewInfo.subresourceRange.layerCount = 1;

    VkImageView view = VK_NULL_HANDLE;
    VkResult viewRes = m_backend->dispatch().vkCreateImageView(m_backend->device(), &viewInfo, nullptr, &view);
    if (viewRes != VK_SUCCESS) {
        /* Do not cache the failure: a null entry would poison this
         * (mip, face) pair for the surface's whole lifetime, and callers
         * already treat a null return as "no view". */
        log_msg("[libqemu_svga3d] getRenderTargetView: vkCreateImageView failed (%d)\n", viewRes);
        return VK_NULL_HANDLE;
    }
    m_rtViews[key] = view;
    return view;
}

const SurfaceMipLevel* VlknSurface::getMipInfo(uint32_t mipLevel) const {
    if (mipLevel < m_mips.size()) {
        return &m_mips[mipLevel];
    }
    return nullptr;
}

/* Vulkan buffer copies use separate depth and stencil planes. The legacy
 * D24 and DX D24 formats place stencil at opposite ends of the guest word. */
Svga3VlknStatus VlknSurface::dmaPackedDepth(bool upload, uint32_t mipLevel,
                                          const SVGA3dBox *box, void *guestData,
                                          size_t guestStride, uint32_t face) {
    const auto &mip = m_mips[mipLevel];
    const SVGA3dBox area = box ? *box : SVGA3dBox{0, 0, 0, mip.width, mip.height, mip.depth};
    const size_t pixels = size_t(area.w) * area.h * area.d;
    const bool stencil = svga3_format_has_stencil(m_svgaFormat);
    if (pixels > SIZE_MAX / (stencil ? 5 : 4)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t depthBytes = pixels * 4;
    const size_t bytes = depthBytes + (stencil ? pixels : 0);
    const bool depth32Stencil = m_svgaFormat == SVGA3D_D32_FLOAT_S8X24_UINT;
    const bool dxDepth24 = m_svgaFormat == SVGA3D_R24G8_TYPELESS || m_svgaFormat == SVGA3D_D24_UNORM_S8_UINT;
    const size_t texelBytes = depth32Stencil ? 8 : 4;
    const size_t stride = guestStride ? guestStride : size_t(area.w) * texelBytes;
    /* New depth buffers are bound to zeroed pages. Zero is depth 0, stencil 0
     * in every packed format, so a clear stores the same texels without the
     * conversion and without waiting for a temporary buffer. */
    const size_t guestBytes = pixels * texelBytes;
    const auto *texels = static_cast<const uint8_t*>(guestData);
    if (upload && pixels && m_mipLevels == 1 && m_arrayLayers == 1 && !isVolumeImage() &&
        area.w == mip.width && area.h == mip.height && stride == size_t(area.w) * texelBytes &&
        !texels[0] && !memcmp(texels, texels + 1, guestBytes - 1)) {
        const VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
        if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearDepthStencilValue zero{};
        const VkImageSubresourceRange range{nativeAspectMask(), 0, 1, 0, 1};
        m_backend->dispatch().vkCmdClearDepthStencilImage(cb, m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                          &zero, 1, &range);
        return SVGA3_VLKN_SUCCESS;
    }
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    auto st = m_backend->createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buffer, &memory);
    if (st != SVGA3_VLKN_SUCCESS) return st;
    void *mapped = nullptr;
    if (m_backend->dispatch().vkMapMemory(m_backend->device(), memory, 0, bytes, 0, &mapped) != VK_SUCCESS || !mapped) {
        m_backend->destroyBuffer(buffer, memory);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    auto *plane = static_cast<uint8_t*>(mapped);
    auto *guest = static_cast<uint8_t*>(guestData);
    if (upload) {
        for (size_t i = 0; i < pixels; ++i) {
            const auto *texel = guest + (i / area.w) * stride + (i % area.w) * texelBytes;
            uint32_t packed;
            memcpy(&packed, texel, 4);
            if (depth32Stencil || dxDepth24) {
                const uint32_t depth = depth32Stencil ? packed : (packed & 0xffffffu);
                memcpy(plane + i * 4, &depth, 4);
                plane[depthBytes + i] = texel[depth32Stencil ? 4 : 3];
                continue;
            }
            if (m_vkFormat == VK_FORMAT_D32_SFLOAT) {
                const float depth = float(packed >> 8) / 16777215.0f;
                memcpy(plane + i * 4, &depth, 4);
            } else {
                const uint32_t depth = packed >> 8;
                memcpy(plane + i * 4, &depth, 4);
            }
            if (stencil) plane[depthBytes + i] = uint8_t(packed);
        }
    }
    const VkImageAspectFlags aspects = nativeAspectMask();
    const VkImageLayout transferLayout = upload ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) {
        m_backend->dispatch().vkUnmapMemory(m_backend->device(), memory);
        m_backend->destroyBuffer(buffer, memory);
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = subresourceLayout(mipLevel,face) == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = upload ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = subresourceLayout(mipLevel,face);
    barrier.newLayout = transferLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = m_image;
    barrier.subresourceRange = {aspects, mipLevel, 1, face,
        isVolumeImage() ? VK_REMAINING_ARRAY_LAYERS : 1};
    m_backend->dispatch().vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkBufferImageCopy regions[2] = {};
    regions[0].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, mipLevel, face, 1};
    regions[0].imageOffset = {int32_t(area.x), int32_t(area.y), int32_t(area.z)};
    regions[0].imageExtent = {area.w, area.h, area.d};
    regions[1] = regions[0];
    regions[1].bufferOffset = depthBytes;
    regions[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    if (upload) m_backend->dispatch().vkCmdCopyBufferToImage(cb, buffer, m_image, transferLayout, stencil ? 2 : 1, regions);
    else m_backend->dispatch().vkCmdCopyImageToBuffer(cb, m_image, transferLayout, buffer, stencil ? 2 : 1, regions);
    barrier.oldLayout = transferLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    barrier.srcAccessMask = upload ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    m_backend->dispatch().vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);
    setSubresourceLayout(mipLevel,face,barrier.newLayout);
    if (!upload) m_backend->recordHostReadBarrier(cb, buffer, 0, bytes);
    const uint64_t serial = m_backend->recordingSerial();
    st = m_backend->flushCommandBuffer();
    if (st == SVGA3_VLKN_SUCCESS && !upload) {
        for (size_t i = 0; i < pixels; ++i) {
            auto *texel = guest + (i / area.w) * stride + (i % area.w) * texelBytes;
            if (depth32Stencil) {
                memcpy(texel, plane + i * 4, 4);
                memset(texel + 4, 0, 4);
                texel[4] = plane[depthBytes + i];
                continue;
            }
            uint32_t depth;
            if (m_vkFormat == VK_FORMAT_D32_SFLOAT) {
                float value;
                memcpy(&value, plane + i * 4, 4);
                depth = uint32_t(std::lround(std::clamp(double(value), 0.0, 1.0) * 16777215.0));
            } else memcpy(&depth, plane + i * 4, 4);
            const uint32_t stencilByte = stencil ? plane[depthBytes + i] : 0;
            const uint32_t packed = dxDepth24 ? (depth & 0xffffffu) | stencilByte << 24 :
                ((depth & 0xffffffu) << 8) | stencilByte;
            memcpy(texel, &packed, 4);
        }
    }
    if (st == SVGA3_VLKN_SUCCESS) {
        m_backend->dispatch().vkUnmapMemory(m_backend->device(), memory);
        m_backend->destroyBuffer(buffer, memory);
    } else {
        m_backend->retireBuffer(buffer, memory, mapped, serial, 0);
    }
    return st;
}

void VlknSurface::dropCompletedPatches()
{
    const uint64_t completed = m_backend->completedSubmissionSerial();
    while (!m_patches.empty() && m_patches.front().serial <= completed) m_patches.pop_front();
}

bool VlknSurface::overlapsPatch(size_t offset, size_t size) const
{
    return std::any_of(m_patches.begin(), m_patches.end(), [&](const BufferPatch &patch) {
        return patch.offset < offset + size && offset < patch.offset + patch.size;
    });
}

void VlknSurface::readCurrent(size_t offset, void *out, size_t size) const
{
    memcpy(out, static_cast<const uint8_t *>(m_bufferMapped) + offset, size);
    /* The GPU may not have written these bytes yet. Oldest first, so the
     * newest patch wins. */
    for (const auto &patch : m_patches) {
        const size_t begin = std::max(offset, patch.offset);
        const size_t end = std::min(offset + size, patch.offset + patch.size);
        if (begin < end)
            memcpy(static_cast<uint8_t *>(out) + (begin - offset), patch.data + (begin - patch.offset), end - begin);
    }
}

const uint8_t *VlknSurface::currentBytes(size_t offset, size_t size, std::vector<uint8_t> &scratch) const
{
    if (!overlapsPatch(offset, size)) return static_cast<const uint8_t *>(m_bufferMapped) + offset;
    scratch.resize(size);
    readCurrent(offset, scratch.data(), size);
    return scratch.data();
}

/* Move to a new allocation, leaving the old one to recorded commands. The
 * caller fills [begin, end); the rest keeps its contents when `preserve`.
 * Both stay charged to the budget until the old one is retired. */
bool VlknSurface::renameBuffer(size_t begin, size_t end, bool preserve)
{
    auto &budgets = m_backend->resourceBudgets();
    if (!budgets.tryReserveSurfaceBytes(m_bufferSize)) return false;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    const auto status = m_backend->createBuffer(
        m_bufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        (m_svgaFormat == SVGA3D_BUFFER ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : 0) |
        (supportsStreamOutput() ? VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT : 0),
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        &buffer, &memory);
    if (status != SVGA3_VLKN_SUCCESS ||
        m_backend->dispatch().vkMapMemory(m_backend->device(), memory, 0, m_bufferSize, 0, &mapped) != VK_SUCCESS) {
        if (buffer || memory) m_backend->destroyBuffer(buffer, memory);
        budgets.releaseSurfaceBytes(m_bufferSize);
        return false;
    }
    if (preserve) {
        readCurrent(0, mapped, begin);
        readCurrent(end, static_cast<uint8_t *>(mapped) + end, m_bufferSize - end);
    }
    m_backend->retireBuffer(m_buffer, m_bufferMemory, m_bufferMapped, m_lastBoundDrawSerial, m_bufferSize);
    m_buffer = buffer;
    m_bufferMemory = memory;
    m_bufferMapped = mapped;
    m_lastBoundDrawSerial = 0;
    m_patches.clear();
    return true;
}

/* Change bytes that recorded commands may still read, by copying on the GPU
 * in command order: earlier draws see the old bytes, later commands the new
 * ones. Guests commonly resend a whole buffer to change a few bytes, so only
 * what differs is copied. Returns OUT_OF_MEMORY, having changed nothing, when
 * a new allocation suits the upload better. */
Svga3VlknStatus VlknSurface::patchBuffer(size_t offset, size_t size, const BufferSource &read)
{
    if (m_backend->prefersBufferRename(m_bufferSize)) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    constexpr size_t maxEdits = 16, maxPatches = 64;
    constexpr size_t chunkBytes = 32 * 1024, pageBytes = 4096, lineBytes = 64;
    const size_t maxBytes = std::clamp<size_t>(m_bufferSize / 4, 64 * 1024, 1024 * 1024);
    /* Comparing against uncached memory costs more than it saves. */
    const bool compare = m_backend->hasCachedBufferMemory();
    if (!compare && size > maxBytes) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;

    std::array<VkBufferCopy, maxEdits> edits;   /* srcOffset is relative to `bytes` */
    size_t count = 0, kept = 0;
    std::unique_ptr<uint8_t[]> bytes(new uint8_t[std::min(size, maxBytes + chunkBytes)]);
    std::vector<uint8_t> scratch;
    for (size_t done = 0, chunk; done < size; done += chunk) {
        chunk = std::min(chunkBytes, size - done);
        const uint8_t *incoming = bytes.get() + kept;
        const auto status = read(done, bytes.get() + kept, chunk);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        const uint8_t *current = compare ? currentBytes(offset + done, chunk, scratch) : nullptr;
        for (size_t page = 0; page < chunk; page += pageBytes) {
            size_t begin = page, end = std::min(page + pageBytes, chunk);
            if (compare) {
                const auto same = [&](size_t at, size_t length) { return !memcmp(incoming + at, current + at, length); };
                if (same(begin, end - begin)) continue;
                while (end - begin > lineBytes && same(begin, lineBytes)) begin += lineBytes;
                while (end - begin > lineBytes && same(end - lineBytes, lineBytes)) end -= lineBytes;
            }
            const size_t length = end - begin, target = offset + done + begin;
            if (kept + length > maxBytes) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            if (count && edits[count - 1].dstOffset + edits[count - 1].size == target) {
                edits[count - 1].size += length;
            } else {
                /* The limit on pending patches bounds what readers walk. */
                if (count == maxEdits || m_patches.size() + count == maxPatches)
                    return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
                edits[count++] = {kept, target, length};
            }
            memmove(bytes.get() + kept, incoming + begin, length);
            kept += length;
        }
    }
    if (!count) return SVGA3_VLKN_SUCCESS;

    std::lock_guard<std::mutex> lock(m_backend->stagingMutex());
    const VkDeviceSize staging = m_backend->stagingAlloc(kept);
    if (staging == VlknBackend::kStagingAllocFailed) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    m_backend->endActiveRenderPass();
    const VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const uint64_t serial = m_backend->recordingSerial();
    const auto *data = static_cast<const uint8_t *>(memcpy(m_backend->stagingMappedAt(staging), bytes.get(), kept));
    for (size_t i = 0; i < count; ++i) {
        m_patches.push_back({serial, size_t(edits[i].dstOffset), size_t(edits[i].size), data + edits[i].srcOffset});
        edits[i].srcOffset += staging;
    }
    const auto &vk = m_backend->dispatch();
    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = m_buffer;
    barrier.offset = edits[0].dstOffset;
    barrier.size = edits[count - 1].dstOffset + edits[count - 1].size - barrier.offset;
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 0, nullptr, 1, &barrier, 0, nullptr);
    vk.vkCmdCopyBuffer(cb, m_backend->stagingBuffer(), m_buffer, uint32_t(count), edits.data());
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                            VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                            0, 0, nullptr, 1, &barrier, 0, nullptr);
    /* Until the copy completes, a direct CPU write here would race it. */
    markBoundRangeForDraw(serial, barrier.offset, barrier.size);
    invalidateIndexBounds();
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurface::uploadBuffer(size_t offset, size_t size, const BufferSource &read)
{
    if (size > SVGA3_MAX_DMA_BYTES || offset > SVGA3_MAX_DMA_BYTES - size) {
        log_msg("[libqemu_svga3d] uploadBuffer error: range %zu+%zu exceeds max %zu (sid=%u)\n",
                offset, size, SVGA3_MAX_DMA_BYTES, m_sid);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    const size_t end = offset + size;
    if (end > m_bufferSize) {
        const auto status = ensureBufferSize(end);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    if (!m_buffer || !m_bufferMemory) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    /* Bytes written by copies and stream output are known only once done. */
    if (m_lastGpuBufferWrite > m_backend->completedSubmissionSerial()) {
        const auto status = m_backend->flushCommandBuffer();
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    dropCompletedPatches();
    if (!m_bufferMapped &&
        m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0, m_bufferSize, 0,
                                          &m_bufferMapped) != VK_SUCCESS) {
        m_bufferMapped = nullptr;
        log_msg("[libqemu_svga3d] uploadBuffer error: vkMapMemory failed (sid=%u, bufSize=%zu)\n", m_sid, m_bufferSize);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    /* The part of the upload that pending commands use. An unsynchronized
     * upload promises to avoid the guest's draws, but the guest does not
     * know about our own pending patches. */
    size_t usedBegin = end, usedEnd = end;
    if (m_lastBoundDrawSerial > m_backend->completedSubmissionSerial()) {
        size_t first = 0, last = m_bufferSize;
        if (m_uploadUnsynchronized) {
            first = m_bufferSize;
            last = 0;
            for (const auto &patch : m_patches) {
                first = std::min(first, patch.offset);
                last = std::max(last, patch.offset + patch.size);
            }
        } else if (m_boundRangeEnd) {
            first = m_boundRangeStart;
            last = m_boundRangeEnd;
        }
        first = std::max(first, offset);
        last = std::min(last, end);
        if (first < last) {
            usedBegin = first;
            usedEnd = last;
        }
    }
    if (usedBegin < usedEnd) {
        auto status = patchBuffer(usedBegin, usedEnd - usedBegin, [&](size_t at, void *out, size_t bytes) {
            return read(usedBegin - offset + at, out, bytes);
        });
        if (status == SVGA3_VLKN_ERROR_OUT_OF_MEMORY) {
            /* Without room for a new allocation, wait and write in place. */
            if (!renameBuffer(offset, end, !m_uploadDiscard)) {
                status = m_backend->flushCommandBuffer();
                if (status != SVGA3_VLKN_SUCCESS) return status;
                dropCompletedPatches();
            }
            usedBegin = usedEnd = end;
        } else if (status != SVGA3_VLKN_SUCCESS) {
            return status;
        }
    }

    /* The CPU writes the rest directly. */
    if (usedBegin == offset && usedEnd == end) return SVGA3_VLKN_SUCCESS;
    invalidateIndexBounds();
    auto *mapped = static_cast<uint8_t *>(m_bufferMapped);
    if (offset < usedBegin) {
        const auto status = read(0, mapped + offset, usedBegin - offset);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    return usedEnd < end ? read(usedEnd - offset, mapped + usedEnd, end - usedEnd) : SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurface::dmaUpload(uint32_t mipLevel,
                                      const SVGA3dBox *box,
                                      const void *guestData,
                                      size_t guestStride,
                                      bool isLinear, uint32_t face)
{
    if (!guestData || (mipLevel >= m_mipLevels || face >= m_arrayLayers)) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }


    const SurfaceMipLevel &mip = m_mips[mipLevel];
    uint32_t bw = box ? box->w : mip.width;
    uint32_t bh = box ? box->h : mip.height;
    uint32_t bd = box ? box->d : mip.depth;
    uint32_t bx = box ? box->x : 0;
    uint32_t by = box ? box->y : 0;
    uint32_t bz = box ? box->z : 0;

    bool isLinearBuffer = isLinear || (m_svgaFormat == SVGA3D_BUFFER) ||
                          (m_image == VK_NULL_HANDLE) ||
                          (((m_flags & (SVGA3D_SURFACE_HINT_VERTEXBUFFER | SVGA3D_SURFACE_HINT_INDEXBUFFER)) != 0) && m_height <= 1 && m_depth <= 1) ||
                          (m_height <= 1 && m_depth <= 1 && (bw > mip.width || (bx + bw) > mip.width));

    if (isLinearBuffer) {
        const auto *bytes = static_cast<const uint8_t *>(guestData);
        return uploadBuffer(bx, bw, [bytes](size_t at, void *out, size_t size) {
            memcpy(out, bytes + at, size);
            return SVGA3_VLKN_SUCCESS;
        });
    }

    const bool compressed = svga3_format_is_compressed(m_svgaFormat);
    const size_t block = compressed ? 4 : 1;
    const size_t bpp = svga3_format_bytes_per_pixel(m_svgaFormat);
    if (!bw || !bh || !bd || !bpp || uint64_t(bx) + bw > mip.width ||
        uint64_t(by) + bh > mip.height || uint64_t(bz) + bd > mip.depth ||
        (compressed && ((bx % block) || (by % block) ||
         ((bw % block) && uint64_t(bx) + bw != mip.width) ||
         ((bh % block) && uint64_t(by) + bh != mip.height))))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t copyRowBytes = ((size_t(bw) + block - 1) / block) * bpp;
    const size_t copyRows = (size_t(bh) + block - 1) / block;
    if (copyRowBytes > SIZE_MAX / copyRows / bd)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t totalBytes = copyRowBytes * copyRows * bd;
    if (guestStride && guestStride < copyRowBytes)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    /* 64-bit comparisons: the 32-bit sums wrapped for large boxes,
     * letting out-of-image boxes pass and driving negative Vulkan extents. */
    bool fitsInImage = (m_image != VK_NULL_HANDLE) &&
                       ((uint64_t)bx + bw <= mip.width) &&
                       ((uint64_t)by + bh <= mip.height) &&
                       ((uint64_t)bz + bd <= mip.depth);

    if (!fitsInImage) {
        log_msg("[libqemu_svga3d] dmaUpload error: box does not fit in image (sid=%u, box=(%u,%u %ux%u), mip=(%ux%u))\n",
                m_sid, bx, by, bw, bh, mip.width, mip.height);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (mipLevel > 0) {
        ensureViewMipLevels(mipLevel + 1);
    }
    if (isPackedDepth()) return dmaPackedDepth(true, mipLevel, box, const_cast<void*>(guestData), guestStride, face);

    /* Validate the linear shadow-copy range BEFORE recording anything: a
     * failure here must not leave a half-recorded barrier in the open
     * command buffer with subresourceLayout(mipLevel,face) unchanged. */
    const bool doLinearShadowCopy = (mipLevel == 0 && m_buffer && m_bufferMemory && !compressed);
    if (doLinearShadowCopy) {
        /* 64-bit: (bx+bw) wrapped in 32-bit, undersizing the buffer. */
        uint64_t bxw = (uint64_t)bx + bw;
        uint64_t bzw = (uint64_t)bz + bd;
        uint64_t byh = (uint64_t)by + bh;
        uint64_t maxOffset64 = 0;
        bool ov = (bd == 0 || bzw == 0) ||
                  __builtin_mul_overflow(bzw - 1, (uint64_t)mip.height, &maxOffset64) ||
                  __builtin_add_overflow(maxOffset64, byh - (bh ? 1 : 0), &maxOffset64) ||
                  __builtin_mul_overflow(maxOffset64, (uint64_t)mip.rowPitch, &maxOffset64) ||
                  __builtin_add_overflow(maxOffset64, bxw * bpp, &maxOffset64);
        if (ov || maxOffset64 > SVGA3_MAX_DMA_BYTES) {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        Svga3VlknStatus ensSt = ensureBufferSize((size_t)maxOffset64);
        if (ensSt != SVGA3_VLKN_SUCCESS) return ensSt;
        if (m_lastBoundDrawSerial > m_backend->completedSubmissionSerial()) {
            Svga3VlknStatus flushSt = m_backend->flushCommandBuffer();
            if (flushSt != SVGA3_VLKN_SUCCESS) return flushSt;
        }
    }

    /* Allocate staging buffer space: bump-allocate the persistent buffer so
     * consecutive uploads batch without a queue idle each. Flush only when
     * the range would be reused (bump overflow) or when a reader runs. */
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    void *mapped = nullptr;
    VkDeviceSize stagingOffset = 0;
    std::unique_lock<std::mutex> stagingLock;
    bool usingPersistentStaging = false;

    if (totalBytes <= m_backend->stagingSize() && m_backend->stagingBuffer() && m_backend->stagingMapped()) {
        stagingLock = std::unique_lock<std::mutex>(m_backend->stagingMutex());
        stagingOffset = m_backend->stagingAlloc(totalBytes);
        if (stagingOffset == VlknBackend::kStagingAllocFailed) {
            /* Range would be reused: flush to retire pending ranges, retry. */
            Svga3VlknStatus fst = m_backend->flushCommandBuffer();
            if (fst != SVGA3_VLKN_SUCCESS) return fst;
            stagingOffset = m_backend->stagingAlloc(totalBytes);
            if (stagingOffset == VlknBackend::kStagingAllocFailed)
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }
        stagingBuf = m_backend->stagingBuffer();
        mapped = m_backend->stagingMappedAt(stagingOffset);
        usingPersistentStaging = true;
    } else {
        Svga3VlknStatus st = m_backend->createBuffer(
            totalBytes,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &stagingBuf,
            &stagingMem
        );
        if (st != SVGA3_VLKN_SUCCESS) return st;
        if (m_backend->dispatch().vkMapMemory(m_backend->device(), stagingMem, 0,
                                              totalBytes, 0, &mapped) != VK_SUCCESS ||
            !mapped) {
            m_backend->destroyBuffer(stagingBuf, stagingMem);
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        }
    }

    if (guestStride == 0 || guestStride == copyRowBytes) {
        memcpy(mapped, guestData, totalBytes);
    } else {
        /* Strided row-by-row copy */
        uint8_t *dst = (uint8_t*)mapped;
        const uint8_t *src = (const uint8_t*)guestData;
        for (uint32_t z = 0; z < bd; ++z) {
            for (size_t y = 0; y < copyRows; ++y) {
                memcpy(dst, src, copyRowBytes);
                dst += copyRowBytes;
                src += guestStride;
            }
        }
    }

    /* Also copy into vertex/index backing VkBuffer (range validated above,
     * before any command was recorded). */
    if (doLinearShadowCopy) {
        if (m_buffer && m_bufferMemory) {
            void *bufMapped = m_bufferMapped;
            bool needUnmap = false;
            if (!bufMapped) {
                if (m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0, m_bufferSize, 0, &bufMapped) == VK_SUCCESS) {
                    needUnmap = true;
                }
            }
            if (bufMapped) {
                invalidateIndexBounds();
                uint8_t *dstBuf = static_cast<uint8_t*>(bufMapped);
                const uint8_t *srcBuf = static_cast<const uint8_t*>(mapped);
                for (uint32_t z = 0; z < bd; ++z) {
                    for (size_t y = 0; y < copyRows; ++y) {
                        size_t dstOffset = (static_cast<size_t>(bz + z) * mip.height + (by + y)) * mip.rowPitch + static_cast<size_t>(bx) * bpp;
                        if (dstOffset < m_bufferSize) {
                            size_t copyLen = std::min(copyRowBytes, m_bufferSize - dstOffset);
                            memcpy(dstBuf + dstOffset, srcBuf + (z * copyRows + y) * copyRowBytes, copyLen);
                        }
                    }
                }
                if (needUnmap) {
                    m_backend->dispatch().vkUnmapMemory(m_backend->device(), m_bufferMemory);
                }

                static uint32_t vbuf_upload_cnt = 0;
                vbuf_upload_cnt++;
                if (vbuf_upload_cnt <= 10 || (vbuf_upload_cnt % 500) == 0) {
                    log_msg("[libqemu_svga3d] 2D Buffer upload #%u: sid=%u, box=(%u,%u %ux%u), bpp=%zu, totalBytes=%zu\n",
                            vbuf_upload_cnt, m_sid, bx, by, bw, bh, bpp, totalBytes);
                }
            }
        }
    }

    /* Guest A4R4G4B4 is ARGB in a 16-bit word; the portable Vulkan
     * B4G4R4A4 format reverses the component nibble order. */
    if (m_svgaFormat == SVGA3D_A4R4G4B4) {
        for (size_t i = 0; i < totalBytes; i += 2) {
            uint16_t value;
            memcpy(&value, static_cast<uint8_t*>(mapped) + i, 2);
            value = uint16_t(((value & 0x000F) << 12) | ((value & 0x00F0) << 4) |
                             ((value & 0x0F00) >> 4) | ((value & 0xF000) >> 12));
            memcpy(static_cast<uint8_t*>(mapped) + i, &value, 2);
        }
    }

    if (!usingPersistentStaging) {
        m_backend->dispatch().vkUnmapMemory(m_backend->device(), stagingMem);
    }

    if (m_svgaFormat == SVGA3D_BUFFER) {
        if (!usingPersistentStaging) {
            m_backend->destroyBuffer(stagingBuf, stagingMem);
        }
        return SVGA3_VLKN_SUCCESS;
    }

    /* Allocation may submit and reset the command buffer on arena wrap.
     * Acquire the recording buffer only after allocation and host writes. */
    /* Transition image to TRANSFER_DST_OPTIMAL */
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) {
        if (!usingPersistentStaging) {
            m_backend->destroyBuffer(stagingBuf, stagingMem);
        }
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }

    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = subresourceLayout(mipLevel,face) == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = subresourceLayout(mipLevel,face);
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.image = m_image;
    barrier.subresourceRange.aspectMask = nativeAspectMask();
    barrier.subresourceRange.baseMipLevel = mipLevel;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = face;
    barrier.subresourceRange.layerCount = isVolumeImage() ? VK_REMAINING_ARRAY_LAYERS : 1;

    m_backend->dispatch().vkCmdPipelineBarrier(
        cb,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier
    );

    /* Record buffer to image copy */
    VkBufferImageCopy region = {};
    region.bufferOffset = usingPersistentStaging ? stagingOffset : 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mipLevel;
    region.imageSubresource.baseArrayLayer = face;
    region.imageSubresource.layerCount = 1;
    region.imageOffset.x = (int32_t)bx;
    region.imageOffset.y = (int32_t)by;
    region.imageOffset.z = (int32_t)bz;
    region.imageExtent.width = bw;
    region.imageExtent.height = bh;
    region.imageExtent.depth = bd;

    const PixelBounds unpresented = m_unpresented;
    m_backend->dispatch().vkCmdCopyBufferToImage(
        cb, stagingBuf, m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region
    );

    /* Transition back to SHADER_READ_ONLY_OPTIMAL or COLOR_ATTACHMENT_OPTIMAL */
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    m_backend->dispatch().vkCmdPipelineBarrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier
    );

    setSubresourceLayout(mipLevel,face,barrier.newLayout);
    markWritten(unpresented, PixelBounds::rect(bx, by, bw, bh));
    if (!usingPersistentStaging) {
        /* Temporary buffer: must complete before it can be destroyed. */
        const uint64_t serial = m_backend->recordingSerial();
        Svga3VlknStatus flushSt = m_backend->flushCommandBuffer();
        if (flushSt == SVGA3_VLKN_SUCCESS) {
            m_backend->destroyBuffer(stagingBuf, stagingMem);
        } else {
            m_backend->retireBuffer(stagingBuf, stagingMem, nullptr, serial, 0);
        }
        return flushSt;
    }
    /* Persistent staging: leave the copy unflushed. The next reader (present,
     * blit readback, guest readback, SVGA_CMD_FENCE) or a bump-overflow flush
     * submits it in order, so pixel order is unchanged. */
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurface::dmaDownloadToStaging(uint32_t mipLevel,
                                                const SVGA3dBox *box,
                                                const void **outMappedData,
                                                size_t *outRowPitch,
                                                std::unique_lock<std::mutex> &outLock, uint32_t face)
{
    if (!outMappedData || !outRowPitch || (mipLevel >= m_mipLevels || face >= m_arrayLayers)) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    /* Buffer surfaces have no VkImage; the copy below would null-deref. */
    if (m_image == VK_NULL_HANDLE) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    const SurfaceMipLevel &mip = m_mips[mipLevel];
    uint32_t bw = box ? box->w : mip.width;
    uint32_t bh = box ? box->h : mip.height;
    uint32_t bd = box ? box->d : mip.depth;
    uint32_t bx = box ? box->x : 0;
    uint32_t by = box ? box->y : 0;
    uint32_t bz = box ? box->z : 0;

    const bool compressed = svga3_format_is_compressed(m_svgaFormat);
    const size_t block = compressed ? 4 : 1;
    const size_t bpp = svga3_format_bytes_per_pixel(m_svgaFormat);
    if (!bw || !bh || !bd || !bpp || uint64_t(bx) + bw > mip.width ||
        uint64_t(by) + bh > mip.height || uint64_t(bz) + bd > mip.depth ||
        (compressed && ((bx % block) || (by % block) ||
         ((bw % block) && uint64_t(bx) + bw != mip.width) ||
         ((bh % block) && uint64_t(by) + bh != mip.height))))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t copyRowBytes = ((size_t(bw) + block - 1) / block) * bpp;
    const size_t copyRows = (size_t(bh) + block - 1) / block;
    if (copyRowBytes > SIZE_MAX / copyRows / bd)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t totalBytes = copyRowBytes * copyRows * bd;


    if (isPackedDepth()) {
        std::unique_lock<std::mutex> lock(m_backend->stagingMutex());
        m_packedDepthReadback.resize(totalBytes);
        auto st = dmaPackedDepth(false, mipLevel, box, m_packedDepthReadback.data(), copyRowBytes, face);
        if (st != SVGA3_VLKN_SUCCESS) return st;
        *outMappedData = m_packedDepthReadback.data();
        *outRowPitch = copyRowBytes;
        outLock = std::move(lock);
        return SVGA3_VLKN_SUCCESS;
    }

    if (totalBytes > m_backend->stagingSize() || !m_backend->stagingBuffer() || !m_backend->stagingMapped()) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    std::unique_lock<std::mutex> lock(m_backend->stagingMutex());

    /* Bump-allocate the download range. This is a reader: the flush below
     * submits any pending uploads first, in order, then this copy. */
    VkDeviceSize stagingOffset = m_backend->stagingAlloc(totalBytes);
    if (stagingOffset == VlknBackend::kStagingAllocFailed) {
        Svga3VlknStatus fst = m_backend->flushCommandBuffer();
        if (fst != SVGA3_VLKN_SUCCESS) return fst;
        stagingOffset = m_backend->stagingAlloc(totalBytes);
        if (stagingOffset == VlknBackend::kStagingAllocFailed)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;

    /* Transition image to TRANSFER_SRC_OPTIMAL */
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = subresourceLayout(mipLevel,face);
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.image = m_image;
    barrier.subresourceRange.aspectMask = nativeAspectMask();
    barrier.subresourceRange.baseMipLevel = mipLevel;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = face;
    barrier.subresourceRange.layerCount = isVolumeImage() ? VK_REMAINING_ARRAY_LAYERS : 1;

    // A prior transfer-source layout has only readers since its last
    // transition. Preserve every write-to-read dependency on other layouts.
    if (subresourceLayout(mipLevel,face) != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        m_backend->dispatch().vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    VkBufferImageCopy region = {};
    region.bufferOffset = stagingOffset;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mipLevel;
    region.imageSubresource.baseArrayLayer = face;
    region.imageSubresource.layerCount = 1;
    region.imageOffset.x = (int32_t)bx;
    region.imageOffset.y = (int32_t)by;
    region.imageOffset.z = (int32_t)bz;
    region.imageExtent.width = bw;
    region.imageExtent.height = bh;
    region.imageExtent.depth = bd;

    m_backend->dispatch().vkCmdCopyImageToBuffer(
        cb, m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_backend->stagingBuffer(), 1, &region
    );

    // Color images remain transfer sources until their next consumer requests
    // its layout. This avoids a restore/transition pair on repeated readbacks.
    // Depth restoration retains its existing attachment synchronization.
    if (m_isDepthStencil) {
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        m_backend->dispatch().vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);
        setSubresourceLayout(mipLevel,face,barrier.newLayout);
    } else {
        setSubresourceLayout(mipLevel,face,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
    m_backend->recordHostReadBarrier(cb, m_backend->stagingBuffer(), stagingOffset, totalBytes);
    Svga3VlknStatus flushSt = m_backend->flushCommandBuffer();
    if (flushSt != SVGA3_VLKN_SUCCESS) {
        return flushSt;
    }

    if (m_svgaFormat == SVGA3D_A4R4G4B4) {
        auto *packed = static_cast<uint8_t*>(m_backend->stagingMappedAt(stagingOffset));
        for (size_t i = 0; i < totalBytes; i += 2) {
            uint16_t value;
            memcpy(&value, packed + i, 2);
            value = uint16_t(((value & 0x000F) << 12) | ((value & 0x00F0) << 4) |
                             ((value & 0x0F00) >> 4) | ((value & 0xF000) >> 12));
            memcpy(packed + i, &value, 2);
        }
    }
    *outMappedData = m_backend->stagingMappedAt(stagingOffset);
    *outRowPitch = copyRowBytes;
    outLock = std::move(lock);

    return SVGA3_VLKN_SUCCESS;
}

void VlknSurface::markBoundRangeForDraw(uint64_t serial, size_t offset, size_t size)
{
    const size_t end = offset + size;
    if (m_lastBoundDrawSerial <= m_backend->completedSubmissionSerial()) {
        m_boundRangeStart = offset;
        m_boundRangeEnd = end;
    } else if (m_boundRangeEnd) {
        m_boundRangeStart = std::min(m_boundRangeStart, offset);
        m_boundRangeEnd = std::max(m_boundRangeEnd, end);
    }
    m_lastBoundDrawSerial = serial;
}

/* Min/max over the non-restart values of `count` indices, noting
 * whether the restart value and any other value occur. Branch-free so the
 * compiler can vectorize it. */
template <typename T>
static void scanIndexRange(const uint8_t *base, uint64_t count, uint32_t &minimum,
                           uint32_t &maximum, bool &hasCut, bool &hasOther)
{
    constexpr T cut = std::numeric_limits<T>::max();
    T low = cut, high = 0;
    bool cutSeen = false, otherSeen = false;
    for (uint64_t i = 0; i < count; ++i) {
        T value;
        memcpy(&value, base + i * sizeof(T), sizeof(T));
        const bool isCut = value == cut;
        cutSeen |= isCut;
        otherSeen |= !isCut;
        low = std::min<T>(low, isCut ? cut : value);
        high = std::max<T>(high, isCut ? T(0) : value);
    }
    hasCut = cutSeen;
    hasOther = otherSeen;
    minimum = otherSeen ? low : UINT32_MAX;
    maximum = otherSeen ? high : 0;
}

Svga3VlknStatus VlknSurface::indexBounds(uint32_t offset, uint32_t count, uint32_t elementBytes,
                                        bool restart, IndexBounds &bounds)
{
    if (!count || (elementBytes != 2 && elementBytes != 4) ||
        uint64_t(offset) + uint64_t(count) * elementBytes > m_bufferSize)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const auto &cached = m_indexBounds;
    if (cached.offset == offset && cached.count == count && cached.elementBytes == elementBytes &&
        cached.restart == restart) {
        bounds = cached.bounds;
        return SVGA3_VLKN_SUCCESS;
    }

    if (m_lastGpuBufferWrite > m_backend->completedSubmissionSerial()) {
        const auto status = m_backend->flushCommandBuffer();
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    if (!m_bufferMapped &&
        m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0,
                                            m_bufferSize, 0, &m_bufferMapped) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    dropCompletedPatches();
    std::vector<uint8_t> scratch;
    const uint32_t cut = elementBytes == 2 ? UINT16_MAX : UINT32_MAX;
    constexpr uint64_t blockElements = 256;
    /* Legacy draws can grow the buffer, so the block count is checked too. */
    const size_t blockCount = m_bufferSize / elementBytes / blockElements;
    if (m_indexSummary.elementBytes != elementBytes || m_indexSummary.blocks.size() != blockCount) {
        m_indexSummary.elementBytes = elementBytes;
        m_indexSummary.blocks.assign(blockCount, {});
    }
    IndexBlock total;
    auto merge = [&](const IndexBlock &b) {
        total.minimum = std::min(total.minimum, b.minimum);
        total.maximum = std::max(total.maximum, b.maximum);
        total.hasCut |= b.hasCut;
        total.hasOther |= b.hasOther;
    };
    auto scan = [&](uint64_t first, uint64_t end) {
        IndexBlock b;
        const auto *base = currentBytes(first * elementBytes, (end - first) * elementBytes, scratch);
        if (elementBytes == 2)
            scanIndexRange<uint16_t>(base, end - first, b.minimum, b.maximum, b.hasCut, b.hasOther);
        else
            scanIndexRange<uint32_t>(base, end - first, b.minimum, b.maximum, b.hasCut, b.hasOther);
        return b;
    };
    const uint64_t first = offset / elementBytes, end = first + count;
    const uint64_t firstBlock = (first + blockElements - 1) / blockElements, endBlock = end / blockElements;
    if (firstBlock >= endBlock) {
        merge(scan(first, end));
    } else {
        merge(scan(first, firstBlock * blockElements));
        for (uint64_t i = firstBlock; i < endBlock; ++i) {
            auto &block = m_indexSummary.blocks[i];
            if (block.generation != m_indexSummary.generation) {
                block = scan(i * blockElements, (i + 1) * blockElements);
                block.generation = m_indexSummary.generation;
            }
            merge(block);
        }
        merge(scan(endBlock * blockElements, end));
    }
    bounds = {};
    if (total.hasOther) {
        bounds.minimum = total.minimum;
        bounds.maximum = total.maximum;
        bounds.hasIndices = true;
    }
    if (!restart && total.hasCut) {
        bounds.minimum = std::min(bounds.minimum, cut);
        bounds.maximum = cut;
        bounds.hasIndices = true;
    }
    m_indexBounds = {offset, count, elementBytes, restart, bounds};
    return SVGA3_VLKN_SUCCESS;
}

bool VlknSurface::usesLinearDma(uint32_t mipLevel, uint32_t x, uint32_t width) const
{
    if (m_svgaFormat == SVGA3D_BUFFER || !m_image) return true;
    if (m_height > 1 || m_depth > 1) return false;
    const auto *mip = getMipInfo(mipLevel);
    return (m_flags & (SVGA3D_SURFACE_HINT_VERTEXBUFFER | SVGA3D_SURFACE_HINT_INDEXBUFFER)) ||
           (mip && uint64_t(x) + width > mip->width);
}

Svga3VlknStatus VlknSurface::dmaDownload(uint32_t mipLevel,
                                        const SVGA3dBox *box,
                                        void *outGuestData,
                                        size_t guestStride,
                                        bool isLinear, uint32_t face)
{
    if (!outGuestData || (mipLevel >= m_mipLevels || face >= m_arrayLayers)) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    const SurfaceMipLevel &mip = m_mips[mipLevel];
    uint32_t bw = box ? box->w : mip.width;
    uint32_t bh = box ? box->h : mip.height;
    uint32_t bd = box ? box->d : mip.depth;
    uint32_t bx = box ? box->x : 0;
    uint32_t by = box ? box->y : 0;
    uint32_t bz = box ? box->z : 0;

    if (isLinear || usesLinearDma(mipLevel, bx, bw)) {
        if (!m_buffer || !m_bufferMemory) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (m_lastGpuBufferWrite > m_backend->completedSubmissionSerial()) {
            const auto status = m_backend->flushCommandBuffer();
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        size_t copied = 0;
        if (bx < m_bufferSize) {
            if (!m_bufferMapped &&
                m_backend->dispatch().vkMapMemory(m_backend->device(), m_bufferMemory, 0,
                                                   m_bufferSize, 0, &m_bufferMapped) != VK_SUCCESS)
                return SVGA3_VLKN_ERROR_DEVICE_LOST;
            copied = std::min(size_t(bw), m_bufferSize - bx);
            dropCompletedPatches();
            readCurrent(bx, outGuestData, copied);
        }
        memset(static_cast<uint8_t*>(outGuestData) + copied, 0, bw - copied);
        return SVGA3_VLKN_SUCCESS;
    }

    const bool compressed = svga3_format_is_compressed(m_svgaFormat);
    const size_t block = compressed ? 4 : 1;
    const size_t bpp = svga3_format_bytes_per_pixel(m_svgaFormat);
    if (!bw || !bh || !bd || !bpp || uint64_t(bx) + bw > mip.width ||
        uint64_t(by) + bh > mip.height || uint64_t(bz) + bd > mip.depth ||
        (compressed && ((bx % block) || (by % block) ||
         ((bw % block) && uint64_t(bx) + bw != mip.width) ||
         ((bh % block) && uint64_t(by) + bh != mip.height))))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t copyRowBytes = ((size_t(bw) + block - 1) / block) * bpp;
    const size_t copyRows = (size_t(bh) + block - 1) / block;
    if (copyRowBytes > SIZE_MAX / copyRows / bd)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const size_t totalBytes = copyRowBytes * copyRows * bd;
    if (guestStride && guestStride < copyRowBytes)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    /* 64-bit comparisons: the 32-bit sums wrapped for large boxes,
     * letting out-of-image boxes pass and driving negative Vulkan extents. */
    bool fitsInImage = (m_image != VK_NULL_HANDLE) &&
                       ((uint64_t)bx + bw <= mip.width) &&
                       ((uint64_t)by + bh <= mip.height) &&
                       ((uint64_t)bz + bd <= mip.depth);

    if (!fitsInImage) {
        log_msg("[libqemu_svga3d] dmaDownload error: box does not fit in image (sid=%u, box=(%u,%u %ux%u), mip=(%ux%u))\n",
                m_sid, bx, by, bw, bh, mip.width, mip.height);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (isPackedDepth()) return dmaPackedDepth(false, mipLevel, box, outGuestData, guestStride, face);

    if (totalBytes <= m_backend->stagingSize() && m_backend->stagingBuffer() && m_backend->stagingMapped()) {
        const void *mapped = nullptr;
        size_t rowPitch = 0;
        std::unique_lock<std::mutex> lock;
        Svga3VlknStatus st = dmaDownloadToStaging(mipLevel, box, &mapped, &rowPitch, lock, face);
        if (st != SVGA3_VLKN_SUCCESS) {
            return st;
        }

        if (guestStride == 0 || guestStride == copyRowBytes) {
            memcpy(outGuestData, mapped, totalBytes);
        } else {
            const uint8_t *src = (const uint8_t*)mapped;
            uint8_t *dst = (uint8_t*)outGuestData;
            for (uint32_t z = 0; z < bd; ++z) {
                for (size_t y = 0; y < copyRows; ++y) {
                    memcpy(dst, src, copyRowBytes);
                    src += copyRowBytes;
                    dst += guestStride;
                }
            }
        }
        return SVGA3_VLKN_SUCCESS;
    }

    VkBuffer stagingBuf;
    VkDeviceMemory stagingMem;
    Svga3VlknStatus st = m_backend->createBuffer(
        totalBytes,
        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        &stagingBuf,
        &stagingMem
    );
    if (st != SVGA3_VLKN_SUCCESS) return st;

    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) {
        m_backend->destroyBuffer(stagingBuf, stagingMem);
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    }

    /* Transition image to TRANSFER_SRC_OPTIMAL */
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = subresourceLayout(mipLevel,face);
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.image = m_image;
    barrier.subresourceRange.aspectMask = nativeAspectMask();
    barrier.subresourceRange.baseMipLevel = mipLevel;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = face;
    barrier.subresourceRange.layerCount = isVolumeImage() ? VK_REMAINING_ARRAY_LAYERS : 1;

    m_backend->dispatch().vkCmdPipelineBarrier(
        cb,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier
    );

    VkBufferImageCopy region = {};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = m_isDepthStencil ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mipLevel;
    region.imageSubresource.baseArrayLayer = face;
    region.imageSubresource.layerCount = 1;
    region.imageOffset.x = (int32_t)bx;
    region.imageOffset.y = (int32_t)by;
    region.imageOffset.z = (int32_t)bz;
    region.imageExtent.width = bw;
    region.imageExtent.height = bh;
    region.imageExtent.depth = bd;

    m_backend->dispatch().vkCmdCopyImageToBuffer(
        cb, m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuf, 1, &region
    );

    /* Transition back */
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    m_backend->dispatch().vkCmdPipelineBarrier(
        cb,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier
    );

    setSubresourceLayout(mipLevel,face,barrier.newLayout);
    m_backend->recordHostReadBarrier(cb, stagingBuf, 0, totalBytes);
    const uint64_t serial = m_backend->recordingSerial();
    Svga3VlknStatus flushSt = m_backend->flushCommandBuffer();
    if (flushSt != SVGA3_VLKN_SUCCESS) {
        m_backend->retireBuffer(stagingBuf, stagingMem, nullptr, serial, 0);
        return flushSt;
    }

    void *mapped = nullptr;
    if (m_backend->dispatch().vkMapMemory(m_backend->device(), stagingMem, 0,
                                          totalBytes, 0, &mapped) != VK_SUCCESS ||
        !mapped) {
        m_backend->destroyBuffer(stagingBuf, stagingMem);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    if (m_svgaFormat == SVGA3D_A4R4G4B4) {
        for (size_t i = 0; i < totalBytes; i += 2) {
            uint16_t value;
            memcpy(&value, static_cast<uint8_t*>(mapped) + i, 2);
            value = uint16_t(((value & 0x000F) << 12) | ((value & 0x00F0) << 4) |
                             ((value & 0x0F00) >> 4) | ((value & 0xF000) >> 12));
            memcpy(static_cast<uint8_t*>(mapped) + i, &value, 2);
        }
    }
    if (guestStride == 0 || guestStride == copyRowBytes) {
        memcpy(outGuestData, mapped, totalBytes);
    } else {
        const uint8_t *src = (const uint8_t*)mapped;
        uint8_t *dst = (uint8_t*)outGuestData;
        for (uint32_t z = 0; z < bd; ++z) {
            for (size_t y = 0; y < copyRows; ++y) {
                memcpy(dst, src, copyRowBytes);
                src += copyRowBytes;
                dst += guestStride;
            }
        }
    }


    m_backend->dispatch().vkUnmapMemory(m_backend->device(), stagingMem);
    m_backend->destroyBuffer(stagingBuf, stagingMem);

    return SVGA3_VLKN_SUCCESS;
}

VlknSurfaceManager::VlknSurfaceManager(VlknBackend *backend, uint32_t capacity)
    : m_checkPartialPresents(std::getenv("SVGA3_VLKN_CHECK_PRESENTS") != nullptr),
      m_backend(backend), m_capacity(std::min(capacity, SVGA3_MAX_SURFACES))
{}

VlknSurfaceManager::~VlknSurfaceManager() {
    clear();
}

/* Destroyed surfaces keep their memory until the GPU is done with it. Wait for
 * that before refusing a new surface; false if there is nothing to wait for. */
bool VlknSurfaceManager::waitForRetiredMemory() {
    return m_backend->hasRetiredMemory() && m_backend->waitIdle() == SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurfaceManager::defineSurface(uint32_t sid,
                                                 uint32_t surfaceFlags,
                                                 SVGA3dSurfaceFormat format,
                                                 const SVGA3dSize *sizes,
                                                 uint32_t numSizes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_surfaces.find(sid);
    const size_t oldBytes = it == m_surfaces.end() ? 0 : it->second->budgetedBytes();
    if (it == m_surfaces.end() && m_surfaces.size() >= m_capacity)
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;

    auto surf = std::make_unique<VlknSurface>(m_backend, sid, surfaceFlags, format, sizes, numSizes);
    /* Aggregate device budget: reject before touching the host allocator,
     * so a guest cannot exhaust host memory with many per-object-legal
     * surfaces. */
    size_t needBytes = surf->budgetedBytes();
    const size_t extraBytes = needBytes > oldBytes ? needBytes - oldBytes : 0;
    if (!m_backend->resourceBudgets().tryReserveSurfaceBytes(extraBytes) &&
        !(waitForRetiredMemory() && m_backend->resourceBudgets().tryReserveSurfaceBytes(extraBytes))) {
        log_msg("[libqemu_svga3d] defineSurface error: aggregate surface budget exhausted (%zu bytes, sid=%u)\n",
                needBytes, sid);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    Svga3VlknStatus st = surf->allocate();
    if (st == SVGA3_VLKN_ERROR_OUT_OF_MEMORY && waitForRetiredMemory()) {
        surf = std::make_unique<VlknSurface>(m_backend, sid, surfaceFlags, format, sizes, numSizes);
        st = surf->allocate();
    }
    if (st != SVGA3_VLKN_SUCCESS) {
        m_backend->resourceBudgets().releaseSurfaceBytes(extraBytes);
        return st;
    }

    if (it != m_surfaces.end() && m_contextMgr) {
        st = m_contextMgr->invalidateSurface(sid);
        if (st != SVGA3_VLKN_SUCCESS) {
            m_backend->resourceBudgets().releaseSurfaceBytes(extraBytes);
            return st;
        }
    }
    if (oldBytes > needBytes) m_backend->resourceBudgets().releaseSurfaceBytes(oldBytes - needBytes);
    m_surfaces[sid] = std::move(surf);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurfaceManager::destroySurface(uint32_t sid) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_surfaces.find(sid);
    if (it == m_surfaces.end()) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    if (m_contextMgr) {
        const auto status = m_contextMgr->invalidateSurface(sid);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    m_backend->resourceBudgets().releaseSurfaceBytes(it->second->budgetedBytes());
    m_surfaces.erase(it);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurfaceManager::ensureVolumeSurface(uint32_t sid) {
    auto *surface = getSurface(sid);
    if (!surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
    if (surface->isVolumeImage()) return SVGA3_VLKN_SUCCESS;
    if (m_contextMgr) {
        const auto status = m_contextMgr->invalidateSurface(sid);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    return surface->ensureVolumeImage();
}

VlknSurface* VlknSurfaceManager::getSurface(uint32_t sid) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_surfaces.find(sid);
    if (it != m_surfaces.end()) {
        return it->second.get();
    }
    return nullptr;
}

bool VlknSurfaceManager::exists(uint32_t sid) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_surfaces.find(sid) != m_surfaces.end();
}

void VlknSurfaceManager::clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_backend) m_backend->waitIdle();
    m_pendingPresents.clear();
    m_presentsHeldSince.reset();
    forgetScreenContents();
    if (m_contextMgr) {
        for (const auto &pair : m_surfaces) {
            if (m_contextMgr->invalidateSurface(pair.first) != SVGA3_VLKN_SUCCESS) return;
        }
    }
    if (m_backend) {
        for (const auto &pair : m_surfaces) {
            m_backend->resourceBudgets().releaseSurfaceBytes(pair.second->budgetedBytes());
        }
    }
    m_surfaces.clear();
}

size_t VlknSurfaceManager::count() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_surfaces.size();
}

Svga3VlknStatus VlknSurfaceManager::copy(uint32_t srcSid,
                                        uint32_t dstSid,
                                        const SVGA3dCopyBox *boxes,
                                        uint32_t numBoxes,
                                        uint32_t srcMip,
                                        uint32_t srcFace,
                                        uint32_t dstMip,
                                        uint32_t dstFace,
                                        bool dxImageCopy)
{
    VlknSurface *src = getSurface(srcSid);
    VlknSurface *dst = getSurface(dstSid);
    if (!src || !dst) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    /* The command's image ids select one mip level / face per side.
     * Mesa's level-restricted sampler views depend on this: a view
     * surface's level 0 is filled from the texture's level N, and
     * copying level 0 instead produces visibly wrong sampling. */
    const SurfaceMipLevel *srcMipInfo = src->getMipInfo(srcMip);
    const SurfaceMipLevel *dstMipInfo = dst->getMipInfo(dstMip);
    if (!srcMipInfo || !dstMipInfo ||
        srcFace >= src->arrayLayers() || dstFace >= dst->arrayLayers()) {
        log_msg("[libqemu_svga3d] copy error: mip/face out of range (src mip=%u face=%u, dst mip=%u face=%u)\n",
                srcMip, srcFace, dstMip, dstFace);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (numBoxes && !boxes) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (src->image() && dst->image()) {
        if (dxImageCopy && (src->is1DImage() != dst->is1DImage() ||
                            src->isVolumeImage() != dst->isVolumeImage()))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (src->vkFormat() != dst->vkFormat() && (!dxImageCopy || !src->copyCompatibleFormat(*dst)))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    const bool srcCompressed = src->image() && svga3_format_is_compressed(src->svgaFormat());
    const bool dstCompressed = dst->image() && svga3_format_is_compressed(dst->svgaFormat());
    bool hasImageOverlap = false;
    bool hasBufferOverlap = false;
    for (uint32_t i = 0; i < numBoxes; ++i) {
        const auto &b = boxes[i];
        const uint32_t bh = b.h ? b.h : 1;
        const uint32_t bd = b.d ? b.d : 1;
        if (src->buffer() && dst->buffer()) {
            size_t bytes = b.w;
            if (src->image()) {
                if (__builtin_mul_overflow(bytes, size_t(bh), &bytes) ||
                    __builtin_mul_overflow(bytes, size_t(bd), &bytes) ||
                    __builtin_mul_overflow(bytes, svga3_format_bytes_per_pixel(src->svgaFormat()), &bytes))
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            if (b.srcx > src->bufferSize() || bytes > src->bufferSize() - b.srcx ||
                b.x > dst->bufferSize() || bytes > dst->bufferSize() - b.x)
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            if (src == dst && bytes > 0 &&
                uint64_t(b.srcx) < uint64_t(b.x) + bytes &&
                uint64_t(b.x) < uint64_t(b.srcx) + bytes) {
                hasBufferOverlap = true;
            }
        }
        if (src->image() && dst->image()) {
            if (!b.w || !b.h ||
                uint64_t(b.srcx) + b.w > srcMipInfo->width ||
                uint64_t(b.srcy) + bh > srcMipInfo->height ||
                uint64_t(b.srcz) + bd > srcMipInfo->depth ||
                uint64_t(b.x) + b.w > dstMipInfo->width ||
                uint64_t(b.y) + bh > dstMipInfo->height ||
                uint64_t(b.z) + bd > dstMipInfo->depth)
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            if (srcCompressed && ((b.srcx % 4) || (b.srcy % 4) ||
                ((b.w % 4) && uint64_t(b.srcx) + b.w != srcMipInfo->width) ||
                ((bh % 4) && uint64_t(b.srcy) + bh != srcMipInfo->height)))
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            if (dstCompressed && ((b.x % 4) || (b.y % 4) ||
                ((b.w % 4) && uint64_t(b.x) + b.w != dstMipInfo->width) ||
                ((bh % 4) && uint64_t(b.y) + bh != dstMipInfo->height)))
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            if (src == dst && srcMip == dstMip && srcFace == dstFace &&
                uint64_t(b.srcx) < uint64_t(b.x) + b.w && uint64_t(b.x) < uint64_t(b.srcx) + b.w &&
                uint64_t(b.srcy) < uint64_t(b.y) + bh && uint64_t(b.y) < uint64_t(b.srcy) + bh &&
                uint64_t(b.srcz) < uint64_t(b.z) + bd && uint64_t(b.z) < uint64_t(b.srcz) + bd) {
                hasImageOverlap = true;
            }
        }
    }

    size_t snapshotBytes = 0;
    struct BudgetReservation {
        VlknBackend *backend; size_t &bytes;
        ~BudgetReservation() { if (bytes) backend->resourceBudgets().releaseSurfaceBytes(bytes); }
    } reservation{m_backend, snapshotBytes};
    std::unique_ptr<VlknSurface> snapshot;
    if (hasImageOverlap) {
        SVGA3dSize size{srcMipInfo->width, srcMipInfo->height, srcMipInfo->depth};
        const uint32_t flags = src->flags() & SVGA3D_SURFACE_1D;
        snapshot = std::make_unique<VlknSurface>(m_backend, SVGA3D_INVALID_ID, flags, src->svgaFormat(), &size, 1);
        size_t bytes = snapshot->budgetedBytes();
        if (!m_backend->resourceBudgets().tryReserveSurfaceBytes(bytes)) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        snapshotBytes = bytes;
        auto st = snapshot->allocate();
        if (st != SVGA3_VLKN_SUCCESS) return st;
        if (src->isVolumeImage() && !snapshot->isVolumeImage()) {
            st = snapshot->ensureVolumeImage();
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
    }

    if (m_contextMgr) m_contextMgr->endAllRenderPasses();
    if (hasBufferOverlap) {
        auto fst = m_backend->flushCommandBuffer();
        if (fst != SVGA3_VLKN_SUCCESS) return fst;
    }
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    PixelBounds unpresented = dst->unpresented();
    const VkImageLayout srcLayout = (src == dst && !snapshot) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkImageLayout dstLayout = (src == dst && !snapshot) || dst->isScanoutImage() ?
        VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (src->image()) src->transitionLayout(cb, srcLayout);
    if (snapshot) {
        snapshot->transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy snapCopy{};
        snapCopy.srcSubresource = {src->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, srcMip, srcFace, 1};
        snapCopy.dstSubresource = {snapCopy.srcSubresource.aspectMask, 0, 0, 1};
        snapCopy.extent = {srcMipInfo->width, srcMipInfo->height, srcMipInfo->depth};
        m_backend->dispatch().vkCmdCopyImage(cb, src->image(), srcLayout, snapshot->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &snapCopy);
        if (svga3_format_has_stencil(src->svgaFormat())) {
            snapCopy.srcSubresource.aspectMask = snapCopy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            m_backend->dispatch().vkCmdCopyImage(cb, src->image(), srcLayout, snapshot->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &snapCopy);
        }
        snapshot->transitionLayout(cb, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        dst->transitionLayout(cb, dstLayout);
    } else if (dst->image() && dst != src) {
        dst->transitionLayout(cb, dstLayout);
    }

    for (uint32_t i = 0; i < numBoxes; ++i) {
        const SVGA3dCopyBox &b = boxes[i];

        /* Copy backing buffer if present */
        if (src->buffer() && dst->buffer()) {
            /* Overflow-checked: b.w*b.h*b.d*bpp wrapped for huge boxes,
             * shrinking copyBytes and bypassing the bounds checks below. */
            size_t copyBytes = b.w;
            if (src->image() != VK_NULL_HANDLE) {
                size_t bpp = svga3_format_bytes_per_pixel(src->svgaFormat());
                size_t whd = 0;
                if (__builtin_mul_overflow((size_t)b.w, (size_t)(b.h ? b.h : 1), &whd) ||
                    __builtin_mul_overflow(whd, (size_t)(b.d ? b.d : 1), &whd) ||
                    __builtin_mul_overflow(whd, bpp, &copyBytes)) {
                    continue;
                }
            }
            /* 64-bit: b.srcx + copyBytes wrapped in 32-bit for huge boxes. */
            uint64_t srcEnd = (uint64_t)b.srcx + copyBytes;
            uint64_t dstEnd = (uint64_t)b.x + copyBytes;
            if (srcEnd <= src->bufferSize() && dstEnd <= dst->bufferSize()) {
                if (hasBufferOverlap && copyBytes > 0) {
                    void *srcMap = src->bufferMapped();
                    bool needUnmap = false;
                    if (!srcMap && src->bufferMemory()) {
                        if (m_backend->dispatch().vkMapMemory(m_backend->device(), src->bufferMemory(), 0, src->bufferSize(), 0, &srcMap) == VK_SUCCESS) {
                            needUnmap = true;
                        }
                    }
                    if (srcMap) {
                        auto *mapped = static_cast<uint8_t*>(srcMap);
                        memmove(mapped + b.x, mapped + b.srcx, copyBytes);
                        dst->invalidateIndexBounds();
                        if (needUnmap) {
                            m_backend->dispatch().vkUnmapMemory(m_backend->device(), src->bufferMemory());
                        }
                    }
                } else if (copyBytes > 0) {
                    VkBufferCopy bufCopy = {};
                    bufCopy.srcOffset = b.srcx;
                    bufCopy.dstOffset = b.x;
                    bufCopy.size = copyBytes;
                    m_backend->dispatch().vkCmdCopyBuffer(cb, src->buffer(), dst->buffer(), 1, &bufCopy);
                    dst->markGpuBufferWrite(m_backend->recordingSerial());
                }
            }
        }

        /* Copy VkImage if both surfaces have images.
         * 64-bit box validation (C5): guest box fields went verbatim into
         * VkImageCopy; out-of-extents copies are Vulkan-level OOB. */
        if (src->image() != VK_NULL_HANDLE && dst->image() != VK_NULL_HANDLE) {
            uint32_t bd = b.d ? b.d : 1;
            if ((uint64_t)b.srcx + b.w > srcMipInfo->width ||
                (uint64_t)b.srcy + (b.h ? b.h : 1) > srcMipInfo->height ||
                (uint64_t)b.srcz + bd > srcMipInfo->depth ||
                (uint64_t)b.x + b.w > dstMipInfo->width ||
                (uint64_t)b.y + (b.h ? b.h : 1) > dstMipInfo->height ||
                (uint64_t)b.z + bd > dstMipInfo->depth) {
                log_msg("[libqemu_svga3d] copy error: box %u out of image bounds\n", i);
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            VkImage copySrcImage = snapshot ? snapshot->image() : src->image();
            VkImageLayout copySrcLayout = snapshot ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : srcLayout;
            VkImageCopy copyRegion = {};
            copyRegion.srcSubresource.aspectMask = src->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            copyRegion.srcSubresource.mipLevel = snapshot ? 0 : srcMip;
            copyRegion.srcSubresource.baseArrayLayer = snapshot ? 0 : srcFace;
            copyRegion.srcSubresource.layerCount = 1;
            copyRegion.srcOffset.x = (int32_t)b.srcx;
            copyRegion.srcOffset.y = (int32_t)b.srcy;
            copyRegion.srcOffset.z = (int32_t)b.srcz;

            copyRegion.dstSubresource.aspectMask = dst->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            copyRegion.dstSubresource.mipLevel = dstMip;
            copyRegion.dstSubresource.baseArrayLayer = dstFace;
            copyRegion.dstSubresource.layerCount = 1;
            copyRegion.dstOffset.x = (int32_t)b.x;
            copyRegion.dstOffset.y = (int32_t)b.y;
            copyRegion.dstOffset.z = (int32_t)b.z;

            copyRegion.extent.width = b.w;
            copyRegion.extent.height = b.h;
            copyRegion.extent.depth = b.d ? b.d : 1;

            m_backend->dispatch().vkCmdCopyImage(
                cb,
                copySrcImage, copySrcLayout,
                dst->image(), dstLayout,
                1, &copyRegion
            );
            if (svga3_format_has_stencil(src->svgaFormat()) && svga3_format_has_stencil(dst->svgaFormat())) {
                copyRegion.srcSubresource.aspectMask = copyRegion.dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                m_backend->dispatch().vkCmdCopyImage(cb, copySrcImage, copySrcLayout, dst->image(), dstLayout, 1, &copyRegion);
            }
        }
    }

    /* Image copies only write their boxes; buffers have nothing to present. */
    for (uint32_t i = 0; i < numBoxes; ++i)
        unpresented = unpresented.unite(PixelBounds::rect(boxes[i].x, boxes[i].y, boxes[i].w, boxes[i].h));
    dst->markWritten(unpresented, PixelBounds{0, 0, 0, 0});

    /* The destination's contents changed: invalidate its readback cache. */
    if ((m_batchImageTransfers || dxImageCopy) && numBoxes == 1 && src != dst && src->image() && dst->image() &&
        !(src->buffer() && dst->buffer()))
        return SVGA3_VLKN_SUCCESS;
    return m_backend->flushCommandBuffer();
}

Svga3VlknStatus VlknSurfaceManager::defineSurfaceV2(uint32_t sid,
                                                  uint32_t surfaceFlags,
                                                  SVGA3dSurfaceFormat format,
                                                  uint32_t multisampleCount,
                                                  SVGA3dTextureFilter autogenFilter,
                                                  const SVGA3dSize *sizes,
                                                  uint32_t numSizes,
                                                  uint32_t arrayLayers)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_surfaces.find(sid);
    const size_t oldBytes = it == m_surfaces.end() ? 0 : it->second->budgetedBytes();
    if (it == m_surfaces.end() && m_surfaces.size() >= m_capacity)
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;

    auto surf = std::make_unique<VlknSurface>(m_backend, sid, surfaceFlags, format, sizes, numSizes, multisampleCount, autogenFilter, arrayLayers);
    size_t needBytes = surf->budgetedBytes();
    const size_t extraBytes = needBytes > oldBytes ? needBytes - oldBytes : 0;
    if (!m_backend->resourceBudgets().tryReserveSurfaceBytes(extraBytes) &&
        !(waitForRetiredMemory() && m_backend->resourceBudgets().tryReserveSurfaceBytes(extraBytes))) {
        log_msg("[libqemu_svga3d] defineSurfaceV2 error: aggregate surface budget exhausted (%zu bytes, sid=%u)\n",
                needBytes, sid);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    Svga3VlknStatus st = surf->allocate();
    if (st == SVGA3_VLKN_ERROR_OUT_OF_MEMORY && waitForRetiredMemory()) {
        surf = std::make_unique<VlknSurface>(m_backend, sid, surfaceFlags, format, sizes, numSizes, multisampleCount, autogenFilter, arrayLayers);
        st = surf->allocate();
    }
    if (st != SVGA3_VLKN_SUCCESS) {
        m_backend->resourceBudgets().releaseSurfaceBytes(extraBytes);
        return st;
    }

    if (it != m_surfaces.end() && m_contextMgr) {
        st = m_contextMgr->invalidateSurface(sid);
        if (st != SVGA3_VLKN_SUCCESS) {
            m_backend->resourceBudgets().releaseSurfaceBytes(extraBytes);
            return st;
        }
    }
    if (oldBytes > needBytes) m_backend->resourceBudgets().releaseSurfaceBytes(oldBytes - needBytes);
    m_surfaces[sid] = std::move(surf);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurfaceManager::stretchBlt(uint32_t srcSid,
                                              uint32_t dstSid,
                                              const SVGA3dBox &boxSrc,
                                              const SVGA3dBox &boxDest,
                                              SVGA3dStretchBltMode mode,
                                              uint32_t srcMip, uint32_t srcFace,
                                              uint32_t dstMip, uint32_t dstFace)
{
    VlknSurface *src = getSurface(srcSid);
    VlknSurface *dst = getSurface(dstSid);
    if (!src || !dst) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }
    /* Buffer surfaces have no VkImage; blitting would null-deref. */
    if (src->image() == VK_NULL_HANDLE || dst->image() == VK_NULL_HANDLE) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    const auto *sm=src->getMipInfo(srcMip), *dm=dst->getMipInfo(dstMip);
    if (!sm || !dm || srcFace>=src->arrayLayers() || dstFace>=dst->arrayLayers() ||
        !boxSrc.w || !boxSrc.h || !boxDest.w || !boxDest.h ||
        (mode!=SVGA3D_STRETCH_BLT_LINEAR && mode!=SVGA3D_STRETCH_BLT_POINT))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (src->multisampleCount()>1 || dst->multisampleCount()>1) {
        log_msg("[libqemu_svga3d] stretchBlt: multisample resolve unsupported\n");
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    VkFormatProperties sp{},dp{};
    auto &vk=m_backend->dispatch();
    vk.vkGetPhysicalDeviceFormatProperties(m_backend->physicalDevice(),src->vkFormat(),&sp);
    vk.vkGetPhysicalDeviceFormatProperties(m_backend->physicalDevice(),dst->vkFormat(),&dp);
    if (!(sp.optimalTilingFeatures&VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(dp.optimalTilingFeatures&VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
        (mode==SVGA3D_STRETCH_BLT_LINEAR && !src->isDepthStencil() && !(sp.optimalTilingFeatures&VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) ||
        src->isDepthStencil()!=dst->isDepthStencil() || (src->isDepthStencil() && src->vkFormat()!=dst->vkFormat()))
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    /* 64-bit box validation: (x+w) wrapped in 32-bit, producing negative
     * Vulkan extents and out-of-image blits. */
    if ((uint64_t)boxSrc.x + boxSrc.w > sm->width ||
        (uint64_t)boxSrc.y + boxSrc.h > sm->height ||
        (uint64_t)boxSrc.z + (boxSrc.d ? boxSrc.d : 1) > sm->depth ||
        (uint64_t)boxDest.x + boxDest.w > dm->width ||
        (uint64_t)boxDest.y + boxDest.h > dm->height ||
        (uint64_t)boxDest.z + (boxDest.d ? boxDest.d : 1) > dm->depth) {
        log_msg("[libqemu_svga3d] stretchBlt error: box out of image bounds\n");
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    size_t snapshotBytes=0;
    struct BudgetReservation {
        VlknBackend *backend; size_t &bytes;
        ~BudgetReservation() { if (bytes) backend->resourceBudgets().releaseSurfaceBytes(bytes); }
    } reservation{m_backend,snapshotBytes};
    std::unique_ptr<VlknSurface> snapshot;
    if (src==dst) {
        SVGA3dSize size{boxSrc.w,boxSrc.h,boxSrc.d ? boxSrc.d : 1};
        snapshot=std::make_unique<VlknSurface>(m_backend,SVGA3D_INVALID_ID,0,src->svgaFormat(),&size,1);
        size_t bytes=snapshot->budgetedBytes();
        if (!m_backend->resourceBudgets().tryReserveSurfaceBytes(bytes)) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        snapshotBytes=bytes;
        auto st=snapshot->allocate(); if (st!=SVGA3_VLKN_SUCCESS) return st;
    }
    if (m_contextMgr) m_contextMgr->endAllRenderPasses();
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const VkImageLayout srcLayout = src == dst ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkImageLayout dstLayout = src == dst ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (src->image()) src->transitionLayout(cb, srcLayout);
    if (dst->image() && dst != src) dst->transitionLayout(cb, dstLayout);

    VkImageBlit blit = {};
    blit.srcSubresource.aspectMask = src->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.mipLevel = srcMip;
    blit.srcSubresource.baseArrayLayer = srcFace;
    blit.srcSubresource.layerCount = 1;
    blit.srcOffsets[0] = { (int32_t)boxSrc.x, (int32_t)boxSrc.y, (int32_t)boxSrc.z };
    blit.srcOffsets[1] = { (int32_t)(boxSrc.x + boxSrc.w), (int32_t)(boxSrc.y + boxSrc.h), (int32_t)(boxSrc.z + (boxSrc.d ? boxSrc.d : 1)) };

    blit.dstSubresource.aspectMask = dst->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    blit.dstSubresource.mipLevel = dstMip;
    blit.dstSubresource.baseArrayLayer = dstFace;
    blit.dstSubresource.layerCount = 1;
    blit.dstOffsets[0] = { (int32_t)boxDest.x, (int32_t)boxDest.y, (int32_t)boxDest.z };
    blit.dstOffsets[1] = { (int32_t)(boxDest.x + boxDest.w), (int32_t)(boxDest.y + boxDest.h), (int32_t)(boxDest.z + (boxDest.d ? boxDest.d : 1)) };

    VkImage sourceImage=src->image(); VkImageLayout sourceLayout=srcLayout;
    if (snapshot) {
        snapshot->transitionLayout(cb,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy copy{};
        copy.srcSubresource=blit.srcSubresource; copy.srcOffset=blit.srcOffsets[0];
        copy.dstSubresource={copy.srcSubresource.aspectMask,0,0,1};
        copy.extent={boxSrc.w,boxSrc.h,boxSrc.d ? boxSrc.d : 1};
        vk.vkCmdCopyImage(cb,src->image(),srcLayout,snapshot->image(),VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
        if (svga3_format_has_stencil(src->svgaFormat())) {
            copy.srcSubresource.aspectMask=copy.dstSubresource.aspectMask=VK_IMAGE_ASPECT_STENCIL_BIT;
            vk.vkCmdCopyImage(cb,src->image(),srcLayout,snapshot->image(),VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&copy);
        }
        snapshot->transitionLayout(cb,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        sourceImage=snapshot->image(); sourceLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        blit.srcSubresource.mipLevel=0; blit.srcSubresource.baseArrayLayer=0;
        blit.srcOffsets[0]={0,0,0}; blit.srcOffsets[1]={int32_t(boxSrc.w),int32_t(boxSrc.h),int32_t(copy.extent.depth)};
    }
    VkFilter filter = (!src->isDepthStencil() && mode == SVGA3D_STRETCH_BLT_LINEAR) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    m_backend->dispatch().vkCmdBlitImage(
        cb,
        sourceImage, sourceLayout,
        dst->image(), dstLayout,
        1, &blit, filter
    );
    if (svga3_format_has_stencil(src->svgaFormat()) && svga3_format_has_stencil(dst->svgaFormat())) {
        blit.srcSubresource.aspectMask = blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        m_backend->dispatch().vkCmdBlitImage(cb, sourceImage, sourceLayout, dst->image(), dstLayout, 1, &blit, VK_FILTER_NEAREST);
    }
    // Self-blits own a temporary snapshot whose lifetime ends here. Complete
    // those before releasing it. Distinct images remain owned by the manager.
    if (m_batchImageTransfers && src != dst) return SVGA3_VLKN_SUCCESS;
    return m_backend->flushCommandBuffer();
}

Svga3VlknStatus VlknSurfaceManager::surfaceDMA(const SVGA3dGuestImage &guest,
                                              const SVGA3dSurfaceImageId &host,
                                              SVGA3dTransferType transfer,
                                              const SVGA3dCopyBox *boxes,
                                              uint32_t numBoxes,
                                              GuestMemoryManager *guestMem,
                                              const void *guestBuffer,
                                              size_t guestBufferSize)
{
    VlknSurface *surf = getSurface(host.sid);
    if (!surf) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    if (numBoxes == 0 || !boxes) {
        return SVGA3_VLKN_SUCCESS;
    }

    // FIFO/GMR DMA bypasses the public API wrapper. End any active
    // render pass before recording image transfer barriers or copies.
    const bool isLinear = surf->usesLinearDma(host.mipmap);
    if (!isLinear && m_contextMgr) {
        m_contextMgr->endAllRenderPasses();
    }

    size_t baseBpp = svga3_format_bytes_per_pixel(surf->svgaFormat());
    for (uint32_t i = 0; i < numBoxes; ++i) {
        const SVGA3dCopyBox &box = boxes[i];
        uint32_t bw = box.w;
        uint32_t bh = box.h;
        uint32_t bd = box.d ? box.d : 1;
        if (bw == 0 || bh == 0) continue;

        const bool isLinearBuffer = surf->usesLinearDma(host.mipmap, box.x, bw);
        if (isLinearBuffer && surf->height() <= 1 && surf->depth() <= 1) {
            surf->addFlags(SVGA3D_SURFACE_HINT_VERTEXBUFFER);
        }

        const bool compressed = !isLinearBuffer && svga3_format_is_compressed(surf->svgaFormat());
        const uint32_t blockSize = compressed ? 4 : 1;
        if (compressed && (box.x % 4 || box.y % 4 || box.srcx % 4 || box.srcy % 4))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const size_t bpp = isLinearBuffer ? 1 : baseBpp;
        const size_t columns = (uint64_t(bw) + blockSize - 1) / blockSize;
        const uint32_t rows = static_cast<uint32_t>((uint64_t(bh) + blockSize - 1) / blockSize);
        size_t rowBytes = 0;
        if (!bpp || __builtin_mul_overflow(columns, bpp, &rowBytes))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const size_t guestStride = guest.pitch ? guest.pitch : rowBytes;
        if (guestStride < rowBytes) return SVGA3_VLKN_ERROR_INVALID_PARAM;

        // A guest pitch addresses block rows for BC images. Validate the last
        // byte touched, including source coordinates and partial final rows.
        uint64_t guestSlicePitch = 0, guestOffset = 0, yOffset = 0, xOffset = 0;
        uint64_t xferBytes = 0, tailRows = 0, endOffset = 0;
        if (__builtin_mul_overflow(uint64_t(guestStride), uint64_t(rows), &guestSlicePitch) ||
            __builtin_mul_overflow(uint64_t(box.srcz), guestSlicePitch, &guestOffset) ||
            __builtin_mul_overflow(uint64_t(box.srcy / blockSize), uint64_t(guestStride), &yOffset) ||
            __builtin_mul_overflow(uint64_t(box.srcx / blockSize), uint64_t(bpp), &xOffset) ||
            __builtin_add_overflow(guestOffset, uint64_t(guest.ptr.offset), &guestOffset) ||
            __builtin_add_overflow(guestOffset, yOffset, &guestOffset) ||
            __builtin_add_overflow(guestOffset, xOffset, &guestOffset) ||
            __builtin_mul_overflow(uint64_t(bd - 1), guestSlicePitch, &xferBytes) ||
            __builtin_mul_overflow(uint64_t(rows - 1), uint64_t(guestStride), &tailRows) ||
            __builtin_add_overflow(xferBytes, tailRows, &xferBytes) ||
            __builtin_add_overflow(xferBytes, uint64_t(rowBytes), &xferBytes) ||
            __builtin_add_overflow(guestOffset, xferBytes, &endOffset))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (transfer != SVGA3D_WRITE_HOST_VRAM && transfer != SVGA3D_READ_HOST_VRAM)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;

        SVGA3dBox sBox;
        sBox.x = box.x;
        sBox.y = box.y;
        sBox.z = box.z;
        sBox.w = bw;
        sBox.h = bh;
        sBox.d = bd;

        if (guestMem) {
            /* Overflow-checked: bw/bh/bd are guest-controlled, and a wrapped
             * product would undersize `staging`, overflowing the heap in the
             * row loops below. */
            size_t totalBytes = 0;
            if (__builtin_mul_overflow(rowBytes, static_cast<size_t>(rows), &totalBytes) ||
                __builtin_mul_overflow(totalBytes, static_cast<size_t>(bd), &totalBytes)) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            /* Cap the staging allocation: one guest DMA must not allocate
             * gigabytes of host memory (DoS). */
            if (totalBytes > SVGA3_MAX_DMA_BYTES) {
                log_msg("[libqemu_svga3d] surfaceDMA error: transfer %zu bytes exceeds max %zu (sid=%u)\n",
                        totalBytes, SVGA3_MAX_DMA_BYTES, surf->sid());
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            const bool packedMob = guest.ptr.gmrId != SVGA_GMR_FRAMEBUFFER &&
                                   (guest.ptr.gmrId & SVGA3_MOB_GMR_TAG) && guestStride == rowBytes;
            if (packedMob && endOffset > uint64_t(UINT32_MAX) + 1)
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            /* Read buffers straight from the MOB. Checking it first keeps a
             * failed upload from changing part of the buffer. */
            if (transfer == SVGA3D_WRITE_HOST_VRAM && packedMob && isLinearBuffer && rows == 1 && bd == 1 &&
                guestMem->mobReadable(guest.ptr.gmrId & ~SVGA3_MOB_GMR_TAG, endOffset)) {
                const auto status = surf->uploadBuffer(box.x, bw, [&](size_t at, void *out, size_t size) {
                    return guestMem->readGuest({guest.ptr.gmrId, uint32_t(guestOffset + at)}, out, size);
                });
                if (status != SVGA3_VLKN_SUCCESS) return status;
                continue;
            }
            std::vector<uint8_t> staging(totalBytes);

            if (transfer == SVGA3D_WRITE_HOST_VRAM) {
                if (packedMob) {
                    const SVGAGuestPtr start{guest.ptr.gmrId, uint32_t(guestOffset)};
                    const auto status = guestMem->readGuest(start, staging.data(), totalBytes);
                    if (status != SVGA3_VLKN_SUCCESS) return status;
                } else {
                    for (uint32_t z = 0; z < bd; ++z) {
                        for (uint32_t y = 0; y < rows; ++y) {
                            uint64_t rowGuestOffset = guestOffset + uint64_t(z) * guestSlicePitch + uint64_t(y) * guestStride;
                            if (rowGuestOffset > UINT32_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                            SVGAGuestPtr rowPtr = { guest.ptr.gmrId, static_cast<uint32_t>(rowGuestOffset) };
                            uint8_t *dstRow = staging.data() + (size_t(z) * rows + y) * rowBytes;
                            Svga3VlknStatus st = guestMem->readGuest(rowPtr, dstRow, rowBytes);
                            if (st != SVGA3_VLKN_SUCCESS) {
                                static uint32_t dma_read_err_cnt = 0;
                                if (++dma_read_err_cnt <= 10) {
                                    log_msg("[libqemu_svga3d] surfaceDMA error: readGuest failed (st=%d, gmrId=%u, offset=%lu, rowBytes=%zu)\n",
                                            st, rowPtr.gmrId, (unsigned long)rowGuestOffset, rowBytes);
                                }
                                return st;
                            }
                        }
                    }
                }
                Svga3VlknStatus st = surf->dmaUpload(host.mipmap, &sBox, staging.data(), rowBytes, isLinearBuffer, host.face);
                if (st != SVGA3_VLKN_SUCCESS) {
                    static uint32_t dma_upload_err_cnt = 0;
                    if (++dma_upload_err_cnt <= 10) {
                        log_msg("[libqemu_svga3d] surfaceDMA error: dmaUpload failed (st=%d, sid=%u, mip=%u)\n",
                                st, surf->sid(), host.mipmap);
                    }
                    return st;
                }
            } else if (transfer == SVGA3D_READ_HOST_VRAM) {
                Svga3VlknStatus st = surf->dmaDownload(host.mipmap, &sBox, staging.data(), rowBytes, isLinearBuffer, host.face);
                if (st != SVGA3_VLKN_SUCCESS) {
                    static uint32_t dma_dl_err_cnt = 0;
                    if (++dma_dl_err_cnt <= 10) {
                        log_msg("[libqemu_svga3d] surfaceDMA error: dmaDownload failed (st=%d, sid=%u, mip=%u)\n",
                                st, surf->sid(), host.mipmap);
                    }
                    return st;
                }

                if (packedMob) {
                    const SVGAGuestPtr start{guest.ptr.gmrId, uint32_t(guestOffset)};
                    const auto status = guestMem->writeGuest(start, staging.data(), totalBytes);
                    if (status != SVGA3_VLKN_SUCCESS) return status;
                    continue;
                }
                for (uint32_t z = 0; z < bd; ++z) {
                    for (uint32_t y = 0; y < rows; ++y) {
                        uint64_t rowGuestOffset = guestOffset + uint64_t(z) * guestSlicePitch + uint64_t(y) * guestStride;
                        if (rowGuestOffset > UINT32_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                        SVGAGuestPtr rowPtr = { guest.ptr.gmrId, static_cast<uint32_t>(rowGuestOffset) };
                        const uint8_t *srcRow = staging.data() + (size_t(z) * rows + y) * rowBytes;
                        st = guestMem->writeGuest(rowPtr, srcRow, rowBytes);
                        if (st != SVGA3_VLKN_SUCCESS) {
                            static uint32_t dma_write_err_cnt = 0;
                            if (++dma_write_err_cnt <= 10) {
                                log_msg("[libqemu_svga3d] surfaceDMA error: writeGuest failed (st=%d, gmrId=%u, offset=%lu, rowBytes=%zu)\n",
                                        st, rowPtr.gmrId, (unsigned long)rowGuestOffset, rowBytes);
                            }
                            return st;
                        }
                    }
                }
            }
        } else if (guestBuffer) {
            /* Same limits as the guest-memory path: guest offsets are 32-bit
             * and one DMA moves at most SVGA3_MAX_DMA_BYTES. */
            size_t limitBytes = 0;
            if (endOffset > guestBufferSize || endOffset > uint64_t(UINT32_MAX) + 1 ||
                __builtin_mul_overflow(rowBytes, size_t(rows), &limitBytes) ||
                __builtin_mul_overflow(limitBytes, size_t(bd), &limitBytes) || limitBytes > SVGA3_MAX_DMA_BYTES)
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            auto *data = reinterpret_cast<const uint8_t*>(guestBuffer) + guestOffset;
            Svga3VlknStatus st = transfer == SVGA3D_WRITE_HOST_VRAM
                ? surf->dmaUpload(host.mipmap, &sBox, data, guestStride, isLinearBuffer, host.face)
                : surf->dmaDownload(host.mipmap, &sBox, const_cast<uint8_t*>(data), guestStride, isLinearBuffer, host.face);
            if (st != SVGA3_VLKN_SUCCESS) return st;
        } else {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
    }

    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurfaceManager::presentScanoutImage(VlknSurface &surface, const FramebufferInfo &fb,
                                                          const SVGA3dCopyRect &rect, bool deferSubmit)
{
    const VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (surface.currentLayout() != VK_IMAGE_LAYOUT_GENERAL)
        surface.transitionLayout(cb, VK_IMAGE_LAYOUT_GENERAL);
    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    m_backend->dispatch().vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    if (!deferSubmit) {
        const auto status = m_backend->submitCommandBuffer();
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    notePendingPresent(fb, rect);
    return SVGA3_VLKN_SUCCESS;
}

void VlknSurfaceManager::notePendingPresent(const FramebufferInfo &fb, const SVGA3dCopyRect &r) {
    if (!r.w || !r.h) return;
    notePendingPresent(fb.scanoutOffset + size_t(r.y) * fb.pitch + size_t(r.x) * 4,
                       fb.scanoutOffset + size_t(r.y + r.h - 1) * fb.pitch + size_t(r.x + r.w) * 4, r, true);
}

void VlknSurfaceManager::notePendingPresent(size_t lo, size_t hi, const SVGA3dCopyRect &r, bool notify) {
    PendingPresent p{m_backend->newestWorkSerial(), r, lo, hi, notify};
    std::lock_guard<std::mutex> lock(m_mutex);
    /* Bounded: past the cap, fold everything into one covering entry. */
    if (m_pendingPresents.size() >= 64) {
        PendingPresent all = m_pendingPresents.front();
        bool first = !all.notify;
        for (const auto &q : m_pendingPresents) {
            all.lo = std::min(all.lo, q.lo); all.hi = std::max(all.hi, q.hi);
            all.serial = std::max(all.serial, q.serial);
            if (!q.notify) continue;
            if (first) { all.rect = q.rect; all.notify = true; first = false; continue; }
            const uint32_t x0 = std::min(all.rect.x, q.rect.x), y0 = std::min(all.rect.y, q.rect.y);
            const uint32_t x1 = std::max(all.rect.x + all.rect.w, q.rect.x + q.rect.w);
            const uint32_t y1 = std::max(all.rect.y + all.rect.h, q.rect.y + q.rect.h);
            all.rect = SVGA3dCopyRect{x0, y0, x1 - x0, y1 - y0, 0, 0};
            all.notify = true;
        }
        m_pendingPresents.assign(1, all);
    }
    m_pendingPresents.push_back(p);
}

void VlknSurfaceManager::deliverPresents(GuestMemoryManager *guestMem) {
    /* About one refresh. Holding longer trades a possible tear for a frozen screen. */
    constexpr auto maxHold = std::chrono::milliseconds(16);
    std::vector<SVGA3dCopyRect> done;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pendingPresents.empty()) return;
        // All decisions in this delivery use the same completed serial.
        m_backend->submissionComplete(m_pendingPresents.back().serial);
        const uint64_t completed = m_backend->completedSubmissionSerial();
        const auto now = std::chrono::steady_clock::now();
        const bool heldTooLong = m_presentsHeldSince && now - *m_presentsHeldSince >= maxHold;
        size_t kept = 0;
        bool holding = false;
        for (const auto &p : m_pendingPresents) {
            const bool overwritten = p.notify && p.serial <= completed && !heldTooLong &&
                std::any_of(m_pendingPresents.begin(), m_pendingPresents.end(),
                    [&](const PendingPresent &pending) {
                        if (pending.serial <= completed || p.lo >= pending.hi || pending.lo >= p.hi)
                            return false;
                        if (!pending.notify) return true;
                        const auto &a = p.rect;
                        const auto &b = pending.rect;
                        return a.x < uint64_t(b.x) + b.w && b.x < uint64_t(a.x) + a.w &&
                               a.y < uint64_t(b.y) + b.h && b.y < uint64_t(a.y) + a.h;
                    });
            holding |= overwritten;
            if (p.serial > completed || overwritten) {
                m_pendingPresents[kept++] = p;
            } else if (p.notify) {
                done.push_back(p.rect);
            }
        }
        m_pendingPresents.resize(kept);
        /* Keep the start time if nothing was held or reported: folding the list
         * may have merged held damage into a present that is still running. */
        if (holding) {
            if (!m_presentsHeldSince) m_presentsHeldSince = now;
        } else if (!done.empty() || m_pendingPresents.empty()) {
            m_presentsHeldSince.reset();
        }
    }
    if (guestMem)
        for (const auto &r : done) guestMem->notifyDisplayUpdate(r.x, r.y, r.w, r.h);
}

Svga3VlknStatus VlknSurfaceManager::finishPresents(GuestMemoryManager *guestMem, size_t lo, size_t hi) {
    bool overlap = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &p : m_pendingPresents) overlap |= lo < p.hi && p.lo < hi;
    }
    if (overlap) {
        Svga3VlknStatus st = m_backend->waitIdle();
        if (st != SVGA3_VLKN_SUCCESS) return st;
    }
    deliverPresents(guestMem);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus VlknSurfaceManager::generateMipmaps(uint32_t sid, SVGA3dTextureFilter filter,
                                                     uint32_t firstMip, uint32_t mipCount,
                                                     uint32_t firstLayer, uint32_t layerCount, bool deferCompletion)
{
    VlknSurface *surf = getSurface(sid);
    if (!surf) return SVGA3_VLKN_ERROR_NOT_FOUND;
    if (firstMip >= surf->mipLevels() || firstLayer >= surf->arrayLayers())
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (mipCount == VK_REMAINING_MIP_LEVELS) mipCount = surf->mipLevels() - firstMip;
    if (layerCount == VK_REMAINING_ARRAY_LAYERS) layerCount = surf->arrayLayers() - firstLayer;
    if (!mipCount || mipCount > surf->mipLevels() - firstMip ||
        !layerCount || layerCount > surf->arrayLayers() - firstLayer)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (mipCount == 1) return SVGA3_VLKN_SUCCESS;
    /* Buffer surfaces have no VkImage; blitting would null-deref. */
    if (surf->image() == VK_NULL_HANDLE) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    if (surf->isDepthStencil() || svga3_format_is_compressed(surf->svgaFormat()))
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    VkFormatProperties properties{};
    m_backend->dispatch().vkGetPhysicalDeviceFormatProperties(m_backend->physicalDevice(),surf->vkFormat(),&properties);
    VkFormatFeatureFlags required=VK_FORMAT_FEATURE_BLIT_SRC_BIT|VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (filter!=SVGA3D_TEX_FILTER_NEAREST) required|=VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((properties.optimalTilingFeatures&required)!=required) return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    if (m_contextMgr) m_contextMgr->endAllRenderPasses();
    VkCommandBuffer cb = m_backend->getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    surf->transitionLayout(cb, VK_IMAGE_LAYOUT_GENERAL);
    VkFilter vkFilt = (filter == SVGA3D_TEX_FILTER_NEAREST) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

    for (uint32_t i = firstMip + 1; i < firstMip + mipCount; ++i) {
        if (i > firstMip + 1) surf->transitionLayout(cb, VK_IMAGE_LAYOUT_GENERAL);
        const SurfaceMipLevel *prevMip = surf->getMipInfo(i - 1);
        const SurfaceMipLevel *curMip = surf->getMipInfo(i);
        if (!prevMip || !curMip) break;

        VkImageBlit blit = {};
        blit.srcSubresource.aspectMask = surf->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.mipLevel = i - 1;
        blit.srcSubresource.baseArrayLayer = firstLayer;
        blit.srcSubresource.layerCount = layerCount;
        blit.srcOffsets[0] = { 0, 0, 0 };
        blit.srcOffsets[1] = { (int32_t)prevMip->width, (int32_t)prevMip->height, (int32_t)prevMip->depth };

        blit.dstSubresource.aspectMask = surf->isDepthStencil() ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.mipLevel = i;
        blit.dstSubresource.baseArrayLayer = firstLayer;
        blit.dstSubresource.layerCount = layerCount;
        blit.dstOffsets[0] = { 0, 0, 0 };
        blit.dstOffsets[1] = { (int32_t)curMip->width, (int32_t)curMip->height, (int32_t)curMip->depth };

        m_backend->dispatch().vkCmdBlitImage(
            cb,
            surf->image(), VK_IMAGE_LAYOUT_GENERAL,
            surf->image(), VK_IMAGE_LAYOUT_GENERAL,
            1, &blit, vkFilt
        );
    }

    surf->transitionLayout(cb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    surf->ensureViewMipLevels(surf->mipLevels());

    return deferCompletion ? SVGA3_VLKN_SUCCESS : m_backend->flushCommandBuffer();
}

namespace {
/* How a surface's stored pixels become scanout pixels. A 32-bit scanout is
 * XRGB8888, i.e. B,G,R,X bytes; equal pixel size alone does not make a
 * format displayable. */
enum class ScanoutConversion { Unsupported, Copy, SwapRedBlue, Rgb10, Bgr10 };

ScanoutConversion scanoutConversion(const VlknSurface &surface, size_t scanoutBpp) {
    const size_t bpp = svga3_format_bytes_per_pixel(surface.svgaFormat());
    if (!bpp || bpp != scanoutBpp || surface.isDepthStencil() ||
        svga3_format_is_compressed(surface.svgaFormat())) return ScanoutConversion::Unsupported;
    if (scanoutBpp != 4) return ScanoutConversion::Copy;
    switch (surface.vkFormat()) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: return ScanoutConversion::Copy;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB: return ScanoutConversion::SwapRedBlue;
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return ScanoutConversion::Rgb10;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return ScanoutConversion::Bgr10;
        default: return ScanoutConversion::Unsupported;
    }
}

template <typename Convert>
void convertPixels(uint8_t *dst, const uint8_t *src, size_t count, Convert convert) {
    for (size_t i = 0; i < count; ++i) {
        uint32_t value;
        memcpy(&value, src + i * 4, 4);
        value = convert(value);
        memcpy(dst + i * 4, &value, 4);
    }
}

void copyScanoutPixels(uint8_t *dst, const uint8_t *src, size_t count, size_t bpp, ScanoutConversion conversion) {
    const auto narrow = [](uint32_t v) { return ((v & 0x3ff) * 255 + 511) / 1023; };
    switch (conversion) {
        case ScanoutConversion::SwapRedBlue:
            convertPixels(dst, src, count, [](uint32_t v) {
                return (v & 0xff00ff00u) | ((v >> 16) & 0xff) | ((v & 0xff) << 16);
            });
            break;
        case ScanoutConversion::Rgb10:
            convertPixels(dst, src, count, [&](uint32_t v) {
                return (v >> 30) * 0x55000000u | narrow(v >> 20) << 16 | narrow(v >> 10) << 8 | narrow(v);
            });
            break;
        case ScanoutConversion::Bgr10:
            convertPixels(dst, src, count, [&](uint32_t v) {
                return (v >> 30) * 0x55000000u | narrow(v) << 16 | narrow(v >> 10) << 8 | narrow(v >> 20);
            });
            break;
        default:
            memcpy(dst, src, count * bpp);
    }
}

/* The whole framebuffer imported as one buffer, shared by presents and DMAs
 * so they never re-import each other's range. */
VkBuffer importedFramebuffer(VlknBackend *backend, const FramebufferInfo &fb, size_t &usable) {
    const size_t alignment = backend->framebufferImportAlignment();
    usable = alignment ? fb.size / alignment * alignment : 0;
    if (!usable || !fb.hva) return VK_NULL_HANDLE;
    return backend->importFramebuffer(fb.hva, usable);
}

// A coherent imported framebuffer is the transfer destination itself. Only
// single rectangles use this path: no scaling, conversion or overlapping GPU
// writes, and no dependency on staging memory or its allocation epoch. The copy
// moves raw texels, so only formats already laid out as XRGB8888 qualify.
bool directPresentation(VlknBackend *backend, VlknSurface *surface,
                        uint32_t mip, uint32_t face, const FramebufferInfo &fb,
                        const SVGA3dCopyRect &rect, Svga3VlknStatus &status) {
    if (!surface->image() || backend->isRenderPassActive() || fb.bpp != 4 || fb.pitch % 4 || fb.scanoutOffset % 4 ||
        surface->isVolumeImage() || scanoutConversion(*surface, 4) != ScanoutConversion::Copy) return false;
    if (uint64_t(rect.y + rect.h - 1) * fb.pitch + uint64_t(rect.x + rect.w) * 4 > fb.scanoutSize())
        return false;
    size_t usable = 0;
    VkBuffer buffer = importedFramebuffer(backend, fb, usable);
    const size_t scanoutOffset = fb.scanoutOffset;
    if (!buffer || uint64_t(scanoutOffset) + uint64_t(rect.y + rect.h - 1) * fb.pitch +
                   uint64_t(rect.x + rect.w) * 4 > usable) return false;
    VkCommandBuffer commands = backend->getActiveCommandBuffer();
    if (!commands) { status = SVGA3_VLKN_ERROR_DEVICE_LOST; return true; }
    surface->transitionLayout(commands, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = buffer;
    host.offset = 0;
    host.size = VK_WHOLE_SIZE;
    backend->dispatch().vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
    VkBufferImageCopy copy{};
    copy.bufferOffset = scanoutOffset + VkDeviceSize(rect.y) * fb.pitch + VkDeviceSize(rect.x) * 4;
    copy.bufferRowLength = fb.pitch / 4;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, face, 1};
    copy.imageOffset = {int32_t(rect.srcx), int32_t(rect.srcy), 0};
    copy.imageExtent = {rect.w, rect.h, 1};
    backend->dispatch().vkCmdCopyImageToBuffer(commands, surface->image(),
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    backend->recordHostReadBarrier(commands, buffer, 0, VK_WHOLE_SIZE);
    if (auto *counters = backend->performanceCounters())
        counters->readbackBytes += uint64_t(rect.w) * rect.h * 4;
    /* Submit without waiting: the GPU writes scanout memory asynchronously.
     * Waiting here stalled every present behind all queued rendering. Host
     * readers of the framebuffer (screen-to-GMRFB blits) wait for the GPU
     * themselves; submitting keeps presents prompt for integrations that do
     * not submit at the end of each batch. */
    status = backend->submitCommandBuffer();
    return true;
}

// Merge only when the union is itself a rectangle and source mapping agrees.
// For PRESENT this is applied only to consecutive writes, preserving ordering.
bool mergePresentationRect(SVGA3dCopyRect &a, const SVGA3dCopyRect &b) {
    if (int64_t(a.srcx) - a.x != int64_t(b.srcx) - b.x ||
        int64_t(a.srcy) - a.y != int64_t(b.srcy) - b.y) return false;
    const uint64_t ar = uint64_t(a.x) + a.w, ab = uint64_t(a.y) + a.h;
    const uint64_t br = uint64_t(b.x) + b.w, bb = uint64_t(b.y) + b.h;
    const bool contains = (a.x <= b.x && a.y <= b.y && ar >= br && ab >= bb) ||
                          (b.x <= a.x && b.y <= a.y && br >= ar && bb >= ab);
    const bool horizontal = a.y == b.y && a.h == b.h && a.x <= br && b.x <= ar;
    const bool vertical = a.x == b.x && a.w == b.w && a.y <= bb && b.y <= ab;
    if (!contains && !horizontal && !vertical) return false;
    const uint32_t x = std::min(a.x, b.x), y = std::min(a.y, b.y);
    a.srcx = uint32_t(int64_t(a.srcx) + int64_t(x) - a.x);
    a.srcy = uint32_t(int64_t(a.srcy) + int64_t(y) - a.y);
    a.x = x; a.y = y;
    a.w = uint32_t(std::max(ar, br) - x);
    a.h = uint32_t(std::max(ab, bb) - y);
    return true;
}

// Collapse tightly packed rows into one copy, retaining a pitched fallback.
bool copyPresentationRect(uint8_t *dst, size_t dstSize, size_t dstPitch,
                          const uint8_t *src, size_t srcPitch, size_t bpp, ScanoutConversion conversion,
                          const SVGA3dCopyRect &r, PerformanceCounters *counters) {
    const uint64_t first = uint64_t(r.y) * dstPitch + uint64_t(r.x) * bpp;
    const uint64_t last = uint64_t(r.y + r.h - 1) * dstPitch + uint64_t(r.x + r.w - 1) * bpp;
    if (last > dstSize || bpp > dstSize - last) return false;
    dst += size_t(first);
    src += size_t(r.srcy) * srcPitch + size_t(r.srcx) * bpp;
    const size_t rowBytes = size_t(r.w) * bpp;
    const bool packed = srcPitch == rowBytes && dstPitch == rowBytes;
    const size_t runs = packed ? 1 : r.h, pixels = packed ? size_t(r.w) * r.h : r.w;
    for (size_t y = 0; y < runs; ++y)
        copyScanoutPixels(dst + y * dstPitch, src + y * srcPitch, pixels, bpp, conversion);
    if (counters) { counters->framebufferCopyBytes += rowBytes * r.h; counters->framebufferCopyCalls += runs; }
    return true;
}
}

void VlknSurfaceManager::checkPartialPresent(VlknSurface &surface, const FramebufferInfo &fb) {
    const uint32_t w = std::min(surface.width(), fb.width), h = std::min(surface.height(), fb.height);
    const PixelBounds unpresented = surface.unpresented();
    const uint64_t shown = surface.shownGeneration();
    const SVGA3dBox box{0, 0, 0, w, h, 1};
    const void *pixels = nullptr;
    size_t pitch = 0;
    std::unique_lock<std::mutex> lock;
    if (m_backend->waitIdle() != SVGA3_VLKN_SUCCESS ||
        surface.dmaDownloadToStaging(0, &box, &pixels, &pitch, lock, 0) != SVGA3_VLKN_SUCCESS) return;
    uint64_t wrong = 0;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *want = static_cast<const uint8_t *>(pixels) + size_t(y) * pitch;
        const uint8_t *have = fb.scanoutHva() + size_t(y) * fb.pitch;
        if (!memcmp(want, have, size_t(w) * 4)) continue;
        /* Pixels outside the requested rectangle may still wait for a present. */
        for (uint32_t x = 0; x < w; ++x)
            if (memcmp(want + size_t(x) * 4, have + size_t(x) * 4, 4) != 0 &&
                !unpresented.contains(PixelBounds::rect(x, y, 1, 1))) ++wrong;
    }
    /* Reading the image back recorded a layout; it wrote nothing. */
    surface.setPresented(shown, unpresented);
    ++m_partialPresentsChecked;
    if (wrong) ++m_partialPresentMismatches;
    if (wrong || !(m_partialPresentsChecked & (m_partialPresentsChecked - 1)))
        log_msg("[libqemu_svga3d] Partial present check %llu: %llu stale pixels%s\n",
                static_cast<unsigned long long>(m_partialPresentsChecked), static_cast<unsigned long long>(wrong),
                wrong ? ", PRESENT MISMATCH" : "");
}

/* Copy one rectangle to the screen on the GPU. The guest usually asks for the
 * whole screen, so copy only what changed when the screen is known to show an
 * older version of this same surface. */
bool VlknSurfaceManager::presentDirectly(VlknSurface &surface, uint32_t mip, uint32_t face,
                                         GuestMemoryManager &guestMem, SVGA3dCopyRect rect,
                                         Svga3VlknStatus &status) {
    const auto &fb = guestMem.getFramebuffer();
    const auto &vram = guestMem.getVram();
    /* The guest writes VRAM behind our back; only a screen outside it can be tracked. */
    const uintptr_t screen = reinterpret_cast<uintptr_t>(fb.hva), video = reinterpret_cast<uintptr_t>(vram.hva);
    const bool privateScreen = screen >= video ? screen - video >= vram.size : video - screen >= fb.size;
    const bool trackable = privateScreen && surface.hasOneSubresource() && !mip && !face &&
                           rect.x == rect.srcx && rect.y == rect.srcy;
    const auto requested = PixelBounds::rect(rect.x, rect.y, rect.w, rect.h);
    const bool partial = trackable && surface.shownGeneration() == m_screenGeneration;
    if (partial) {
        const auto changed = requested.intersect(surface.unpresented());
        if (changed.empty()) {
            status = m_backend->submitCommandBuffer();
            if (m_checkPartialPresents && status == SVGA3_VLKN_SUCCESS) checkPartialPresent(surface, fb);
            return true;
        }
        rect = SVGA3dCopyRect{changed.left, changed.top, changed.right - changed.left, changed.bottom - changed.top,
                              changed.left, changed.top};
    }
    const PixelBounds unpresented = surface.unpresented();
    if (!directPresentation(m_backend, &surface, mip, face, fb, rect, status)) return false;
    if (status != SVGA3_VLKN_SUCCESS) {
        forgetScreenContents();
        return true;
    }
    notePendingPresent(fb, rect);   /* shown on completion */
    const auto visible = PixelBounds::rect(0, 0, std::min(surface.width(), fb.width),
                                           std::min(surface.height(), fb.height));
    const PixelBounds nothing{0, 0, 0, 0};
    if (partial) {
        surface.setPresented(m_screenGeneration, requested.contains(unpresented.intersect(visible)) ? nothing : unpresented);
        if (m_checkPartialPresents) checkPartialPresent(surface, fb);
    } else {
        forgetScreenContents();
        if (trackable && requested.contains(visible)) surface.setPresented(m_screenGeneration, nothing);
    }
    return true;
}

Svga3VlknStatus VlknSurfaceManager::blitSurfaceToScreen(const SVGA3dSurfaceImageId &guestImage,
                                                      const SVGASignedRect &srcRect,
                                                      uint32_t destScreenId,
                                                      const SVGASignedRect &destRect,
                                                      const SVGASignedRect *clipRects,
                                                      uint32_t numClipRects,
                                                      GuestMemoryManager *guestMem)
{
    if (destScreenId != 0 && destScreenId != SVGA_ID_INVALID) {
        log_msg("[libqemu_svga3d] BLIT_SURFACE_TO_SCREEN: unsupported screen %u (primary screen only)\n", destScreenId);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    auto *counters = m_backend->performanceCounters();
    if (counters) ++counters->presentationCalls;
    VlknSurface *surf = getSurface(guestImage.sid);
    if (!surf) return SVGA3_VLKN_ERROR_NOT_FOUND;
    /* Linux's screen-object code sets only the surface id, so face and mipmap
     * arrive as leftover kernel memory. Show the base image. */
    SVGA3dSurfaceImageId srcImage = guestImage;
    if (!surf->getMipInfo(srcImage.mipmap) || srcImage.face >= surf->arrayLayers())
        srcImage.face = srcImage.mipmap = 0;
    const auto *mip = surf->getMipInfo(srcImage.mipmap);
    if (!mip) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (svga3_format_is_compressed(surf->svgaFormat()) || surf->isDepthStencil())
        return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;

    if (guestMem && guestMem->getFramebuffer().hva) {
        const auto &fb = guestMem->getFramebuffer();
        const size_t bpp = fb.bpp;
        const auto conversion = scanoutConversion(*surf, bpp);
        if (conversion == ScanoutConversion::Unsupported) return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
        const size_t dstPitch = fb.pitch ? fb.pitch : static_cast<size_t>(fb.width) * bpp;

        /* Clip in screen coordinates before readback. Use wide signed values
         * so negative origins and extreme guest rectangle endpoints are safe. */
        const int64_t sx = srcRect.left, sy = srcRect.top;
        const int64_t dx = destRect.left, dy = destRect.top;
        const int64_t sw = int64_t(srcRect.right) - sx;
        const int64_t sh = int64_t(srcRect.bottom) - sy;
        const int64_t dw = int64_t(destRect.right) - dx;
        const int64_t dh = int64_t(destRect.bottom) - dy;
        if (sw > 0 && sh > 0 && dw > 0 && dh > 0 && (sw != dw || sh != dh)) {
            // Scale from an immutable readback, preserving the destination
            // mapping when clipping removes pixels at the screen edges.
            if (dx >= int64_t(fb.width) || dy >= int64_t(fb.height) || dx+dw <= 0 || dy+dh <= 0)
                return SVGA3_VLKN_SUCCESS;
            if (sx < 0 || sy < 0 || sx + sw > mip->width || sy + sh > mip->height)
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            const SVGA3dBox box{uint32_t(sx),uint32_t(sy),0,uint32_t(sw),uint32_t(sh),1};
            const void *mapped=nullptr; size_t pitch=0; std::unique_lock<std::mutex> lock;
            auto st=surf->dmaDownloadToStaging(srcImage.mipmap,&box,&mapped,&pitch,lock,srcImage.face);
            if (st!=SVGA3_VLKN_SUCCESS) return st;
            if (counters) counters->readbackBytes += size_t(sw)*sh*bpp;
            forgetScreenContents();
            std::vector<size_t> columns; std::vector<uint8_t> row;
            auto copy=[&](int64_t l,int64_t t,int64_t r,int64_t b) {
                l=std::max({l,dx,int64_t(0)}); t=std::max({t,dy,int64_t(0)});
                r=std::min({r,dx+dw,int64_t(fb.width)}); b=std::min({b,dy+dh,int64_t(fb.height)});
                if (r<=l || b<=t) return true;
                uint64_t last=uint64_t(b-1)*dstPitch+uint64_t(r)*bpp;
                if (last>fb.scanoutSize()) return false;
                auto *src=static_cast<const uint8_t*>(mapped);
                /* Gather each row, then convert it as a whole. */
                const size_t count=size_t(r-l);
                columns.resize(count); row.resize(count*bpp);
                for (size_t x=0;x<count;++x) columns[x]=size_t((l+int64_t(x)-dx)*sw/dw)*bpp;
                for (int64_t y=t;y<b;++y) {
                    const uint8_t *line=src+size_t((y-dy)*sh/dh)*pitch;
                    if (bpp==4) for (size_t x=0;x<count;++x) memcpy(&row[x*4],line+columns[x],4);
                    else for (size_t x=0;x<count;++x) memcpy(&row[x*bpp],line+columns[x],bpp);
                    copyScanoutPixels(fb.scanoutHva()+size_t(y)*dstPitch+size_t(l)*bpp,row.data(),count,bpp,conversion);
                }
                if (counters) { counters->framebufferCopyBytes+=count*size_t(b-t)*bpp; counters->framebufferCopyCalls+=size_t(b-t); }
                guestMem->notifyDisplayUpdate(int32_t(l),int32_t(t),int32_t(r-l),int32_t(b-t));
                return true;
            };
            bool valid=true;
            if (!numClipRects || !clipRects) valid=copy(dx,dy,dx+dw,dy+dh);
            else for (uint32_t i=0;i<numClipRects;++i)
                valid=copy(dx+clipRects[i].left,dy+clipRects[i].top,dx+clipRects[i].right,dy+clipRects[i].bottom)&&valid;
            return valid ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        const int64_t x0 = std::max({dx, int64_t(0), dx - sx});
        const int64_t y0 = std::max({dy, int64_t(0), dy - sy});
        const int64_t x1 = std::min({dx + std::min(sw, dw), int64_t(fb.width), dx + mip->width - sx});
        const int64_t y1 = std::min({dy + std::min(sh, dh), int64_t(fb.height), dy + mip->height - sy});
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || x1 <= x0 || y1 <= y0)
            return SVGA3_VLKN_SUCCESS;

        /* SVGA clip rectangles are relative to the destination origin. Walk
         * their intersections twice: once to bound the GPU transfer and once
         * to copy visible rows. This avoids a per-frame allocation. */
        auto rawRects = [&](auto &&visit) {
            if (!numClipRects || !clipRects) {
                visit(x0, y0, x1, y1);
            } else {
                for (uint32_t c = 0; c < numClipRects; ++c) {
                    const int64_t cx0 = std::max(x0, dx + clipRects[c].left);
                    const int64_t cy0 = std::max(y0, dy + clipRects[c].top);
                    const int64_t cx1 = std::min(x1, dx + clipRects[c].right);
                    const int64_t cy1 = std::min(y1, dy + clipRects[c].bottom);
                    if (cx1 > cx0 && cy1 > cy0) visit(cx0, cy0, cx1, cy1);
                }
            }
        };
        // All clips in a BLIT share one source mapping. Bound the merge work
        // and scratch storage, falling back to streaming for larger guest lists.
        const bool mergeClips = numClipRects <= 64;
        if (mergeClips) {
            m_presentationRects.clear();
            rawRects([&](int64_t l, int64_t t, int64_t r, int64_t b) {
                SVGA3dCopyRect rect{uint32_t(l), uint32_t(t), uint32_t(r-l), uint32_t(b-t),
                    uint32_t(sx+l-dx), uint32_t(sy+t-dy)};
                for (auto &existing : m_presentationRects)
                    if (mergePresentationRect(existing, rect)) return;
                m_presentationRects.push_back(rect);
            });
        }
        auto forEachRect = [&](auto &&visit) {
            if (!mergeClips) { rawRects(visit); return; }
            for (const auto &r : m_presentationRects)
                visit(int64_t(r.x), int64_t(r.y), int64_t(r.x)+r.w, int64_t(r.y)+r.h);
        };
        int64_t left = x1, top = y1, right = x0, bottom = y0;
        forEachRect([&](int64_t l, int64_t t, int64_t r, int64_t b) {
            left = std::min(left, l); top = std::min(top, t);
            right = std::max(right, r); bottom = std::max(bottom, b);
        });
        if (right <= left || bottom <= top) return SVGA3_VLKN_SUCCESS;

        if (mergeClips && m_presentationRects.size() == 1) {
            Svga3VlknStatus directStatus;
            if (presentDirectly(*surf, srcImage.mipmap, srcImage.face, *guestMem,
                                m_presentationRects.front(), directStatus)) return directStatus;
        }
        forgetScreenContents();

        SVGA3dBox readbackBox = {static_cast<uint32_t>(sx + left - dx),
            static_cast<uint32_t>(sy + top - dy), 0,
            static_cast<uint32_t>(right - left), static_cast<uint32_t>(bottom - top), 1};
        const void *mappedData = nullptr;
        size_t rowPitch = 0;
        std::unique_lock<std::mutex> lock;
        Svga3VlknStatus st = surf->dmaDownloadToStaging(srcImage.mipmap, &readbackBox,
                                                      &mappedData, &rowPitch, lock, srcImage.face);
        if (st != SVGA3_VLKN_SUCCESS) return st;

        bool boundsValid = true;
        uint8_t *scanoutBase = fb.scanoutHva();
        size_t scanoutSz = fb.scanoutSize();
        if (counters) counters->readbackBytes += size_t(readbackBox.w) * readbackBox.h * bpp;
        forEachRect([&](int64_t l, int64_t t, int64_t r, int64_t b) {
            const SVGA3dCopyRect rect{uint32_t(l), uint32_t(t), uint32_t(r-l), uint32_t(b-t),
                                     uint32_t(l-left), uint32_t(t-top)};
            if (!copyPresentationRect(scanoutBase, scanoutSz, dstPitch, static_cast<const uint8_t *>(mappedData),
                                      rowPitch, bpp, conversion, rect, counters)) {
                boundsValid = false; return;
            }
            guestMem->notifyDisplayUpdate(int32_t(l), int32_t(t), int32_t(r-l), int32_t(b-t));
        });
        if (!boundsValid) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        return SVGA3_VLKN_SUCCESS;
    }
    return m_backend->flushCommandBuffer();
}

bool is_buffer_all_zero(const void *data, uint32_t w, uint32_t h, size_t rowPitch, size_t bpp) {
    if (!data) return true;
    const uint8_t *row = static_cast<const uint8_t*>(data);
    size_t rowBytes = w * bpp;
    for (uint32_t y = 0; y < h; ++y) {
        const uint64_t *p64 = reinterpret_cast<const uint64_t*>(row + y * rowPitch);
        size_t n64 = rowBytes / 8;
        for (size_t i = 0; i < n64; ++i) {
            if (p64[i] != 0) return false;
        }
        size_t rem = rowBytes % 8;
        const uint8_t *p8 = reinterpret_cast<const uint8_t*>(p64 + n64);
        for (size_t i = 0; i < rem; ++i) {
            if (p8[i] != 0) return false;
        }
    }
    return true;
}

bool is_buffer_all_black_or_zero(const void *data, uint32_t w, uint32_t h, size_t rowPitch, size_t bpp) {
    if (!data) return true;
    const uint8_t *row = static_cast<const uint8_t*>(data);
    if (bpp == 4) {
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t *p32 = reinterpret_cast<const uint32_t*>(row + y * rowPitch);
            for (uint32_t x = 0; x < w; ++x) {
                if ((p32[x] & 0x00FFFFFF) != 0) return false;
            }
        }
        return true;
    }
    return is_buffer_all_zero(data, w, h, rowPitch, bpp);
}

Svga3VlknStatus VlknSurfaceManager::present(uint32_t sid,
                                            const SVGA3dCopyRect *rects,
                                            uint32_t numRects,
                                            GuestMemoryManager *guestMem)
{
    VlknSurface *surf = getSurface(sid);
    if (!surf) return SVGA3_VLKN_ERROR_NOT_FOUND;
    auto *counters = m_backend->performanceCounters();
    if (counters) ++counters->presentationCalls;
    if (!guestMem || !guestMem->getFramebuffer().hva)
        return m_backend->flushCommandBuffer();
    const auto &fb = guestMem->getFramebuffer();
    const uint32_t surfW = surf->width(), surfH = surf->height();
    const uint32_t dstW = fb.width ? fb.width : surfW, dstH = fb.height ? fb.height : surfH;
    const size_t bpp = fb.bpp ? fb.bpp : 4;
    const auto conversion = scanoutConversion(*surf, bpp);
    if (conversion == ScanoutConversion::Unsupported) return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    const size_t dstPitch = fb.pitch ? fb.pitch : size_t(dstW) * bpp;
    forgetScreenContents();

    // Stream clipped rectangles without allocations. Only neighboring writes
    // with identical mappings may merge; different source mappings retain order.
    auto forEachRect = [&](auto &&visit) {
        SVGA3dCopyRect pending{};
        bool havePending = false;
        auto add = [&](SVGA3dCopyRect r) {
            if (!r.w || !r.h || r.srcx >= surfW || r.srcy >= surfH || r.x >= dstW || r.y >= dstH) return;
            r.w = std::min({r.w, surfW - r.srcx, dstW - r.x});
            r.h = std::min({r.h, surfH - r.srcy, dstH - r.y});
            if (havePending && mergePresentationRect(pending, r)) return;
            if (havePending) visit(pending);
            pending = r; havePending = true;
        };
        if (!numRects || !rects) add({0, 0, surfW, surfH, 0, 0});
        else for (uint32_t i = 0; i < numRects; ++i) add(rects[i]);
        if (havePending) visit(pending);
    };
    uint32_t left = surfW, top = surfH, right = 0, bottom = 0;
    forEachRect([&](const SVGA3dCopyRect &r) {
        left = std::min(left, r.srcx); top = std::min(top, r.srcy);
        right = std::max(right, r.srcx + r.w); bottom = std::max(bottom, r.srcy + r.h);
    });
    // No pixels are observable; leave earlier commands queued for their fence.
    if (right <= left || bottom <= top) return SVGA3_VLKN_SUCCESS;
    SVGA3dCopyRect single{};
    uint32_t visibleCount = 0;
    forEachRect([&](const SVGA3dCopyRect &r) { single = r; ++visibleCount; });
    if (visibleCount == 1) {
        Svga3VlknStatus directStatus;
        if (directPresentation(m_backend, surf, 0, 0, fb, single, directStatus)) {
            if (directStatus == SVGA3_VLKN_SUCCESS) notePendingPresent(fb, single);   /* shown on completion */
            return directStatus;
        }
    }
    const SVGA3dBox box{left, top, 0, right - left, bottom - top, 1};
    const void *mappedData = nullptr;
    size_t rowPitch = 0;
    std::unique_lock<std::mutex> lock;
    const auto st = surf->dmaDownloadToStaging(0, &box, &mappedData, &rowPitch, lock);
    if (st != SVGA3_VLKN_SUCCESS) return st;
    if (counters) counters->readbackBytes += size_t(box.w) * box.h * bpp;
    bool boundsValid = true;
    forEachRect([&](SVGA3dCopyRect r) {
        const uint32_t x = r.x, y = r.y;
        r.srcx -= left; r.srcy -= top;
        if (!copyPresentationRect(fb.scanoutHva(), fb.scanoutSize(), dstPitch, static_cast<const uint8_t *>(mappedData),
                                  rowPitch, bpp, conversion, r, counters)) {
            boundsValid = false; return;
        }
        guestMem->notifyDisplayUpdate(x, y, r.w, r.h);
    });
    // dmaDownloadToStaging already completed all commands needed by this frame.
    return boundsValid ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_INVALID_PARAM;
}

Svga3VlknStatus VlknSurfaceManager::setSurfaceActive(uint32_t sid, bool active) {
    VlknSurface *surf = getSurface(sid);
    if (!surf) return SVGA3_VLKN_ERROR_NOT_FOUND;
    surf->setActive(active);
    return SVGA3_VLKN_SUCCESS;
}

} // namespace svga3_vlkn
