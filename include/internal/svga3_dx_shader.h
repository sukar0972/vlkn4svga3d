#ifndef SVGA3_DX_SHADER_H
#define SVGA3_DX_SHADER_H

#include "svga3_vlkn.h"
#include <array>
#include <vector>
#include <vulkan/vulkan.h>

namespace svga3_vlkn {

struct DxShaderBinding {
    VkDescriptorType type;
    uint32_t binding, guestSlot;
    VkImageViewType viewType;
    VkAccessFlags access;
    bool uniformSet;
};

struct DxStreamOutputEntry {
    uint32_t buffer, reg, component, count, offset;
};

struct DxStreamOutput {
    std::array<uint32_t, 4> strides{};
    uint32_t mobEntryCount = 0;
    bool rasterize = true;
    std::vector<DxStreamOutputEntry> entries;
};

enum class DxComponentType : uint8_t { Uint = 1, Sint, Float };

struct DxShaderCode {
    VkShaderStageFlagBits stage{};
    uint32_t inputMask = 0;
    uint32_t outputMask = 0;
    std::array<DxComponentType, 32> inputTypes{};
    std::array<DxComponentType, 8> outputTypes{};
    std::array<DxComponentType, 128> resourceTypes{};
    std::array<bool, 128> comparisonResources{};
    std::array<uint16_t, 128> resourceSamplers{};
    uint16_t comparisonSamplers = 0;
    uint32_t pushConstantBytes = 0;
    std::vector<uint32_t> spirv;
    std::vector<DxShaderBinding> bindings;
    std::vector<char> uniforms;
};

struct DxShaderVariant {
    const DxStreamOutput *streamOutput = nullptr;
    uint32_t alphaAsRed = 0;
    bool dualSourceBlend = false;
    uint32_t unboundPixelOutputs = 0;
    uint32_t unlinkedInputs = 0;
    const std::array<DxComponentType, 32> *vertexTypes = nullptr;
    const std::array<DxComponentType, 8> *pixelTypes = nullptr;
};

// The SVGA shader body is tokenized DXBC, followed by optional signatures.
Svga3VlknStatus compileDxShader(const uint32_t *words, size_t count, uint32_t type, DxShaderCode &out,
                                 const DxShaderVariant &variant = {});

}
#endif
