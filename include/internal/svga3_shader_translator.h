/*
 * SVGA3=VLKN - D3D9 / SVGA3D Guest Shader Bytecode to SPIR-V Translator
 */

#ifndef ___SVGA3_SHADER_TRANSLATOR_H___
#define ___SVGA3_SHADER_TRANSLATOR_H___

#include "svga3_vlkn.h"
#include <cstdint>
#include <vector>
#include <string>

namespace svga3_vlkn {
constexpr uint32_t kShaderIntOffset=256;
constexpr uint32_t kShaderBoolOffset=272;
/* Vertex bank only: (POINTSIZE, POINTSIZEMIN, POINTSIZEMAX, 0) render states. */
constexpr uint32_t kShaderPointOffset=288;
constexpr uint32_t kShaderConstantVectors=289;
constexpr size_t kShaderConstantBytes=kShaderConstantVectors*16;

/*
 * Translates guest D3D9/SVGA3D shader bytecode to standard Vulkan GLSL450 SPIR-V binary.
 *
 * If the bytecode contains unsupported opcodes or is malformed, returns an error status
 * (e.g. SVGA3_VLKN_ERROR_NOT_SUPPORTED or SVGA3_VLKN_ERROR_INVALID_PARAM) and details in outError.
 * NEVER silently substitutes default dummy shaders.
 */
Svga3VlknStatus svga3_translate_shader_d3d9(SVGA3dShaderType type,
                                            const uint32_t *tokens,
                                            uint32_t numTokens,
                                            std::vector<uint32_t> &outSpirv,
                                            std::string &outError,
                                            uint32_t *outInputMask = nullptr,
                                            uint32_t depthSamplerMask = 0,
                                            bool *outHasBytecodeKill = nullptr,
                                            bool *outWritesDepth = nullptr,
                                            bool depthOnly = false, uint32_t alphaTargetMask = 0, bool pointSprite = false);
/* alphaTargetMask bit i: color output i targets ALPHA8 (native R holds A).
 * Bit 4 + i: color output i targets LUMINANCE8_ALPHA8 (native R holds L,
 * native G holds A). */

} // namespace svga3_vlkn

#endif /* ___SVGA3_SHADER_TRANSLATOR_H___ */
