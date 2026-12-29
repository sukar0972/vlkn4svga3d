#include "svga3_dx.h"
#include "svga3_device.h"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <utility>

namespace svga3_vlkn {
namespace {

Svga3VlknStatus unsupportedDraw(const char *reason)
{
    static const bool trace = std::getenv("SVGA3_VLKN_TRACE_FIFO") != nullptr;
    if (trace) std::fprintf(stderr, "[DX draw] unsupported %s\n", reason);
    return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
}

Svga3VlknStatus unsupportedFormat(const char *usage, uint32_t format)
{
    static const bool trace = std::getenv("SVGA3_VLKN_TRACE_FIFO") != nullptr;
    if (trace) std::fprintf(stderr, "[DX draw] unsupported %s format %u\n", usage, format);
    return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
}

struct DrawObjects {
    VlknBackend &backend;
    VkShaderModule vertex{}, fragment{}, geometry{};
    VkPipelineLayout layout{};
    VkRenderPass renderPass{};
    VkFramebuffer framebuffer{};
    VkPipeline pipeline{};
    bool ownsPipeline = true;
    bool ownsFramebuffer = true;
    VkDescriptorSetLayout descriptorLayout{};
    VkDescriptorSet descriptors{};
    size_t shaderBytes = 0;

    explicit DrawObjects(VlknBackend &deviceBackend) : backend(deviceBackend) {}

    ~DrawObjects()
    {
        const auto &vk = backend.dispatch();
        const VkDevice device = backend.device();
        if (framebuffer && ownsFramebuffer) vk.vkDestroyFramebuffer(device, framebuffer, nullptr);
        if (ownsPipeline) {
            if (pipeline) vk.vkDestroyPipeline(device, pipeline, nullptr);
            if (renderPass) vk.vkDestroyRenderPass(device, renderPass, nullptr);
            if (layout) vk.vkDestroyPipelineLayout(device, layout, nullptr);
        }
        if (geometry) vk.vkDestroyShaderModule(device, geometry, nullptr);
        if (fragment) vk.vkDestroyShaderModule(device, fragment, nullptr);
        if (vertex) vk.vkDestroyShaderModule(device, vertex, nullptr);
        if (descriptors) vk.vkFreeDescriptorSets(device, backend.descriptorPool(), 1, &descriptors);
        if (descriptorLayout) vk.vkDestroyDescriptorSetLayout(device, descriptorLayout, nullptr);
    }
};

const DxShaderCode *activeShader(const DxContext &context, size_t stage)
{
    auto shader = context.shaders.find(context.activeShaders[stage]);
    if (shader == context.shaders.end() || shader->second.code.spirv.empty()) return nullptr;
    return &shader->second.code;
}

struct VertexFormat {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t bytes = 0;
    DxComponentType type = DxComponentType::Float;
};

VertexFormat vertexFormat(uint32_t format)
{
    switch (format) {
    case SVGA3D_R32G32B32A32_FLOAT: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};
    case SVGA3D_R32G32B32_FLOAT: return {VK_FORMAT_R32G32B32_SFLOAT, 12};
    case SVGA3D_R32G32_FLOAT: return {VK_FORMAT_R32G32_SFLOAT, 8};
    case SVGA3D_R32_FLOAT: return {VK_FORMAT_R32_SFLOAT, 4};
    case SVGA3D_R16G16B16A16_FLOAT: return {VK_FORMAT_R16G16B16A16_SFLOAT, 8};
    case SVGA3D_R16G16B16A16_UNORM: return {VK_FORMAT_R16G16B16A16_UNORM, 8};
    case SVGA3D_R16G16B16A16_SNORM: return {VK_FORMAT_R16G16B16A16_SNORM, 8};
    case SVGA3D_R16G16_FLOAT: return {VK_FORMAT_R16G16_SFLOAT, 4};
    case SVGA3D_R16G16_UNORM: return {VK_FORMAT_R16G16_UNORM, 4};
    case SVGA3D_R16G16_SNORM: return {VK_FORMAT_R16G16_SNORM, 4};
    case SVGA3D_R16_FLOAT: return {VK_FORMAT_R16_SFLOAT, 2};
    case SVGA3D_R16_UNORM: return {VK_FORMAT_R16_UNORM, 2};
    case SVGA3D_R16_SNORM: return {VK_FORMAT_R16_SNORM, 2};
    case SVGA3D_R8G8B8A8_UNORM: return {VK_FORMAT_R8G8B8A8_UNORM, 4};
    case SVGA3D_R8G8B8A8_SNORM: return {VK_FORMAT_R8G8B8A8_SNORM, 4};
    case SVGA3D_B8G8R8A8_UNORM: return {VK_FORMAT_B8G8R8A8_UNORM, 4};
    case SVGA3D_R8G8_UNORM: return {VK_FORMAT_R8G8_UNORM, 2};
    case SVGA3D_R8G8_SNORM: return {VK_FORMAT_R8G8_SNORM, 2};
    case SVGA3D_R8_UNORM: return {VK_FORMAT_R8_UNORM, 1};
    case SVGA3D_R8_SNORM: return {VK_FORMAT_R8_SNORM, 1};
    case SVGA3D_R32G32B32A32_UINT: return {VK_FORMAT_R32G32B32A32_UINT, 16, DxComponentType::Uint};
    case SVGA3D_R32G32B32_UINT: return {VK_FORMAT_R32G32B32_UINT, 12, DxComponentType::Uint};
    case SVGA3D_R16G16B16A16_UINT: return {VK_FORMAT_R16G16B16A16_UINT, 8, DxComponentType::Uint};
    case SVGA3D_R32G32_UINT: return {VK_FORMAT_R32G32_UINT, 8, DxComponentType::Uint};
    case SVGA3D_R10G10B10A2_UINT: return {VK_FORMAT_A2B10G10R10_UINT_PACK32, 4, DxComponentType::Uint};
    case SVGA3D_R8G8B8A8_UINT: return {VK_FORMAT_R8G8B8A8_UINT, 4, DxComponentType::Uint};
    case SVGA3D_R16G16_UINT: return {VK_FORMAT_R16G16_UINT, 4, DxComponentType::Uint};
    case SVGA3D_R32_UINT: return {VK_FORMAT_R32_UINT, 4, DxComponentType::Uint};
    case SVGA3D_R8G8_UINT: return {VK_FORMAT_R8G8_UINT, 2, DxComponentType::Uint};
    case SVGA3D_R16_UINT: return {VK_FORMAT_R16_UINT, 2, DxComponentType::Uint};
    case SVGA3D_R8_UINT: return {VK_FORMAT_R8_UINT, 1, DxComponentType::Uint};
    case SVGA3D_R32G32B32A32_SINT: return {VK_FORMAT_R32G32B32A32_SINT, 16, DxComponentType::Sint};
    case SVGA3D_R32G32B32_SINT: return {VK_FORMAT_R32G32B32_SINT, 12, DxComponentType::Sint};
    case SVGA3D_R16G16B16A16_SINT: return {VK_FORMAT_R16G16B16A16_SINT, 8, DxComponentType::Sint};
    case SVGA3D_R32G32_SINT: return {VK_FORMAT_R32G32_SINT, 8, DxComponentType::Sint};
    case SVGA3D_R8G8B8A8_SINT: return {VK_FORMAT_R8G8B8A8_SINT, 4, DxComponentType::Sint};
    case SVGA3D_R16G16_SINT: return {VK_FORMAT_R16G16_SINT, 4, DxComponentType::Sint};
    case SVGA3D_R32_SINT: return {VK_FORMAT_R32_SINT, 4, DxComponentType::Sint};
    case SVGA3D_R8G8_SINT: return {VK_FORMAT_R8G8_SINT, 2, DxComponentType::Sint};
    case SVGA3D_R16_SINT: return {VK_FORMAT_R16_SINT, 2, DxComponentType::Sint};
    case SVGA3D_R8_SINT: return {VK_FORMAT_R8_SINT, 1, DxComponentType::Sint};
    default: return {};
    }
}

struct InputState {
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    std::vector<VkVertexInputBindingDivisorDescriptionEXT> divisors;
    std::array<VlknSurface *, 32> surfaces{};
    std::array<size_t, 32> bytesRead{};
    std::array<DxComponentType, 32> types{};
    bool hasTypeOverrides = false;
};

Svga3VlknStatus vertexInput(::Svga3VlknDevice *dev, const DxContext &context, const DxShaderCode &shader,
                            uint32_t lastVertex, const DxDraw &draw, InputState &input)
{
    const auto inputMask = shader.inputMask;
    if (!inputMask) return SVGA3_VLKN_SUCCESS;
    const auto elements = context.inputLayouts.find(context.inputLayout);
    if (elements == context.inputLayouts.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const auto &limits = dev->backend->properties().limits;
    uint32_t found = 0;
    for (const auto &element : elements->second) {
        const uint32_t bit = 1u << element.location;
        if (!(inputMask & bit)) continue;
        if (element.location >= limits.maxVertexInputAttributes ||
            element.offset > limits.maxVertexInputAttributeOffset ||
            element.slot >= limits.maxVertexInputBindings)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;

        const auto [format, bytes, type] = vertexFormat(element.format);
        if (format == VK_FORMAT_UNDEFINED) return unsupportedFormat("vertex element", element.format);
        if (type != shader.inputTypes[element.location]) {
            input.types[element.location] = type;
            input.hasTypeOverrides = true;
        }
        auto &backend = *dev->backend;
        VkFormatProperties properties{};
        backend.dispatch().vkGetPhysicalDeviceFormatProperties(backend.physicalDevice(), format, &properties);
        if (!(properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT))
            return unsupportedFormat("device vertex element", element.format);
        const auto &binding = context.vertexBuffers[element.slot];
        auto *surface = dev->surfaceMgr->getSurface(binding.sid);
        if (!surface || !surface->buffer() || surface->svgaFormat() != SVGA3D_BUFFER)
            return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (binding.stride > limits.maxVertexInputBindingStride)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const bool perInstance = element.classification == 1;
        const uint32_t stride = perInstance && !element.stepRate ? 0 : binding.stride;
        const uint32_t divisor = perInstance ? std::max(element.stepRate, 1u) : 1;
        if (divisor > backend.maxInstanceDivisor()) return unsupportedDraw("instance step rate");
        // Only the instance count is divided; the first instance is a plain offset.
        const uint64_t lastElement = perInstance ?
            uint64_t(draw.firstInstance) + (draw.instances - 1) / divisor : lastVertex;
        const uint64_t required = lastElement * stride + element.offset + bytes;
        if (required > binding.size || binding.offset + required > surface->width())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;

        if (!input.surfaces[element.slot]) {
            input.surfaces[element.slot] = surface;
            input.bindings.push_back({element.slot, stride,
                                      perInstance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
            if (divisor > 1) input.divisors.push_back({element.slot, divisor});
        }
        input.bytesRead[element.slot] = std::max(input.bytesRead[element.slot], size_t(required));
        input.attributes.push_back({element.location, element.slot, format, element.offset});
        found |= bit;
    }
    return found == inputMask ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_INVALID_PARAM;
}

struct IndexState {
    VlknSurface *surface = nullptr;
    VkIndexType type{};
    uint32_t lastVertex = 0;
    uint32_t offset = 0, bytes = 0;
};

Svga3VlknStatus indexInput(::Svga3VlknDevice *dev, const DxContext &context, const DxDraw &draw,
                            bool restart, IndexState &index)
{
    auto *surface = dev->surfaceMgr->getSurface(context.indexBuffer.sid);
    if (!surface || !surface->buffer() || surface->svgaFormat() != SVGA3D_BUFFER)
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    constexpr uint32_t r16Uint = 89, r32Uint = 77;
    const uint32_t format = context.indexBuffer.format;
    if (format != r16Uint && format != r32Uint) return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
    const uint32_t elementBytes = format == r16Uint ? 2 : 4;
    const uint64_t offset = context.indexBuffer.offset + uint64_t(draw.first) * elementBytes;
    const uint32_t bytes = draw.count * elementBytes;
    if (offset % elementBytes || offset + bytes > surface->width() ||
        offset - context.indexBuffer.offset + bytes > context.indexBuffer.size)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    VlknSurface::IndexBounds range;
    const auto status = surface->indexBounds(uint32_t(offset), draw.count, elementBytes, restart, range);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    const int64_t minimum = int64_t(range.minimum) + draw.baseVertex;
    const int64_t maximum = int64_t(range.maximum) + draw.baseVertex;
    if (range.hasIndices && (minimum < 0 || maximum >= UINT32_MAX))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    index = {surface, format == r16Uint ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32,
             range.hasIndices ? uint32_t(maximum) : 0, uint32_t(offset), bytes};
    return SVGA3_VLKN_SUCCESS;
}

void prepareAttachment(VlknBackend &backend, VkCommandBuffer cb, VlknSurface &surface,
                       VkImageLayout layout, VkPipelineStageFlags stages, VkAccessFlags access)
{
    if (surface.currentLayout() != layout) {
        surface.transitionLayout(cb, layout);
        return;
    }
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = barrier.dstAccessMask = access;
    barrier.oldLayout = barrier.newLayout = layout;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = surface.image();
    barrier.subresourceRange = {surface.nativeAspectMask(), 0, surface.mipLevels(), 0, surface.arrayLayers()};
    backend.dispatch().vkCmdPipelineBarrier(cb, stages, stages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

struct ColorAttachments {
    std::array<VlknSurface *, 8> surfaces{};
    std::array<VkImageView, 8> views{};
    std::array<VkFormat, 8> formats{};
    VkExtent2D extent{};
    uint32_t count = 0, mask = 0, integerMask = 0, alphaMask = 0, opaqueMask = 0;
    std::array<DxComponentType, 8> types{};
};

Svga3VlknStatus colorInput(::Svga3VlknDevice *dev, const DxContext &context, ColorAttachments &colors)
{
    for (size_t i = 0; i < context.renderTargets.size(); ++i) {
        const uint32_t id = context.renderTargets[i];
        if (id == SVGA3D_INVALID_ID) continue;
        const auto view = context.renderTargetViews.find(id);
        if (view == context.renderTargetViews.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto &target = view->second;
        auto *surface = dev->surfaceMgr->getSurface(target.sid);
        if (!surface || !surface->image()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const auto *mip = surface->getMipInfo(target.mip);
        if (!(surface->flags() & SVGA3D_SURFACE_HINT_RENDERTARGET) || !mip || target.layerCount != 1 ||
            i >= dev->backend->properties().limits.maxColorAttachments ||
            std::find(colors.surfaces.begin(), colors.surfaces.begin() + i, surface) != colors.surfaces.begin() + i)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (!colors.count) colors.extent = {mip->width, mip->height};
        if (mip->width != colors.extent.width || mip->height != colors.extent.height)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        colors.views[i] = surface->getRenderTargetView(target.mip, target.firstLayer, target.srgb);
        colors.formats[i] = surface->viewFormat(target.srgb);
        if (!colors.views[i]) return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
        colors.surfaces[i] = surface;
        colors.count = i + 1;
        colors.mask |= 1u << i;
        colors.types[i] = svga3_dx_component_type(surface->svgaFormat());
        if (colors.types[i] != DxComponentType::Float) colors.integerMask |= 1u << i;
        if (surface->svgaFormat() == SVGA3D_ALPHA8 || surface->svgaFormat() == SVGA3D_A8_UNORM)
            colors.alphaMask |= 1u << i;
        switch (surface->svgaFormat()) {
        case SVGA3D_X8R8G8B8:
        case SVGA3D_X1R5G5B5:
        case SVGA3D_B8G8R8X8_TYPELESS:
        case SVGA3D_B8G8R8X8_UNORM:
        case SVGA3D_B8G8R8X8_UNORM_SRGB:
            colors.opaqueMask |= 1u << i;
            break;
        default:
            break;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

struct DepthAttachment {
    VlknSurface *surface = nullptr;
    VkImageView view{};
    VkPipelineDepthStencilStateCreateInfo state{};
};

static Svga3VlknStatus depthInput(::Svga3VlknDevice *dev, const DxContext &context,
                                 VkExtent2D &extent, DepthAttachment &depth)
{
    depth.state.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    if (context.depthStencilTarget == SVGA3D_INVALID_ID) return SVGA3_VLKN_SUCCESS;
    const auto view = context.depthStencilViews.find(context.depthStencilTarget);
    if (view == context.depthStencilViews.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const auto &target = view->second.target;
    auto *surface = dev->surfaceMgr->getSurface(target.sid);
    if (!surface || !surface->image() || surface->isVolumeImage()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const auto *mip = surface->getMipInfo(target.mip);
    if (target.layerCount != 1 || !mip || mip->width < extent.width || mip->height < extent.height)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;

    if (!extent.width) extent = {mip->width, mip->height};
    const auto state = context.depthStencilStates.find(context.depthStencilState);
    if (state != context.depthStencilStates.end()) depth.state = state->second;
    if (depth.state.stencilTestEnable && !(surface->nativeAspectMask() & VK_IMAGE_ASPECT_STENCIL_BIT))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    depth.state.front.reference = depth.state.back.reference = context.stencilReference & 255;
    if (view->second.readOnly & 1) depth.state.depthWriteEnable = VK_FALSE;
    if (view->second.readOnly & 2) depth.state.front.writeMask = depth.state.back.writeMask = 0;
    depth.view = surface->getRenderTargetView(target.mip, target.firstLayer);
    if (!depth.view) return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
    depth.surface = surface;
    return SVGA3_VLKN_SUCCESS;
}

struct OutputState {
    VkPipelineRasterizationStateCreateInfo raster{};
    std::array<VkPipelineColorBlendAttachmentState, 8> blends{};
    VkSampleMask samples = UINT32_MAX;
    bool alphaToCoverage = false;
    bool useScissor = true;
    bool provokingVertexLast = false;
    bool bresenhamLines = false;
};

Svga3VlknStatus outputState(const VlknBackend &backend, const DxContext &context, OutputState &output)
{
    output.raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    output.raster.lineWidth = 1.0f;
    for (auto &blend : output.blends) blend.colorWriteMask = 0xf;
    output.samples = context.sampleMask;
    const auto raster = context.rasterizerStates.find(context.rasterizerState);
    if (raster != context.rasterizerStates.end()) {
        output.raster = raster->second.state;
        output.useScissor = raster->second.scissorEnabled;
        output.provokingVertexLast = raster->second.provokingVertexLast;
    }
    const auto &features = backend.features();
    if ((output.provokingVertexLast && !backend.provokingVertexLast()) ||
        (output.raster.depthClampEnable && !features.depthClamp) ||
        (output.raster.polygonMode != VK_POLYGON_MODE_FILL && !features.fillModeNonSolid) ||
        (output.raster.depthBiasClamp && !features.depthBiasClamp) ||
        (output.raster.lineWidth != 1.0f && (!features.wideLines ||
            output.raster.lineWidth < backend.properties().limits.lineWidthRange[0] ||
            output.raster.lineWidth > backend.properties().limits.lineWidthRange[1])))
        return unsupportedDraw("rasterizer state");

    const auto blend = context.blendStates.find(context.blendState);
    if (blend != context.blendStates.end()) {
        output.blends = blend->second.targets;
        output.alphaToCoverage = blend->second.alphaToCoverage;
    }
    return SVGA3_VLKN_SUCCESS;
}

VkBlendFactor alphaBlendFactorForRed(VkBlendFactor factor)
{
    switch (factor) {
    case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case VK_BLEND_FACTOR_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_ONE;
    default: return factor;
    }
}

VkBlendFactor opaqueDestinationBlendFactor(VkBlendFactor factor)
{
    switch (factor) {
    case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_ONE;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
    case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_ZERO;
    default: return factor;
    }
}

struct DescriptorState {
    std::vector<VkDescriptorSetLayoutBinding> layout;
    std::vector<VkWriteDescriptorSet> writes;
    bool push = false;
    std::vector<VkDescriptorBufferInfo> buffers;
    std::vector<VkDescriptorImageInfo> images;
    std::vector<DxSampler *> samplers;
    std::vector<VkBufferMemoryBarrier> barriers;
    std::vector<VlknSurface *> bufferSurfaces;
    std::vector<std::pair<VlknSurface *, VkShaderStageFlagBits>> imageSurfaces;
};

Svga3VlknStatus appendDescriptors(::Svga3VlknDevice *dev, DxContext &context, const DxShaderCode &shader,
                                   size_t stage, const ColorAttachments &colors, const VlknSurface *depth,
                                   DescriptorState &descriptors)
{
    const auto &limits = dev->backend->properties().limits;
    if (!shader.uniforms.empty() || shader.bindings.size() > limits.maxPerStageResources)
        return unsupportedDraw("shader resource binding limit");
    std::array<uint32_t, 3> count{};
    for (const auto &binding : shader.bindings) {
        descriptors.layout.push_back({binding.binding, binding.type, 1, shader.stage, nullptr});
        descriptors.buffers.emplace_back();
        descriptors.images.emplace_back();
        descriptors.samplers.push_back(nullptr);

        if (binding.type == VK_DESCRIPTOR_TYPE_SAMPLER) {
            if (binding.guestSlot >= context.activeSamplers[stage].size() ||
                ++count[0] > limits.maxPerStageDescriptorSamplers)
                return unsupportedDraw("sampler slot or descriptor count");
            const auto sampler = context.samplers.find(context.activeSamplers[stage][binding.guestSlot]);
            if (sampler == context.samplers.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
            const auto &info = sampler->second.info;
            const bool compare = (shader.comparisonSamplers & (1u << binding.guestSlot)) != 0;
            if (std::abs(info.mipLodBias) > limits.maxSamplerLodBias || bool(info.compareEnable) != compare ||
                (info.anisotropyEnable && info.maxAnisotropy < 1))
                return unsupportedDraw("sampler settings");
            descriptors.samplers.back() = &sampler->second;
            continue;
        }

        if (binding.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
            if (binding.guestSlot >= context.shaderResources[stage].size() ||
                ++count[1] > limits.maxPerStageDescriptorSampledImages)
                return unsupportedDraw("image slot or descriptor count");
            const auto view = context.shaderResourceViews.find(context.shaderResources[stage][binding.guestSlot]);
            if (view == context.shaderResourceViews.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
            const auto &range = view->second;
            auto *surface = dev->surfaceMgr->getSurface(range.sid);
            if (!surface || !surface->image()) return SVGA3_VLKN_ERROR_NOT_FOUND;
            const bool stencil = range.format == SVGA3D_X24_G8_UINT || range.format == SVGA3D_X32_G8X24_UINT;
            const auto type = stencil ? DxComponentType::Uint : svga3_dx_component_type(surface->svgaFormat());
            if (std::find(colors.surfaces.begin(), colors.surfaces.end(), surface) != colors.surfaces.end() ||
                surface == depth || (shader.comparisonResources[binding.guestSlot] && !surface->isDepthStencil()) ||
                shader.resourceTypes[binding.guestSlot] != type)
                return unsupportedDraw("attachment alias or sampled type");
            const VkImageView image = surface->sampledView(binding.viewType, range.firstMip, range.mipCount,
                                                          range.firstLayer, range.layerCount, range.srgb, stencil);
            if (!image) return unsupportedDraw("sampled image view");
            descriptors.images.back() = {VK_NULL_HANDLE, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            descriptors.imageSurfaces.emplace_back(surface, shader.stage);
            uint16_t sampledBy = shader.resourceSamplers[binding.guestSlot];
            for (; sampledBy; sampledBy &= sampledBy - 1) {
                const auto slot = __builtin_ctz(sampledBy);
                const auto sampler = context.samplers.find(context.activeSamplers[stage][slot]);
                if (sampler == context.samplers.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
                const auto &info = sampler->second.info;
                if (!info.compareEnable && (info.minFilter == VK_FILTER_LINEAR || info.magFilter == VK_FILTER_LINEAR ||
                    info.anisotropyEnable || info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR)) {
                    VkFormatProperties properties{};
                    auto &backend = *dev->backend;
                    backend.dispatch().vkGetPhysicalDeviceFormatProperties(backend.physicalDevice(),
                        surface->viewFormat(range.srgb), &properties);
                    if (type != DxComponentType::Float ||
                        !(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                        return unsupportedFormat("linear filtering", range.format);
                    break;
                }
            }
            continue;
        }

        if (binding.type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            binding.guestSlot >= context.constantBuffers[stage].size() ||
            ++count[2] > limits.maxPerStageDescriptorUniformBuffers)
            return unsupportedDraw("descriptor type");
        const auto &constant = context.constantBuffers[stage][binding.guestSlot];
        auto *surface = dev->surfaceMgr->getSurface(constant.sid);
        if (!surface || !surface->buffer() || surface->svgaFormat() != SVGA3D_BUFFER)
            return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (!constant.size || constant.size > limits.maxUniformBufferRange ||
            constant.offset % std::max<VkDeviceSize>(limits.minUniformBufferOffsetAlignment, 1) ||
            uint64_t(constant.offset) + constant.size > surface->width())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;

        descriptors.buffers.back() = {surface->buffer(), constant.offset, constant.size};
        descriptors.bufferSurfaces.push_back(surface);
        VkBufferMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = surface->buffer();
        barrier.offset = constant.offset;
        barrier.size = constant.size;
        descriptors.barriers.push_back(barrier);
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus makeSamplerResident(VlknBackend &backend, DxContext &context, DxSampler &sampler,
                                     const std::vector<DxSampler *> &requested)
{
    if (sampler.handle) return SVGA3_VLKN_SUCCESS;
    // At most 16 samplers per graphics stage are needed by one DX draw.
    constexpr size_t maxResident = 64;
    auto &resident = context.residentSamplers;
    if (resident.size() == maxResident) {
        auto oldest = resident.end();
        for (auto it = resident.begin(); it != resident.end(); ++it) {
            if (std::find(requested.begin(), requested.end(), *it) != requested.end()) continue;
            if (oldest == resident.end() || (*it)->serial < (*oldest)->serial) oldest = it;
        }
        if (oldest == resident.end()) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        backend.retireDxSampler(std::exchange((*oldest)->handle, VK_NULL_HANDLE), (*oldest)->serial);
        resident.erase(oldest);
    }

    if (resident.capacity() < maxResident) resident.reserve(maxResident);
    auto info = sampler.info;
    // Mesa may request 255 for maximum filtering. Use the host limit.
    if (info.anisotropyEnable) {
        info.anisotropyEnable = backend.features().samplerAnisotropy;
        info.maxAnisotropy = std::min(info.maxAnisotropy, backend.properties().limits.maxSamplerAnisotropy);
    }
    VkSamplerCustomBorderColorCreateInfoEXT border{};
    if (info.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT) {
        border.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
        std::copy(sampler.border.begin(), sampler.border.end(), border.customBorderColor.float32);
        border.format = VK_FORMAT_UNDEFINED;
        info.pNext = &border;
    }
    const auto &vk = backend.dispatch();
    if (vk.vkCreateSampler(backend.device(), &info, nullptr, &sampler.handle) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
    resident.push_back(&sampler);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus createDescriptors(DrawObjects &objects, DxContext &context, DescriptorState &descriptors)
{
    if (descriptors.layout.empty()) return SVGA3_VLKN_SUCCESS;
    const auto &vk = objects.backend.dispatch();
    const auto device = objects.backend.device();
    descriptors.push = objects.backend.pushGraphicsDescriptors &&
                       descriptors.layout.size() <= objects.backend.maxPushDescriptors;
    if (objects.ownsPipeline || !descriptors.push) {
        VkDescriptorSetLayoutCreateInfo layout{};
        layout.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layout.flags = descriptors.push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0;
        layout.bindingCount = uint32_t(descriptors.layout.size());
        layout.pBindings = descriptors.layout.data();
        if (vk.vkCreateDescriptorSetLayout(device, &layout, nullptr, &objects.descriptorLayout) != VK_SUCCESS)
            return SVGA3_VLKN_ERROR_PIPELINE_CREATION;
    }
    if (!descriptors.push) {
        VkDescriptorSetAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocate.descriptorPool = objects.backend.descriptorPool();
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &objects.descriptorLayout;
        if (vk.vkAllocateDescriptorSets(device, &allocate, &objects.descriptors) != VK_SUCCESS)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    descriptors.writes.resize(descriptors.layout.size());
    for (size_t i = 0; i < descriptors.writes.size(); ++i) {
        auto &write = descriptors.writes[i];
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = objects.descriptors;
        write.dstBinding = descriptors.layout[i].binding;
        write.descriptorCount = 1;
        write.descriptorType = descriptors.layout[i].descriptorType;
        if (auto *sampler = descriptors.samplers[i]) {
            const auto status = makeSamplerResident(objects.backend, context, *sampler, descriptors.samplers);
            if (status != SVGA3_VLKN_SUCCESS) return status;
            descriptors.images[i].sampler = sampler->handle;
        }
        write.pBufferInfo = &descriptors.buffers[i];
        write.pImageInfo = &descriptors.images[i];
    }
    if (!descriptors.push)
        vk.vkUpdateDescriptorSets(device, uint32_t(descriptors.writes.size()), descriptors.writes.data(), 0, nullptr);
    return SVGA3_VLKN_SUCCESS;
}

struct CaptureState {
    uint32_t count = 0;
    uint32_t verticesPerPrimitive = 0;
    bool query = false;
    uint64_t primitivesWritten = 0, primitivesNeeded = 0;
    std::array<VlknSurface *, 4> surfaces{};
    std::array<VkBuffer, 4> buffers{};
    std::array<VkDeviceSize, 4> offsets{}, sizes{};
    std::array<uint32_t, 4> bytesWritten{};
};

Svga3VlknStatus prepareCapture(::Svga3VlknDevice *dev, const DxContext &context, const DxDraw &draw,
                              const InputState &input, const IndexState &index, const DescriptorState &descriptors,
                              uint32_t unlinkedGeometryInputs, DxShaderCode &shader, CaptureState &capture)
{
    auto output = context.streamOutputs.find(context.streamOutput);
    if (output == context.streamOutputs.end() ||
        std::none_of(context.streamTargets.begin(), context.streamTargets.end(),
                     [](const auto &target) { return target.sid != SVGA3D_INVALID_ID; }))
        return SVGA3_VLKN_SUCCESS;
    if (!dev->backend->hasTransformFeedback()) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (output->second.entries.empty()) return SVGA3_VLKN_ERROR_NOT_FOUND;

    uint32_t inputVertices;
    switch (context.topology) {
    case SVGA3D_PRIMITIVE_POINTLIST: inputVertices = 1; break;
    case SVGA3D_PRIMITIVE_LINELIST: inputVertices = 2; break;
    case SVGA3D_PRIMITIVE_TRIANGLELIST: inputVertices = 3; break;
    case SVGA3D_PRIMITIVE_LINELIST_ADJ: inputVertices = 4; break;
    case SVGA3D_PRIMITIVE_TRIANGLELIST_ADJ: inputVertices = 6; break;
    default: return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
    const bool geometry = context.activeShaders[2] != SVGA3D_INVALID_ID;
    const auto &producer = context.shaders.at(context.activeShaders[geometry ? 2 : 0]);
    const auto &deviceLimits = dev->backend->properties().limits;
    capture.verticesPerPrimitive = inputVertices;
    uint32_t outputComponents = deviceLimits.maxVertexOutputComponents;
    capture.primitivesNeeded = uint64_t(draw.count / inputVertices) * draw.instances;
    if (geometry) {
        capture.query = !producer.geometry.primitivesPerInvocation;
        if (capture.query && !dev->backend->transformFeedbackProperties.transformFeedbackQueries)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
        capture.primitivesNeeded *= capture.query ? producer.geometry.maxOutputVertices :
                                                    producer.geometry.primitivesPerInvocation;
        capture.verticesPerPrimitive = producer.geometry.verticesPerPrimitive;
        outputComponents = std::min(deviceLimits.maxGeometryOutputComponents,
            deviceLimits.maxGeometryTotalOutputComponents / producer.geometry.maxOutputVertices);
    }
    capture.primitivesWritten = capture.primitivesNeeded;
    const size_t outputRegisters = output->second.entries.size() + __builtin_popcount(producer.code.outputMask);
    if (outputRegisters > 32 || outputRegisters + (geometry ? 1 : 0) > outputComponents / 4)
        return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;

    for (const auto &entry : output->second.entries) {
        if (!(producer.code.outputMask & (1u << entry.reg))) return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
        capture.count = std::max(capture.count, entry.buffer + 1);
    }
    const auto &limits = dev->backend->transformFeedbackProperties;
    for (uint32_t i = 0; i < capture.count; ++i) {
        const auto &target = context.streamTargets[i];
        auto *surface = dev->surfaceMgr->getSurface(target.sid);
        const uint32_t stride = output->second.strides[i];
        if (!surface || !surface->supportsStreamOutput() || !surface->buffer() || !stride ||
            target.size > limits.maxTransformFeedbackBufferSize ||
            (target.stride && target.stride != stride) ||
            uint64_t(target.offset) + target.size > surface->width())
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (surface == index.surface || std::find(input.surfaces.begin(), input.surfaces.end(), surface) != input.surfaces.end() ||
            std::find(descriptors.bufferSurfaces.begin(), descriptors.bufferSurfaces.end(), surface) != descriptors.bufferSurfaces.end() ||
            std::find(capture.surfaces.begin(), capture.surfaces.begin() + i, surface) != capture.surfaces.begin() + i)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        capture.surfaces[i] = surface;
        capture.buffers[i] = surface->buffer();
        capture.offsets[i] = target.offset;
        capture.primitivesWritten = std::min(capture.primitivesWritten,
                                            uint64_t(target.size) / (uint64_t(stride) * capture.verticesPerPrimitive));
    }
    if (!capture.query && !capture.primitivesWritten) return SVGA3_VLKN_SUCCESS;
    for (uint32_t i = 0; i < capture.count; ++i) {
        capture.bytesWritten[i] = uint32_t(capture.primitivesWritten *
                                            capture.verticesPerPrimitive * output->second.strides[i]);
        capture.sizes[i] = capture.bytesWritten[i];
        if (!capture.sizes[i]) capture.offsets[i] = 0;
    }
    DxShaderVariant variant;
    variant.streamOutput = &output->second;
    if (geometry) variant.unlinkedInputs = unlinkedGeometryInputs;
    if (!geometry && input.hasTypeOverrides) variant.vertexTypes = &input.types;
    return compileDxShader(producer.words.data(), producer.words.size(), producer.type, shader, variant);
}

DxPipelineCache::Key pipelineKey(const DxContext &context, bool ps, bool gs,
                                    const ColorAttachments &colors, VkPrimitiveTopology topology,
                                    bool restart, const InputState &input, const DepthAttachment &depth,
                                    const OutputState &output)
{
    const auto &raster = output.raster;
    uint32_t lineWidth;
    memcpy(&lineWidth, &raster.lineWidth, sizeof(lineWidth));
    const auto &zs = depth.state;
    DxPipelineCache::Key key;
    key.reserve(128);  // enough for most draws
    key.insert(key.end(), {
        reinterpret_cast<uintptr_t>(&context),
        context.shaders.at(context.activeShaders[0]).generation,
        ps ? context.shaders.at(context.activeShaders[1]).generation : 0,
        gs ? context.shaders.at(context.activeShaders[2]).generation : 0,
        colors.mask, colors.count, colors.alphaMask, depth.surface ? uint32_t(depth.surface->vkFormat()) : 0,
        topology, restart, output.samples, output.alphaToCoverage, raster.rasterizerDiscardEnable,
        raster.depthClampEnable, raster.polygonMode, raster.cullMode, raster.frontFace,
        raster.depthBiasEnable, lineWidth, output.provokingVertexLast, output.bresenhamLines,
        zs.depthTestEnable, zs.depthWriteEnable, zs.depthCompareOp, zs.stencilTestEnable,
        zs.front.failOp, zs.front.passOp, zs.front.depthFailOp, zs.front.compareOp,
        zs.back.failOp, zs.back.passOp, zs.back.depthFailOp, zs.back.compareOp,
        input.bindings.size(), input.divisors.size(), input.attributes.size(),
    });
    for (uint32_t slot = 0; slot < colors.count; ++slot) {
        const auto &blend = output.blends[slot];
        key.insert(key.end(), {colors.formats[slot], blend.blendEnable,
            blend.srcColorBlendFactor, blend.dstColorBlendFactor, blend.colorBlendOp,
            blend.srcAlphaBlendFactor, blend.dstAlphaBlendFactor, blend.alphaBlendOp, blend.colorWriteMask});
    }
    for (const auto &binding : input.bindings)
        key.insert(key.end(), {binding.binding, binding.stride, binding.inputRate});
    for (const auto &divisor : input.divisors)
        key.insert(key.end(), {divisor.binding, divisor.divisor});
    for (const auto &attr : input.attributes)
        key.insert(key.end(), {attr.location, attr.binding, attr.format, attr.offset});
    return key;
}

Svga3VlknStatus createFramebuffer(DrawObjects &objects, const ColorAttachments &colors, const DepthAttachment &depth)
{
    std::array<VkImageView, 9> views{};
    uint32_t count = 0;
    for (const auto view : colors.views) {
        if (view) views[count++] = view;
    }
    if (depth.view) views[count++] = depth.view;
    VkFramebufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    info.renderPass = objects.renderPass;
    info.attachmentCount = count;
    info.pAttachments = views.data();
    info.width = colors.extent.width;
    info.height = colors.extent.height;
    info.layers = 1;
    if (!objects.ownsPipeline) {
        std::array<VkImageView, 9> slots{};
        std::copy(colors.views.begin(), colors.views.end(), slots.begin());
        slots.back() = depth.view;
        objects.ownsFramebuffer = false;
        objects.framebuffer = objects.backend.getDxFramebuffer(info, slots);
        return objects.framebuffer ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_PIPELINE_CREATION;
    }
    return objects.backend.dispatch().vkCreateFramebuffer(objects.backend.device(), &info, nullptr,
        &objects.framebuffer) == VK_SUCCESS ? SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_PIPELINE_CREATION;
}

Svga3VlknStatus createPipeline(DrawObjects &objects, const DxShaderCode &vs, const DxShaderCode *ps, const DxShaderCode *gs,
                               const ColorAttachments &colors, VkPrimitiveTopology topology, bool restart, const InputState &input,
                               const DepthAttachment &depth, const OutputState &output)
{
    const auto &vk = objects.backend.dispatch();
    const auto device = objects.backend.device();
    auto module = [&](const DxShaderCode &shader, VkShaderModule &handle) {
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = shader.spirv.size() * sizeof(uint32_t);
        info.pCode = shader.spirv.data();
        objects.shaderBytes += info.codeSize;
        return vk.vkCreateShaderModule(device, &info, nullptr, &handle);
    };
    if (module(vs, objects.vertex) != VK_SUCCESS || (ps && module(*ps, objects.fragment) != VK_SUCCESS) ||
        (gs && module(*gs, objects.geometry) != VK_SUCCESS))
        return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;

    const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, ps ? ps->pushConstantBytes : 0};
    VkPipelineLayoutCreateInfo layout{};
    layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout.pushConstantRangeCount = push.size ? 1 : 0;
    layout.pPushConstantRanges = &push;
    layout.setLayoutCount = objects.descriptorLayout ? 1 : 0;
    layout.pSetLayouts = &objects.descriptorLayout;
    if (vk.vkCreatePipelineLayout(device, &layout, nullptr, &objects.layout) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_PIPELINE_CREATION;

    std::array<VkAttachmentDescription, 9> attachments{};
    std::array<VkAttachmentReference, 8> colorRefs{};
    uint32_t count = 0;
    const VkAttachmentDescription colorAttachment{
        0, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT,
        VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    for (uint32_t slot = 0; slot < colors.count; ++slot) {
        auto *surface = colors.surfaces[slot];
        if (!surface) {
            colorRefs[slot] = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
            continue;
        }
        colorRefs[slot] = {count, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        attachments[count] = colorAttachment;
        attachments[count].format = colors.formats[slot];
        ++count;
    }
    const VkAttachmentReference depthRef{count, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    if (depth.surface) {
        attachments[count] = colorAttachment;
        attachments[count].format = depth.surface->vkFormat();
        attachments[count].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachments[count].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[count].initialLayout = attachments[count].finalLayout = depthRef.layout;
        ++count;
    }
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = colors.count;
    subpass.pColorAttachments = colorRefs.data();
    subpass.pDepthStencilAttachment = depth.surface ? &depthRef : nullptr;
    VkRenderPassCreateInfo renderPass{};
    renderPass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPass.attachmentCount = count;
    renderPass.pAttachments = attachments.data();
    renderPass.subpassCount = 1;
    renderPass.pSubpasses = &subpass;
    if (vk.vkCreateRenderPass(device, &renderPass, nullptr, &objects.renderPass) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_PIPELINE_CREATION;

    std::array<VkPipelineShaderStageCreateInfo, 3> stages{};
    uint32_t stageCount = 0;
    stages[stageCount++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                            VK_SHADER_STAGE_VERTEX_BIT, objects.vertex, "main", nullptr};
    if (ps) stages[stageCount++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                    VK_SHADER_STAGE_FRAGMENT_BIT, objects.fragment, "main", nullptr};
    if (gs) stages[stageCount++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                    VK_SHADER_STAGE_GEOMETRY_BIT, objects.geometry, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vertex{};
    vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertex.vertexBindingDescriptionCount = uint32_t(input.bindings.size());
    vertex.pVertexBindingDescriptions = input.bindings.data();
    VkPipelineVertexInputDivisorStateCreateInfoEXT divisors{};
    if (!input.divisors.empty()) {
        divisors.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT;
        divisors.vertexBindingDivisorCount = uint32_t(input.divisors.size());
        divisors.pVertexBindingDivisors = input.divisors.data();
        vertex.pNext = &divisors;
    }
    vertex.vertexAttributeDescriptionCount = uint32_t(input.attributes.size());
    vertex.pVertexAttributeDescriptions = input.attributes.data();
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = topology;
    assembly.primitiveRestartEnable = restart;
    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multisample.pSampleMask = &output.samples;
    multisample.alphaToCoverageEnable = output.alphaToCoverage;
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = colors.count;
    blend.pAttachments = output.blends.data();
    const VkDynamicState dynamicStates[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    };
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = uint32_t(std::size(dynamicStates));
    dynamic.pDynamicStates = dynamicStates;
    VkGraphicsPipelineCreateInfo pipeline{};
    pipeline.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline.stageCount = stageCount;
    pipeline.pStages = stages.data();
    pipeline.pVertexInputState = &vertex;
    pipeline.pInputAssemblyState = &assembly;
    pipeline.pViewportState = &vp;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{};
    provoking.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT;
    provoking.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    auto raster = output.raster;
    if (output.provokingVertexLast) raster.pNext = &provoking;
    VkPipelineRasterizationLineStateCreateInfoEXT lines{};
    if (output.bresenhamLines) {
        lines.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT;
        lines.pNext = raster.pNext;
        lines.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT;
        raster.pNext = &lines;
    }
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &multisample;
    pipeline.pColorBlendState = &blend;
    pipeline.pDepthStencilState = depth.surface ? &depth.state : nullptr;
    pipeline.pDynamicState = &dynamic;
    pipeline.layout = objects.layout;
    pipeline.renderPass = objects.renderPass;
    if (auto *counters = objects.backend.performanceCounters()) ++counters->dxPipelineCreations;
    return vk.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &objects.pipeline) == VK_SUCCESS ?
        SVGA3_VLKN_SUCCESS : SVGA3_VLKN_ERROR_PIPELINE_CREATION;
}

}

size_t DxPipelineCache::Hash::operator()(const Key &key) const
{
    uint64_t hash = key.size();
    for (const auto word : key) hash = ((hash << 23 | hash >> 41) ^ word) * 0x9e3779b97f4a7c15u;
    return size_t(hash ^ hash >> 32);
}

DxPipelineCache::Entry *DxPipelineCache::find(const Key &key)
{
    // Consecutive draws often use the same pipeline.
    if (!m_entries.empty() && *m_entries.back().key == key) return &m_entries.back();
    const auto found = m_index.find(key);
    if (found == m_index.end()) return nullptr;
    m_entries.splice(m_entries.end(), m_entries, found->second);
    return &m_entries.back();
}

DxPipelineCache::Entry &DxPipelineCache::insert(VlknBackend &backend, const Key &key, Entry entry)
{
    while (!m_entries.empty() && (m_entries.size() >= maxPipelines ||
                                  m_shaderBytes + entry.shaderBytes > maxShaderBytes))
        erase(backend, m_entries.begin());
    std::list<Entry> node{entry};
    node.front().key = &m_index.emplace(key, node.begin()).first->first;
    m_entries.splice(m_entries.end(), node);
    m_shaderBytes += entry.shaderBytes;
    return m_entries.back();
}

void DxPipelineCache::release(VlknBackend &backend, const DxContext &context)
{
    for (auto entry = m_entries.begin(); entry != m_entries.end();)
        entry = entry->key->front() == reinterpret_cast<uintptr_t>(&context) ? erase(backend, entry) : std::next(entry);
}

void DxPipelineCache::releaseShader(VlknBackend &backend, const DxContext &context, uint64_t generation)
{
    if (!generation) return;  // the shader had no code
    for (auto next = std::next(m_entries.begin(), m_unreachable); next != m_entries.end();) {
        const auto entry = next++;
        const auto &key = *entry->key;
        if (key[0] != reinterpret_cast<uintptr_t>(&context) ||
            std::find(&key[1], &key[4], generation) == &key[4]) continue;
        entry->unreachable = true;
        m_entries.splice(m_entries.begin(), m_entries, entry);
        if (++m_unreachable > maxUnreachable) erase(backend, std::next(m_entries.begin(), maxUnreachable));
    }
}

std::list<DxPipelineCache::Entry>::iterator DxPipelineCache::erase(VlknBackend &backend,
                                                                   std::list<Entry>::iterator entry)
{
    backend.retireCachedPipeline(entry->pipeline, entry->layout, entry->renderPass, entry->serial, entry->pushLayout);
    m_shaderBytes -= entry->shaderBytes;
    m_unreachable -= entry->unreachable;
    m_index.erase(m_index.find(*entry->key));
    return m_entries.erase(entry);
}

DxComponentType svga3_dx_component_type(uint32_t format)
{
    return vertexFormat(format).type;
}

bool svga3_dx_supports_vertex_format(VlknBackend &backend, uint32_t format)
{
    const auto mapped = vertexFormat(format).format;
    if (mapped == VK_FORMAT_UNDEFINED) return false;
    VkFormatProperties properties{};
    backend.dispatch().vkGetPhysicalDeviceFormatProperties(backend.physicalDevice(), mapped, &properties);
    return (properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
}

void svga3_dx_release_draw_resources(::Svga3VlknDevice *dev, DxContext &context)
{
    if (dev->backend) {
        dev->dxPipelines.release(*dev->backend, context);
    }
    svga3_dx_release_samplers(dev, context);
}

Svga3VlknStatus svga3_dx_draw(::Svga3VlknDevice *dev, DxContext &context,
                             const DxDraw &draw)
{
    if (!draw.count || !draw.instances || !svga3_dx_should_render(context))
        return SVGA3_VLKN_SUCCESS;
    if (uint64_t(draw.first) + draw.count > UINT32_MAX ||
        uint64_t(draw.firstInstance) + draw.instances > UINT32_MAX ||
        uint64_t(draw.count) * draw.instances > (1u << 20))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const auto streamOutput = context.streamOutputs.find(context.streamOutput);
    const bool rasterize = streamOutput == context.streamOutputs.end() || streamOutput->second.rasterize;
    const auto *vs = activeShader(context, 0);
    const auto *ps = rasterize ? activeShader(context, 1) : nullptr;
    const auto *gs = activeShader(context, 2);
    if ((context.activeShaders[2] != SVGA3D_INVALID_ID && !gs) || !vs ||
        (rasterize && context.activeShaders[1] != SVGA3D_INVALID_ID && !ps))
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    const uint32_t unlinkedPixelInputs = ps ? ps->inputMask & ~(gs ? gs->outputMask : vs->outputMask) : 0;
    const uint32_t unlinkedGeometryInputs = gs ? gs->inputMask & ~vs->outputMask : 0;
    // The validated shaders do not write a viewport array index.
    // Mesa can still populate every slot, with rasterization using slot zero.
    if (rasterize && !context.viewportCount) return SVGA3_VLKN_SUCCESS;
    ColorAttachments colors;
    Svga3VlknStatus status = SVGA3_VLKN_SUCCESS;
    if (rasterize) {
        status = colorInput(dev, context, colors);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    } else {
        colors.extent = {1, 1};
    }

    VkPrimitiveTopology topology;
    uint32_t inputVertices;
    switch (context.topology) {
    case SVGA3D_PRIMITIVE_POINTLIST: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; inputVertices = 1; break;
    case SVGA3D_PRIMITIVE_LINELIST: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; inputVertices = 2; break;
    case SVGA3D_PRIMITIVE_LINESTRIP: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; inputVertices = 2; break;
    case SVGA3D_PRIMITIVE_TRIANGLELIST: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; inputVertices = 3; break;
    case SVGA3D_PRIMITIVE_TRIANGLESTRIP: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; inputVertices = 3; break;
    case SVGA3D_PRIMITIVE_TRIANGLEFAN: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; inputVertices = 3; break;
    case SVGA3D_PRIMITIVE_LINELIST_ADJ: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; inputVertices = 4; break;
    case SVGA3D_PRIMITIVE_LINESTRIP_ADJ: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY; inputVertices = 4; break;
    case SVGA3D_PRIMITIVE_TRIANGLELIST_ADJ: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; inputVertices = 6; break;
    case SVGA3D_PRIMITIVE_TRIANGLESTRIP_ADJ: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; inputVertices = 6; break;
    default: return unsupportedDraw("primitive topology");
    }

    if (!gs && inputVertices > 3) return unsupportedDraw("adjacency without a geometry shader");
    if (gs) {
        const auto &shader = context.shaders.at(context.activeShaders[2]);
        if (shader.geometry.inputVertices != inputVertices ||
            (gs->inputMask && 4u * (32u - __builtin_clz(gs->inputMask)) >
                dev->backend->properties().limits.maxGeometryInputComponents))
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }

    const bool restart = draw.indexed &&
        (topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ||
         topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN ||
         topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY ||
         topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY);
    IndexState index;
    uint32_t lastVertex = draw.first + draw.count - 1;
    if (draw.indexed) {
        dev->contextMgr->endAllRenderPasses();
        const auto status = indexInput(dev, context, draw, restart, index);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        lastVertex = index.lastVertex;
    }
    InputState input;
    status = vertexInput(dev, context, *vs, lastVertex, draw, input);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    auto &backend = *dev->backend;
    const auto &limits = backend.properties().limits;
    VkViewport viewport{0, 0, 1, 1, 0, 1};
    auto &extent = colors.extent;
    DepthAttachment depth;
    OutputState output;
    output.raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    output.raster.rasterizerDiscardEnable = VK_TRUE;
    output.raster.lineWidth = 1.0f;
    if (rasterize) {
        const auto &vp = context.viewports[0];
        if (!vp.width || !vp.height) return SVGA3_VLKN_SUCCESS;
        if (vp.width > limits.maxViewportDimensions[0] || vp.height > limits.maxViewportDimensions[1] ||
            vp.x < limits.viewportBoundsRange[0] || vp.y < limits.viewportBoundsRange[0] ||
            double(vp.x) + vp.width > limits.viewportBoundsRange[1] ||
            double(vp.y) + vp.height > limits.viewportBoundsRange[1] ||
            (ps && ps->pushConstantBytes > std::min(128u, limits.maxPushConstantsSize)))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        viewport = {vp.x, vp.y + vp.height, vp.width, -vp.height, vp.minDepth, vp.maxDepth};

        status = depthInput(dev, context, extent, depth);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        if (!extent.width) return unsupportedDraw("framebuffer without attachments");
        output.raster.rasterizerDiscardEnable = VK_FALSE;
        status = outputState(backend, context, output);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    const bool rasterizesLines = gs
        ? context.shaders.at(context.activeShaders[2]).geometry.verticesPerPrimitive == 2
        : topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    output.bresenhamLines = rasterize && backend.bresenhamLines() &&
        (rasterizesLines || output.raster.polygonMode == VK_POLYGON_MODE_LINE) &&
        output.raster.lineWidth == 1.0f && !output.alphaToCoverage;
    bool dualSource = false;
    for (uint32_t i = 0; i < colors.count; ++i) {
        auto &blend = output.blends[i];
        if (!ps || !(ps->outputMask & (1u << i))) {
            blend.colorWriteMask = 0;
            blend.blendEnable = VK_FALSE;
        }
        if (colors.integerMask & (1u << i)) blend.blendEnable = VK_FALSE;
        if (colors.alphaMask & (1u << i)) {
            blend.colorWriteMask = (blend.colorWriteMask & VK_COLOR_COMPONENT_A_BIT) ? VK_COLOR_COMPONENT_R_BIT : 0;
            blend.srcColorBlendFactor = alphaBlendFactorForRed(blend.srcAlphaBlendFactor);
            blend.dstColorBlendFactor = alphaBlendFactorForRed(blend.dstAlphaBlendFactor);
            blend.colorBlendOp = blend.alphaBlendOp;
        }
        if (colors.opaqueMask & (1u << i)) {
            blend.srcColorBlendFactor = opaqueDestinationBlendFactor(blend.srcColorBlendFactor);
            blend.dstColorBlendFactor = opaqueDestinationBlendFactor(blend.dstColorBlendFactor);
        }
        if (i && !backend.features().independentBlend && memcmp(&blend, &output.blends[0], sizeof(blend)))
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        auto *target = colors.surfaces[i];
        if (!target || !blend.blendEnable) continue;
        for (auto factor : {blend.srcColorBlendFactor, blend.dstColorBlendFactor,
                            blend.srcAlphaBlendFactor, blend.dstAlphaBlendFactor}) {
            if (factor >= VK_BLEND_FACTOR_SRC1_COLOR && factor <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA)
                dualSource = true;
        }
        if (dualSource && (!backend.features().dualSrcBlend || colors.count != 1 ||
                           colors.alphaMask || !ps || !(ps->outputMask & 2u)))
            return unsupportedDraw("dual-source blending");
        VkFormatProperties properties{};
        backend.dispatch().vkGetPhysicalDeviceFormatProperties(backend.physicalDevice(), colors.formats[i], &properties);
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
            return unsupportedFormat("blend target", target->svgaFormat());
    }
    VkRect2D scissor{{0, 0}, extent};
    if (rasterize && output.useScissor && context.scissorCount) {
        const auto &rect = context.scissors[0];
        const int32_t l = std::clamp(rect.left, 0, int32_t(extent.width));
        const int32_t t = std::clamp(rect.top, 0, int32_t(extent.height));
        const int32_t r = std::clamp(rect.right, l, int32_t(extent.width));
        const int32_t b = std::clamp(rect.bottom, t, int32_t(extent.height));
        scissor = {{l, t}, {uint32_t(r - l), uint32_t(b - t)}};
    }

    DescriptorState descriptors;
    status = appendDescriptors(dev, context, *vs, 0, colors, depth.surface, descriptors);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    if (ps) {
        status = appendDescriptors(dev, context, *ps, 1, colors, depth.surface, descriptors);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    if (gs) {
        status = appendDescriptors(dev, context, *gs, 2, colors, depth.surface, descriptors);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    DxShaderCode captureShader;
    CaptureState capture;
    status = prepareCapture(dev, context, draw, input, index, descriptors,
                            unlinkedGeometryInputs, captureShader, capture);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    DrawObjects objects{backend};
    // Stream-output variants depend on the bound declarations and use the
    // uncached path. The ordinary pipeline key excludes Vulkan dynamic state.
    const bool feedback = capture.query || capture.primitivesWritten;
    const bool cacheable = !feedback;
    const auto key = cacheable ? pipelineKey(context, ps != nullptr, gs != nullptr, colors, topology,
                                       restart, input, depth, output) : DxPipelineCache::Key{};
    auto *cached = cacheable ? dev->dxPipelines.find(key) : nullptr;
    if (cached) {
        objects.pipeline = cached->pipeline;
        objects.layout = cached->layout;
        objects.renderPass = cached->renderPass;
        objects.ownsPipeline = false;
    }
    status = createDescriptors(objects, context, descriptors);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    if (objects.ownsPipeline) {
        DxShaderCode typedVertex;
        const auto *vertex = feedback && !gs ? &captureShader : vs;
        const auto *geometry = feedback && gs ? &captureShader : gs;
        if (vertex == vs && input.hasTypeOverrides) {
            const auto &source = context.shaders.at(context.activeShaders[0]).words;
            DxShaderVariant variant;
            variant.vertexTypes = &input.types;
            status = compileDxShader(source.data(), source.size(), 1, typedVertex, variant);
            if (status != SVGA3_VLKN_SUCCESS) return status;
            vertex = &typedVertex;
        }
        DxShaderCode linkedGeometry;
        if (gs && geometry == gs && unlinkedGeometryInputs) {
            const auto &source = context.shaders.at(context.activeShaders[2]).words;
            DxShaderVariant variant;
            variant.unlinkedInputs = unlinkedGeometryInputs;
            status = compileDxShader(source.data(), source.size(), 3, linkedGeometry, variant);
            if (status != SVGA3_VLKN_SUCCESS) return status;
            geometry = &linkedGeometry;
        }
        DxShaderCode linkedPixel;
        const auto *pixel = ps;
        bool typedPixel = false;
        for (uint32_t i = 0; ps && i < colors.count; ++i)
            typedPixel |= ((colors.mask & ps->outputMask) & (1u << i)) && ps->outputTypes[i] != colors.types[i];
        const uint32_t unboundOutputs = ps ? ps->outputMask & ~(colors.mask | (dualSource ? 2u : 0u)) : 0;
        if (ps && (dualSource || typedPixel || unboundOutputs || (colors.alphaMask & ps->outputMask) || unlinkedPixelInputs)) {
            const auto &source = context.shaders.at(context.activeShaders[1]).words;
            DxShaderVariant variant;
            variant.alphaAsRed = colors.alphaMask;
            variant.dualSourceBlend = dualSource;
            variant.unboundPixelOutputs = unboundOutputs;
            if (typedPixel) variant.pixelTypes = &colors.types;
            variant.unlinkedInputs = unlinkedPixelInputs;
            status = compileDxShader(source.data(), source.size(), 2, linkedPixel, variant);
            if (status != SVGA3_VLKN_SUCCESS) return status;
            pixel = &linkedPixel;
        }
        status = createPipeline(objects, *vertex, pixel, geometry, colors, topology, restart, input, depth, output);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    status = createFramebuffer(objects, colors, depth);
    if (status != SVGA3_VLKN_SUCCESS) return status;

    dev->contextMgr->endAllRenderPasses();
    DxDrawQueries queries;
    status = svga3_dx_prepare_query_draw(dev, context, queries);
    if (status != SVGA3_VLKN_SUCCESS) return status;
    const auto &vk = backend.dispatch();
    if (capture.query && !context.streamOutputPool) {
        VkQueryPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT;
        info.queryCount = 1;
        if (vk.vkCreateQueryPool(backend.device(), &info, nullptr, &context.streamOutputPool) != VK_SUCCESS)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    status = backend.prepareDxDraw();
    if (status != SVGA3_VLKN_SUCCESS) return status;
    const VkCommandBuffer cb = backend.getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (cacheable) {
        if (!cached) {
            const auto pushLayout = descriptors.push ? objects.descriptorLayout : VK_NULL_HANDLE;
            cached = &dev->dxPipelines.insert(backend, key,
                {nullptr, objects.pipeline, objects.layout, objects.renderPass, pushLayout, objects.shaderBytes});
            if (pushLayout) objects.descriptorLayout = VK_NULL_HANDLE;
            objects.ownsPipeline = false;
        }
        cached->serial = backend.recordingSerial();
    }
    // Transient objects and cached pipelines are retired against submission serials.
    const auto pushLayout = descriptors.push ? std::exchange(objects.descriptorLayout, VK_NULL_HANDLE) :
                                               VK_NULL_HANDLE;
    backend.retireDrawPipeline(objects.ownsPipeline ? objects.pipeline : VK_NULL_HANDLE,
                               objects.ownsPipeline ? objects.layout : VK_NULL_HANDLE,
                               objects.ownsPipeline ? objects.renderPass : VK_NULL_HANDLE,
                               objects.ownsFramebuffer ? objects.framebuffer : VK_NULL_HANDLE,
                               objects.descriptors, pushLayout);
    for (auto *sampler : descriptors.samplers) {
        if (sampler) sampler->serial = backend.recordingSerial();
    }
    const VkDescriptorSet set = std::exchange(objects.descriptors, VK_NULL_HANDLE);
    const VkPipeline pipeline = std::exchange(objects.pipeline, VK_NULL_HANDLE);
    const VkPipelineLayout layout = std::exchange(objects.layout, VK_NULL_HANDLE);
    VkRenderPassBeginInfo begin{};
    begin.renderPass = std::exchange(objects.renderPass, VK_NULL_HANDLE);
    begin.framebuffer = std::exchange(objects.framebuffer, VK_NULL_HANDLE);
    for (auto *surface : colors.surfaces) {
        if (!surface) continue;
        const PixelBounds unpresented = surface->unpresented();
        prepareAttachment(backend, cb, *surface, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        /* A draw never writes outside its scissor. */
        surface->markWritten(unpresented, PixelBounds::rect(uint32_t(scissor.offset.x), uint32_t(scissor.offset.y),
                                                            scissor.extent.width, scissor.extent.height));
    }
    if (depth.surface) prepareAttachment(backend, cb, *depth.surface, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    for (auto [image, stage] : descriptors.imageSurfaces) {
        // Surface uploads make the sampled layout visible to the fragment stage.
        if (stage != VK_SHADER_STAGE_FRAGMENT_BIT || image->currentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            image->transitionLayout(cb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (!descriptors.barriers.empty()) {
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                (gs ? VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT : 0), 0,
            0, nullptr, uint32_t(descriptors.barriers.size()), descriptors.barriers.data(), 0, nullptr);
        for (size_t i = 0; i < descriptors.bufferSurfaces.size(); ++i) {
            const auto &range = descriptors.barriers[i];
            descriptors.bufferSurfaces[i]->markBoundRangeForDraw(backend.recordingSerial(), range.offset, range.size);
        }
    }
    if (feedback) {
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
        backend.bindTransformFeedbackBuffers(cb, 0, capture.count, capture.buffers.data(),
                                              capture.offsets.data(), capture.sizes.data());
    }
    if (capture.query) vk.vkCmdResetQueryPool(cb, context.streamOutputPool, 0, 1);
    for (size_t i = 0; i < queries.pools.size(); ++i) {
        if (queries.pools[i]) vk.vkCmdResetQueryPool(cb, queries.pools[i], queries.slots[i], 1);
    }
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderArea = {{0, 0}, extent};
    backend.cmdBeginRenderPass(cb, &begin, VK_SUBPASS_CONTENTS_INLINE);
    for (size_t i = 0; i < queries.pools.size(); ++i) {
        const auto flags = i == 0 && backend.features().occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
        if (queries.pools[i]) vk.vkCmdBeginQuery(cb, queries.pools[i], queries.slots[i], flags);
    }
    backend.bindGraphicsPipeline(cb, pipeline, rasterize);
    GraphicsDrawState state{};
    state.viewport = viewport;
    state.scissor = scissor;
    state.blendConstants = context.blendFactor;
    state.constantBias = output.raster.depthBiasConstantFactor;
    state.slopeBias = output.raster.depthBiasSlopeFactor;
    state.biasClamp = output.raster.depthBiasClamp;
    state.stencil[0] = {depth.state.front.reference, depth.state.back.reference};
    state.stencil[1] = {depth.state.front.compareMask, depth.state.back.compareMask};
    state.stencil[2] = {depth.state.front.writeMask, depth.state.back.writeMask};
    if (rasterize) backend.setGraphicsDrawState(cb, state);
    if (descriptors.push) {
        backend.pushGraphicsDescriptors(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                                        uint32_t(descriptors.writes.size()), descriptors.writes.data());
    } else if (set) {
        vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
    }
    for (const auto &binding : input.bindings) {
        auto *buffer = input.surfaces[binding.binding];
        const VkBuffer handle = buffer->buffer();
        const VkDeviceSize offset = context.vertexBuffers[binding.binding].offset;
        vk.vkCmdBindVertexBuffers(cb, binding.binding, 1, &handle, &offset);
        buffer->markBoundRangeForDraw(backend.recordingSerial(), offset, input.bytesRead[binding.binding]);
    }
    if (ps && ps->pushConstantBytes) {
        std::array<uint32_t, 32> zeros{};
        vk.vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                              ps->pushConstantBytes, zeros.data());
    }
    if (capture.query) vk.vkCmdBeginQuery(cb, context.streamOutputPool, 0, 0);
    if (feedback) backend.beginTransformFeedback(cb, 0, 0, nullptr, nullptr);
    if (draw.indexed) {
        vk.vkCmdBindIndexBuffer(cb, index.surface->buffer(), context.indexBuffer.offset, index.type);
        index.surface->markBoundRangeForDraw(backend.recordingSerial(), index.offset, index.bytes);
        vk.vkCmdDrawIndexed(cb, draw.count, draw.instances, draw.first, draw.baseVertex, draw.firstInstance);
    } else {
        vk.vkCmdDraw(cb, draw.count, draw.instances, draw.first, draw.firstInstance);
    }
    if (feedback) backend.endTransformFeedback(cb, 0, 0, nullptr, nullptr);
    if (capture.query) vk.vkCmdEndQuery(cb, context.streamOutputPool, 0);
    for (size_t i = 0; i < queries.pools.size(); ++i) {
        if (queries.pools[i]) vk.vkCmdEndQuery(cb, queries.pools[i], queries.slots[i]);
    }
    svga3_dx_finish_query_draw(dev, context, queries);
    backend.cmdEndRenderPass(cb);
    const auto serial = backend.recordingSerial();
    if (feedback) {
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    }
    if (capture.query) {
        // Variable geometry output must be known before the next append or DrawAuto.
        status = backend.flushCommandBuffer();
        if (status != SVGA3_VLKN_SUCCESS) return status;
        uint64_t results[2]{};
        if (vk.vkGetQueryPoolResults(backend.device(), context.streamOutputPool, 0, 1,
                sizeof(results), results, sizeof(results), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return SVGA3_VLKN_ERROR_DEVICE_LOST;
        capture.primitivesWritten = std::min(capture.primitivesWritten, results[0]);
        capture.primitivesNeeded = results[1];
        const auto &strides = context.streamOutputs.at(context.streamOutput).strides;
        for (uint32_t i = 0; i < capture.count; ++i) {
            capture.bytesWritten[i] = uint32_t(capture.primitivesWritten *
                                               capture.verticesPerPrimitive * strides[i]);
        }
    }
    if (capture.count)
        svga3_dx_accumulate_stream_output(context, capture.primitivesWritten, capture.primitivesNeeded);
    if (capture.primitivesWritten) {
        for (uint32_t i = 0; i < capture.count; ++i) {
            auto &target = context.streamTargets[i];
            target.offset += capture.bytesWritten[i];
            target.size -= capture.bytesWritten[i];
            target.stride = context.streamOutputs.at(context.streamOutput).strides[i];
            capture.surfaces[i]->markStreamOutputWrite(serial,
                                                     {target.start, target.offset, target.stride});
        }
    }
    return SVGA3_VLKN_SUCCESS;
}
}
