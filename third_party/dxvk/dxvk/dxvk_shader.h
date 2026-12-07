// Standalone compiler adapter. The metadata layout follows DXVK v2.5.3.
#pragma once

#include <optional>
#include <vulkan/vulkan.h>

#include "../spirv/spirv_code_buffer.h"
#include "../util/rc/util_rc.h"

namespace dxvk {
struct DxvkBindingInfo {
    VkDescriptorType descriptorType;
    uint32_t resourceBinding;
    VkImageViewType viewType;
    VkShaderStageFlagBits stage;
    VkAccessFlags access;
    VkBool32 uboSet;
};

struct DxvkShaderCreateInfo {
    VkShaderStageFlagBits stage;
    uint32_t bindingCount = 0;
    const DxvkBindingInfo *bindings = nullptr;
    uint32_t inputMask = 0, outputMask = 0, flatShadingInputs = 0;
    VkShaderStageFlags pushConstStages = 0;
    uint32_t pushConstSize = 0, uniformSize = 0;
    const char *uniformData = nullptr;
    int32_t xfbRasterizedStream = 0;
    uint32_t patchVertexCount = 0, xfbStrides[4]{};
    VkPrimitiveTopology outputTopology = VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
};

class DxvkShader : public RcObject {
public:
    DxvkShader(const DxvkShaderCreateInfo &metadata, SpirvCodeBuffer code)
        : info(metadata), spirv(std::move(code))
    {
        if (info.bindingCount) bindings.assign(info.bindings, info.bindings + info.bindingCount);
        if (info.uniformSize) uniforms.assign(info.uniformData, info.uniformData + info.uniformSize);
        info.bindings = bindings.data();
        info.uniformData = uniforms.data();
    }

    DxvkShaderCreateInfo info;
    SpirvCodeBuffer spirv;
    std::vector<DxvkBindingInfo> bindings;
    std::vector<char> uniforms;
};
}
