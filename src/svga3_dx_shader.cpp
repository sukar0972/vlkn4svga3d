#include "svga3_dx_shader.h"
#include "../third_party/dxvk/dxbc/dxbc_module.h"
#include "../third_party/dxvk/dxbc/dxbc_util.h"

#include <algorithm>
#include <array>
#include <new>
#include <stdexcept>

namespace svga3_vlkn {
namespace {

constexpr uint32_t signatureVersion = 0x08a92d12;
constexpr size_t signatureEntryWords = 5;
constexpr size_t maxShaderWords = 256 * 1024;

constexpr uint32_t fourcc(char a, char b, char c, char d)
{
    return uint32_t(a) | uint32_t(b) << 8 | uint32_t(c) << 16 | uint32_t(d) << 24;
}

void appendChunk(std::vector<uint32_t> &container, size_t index, uint32_t tag,
                 const uint32_t *words, size_t count)
{
    container[8 + index] = uint32_t(container.size() * 4);
    container.push_back(tag);
    container.push_back(uint32_t(count * 4));
    container.insert(container.end(), words, words + count);
}

bool appendSignature(std::vector<uint32_t> &container, size_t index, uint32_t tag,
                     const uint32_t *entries, size_t count)
{
    // ISGN/OSGN/PCSG encode six words per entry and a relative string offset.
    // SVGA links stages by register, so a single name plus register index suffices.
    const uint32_t nameOffset = uint32_t((2 + count * 6) * 4);
    std::vector<uint32_t> signature{uint32_t(count), 8};
    for (size_t i = 0; i < count; ++i, entries += signatureEntryWords) {
        const auto reg = entries[0];
        const auto systemValue = entries[1];
        const auto mask = entries[2];
        const auto component = entries[3];
        if (reg >= 32 || systemValue >= 23 || !mask || mask > 15 || component > 3)
            return false;
        signature.insert(signature.end(), {nameOffset, reg, systemValue, component, reg, mask | mask << 8});
    }
    signature.push_back(fourcc('R', 'E', 'G', '\0'));
    appendChunk(container, index, tag, signature.data(), signature.size());
    return true;
}

}

Svga3VlknStatus compileDxShader(const uint32_t *words, size_t count, uint32_t type, DxShaderCode &out,
                                 const DxShaderVariant &variant)
{
    if (!words || count < 2 || count > maxShaderWords || words[1] < 2 || words[1] > count)
        return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;

    // SVGA numbers VS before PS, while the shader token numbers PS before VS.
    constexpr std::array<uint16_t, 6> types{1, 0, 2, 3, 4, 5};
    if (!type || type > types.size() || words[0] >> 16 != types[type - 1])
        return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
    const uint32_t major = (words[0] >> 4) & 15;
    if (major < 4 || major > 5) return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;

    const size_t codeWords = words[1];
    std::array<uint32_t, 3> counts{};
    const uint32_t *entries = words + codeWords;
    if (count != codeWords) {
        if (count - codeWords < 4 || entries[0] != signatureVersion)
            return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;
        for (size_t i = 0; i < counts.size(); ++i) {
            counts[i] = entries[i + 1];
            if (counts[i] > 128) return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;
        }
        const size_t total = counts[0] + counts[1] + counts[2];
        if (count - codeWords != 4 + total * signatureEntryWords)
            return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;
        entries += 4;
    }

    try {
        std::vector<uint32_t> container(12);
        container[0] = fourcc('D', 'X', 'B', 'C');
        container[5] = 1;
        container[7] = 4;
        appendChunk(container, 0, fourcc('S', 'H', 'E', 'X'), words, codeWords);
        constexpr std::array tags{fourcc('I', 'S', 'G', 'N'), fourcc('O', 'S', 'G', 'N'),
                                  fourcc('P', 'C', 'S', 'G')};
        for (size_t i = 0; i < counts.size(); ++i) {
            if (!appendSignature(container, i + 1, tags[i], entries, counts[i]))
                return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;
            entries += counts[i] * signatureEntryWords;
        }
        container[6] = uint32_t(container.size() * 4);

        dxvk::DxbcReader reader(reinterpret_cast<const char *>(container.data()), container.size() * 4);
        const dxvk::DxbcModule module(reader);
        dxvk::DxbcModuleInfo info{};
        // Share an iteration limit across nested loops in each invocation.
        info.options.loopBudget = 4096;
        info.options.alphaAsRed = variant.alphaAsRed;
        info.options.dualSourceBlend = variant.dualSourceBlend;
        info.options.unboundPixelOutputs = variant.unboundPixelOutputs;
        info.options.unlinkedInputs = variant.unlinkedInputs;
        if (variant.vertexTypes) {
            for (size_t i = 0; i < variant.vertexTypes->size(); ++i)
                info.options.vertexInputComponents[i] = uint8_t((*variant.vertexTypes)[i]);
        }
        if (variant.pixelTypes) {
            for (size_t i = 0; i < variant.pixelTypes->size(); ++i)
                info.options.pixelOutputComponents[i] = uint8_t((*variant.pixelTypes)[i]);
        }
        const auto *streamOutput = variant.streamOutput;
        dxvk::DxbcXfbInfo feedback{};
        if (streamOutput) {
            const auto outputs = module.osgn();
            if ((type != 1 && type != 3) || !outputs || streamOutput->entries.size() > std::size(feedback.entries))
                return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
            feedback.rasterizedStream = streamOutput->rasterize ? 0 : -1;
            feedback.singleStream = true;
            std::copy(streamOutput->strides.begin(), streamOutput->strides.end(), feedback.strides);
            for (const auto &entry : streamOutput->entries) {
                const auto *signature = outputs->find("REG", entry.reg, 0);
                if (!signature || entry.component + entry.count > signature->componentMask.popCount())
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                feedback.entries[feedback.entryCount++] = {
                    "REG", entry.reg, entry.component, entry.count, 0, entry.buffer, entry.offset,
                };
            }
            info.xfb = &feedback;
        }
        const auto compiled = module.compile(info, "SVGA DX shader");
        DxShaderCode result;
        result.stage = compiled->info.stage;
        result.inputMask = compiled->info.inputMask;
        result.outputMask = compiled->info.outputMask;
        // Clip distances are built-ins, not generic inputs to the next stage.
        for (const auto &entry : *module.osgn()) {
            if (entry.systemValue == dxvk::DxbcSystemValue::ClipDistance)
                result.outputMask &= ~(1u << entry.registerId);
        }
        result.inputTypes.fill(DxComponentType::Float);
        if (type == 1) {
            const auto signature = module.isgn();
            for (const auto &entry : *signature) {
                if (entry.systemValue == dxvk::DxbcSystemValue::None) {
                    if (entry.componentType == dxvk::DxbcScalarType::Uint32)
                        result.inputTypes.at(entry.registerId) = DxComponentType::Uint;
                    else if (entry.componentType == dxvk::DxbcScalarType::Sint32)
                        result.inputTypes.at(entry.registerId) = DxComponentType::Sint;
                }
            }
        }
        uint16_t usedSamplers = 0;
        dxvk::DxbcCodeSlice instructions(words + 2, words + codeWords);
        dxvk::DxbcDecodeContext decoder;
        while (!instructions.atEnd()) {
            decoder.decodeInstruction(instructions);
            const auto &instruction = decoder.getInstruction();
            using Opcode = dxvk::DxbcOpcode;
            if (instruction.op == Opcode::DclResource) {
                const auto components = instruction.imm[0].u32;
                result.resourceTypes.at(instruction.dst[0].idx[0].offset) =
                    components == 0x4444 ? DxComponentType::Uint :
                    components == 0x3333 ? DxComponentType::Sint : DxComponentType::Float;
            } else if (instruction.op >= Opcode::Sample && instruction.op <= Opcode::SampleB) {
                const auto resource = instruction.src[1].idx[0].offset;
                const auto sampler = instruction.src[2].idx[0].offset;
                if (sampler >= 16) return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                const uint16_t bit = uint16_t(1u << sampler);
                result.resourceSamplers.at(resource) |= bit;
                usedSamplers |= bit;
                if (instruction.op == Opcode::SampleC || instruction.op == Opcode::SampleClz) {
                    result.comparisonResources.at(resource) = true;
                    result.comparisonSamplers |= bit;
                }
            }
        }
        result.outputTypes.fill(DxComponentType::Float);
        if (type == 2) {
            const auto signature = module.osgn();
            for (const auto &entry : *signature) {
                if (entry.registerId >= result.outputTypes.size()) continue;
                if (entry.componentType == dxvk::DxbcScalarType::Uint32)
                    result.outputTypes[entry.registerId] = DxComponentType::Uint;
                else if (entry.componentType == dxvk::DxbcScalarType::Sint32)
                    result.outputTypes[entry.registerId] = DxComponentType::Sint;
            }
        }
        result.pushConstantBytes = compiled->info.pushConstSize;
        result.spirv.assign(compiled->spirv.data(), compiled->spirv.data() + compiled->spirv.dwords());
        result.uniforms = compiled->uniforms;
        for (const auto &binding : compiled->bindings) {
            const uint32_t stageOffset = dxvk::computeStageBindingOffset(module.programInfo()->type());
            uint32_t offset = stageOffset;
            if (binding.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) offset += dxvk::DxbcSamplerBindingIndex;
            if (binding.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) offset += dxvk::DxbcResourceBindingIndex;
            const uint32_t slot = binding.resourceBinding - offset;
            if (binding.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER &&
                (slot >= 16 || !(usedSamplers & (1u << slot)))) continue;
            result.bindings.push_back({binding.descriptorType, binding.resourceBinding,
                                       slot, binding.viewType,
                                       binding.access, binding.uboSet != 0});
        }
        out = std::move(result);
        return SVGA3_VLKN_SUCCESS;
    } catch (const std::bad_alloc &) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    } catch (const dxvk::DxvkError &) {
        return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;
    } catch (const std::out_of_range &) {
        return SVGA3_VLKN_ERROR_SHADER_TRANSLATION;
    }
}
}
