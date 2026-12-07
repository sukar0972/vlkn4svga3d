#ifndef SVGA3_DX_SHADER_H
#define SVGA3_DX_SHADER_H

#include "svga3_vlkn.h"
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

struct DxShaderCode {
    VkShaderStageFlagBits stage{};
    uint32_t inputMask = 0;
    uint32_t outputMask = 0;
    uint32_t pushConstantBytes = 0;
    std::vector<uint32_t> spirv;
    std::vector<DxShaderBinding> bindings;
    std::vector<char> uniforms;
};

// The SVGA shader body is tokenized DXBC, followed by optional signatures.
Svga3VlknStatus compileDxShader(const uint32_t *words, size_t count, uint32_t type, DxShaderCode &out);

}
#endif
