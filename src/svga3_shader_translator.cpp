/*
 * SVGA3=VLKN - D3D9 / SVGA3D Guest Shader Bytecode to SPIR-V Translator
 */

#include "svga3_shader_translator.h"
#include "svga3_semantics.h"
#include <set>
#include "svga3_spirv_builder.h"
#include <map>
#include <unordered_map>
#include <sstream>
#include <iomanip>
#include <iostream>

namespace svga3_vlkn {

/* SVGA3D / D3D9 Opcodes */
enum D3dOpcode {
    D3DSIO_NOP = 0,
    D3DSIO_MOV = 1,
    D3DSIO_ADD = 2,
    D3DSIO_SUB = 3,
    D3DSIO_MAD = 4,
    D3DSIO_MUL = 5,
    D3DSIO_RCP = 6,
    D3DSIO_RSQ = 7,
    D3DSIO_DP3 = 8,
    D3DSIO_DP4 = 9,
    D3DSIO_MIN = 10,
    D3DSIO_MAX = 11,
    D3DSIO_SLT = 12,
    D3DSIO_SGE = 13,
    D3DSIO_EXP = 14,
    D3DSIO_LOG = 15,
    D3DSIO_LIT = 16,
    D3DSIO_DST = 17,
    D3DSIO_LRP = 18,
    D3DSIO_FRC = 19,
    D3DSIO_M4x4 = 20,
    D3DSIO_M4x3 = 21,
    D3DSIO_M3x4 = 22,
    D3DSIO_M3x3 = 23,
    D3DSIO_M3x2 = 24,
    D3DSIO_CALL = 25,
    D3DSIO_CALLNZ = 26,
    D3DSIO_LOOP = 27,
    D3DSIO_RET = 28,
    D3DSIO_ENDLOOP = 29,
    D3DSIO_LABEL = 30,
    D3DSIO_DCL = 31,
    D3DSIO_POW = 32,
    D3DSIO_CRS = 33,
    D3DSIO_SGN = 34,
    D3DSIO_ABS = 35,
    D3DSIO_NRM = 36,
    D3DSIO_SINCOS = 37,
    D3DSIO_REP = 38,
    D3DSIO_ENDREP = 39,
    D3DSIO_IF = 40,
    D3DSIO_IFC = 41,
    D3DSIO_ELSE = 42,
    D3DSIO_ENDIF = 43,
    D3DSIO_BREAK = 44,
    D3DSIO_BREAKC = 45,
    D3DSIO_MOVA = 46,
    D3DSIO_DEFB = 47,
    D3DSIO_DEFI = 48,
    D3DSIO_TEXCOORD = 64,
    D3DSIO_TEXKILL = 65,
    D3DSIO_TEX = 66,
    D3DSIO_DEF = 81,
    D3DSIO_CMP = 88,
    D3DSIO_DP2ADD = 90,
    D3DSIO_DSX = 91,
    D3DSIO_DSY = 92,
    D3DSIO_TEXLDD = 93,
    D3DSIO_SETP = 94,
    D3DSIO_TEXLDL = 95,
    D3DSIO_BREAKP = 96,
    D3DSIO_COMMENT = 0xFFFE,
    D3DSIO_END = 0xFFFF
};

/* Register Types */
enum D3dRegType {
    D3DSPR_TEMP = 0,
    D3DSPR_INPUT = 1,
    D3DSPR_CONST = 2,
    D3DSPR_ADDR = 3,
    D3DSPR_TEXTURE = 3,
    D3DSPR_RASTOUT = 4,
    D3DSPR_ATTROUT = 5,
    D3DSPR_TEXCRDOUT = 6,
    D3DSPR_OUTPUT = 6,
    D3DSPR_CONSTINT = 7,
    D3DSPR_COLOROUT = 8,
    D3DSPR_DEPTHOUT = 9,
    D3DSPR_SAMPLER = 10,
    /* SVGA3D dialect numbering (SVGA3dShaderRegType in svga3d_shaderdefs.h):
     * unlike stock D3D9, CONSTBOOL/LOOP/TEMPFLOAT16 occupy 14/15/16, so
     * MISCTYPE is 17, not 14. Guest bytecode arriving via SHADER_DEFINE is
     * SVGA3D dialect (Mesa's SVGA backend emits it); the PS misc registers
     * vPos/vFace decode as MISCTYPE 0/1. */
    D3DSPR_CONST2 = 11,
    D3DSPR_CONST3 = 12,
    D3DSPR_CONST4 = 13,
    D3DSPR_CONSTBOOL = 14,
    D3DSPR_LOOP = 15,
    D3DSPR_TEMPFLOAT16 = 16,
    D3DSPR_MISCTYPE = 17,
    D3DSPR_LABEL = 18,
    D3DSPR_PREDICATE = 19
};

struct ParsedDest {
    uint32_t regNum;
    uint32_t regType;
    uint32_t writeMask;
    uint32_t dstMod;
};

struct ParsedSrc {
    uint32_t regNum;
    uint32_t regType;
    uint32_t swizzle[4];
    uint32_t srcMod;
    uint32_t relativeToken = 0;
};

struct ShaderDefConst {
    float values[4];
};

struct ShaderDefConstI {
    int32_t values[4];
};

static bool parseDest(uint32_t token, ParsedDest &dst) {
    if ((token & 0x80000000) == 0 || (token & (1u << 13))) return false;
    dst.regNum = token & 0x7FF;
    dst.regType = ((token >> 28) & 0x7) | ((token >> 8) & 0x18);
    dst.writeMask = (token >> 16) & 0x0F;
    dst.dstMod = (token >> 20) & 0x0F;
    return true;
}

static bool parseSrc(uint32_t token, ParsedSrc &src) {
    if ((token & 0x80000000) == 0) return false;
    src.regNum = token & 0x7FF;
    src.regType = ((token >> 28) & 0x7) | ((token >> 8) & 0x18);
    uint32_t swiz = (token >> 16) & 0xFF;
    src.swizzle[0] = (swiz >> 0) & 0x3;
    src.swizzle[1] = (swiz >> 2) & 0x3;
    src.swizzle[2] = (swiz >> 4) & 0x3;
    src.swizzle[3] = (swiz >> 6) & 0x3;
    src.srcMod = (token >> 24) & 0x0F;
    return true;
}

/* Detects the SM 1.x dest-only `tex t#` form: zero length field with a
 * texture-register destination, carrying only a destination operand and no
 * coordinate source. */
static bool isDestOnlyTex(const uint32_t *tokens, uint32_t pc, uint32_t numTokens, uint32_t instLen) {
    if (instLen != 0 || pc + 1 >= numTokens) {
        return false;
    }
    ParsedDest dst;
    return parseDest(tokens[pc + 1], dst) && dst.regType == D3DSPR_TEXTURE;
}

Svga3VlknStatus svga3_translate_shader_d3d9(SVGA3dShaderType shaderType,
                                            const uint32_t *tokens,
                                            uint32_t numTokens,
                                            std::vector<uint32_t> &outSpirv,
                                            std::string &outError,
                                            uint32_t *outInputMask,
                                            uint32_t depthSamplerMask,
                                            bool *outHasBytecodeKill,
                                            bool *outWritesDepth, bool depthOnly, uint32_t alphaTargetMask, bool pointSprite)
{
    outSpirv.clear();
    outError.clear();
    if (outInputMask) *outInputMask = 0;
    if (outHasBytecodeKill) *outHasBytecodeKill = false;
    if (outWritesDepth) *outWritesDepth = false;
    bool writesDepth = false;
    uint32_t colorOutputMask = 0;

    /* Debug: dump D3D9 input alongside SPIR-V when SVGA3_VLKN_DUMP_SPIRV is set. */
    if (getenv("SVGA3_VLKN_DUMP_SPIRV")) {
        char path[256];
        static int d3d9DumpIdx = 0;
        int idx = __sync_fetch_and_add(&d3d9DumpIdx, 1);
        snprintf(path, sizeof(path), "/tmp/d3d9_dump_%d_%s.bin",
                 idx, shaderType == SVGA3D_SHADERTYPE_VS ? "vs" : "ps");
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(tokens, sizeof(uint32_t), numTokens, f);
            fclose(f);
        }
    }

    if (!tokens || numTokens < 2) {
        outError = "Shader bytecode too short or null";
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    /* Cap shader bytecode: without a limit a guest can submit megabytes of
     * bytecode, exhausting host memory in the translator and SPIR-V
     * builder. 64K dwords (256KB) is far above any legitimate shader. */
    static const uint32_t MAX_SHADER_DWORDS = 65536;
    if (numTokens > MAX_SHADER_DWORDS) {
        outError = "Shader bytecode exceeds maximum size";
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    uint32_t versionToken = tokens[0];
    uint32_t magic = versionToken >> 16;
    uint32_t major = (versionToken >> 8) & 0xFF;
    uint32_t minor = versionToken & 0xFF;
    (void)minor;
    if (major < 2 || major > 3) {
        outError = "Only shader models 2 and 3 are supported";
        return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
    }

    bool isVS = (shaderType == SVGA3D_SHADERTYPE_VS);
    if (isVS) {
        if (magic != 0xFFFE) {
            std::ostringstream ss;
            ss << "Invalid Vertex Shader version magic 0x" << std::hex << magic << " (expected 0xFFFE)";
            outError = ss.str();
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
    } else {
        if (magic != 0xFFFF) {
            std::ostringstream ss;
            ss << "Invalid Pixel Shader version magic 0x" << std::hex << magic << " (expected 0xFFFF)";
            outError = ss.str();
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
    }

    // Remove relative-address extension tokens into metadata so both translation
    // passes continue to count logical operands. Never interpret DEF literals or
    // DCL semantics as source parameters, or predicate negation as addressing.
    std::vector<uint32_t> normalized{tokens[0]};
    std::map<uint32_t, uint32_t> relativeOperands;
    for (uint32_t cursor = 1; cursor < numTokens;) {
        uint32_t instruction = tokens[cursor], op = instruction & 0xffff;
        uint32_t length = op == D3DSIO_COMMENT ? (instruction >> 16) & 0x7fff : (instruction >> 24) & 15;
        if (op == D3DSIO_END) { normalized.push_back(instruction); break; }
        if (length >= numTokens - cursor) {
            outError = "Truncated shader instruction";
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        uint32_t start = normalized.size();
        normalized.push_back(instruction);
        for (uint32_t i = 1; i <= length; ++i) {
            uint32_t token = tokens[cursor + i];
            bool source = op != D3DSIO_COMMENT && op != D3DSIO_DEF && op != D3DSIO_DEFI &&
                op != D3DSIO_DCL && (i > 1 || op == D3DSIO_IF) &&
                !((instruction & (1u << 28)) && i == 2);
            if (source && (token & (1u << 13))) {
                ParsedSrc src, address;
                if (++i > length || !parseSrc(token, src) || src.regType != D3DSPR_CONST ||
                    !parseSrc(tokens[cursor + i], address) || address.regNum != 0 || address.srcMod ||
                    (tokens[cursor + i] & (1u << 13)) ||
                    !((isVS && address.regType == D3DSPR_ADDR) || address.regType == D3DSPR_LOOP) ||
                    address.swizzle[0] != address.swizzle[1] || address.swizzle[0] != address.swizzle[2] ||
                    address.swizzle[0] != address.swizzle[3] ||
                    (address.regType == D3DSPR_LOOP && address.swizzle[0] != 0)) {
                    outError = "Invalid relative constant address operand";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                relativeOperands[normalized.size()] = tokens[cursor + i];
                token &= ~(1u << 13);
            }
            normalized.push_back(token);
        }
        if (op != D3DSIO_COMMENT)
            normalized[start] = (instruction & ~(15u << 24)) | ((normalized.size() - start - 1) << 24);
        cursor += length + 1;
    }
    tokens = normalized.data();
    numTokens = normalized.size();
    auto parseOperand = [&](uint32_t index, ParsedSrc &src) {
        bool valid = parseSrc(tokens[index], src);
        auto relative = relativeOperands.find(index);
        if (relative != relativeOperands.end()) src.relativeToken = relative->second;
        return valid;
    };

    /* First pass: validate opcodes and extract DEF constants */
    std::map<uint32_t, ShaderDefConst> defConstants;
    std::map<uint32_t, ShaderDefConstI> defIntConstants;
    std::vector<uint32_t> dclPositions; /* true DCL instruction boundaries */
    std::unordered_map<uint32_t, bool> explicitVsOutputRegs;
    /* DCL-less SM 3.0 VS: o0/oT0 (regtype 6) is ambiguous — it is the implicit
     * position output only when the shader does NOT explicitly write oPos
     * (RASTOUT). If oPos is written, regtype-6 outputs are real texcoords and
     * TEMP r0/r1 are genuine temporaries. Computed in the pre-pass below. */
    bool writesExplicitPosition = false;
    /* Structured control-flow balance stack: (isLoop, elseSeen). */
    std::vector<std::pair<bool, bool>> ctrlValidateStack;
    /* MISCTYPE (vPos/vFace) usage recorded in pass 1 so the fragment
     * builtins are declared only when the shader actually reads them. */
    bool miscUsed[2] = { false, false };
    uint32_t pc = 1;
    bool foundEnd = false;

    while (pc < numTokens) {
        uint32_t instToken = tokens[pc];
        uint32_t op = instToken & 0xFFFF;

        if (op == D3DSIO_END) {
            foundEnd = true;
            break;
        }

        if (op == D3DSIO_COMMENT) {
            uint32_t count = (instToken >> 16) & 0x7FFF;
            if (1 + count > numTokens - pc) {
                outError = "Truncated D3DSIO_COMMENT instruction";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            pc += 1 + count;
            continue;
        }

        if (isVS && (op == D3DSIO_TEX || op == D3DSIO_TEXLDL)) {
            outError = "Vertex shader texture sampling is unsupported";
            return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
        }
        if ((instToken & (1u << 28)) && op != D3DSIO_MOV) {
            outError = "Predication is supported only for MOV";
            return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
        }
        uint32_t instLen = (instToken >> 24) & 0x0F;
        if (op == D3DSIO_DEF) {
            if (pc + 5 >= numTokens) {
                outError = "Truncated D3DSIO_DEF instruction";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            ParsedDest dst;
            if (!parseDest(tokens[pc + 1], dst)) {
                outError = "Malformed D3DSIO_DEF dest parameter";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            if (dst.regType != D3DSPR_CONST || dst.regNum >= 256 ||
                (major >= 2 && instLen != 5)) {
                outError = "Invalid D3DSIO_DEF destination or operand count";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            ShaderDefConst def;
            memcpy(def.values, &tokens[pc + 2], sizeof(float) * 4);
            defConstants[dst.regNum] = def;
            pc += 6;
            continue;
        }

        if (op == D3DSIO_DEFI) {
            if (pc + 5 >= numTokens) {
                outError = "Truncated D3DSIO_DEFI instruction";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            ParsedDest dst;
            if (!parseDest(tokens[pc + 1], dst)) {
                outError = "Malformed D3DSIO_DEFI dest parameter";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            if (dst.regType != D3DSPR_CONSTINT || dst.regNum >= 16 ||
                (major >= 2 && instLen != 5)) {
                outError = "Invalid D3DSIO_DEFI destination or operand count";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            ShaderDefConstI defi;
            memcpy(defi.values, &tokens[pc + 2], sizeof(int32_t) * 4);
            defIntConstants[dst.regNum] = defi;
            pc += 6;
            continue;
        }

        /* Reject malformed lengths before either pass can read parameters.
         * D3D9 token lengths count every following parameter token. */
        uint32_t requiredParams = UINT32_MAX;
        switch (op) {
            case D3DSIO_NOP:
            case D3DSIO_ELSE: case D3DSIO_ENDIF:
            case D3DSIO_ENDLOOP: case D3DSIO_BREAK:
                requiredParams = 0; break;
            case D3DSIO_TEXKILL: case D3DSIO_IF: requiredParams = 1; break;
            case D3DSIO_MOVA: case D3DSIO_MOV: case D3DSIO_RCP: case D3DSIO_RSQ: case D3DSIO_ABS:
            case D3DSIO_FRC: case D3DSIO_EXP:
            case D3DSIO_LOOP: case D3DSIO_IFC:
            case D3DSIO_DCL:
                requiredParams = 2; break;
            case D3DSIO_SINCOS: requiredParams = major == 2 ? 4 : 2; break;
            case D3DSIO_ADD: case D3DSIO_SUB: case D3DSIO_MUL: case D3DSIO_DP3:
            case D3DSIO_DP4: case D3DSIO_MIN: case D3DSIO_MAX: case D3DSIO_M4x4:
            case D3DSIO_SLT: case D3DSIO_SGE: case D3DSIO_SETP:
            case D3DSIO_TEX: case D3DSIO_TEXLDL: case D3DSIO_POW:
                requiredParams = 3; break;
            case D3DSIO_MAD: case D3DSIO_LRP: case D3DSIO_CMP:
                requiredParams = 4; break;
            default: break; /* The opcode allowlist below rejects these. */
        }
        if (requiredParams != UINT32_MAX) {
            /* Predication (instruction-token bit 28, SM 3.0): one extra
             * predicate operand token follows the destination token. */
            bool predicated = (instToken & (1u << 28)) != 0;
            if (predicated && instLen == 0) {
                outError = "Predicated SM 1.x shader instructions are not supported";
                return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
            }
            uint32_t expected = requiredParams + (predicated ? 1 : 0);
            if ((major >= 2 && instLen != expected) ||
                expected >= numTokens - pc) {
                outError = "Invalid shader instruction operand count";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            for (uint32_t i = 1; i <= expected; ++i) {
                if (!(tokens[pc + i] & 0x80000000u)) {
                    outError = "Invalid shader parameter token";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                if (predicated && i == 2) {
                    /* Predicate operand: must name a predicate register; its
                     * bit 13 is the negate flag, not relative addressing. */
                    ParsedSrc pred;
                    if (!parseOperand(pc + i, pred) ||
                        pred.regType != D3DSPR_PREDICATE || pred.regNum >= 4) {
                        outError = "Invalid predicate operand token";
                        return SVGA3_VLKN_ERROR_INVALID_PARAM;
                    }
                    continue;
                }
                if (tokens[pc + i] & (1u << 13)) {
                    outError = "Relative register addressing is not supported";
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                }
                /* Record MISCTYPE reads for builtin declaration gating.
                 * Register-type bits sit at the same offsets in source and
                 * destination tokens, and MISCTYPE is never a destination,
                 * so scanning every parameter token is safe. */
                {
                    ParsedSrc anyOp;
                    if (parseOperand(pc + i, anyOp) &&
                        anyOp.regType == D3DSPR_MISCTYPE && anyOp.regNum < 2) {
                        miscUsed[anyOp.regNum] = true;
                    }
                }
            }
        }

        if (!isVS && pc + 1 < numTokens) {
            ParsedDest destination;
            if (parseDest(tokens[pc + 1], destination) && destination.regType == D3DSPR_DEPTHOUT)
                writesDepth = true;
            if (parseDest(tokens[pc + 1], destination) && destination.regType == D3DSPR_COLOROUT && destination.regNum < 4)
                colorOutputMask |= 1u << destination.regNum;
        }
        /* Check for unsupported instructions */
        switch (op) {
            case D3DSIO_NOP:
            case D3DSIO_MOVA: case D3DSIO_MOV:
            case D3DSIO_ADD:
            case D3DSIO_SUB:
            case D3DSIO_MUL:
            case D3DSIO_MAD:
            case D3DSIO_DP3:
            case D3DSIO_DP4:
            case D3DSIO_M4x4:
            case D3DSIO_RCP:
            case D3DSIO_RSQ:
            case D3DSIO_MIN:
            case D3DSIO_MAX:
            case D3DSIO_SLT: case D3DSIO_SGE:
            case D3DSIO_EXP:
            case D3DSIO_POW:
            case D3DSIO_SINCOS:
            case D3DSIO_ABS:
            case D3DSIO_LRP:
            case D3DSIO_FRC:
            case D3DSIO_CMP:
            case D3DSIO_SETP:
            case D3DSIO_LOOP:
            case D3DSIO_ENDLOOP:
            case D3DSIO_IF:
            case D3DSIO_IFC:
            case D3DSIO_ELSE:
            case D3DSIO_ENDIF:
            case D3DSIO_BREAK:
            case D3DSIO_TEXKILL:
            case D3DSIO_TEX: case D3DSIO_TEXLDL:
            case D3DSIO_DCL:
                break;
            default: {
                std::ostringstream ss;
                ss << "Unsupported D3D9/SVGA3D shader opcode: " << op;
                outError = ss.str();
                return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
            }
        }

        /* Structured control flow must be balanced (fail-closed): pass 2
         * lowers it directly to SPIR-V blocks and cannot recover from
         * malformed nesting. */
        switch (op) {
            case D3DSIO_LOOP:
                ctrlValidateStack.push_back({ true, false });
                break;
            case D3DSIO_IF: case D3DSIO_IFC:
                ctrlValidateStack.push_back({ false, false });
                break;
            case D3DSIO_ELSE:
                if (ctrlValidateStack.empty() || ctrlValidateStack.back().first ||
                    ctrlValidateStack.back().second) {
                    outError = "Unbalanced D3DSIO_ELSE in shader control flow";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                ctrlValidateStack.back().second = true;
                break;
            case D3DSIO_ENDIF:
                if (ctrlValidateStack.empty() || ctrlValidateStack.back().first) {
                    outError = "Unbalanced D3DSIO_ENDIF in shader control flow";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                ctrlValidateStack.pop_back();
                break;
            case D3DSIO_ENDLOOP:
                if (ctrlValidateStack.empty() || !ctrlValidateStack.back().first) {
                    outError = "Unbalanced D3DSIO_ENDLOOP in shader control flow";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                ctrlValidateStack.pop_back();
                break;
            case D3DSIO_BREAK: {
                bool inLoop = false;
                for (const auto &frame : ctrlValidateStack) {
                    if (frame.first) inLoop = true;
                }
                if (!inLoop) {
                    outError = "D3DSIO_BREAK outside any loop";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                break;
            }
            default: break;
        }

        /* Record true DCL instruction boundaries for the semantic scan. */
        if (op == D3DSIO_DCL) {
            dclPositions.push_back(pc);
        }

        /* Advance PC, verifying the parameter tokens exist first. */
        uint32_t advance;
        if (instLen > 0) {
            advance = 1 + instLen;
        } else {
            /* Fallback parameter count for SM 1.x where length field was 0 */
            switch (op) {
                case D3DSIO_NOP: advance = 1; break;
                case D3DSIO_MOVA: case D3DSIO_MOV:
                case D3DSIO_RCP:
                case D3DSIO_RSQ:
                case D3DSIO_ABS:
                case D3DSIO_EXP:
                case D3DSIO_SINCOS:
                case D3DSIO_FRC: advance = 3; break;
                case D3DSIO_ADD:
                case D3DSIO_SUB:
                case D3DSIO_MUL:
                case D3DSIO_DP3:
                case D3DSIO_DP4:
                case D3DSIO_MIN:
                case D3DSIO_MAX:
                case D3DSIO_SLT: case D3DSIO_SGE:
                case D3DSIO_POW:
                case D3DSIO_TEXLDL:
                case D3DSIO_M4x4: advance = 4; break;
                case D3DSIO_TEX:
                    /* SM 1.x dest-only `tex t#` carries just the destination. */
                    advance = isDestOnlyTex(tokens, pc, numTokens, instLen) ? 2 : 4;
                    break;
                case D3DSIO_MAD:
                case D3DSIO_LRP:
                case D3DSIO_CMP: advance = 5; break;
                case D3DSIO_SETP: advance = 4; break;
                case D3DSIO_LOOP:
                case D3DSIO_IFC: advance = 3; break;
                case D3DSIO_TEXKILL: case D3DSIO_IF: advance = 2; break;
                case D3DSIO_DCL: advance = 3; break;
                default: advance = 1; break;
            }
        }
        if (advance > numTokens - pc) {
            outError = "Truncated shader instruction: parameter tokens exceed bytecode length";
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        /* D3D9 TEMP and OUTPUT registers are separate namespaces. Remember
         * explicit OUTPUT writes so the Mesa TEMP-output compatibility path
         * below does not steal same-numbered temporaries used for calculations. */
        if (isVS && major >= 3 && op != D3DSIO_DCL && advance > 1) {
            ParsedDest dst;
            if (parseDest(tokens[pc + 1], dst)) {
                if (dst.regType == D3DSPR_OUTPUT) {
                    explicitVsOutputRegs[dst.regNum] = true;
                }
                if (dst.regType == D3DSPR_RASTOUT && dst.regNum == 0) {
                    writesExplicitPosition = true;
                }
            }
        }
        pc += advance;
    }

    if (!foundEnd) {
        outError = "Shader bytecode missing D3DSIO_END terminator";
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    if (!ctrlValidateStack.empty()) {
        outError = "Unbalanced shader control flow at D3DSIO_END";
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    /* Second pass: SPIR-V generation */
    SpirvBuilder b;

    /* Capabilities */
    b.emitInst(b.capabilities, SpvOpCapability, { SpvCapabilityShader });

    /* ExtInstImport GLSL.std.450 */
    uint32_t glslSetId = b.allocId();
    std::vector<uint32_t> extOps;
    extOps.push_back(glslSetId);
    b.emitString(extOps, "GLSL.std.450");
    b.emitInst(b.extInstImports, SpvOpExtInstImport, extOps);

    /* MemoryModel */
    b.emitInst(b.memoryModel, SpvOpMemoryModel, { SpvAddressingModelLogical, SpvMemoryModelGLSL450 });

    /* Forward allocate IDs for entry point interface and common types */
    uint32_t mainFuncId = b.allocId();
    uint32_t typeVoid = b.allocId();
    uint32_t typeFunc = b.allocId();
    uint32_t typeBool = b.allocId();
    uint32_t typeV4Bool = b.allocId();
    uint32_t typeFloat = b.allocId();
    uint32_t typeV2Float = b.allocId();
    uint32_t typeV3Float = b.allocId();
    uint32_t typeV4Float = b.allocId();
    uint32_t typeInt = b.allocId();
    uint32_t typeV4Int = b.allocId();
    uint32_t typeUInt = b.allocId();

    /* Common Constants */
    uint32_t const0_f = b.allocId();
    uint32_t const1_f = b.allocId();
    uint32_t constHalf_f = b.allocId();
    uint32_t const2_f = b.allocId();
    uint32_t const0_v4 = b.allocId();
    uint32_t const1_v4 = b.allocId();
    uint32_t constNeg1_f = b.allocId();
    uint32_t constNeg1_v4 = b.allocId();
    uint32_t constFalse_b = b.allocId();
    uint32_t constTrue_b = b.allocId();
    uint32_t constFalse_v4b = b.allocId();
    uint32_t const0_i = b.allocId();
    uint32_t constVPosBias_v4 = b.allocId();

    if (outWritesDepth) *outWritesDepth = writesDepth;

    /* Pointer Types */
    uint32_t ptrFunctionV4Float = b.allocId();
    uint32_t ptrInputV4Float = b.allocId();
    uint32_t ptrOutputV4Float = b.allocId();
    uint32_t ptrOutputFloat = b.allocId();
    uint32_t ptrInputBool = b.allocId();
    uint32_t ptrFunctionV4Bool = b.allocId();
    uint32_t ptrFunctionInt = b.allocId();

    /* Collect DCL semantic declarations */
    struct SemanticInfo {
        uint32_t usage;
        uint32_t usageIndex;
    };
    std::unordered_map<uint32_t, SemanticInfo> inputRegToSemantic;
    std::unordered_map<uint32_t, SemanticInfo> outputRegToSemantic;
    uint32_t samplerDimensions[16];
    std::fill(std::begin(samplerDimensions), std::end(samplerDimensions), 2);
    /* Only honor DCL instructions at true instruction boundaries, as recorded
     * during pass 1. Scanning raw tokens would misread parameter words or DEF
     * literals whose low 16 bits happen to equal D3DSIO_DCL. */
    for (uint32_t dclPc : dclPositions) {
        if (dclPc + 2 >= numTokens) {
            continue; /* Cannot happen: pass 1 validated the bounds. */
        }
        uint32_t semToken = tokens[dclPc + 1];
        uint32_t regToken = tokens[dclPc + 2];
        uint32_t usage = semToken & 0x1F;
        uint32_t usageIndex = (semToken >> 16) & 0x0F;
        uint32_t regNum = regToken & 0x7FF;
        uint32_t regType = ((regToken >> 28) & 0x7) | (((regToken >> 8) & 0x18));
        if (regType == D3DSPR_SAMPLER) {
            const uint32_t dimension = (semToken >> 27) & 0xF;
            /* 0 is SVGA3DSAMP_UNKNOWN: stock Mesa declares 1D shadow and
             * rectangle shadow samplers this way. Sample them as 2D. */
            if (regNum >= 16 || (dimension != 0 && dimension != 2 && dimension != 3 && dimension != 4 && dimension != 5)) {
                outError = "Invalid sampler declaration";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            samplerDimensions[regNum] = (dimension == 0 || dimension == 5) ? 2 : dimension;
        } else if (regType == D3DSPR_INPUT || regType == D3DSPR_TEXTURE) {
            if (!isVS && major==2) {
                usage=regType==D3DSPR_TEXTURE ? 5 : 10;
                usageIndex=regNum;
            }
            uint32_t location=isVS ? vertexSemanticLocation(usage,usageIndex) : varyingSemanticLocation(usage,usageIndex);
            if (location==UINT32_MAX) { outError="Unsupported shader input semantic"; return SVGA3_VLKN_ERROR_INVALID_PARAM; }
            inputRegToSemantic[isVS ? regNum : ((regType<<16)|regNum)] = { usage, usageIndex };
        } else if (regType == 6) { /* D3DSPR_OUTPUT in SM 3.0 */
            if (isVS && !((usage==0 || usage==9 || usage==4) && usageIndex==0) &&
                varyingSemanticLocation(usage,usageIndex)==UINT32_MAX) {
                outError="Unsupported shader output semantic"; return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            outputRegToSemantic[regNum] = { usage, usageIndex };
        }
    }

    std::set<uint32_t> declaredLocations;
    for (const auto &decl:inputRegToSemantic) {
        uint32_t location=isVS ? vertexSemanticLocation(decl.second.usage,decl.second.usageIndex)
            : varyingSemanticLocation(decl.second.usage,decl.second.usageIndex);
        if (!declaredLocations.insert(location).second) {
            outError="Colliding shader input semantics"; return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
    }
    declaredLocations.clear();
    if (isVS) for (const auto &decl:outputRegToSemantic) {
        uint32_t usage=decl.second.usage;
        uint32_t location=(usage==0 || usage==9) ? UINT32_MAX-1 : usage==4 ? UINT32_MAX-2
            : varyingSemanticLocation(usage,decl.second.usageIndex);
        if (!declaredLocations.insert(location).second) {
            outError="Colliding shader output semantics"; return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
    }

    /* Interface Variables */
    std::vector<uint32_t> entryInterface;

    struct VsInputInfo {
        uint32_t varId;
        uint32_t location;
    };
    std::unordered_map<uint32_t, VsInputInfo> vsInRegs;

    uint32_t vsGlPerVertex = 0;
    /* Front COLOR0/1 use locations 0/1; back COLOR2/3 use 10/11,
     * leaving texture-coordinate locations 2..9 unchanged. */
    uint32_t vsOutColor[4] = { 0 };
    uint32_t vsOutTexCoords[8] = { 0 };

    /* PS Interface */
    uint32_t psInColor[4] = { 0 };
    uint32_t psInTexCoords[8] = { 0 };
    uint32_t psOutColor[4] = {};
    uint32_t psOutDepth = 0;
    /* MISCTYPE sources: vPos -> BuiltIn FragCoord, vFace -> FrontFacing. */
    uint32_t psInFragCoord = 0;
    uint32_t psInFrontFacing = 0;
    uint32_t specAlphaTestEnable = 0;
    uint32_t specAlphaFunc = 0;
    uint32_t specAlphaRef = 0;
    uint32_t const_u[8] = { 0 };

    /* Samplers. depthSamplerMask bit N means stage N is a depth texture. */
    uint32_t samplerVars[16] = { 0 };
    uint32_t samplerTypes[16] = {};

    /* Uniform Buffer for constants c[256] */
    uint32_t uboBlockVar = b.allocId();

    const uint32_t pointCoord = pointSprite && !isVS ? b.allocId() : 0;
    const uint32_t pointPtr = pointCoord ? b.allocId() : 0;
    if (pointCoord) {
        entryInterface.push_back(pointCoord);
        b.emitInst(b.annotations, SpvOpDecorate, {pointCoord, SpvDecorationBuiltIn, SpvBuiltInPointCoord});
    }
    uint32_t inLocMask = 0;

    if (isVS) {
        vsGlPerVertex = b.allocId();
        entryInterface.push_back(vsGlPerVertex);

        for (int c = 0; c < 4; ++c) {
            vsOutColor[c] = b.allocId();
            entryInterface.push_back(vsOutColor[c]);
        }
        for (int t = 0; t < 8; ++t) {
            vsOutTexCoords[t] = b.allocId();
            entryInterface.push_back(vsOutTexCoords[t]);
        }

        if (inputRegToSemantic.empty()) {
            uint32_t defRegs[] = { 0, 1, 2, 3 };
            uint32_t defUsages[] = { 0, 10, 5, 5 };
            uint32_t defIndices[] = { 0, 0, 0, 1 };
            for (int k = 0; k < 4; ++k) {
                uint32_t vid = b.allocId();
                uint32_t loc = vertexSemanticLocation(defUsages[k], defIndices[k]);
                vsInRegs[defRegs[k]] = { vid, loc };
                entryInterface.push_back(vid);
                inLocMask |= (1u << loc);
            }
        } else {
            for (const auto &pair : inputRegToSemantic) {
                uint32_t vid = b.allocId();
                uint32_t loc = vertexSemanticLocation(pair.second.usage, pair.second.usageIndex);
                vsInRegs[pair.first] = { vid, loc };
                entryInterface.push_back(vid);
                inLocMask |= (1u << loc);
            }
        }
        if (outInputMask) *outInputMask = inLocMask;
    } else {
        for (int c = 0; c < 4; ++c) {
            psInColor[c] = b.allocId();
            entryInterface.push_back(psInColor[c]);
        }
        for (int t = 0; t < 8; ++t) {
            psInTexCoords[t] = b.allocId();
            entryInterface.push_back(psInTexCoords[t]);
        }
        if (!depthOnly) {
            for (uint32_t i = 0; i < 4; ++i) {
                if (!(colorOutputMask & (1u << i)) && (i != 0 || colorOutputMask)) continue;
                psOutColor[i] = b.allocId();
                entryInterface.push_back(psOutColor[i]);
            }
        }
        if (writesDepth) {
            psOutDepth = b.allocId();
            entryInterface.push_back(psOutDepth);
        }
        if (miscUsed[0]) {
            psInFragCoord = b.allocId();
            entryInterface.push_back(psInFragCoord);
        }
        if (miscUsed[1]) {
            psInFrontFacing = b.allocId();
            entryInterface.push_back(psInFrontFacing);
        }

        for (int i = 0; i < 16; ++i) {
            samplerVars[i] = b.allocId();
        }

        specAlphaTestEnable = b.allocId();
        specAlphaFunc = b.allocId();
        specAlphaRef = b.allocId();
    }

    /* EntryPoint */
    std::vector<uint32_t> entryOps;
    entryOps.push_back(isVS ? SpvExecutionModelVertex : SpvExecutionModelFragment);
    entryOps.push_back(mainFuncId);
    b.emitString(entryOps, "main");
    for (uint32_t ifId : entryInterface) {
        entryOps.push_back(ifId);
    }
    b.emitInst(b.entryPoints, SpvOpEntryPoint, entryOps);

    /* ExecutionMode for Fragment: OriginUpperLeft */
    if (!isVS) {
        b.emitInst(b.executionModes, SpvOpExecutionMode, { mainFuncId, SpvExecutionModeOriginUpperLeft });
        if (writesDepth) b.emitInst(b.executionModes, SpvOpExecutionMode, {mainFuncId, SpvExecutionModeDepthReplacing});
    }

    /* Annotations */
    uint32_t perVertexStructType = 0;
    if (isVS) {
        for (const auto &pair : vsInRegs) {
            b.emitInst(b.annotations, SpvOpDecorate, { pair.second.varId, SpvDecorationLocation, pair.second.location });
        }

        for (int c = 0; c < 4; ++c) {
            b.emitInst(b.annotations, SpvOpDecorate, { vsOutColor[c], SpvDecorationLocation, uint32_t(c < 2 ? c : 8 + c) });
        }
        for (int t = 0; t < 8; ++t) {
            b.emitInst(b.annotations, SpvOpDecorate, { vsOutTexCoords[t], SpvDecorationLocation, (uint32_t)(2 + t) });
        }

        /* Decorate gl_PerVertex struct */
        perVertexStructType = b.allocId();
        b.emitInst(b.annotations, SpvOpMemberDecorate, { perVertexStructType, 0, SpvDecorationBuiltIn, SpvBuiltInPosition });
        b.emitInst(b.annotations, SpvOpMemberDecorate, { perVertexStructType, 1, SpvDecorationBuiltIn, SpvBuiltInPointSize });
        b.emitInst(b.annotations, SpvOpDecorate, { perVertexStructType, SpvDecorationBlock });
    } else {
        for (int c = 0; c < 4; ++c) {
            b.emitInst(b.annotations, SpvOpDecorate, { psInColor[c], SpvDecorationLocation, uint32_t(c < 2 ? c : 8 + c) });
        }
        for (int t = 0; t < 8; ++t) {
            b.emitInst(b.annotations, SpvOpDecorate, { psInTexCoords[t], SpvDecorationLocation, (uint32_t)(2 + t) });
        }
        for (uint32_t i = 0; i < 4; ++i) if (psOutColor[i])
            b.emitInst(b.annotations, SpvOpDecorate, { psOutColor[i], SpvDecorationLocation, i });
        if (psOutDepth) b.emitInst(b.annotations, SpvOpDecorate, {psOutDepth, SpvDecorationBuiltIn, SpvBuiltInFragDepth});
        if (psInFragCoord) {
            b.emitInst(b.annotations, SpvOpDecorate, { psInFragCoord, SpvDecorationBuiltIn, SpvBuiltInFragCoord });
        }
        if (psInFrontFacing) {
            b.emitInst(b.annotations, SpvOpDecorate, { psInFrontFacing, SpvDecorationBuiltIn, SpvBuiltInFrontFacing });
        }

        for (int i = 0; i < 16; ++i) {
            b.emitInst(b.annotations, SpvOpDecorate, { samplerVars[i], SpvDecorationDescriptorSet, 0 });
            b.emitInst(b.annotations, SpvOpDecorate, { samplerVars[i], SpvDecorationBinding, (uint32_t)(2 + i) });
        }

        b.emitInst(b.annotations, SpvOpDecorate, { specAlphaTestEnable, SpvDecorationSpecId, 0 });
        b.emitInst(b.annotations, SpvOpDecorate, { specAlphaFunc, SpvDecorationSpecId, 1 });
        b.emitInst(b.annotations, SpvOpDecorate, { specAlphaRef, SpvDecorationSpecId, 2 });
    }

    /* UBO Block Decoration */
    uint32_t uboStructType = b.allocId();
    b.emitInst(b.annotations, SpvOpMemberDecorate, { uboStructType, 0, SpvDecorationOffset, 0 });
    b.emitInst(b.annotations, SpvOpDecorate, { uboStructType, SpvDecorationBlock });
    b.emitInst(b.annotations, SpvOpDecorate, { uboBlockVar, SpvDecorationDescriptorSet, 0 });
    b.emitInst(b.annotations, SpvOpDecorate, { uboBlockVar, SpvDecorationBinding, isVS ? 0u : 1u });

    /* Types, Constants & Globals */
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeVoid, { typeVoid });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeFunction, { typeFunc, typeVoid });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeBool, { typeBool });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeVector, { typeV4Bool, typeBool, 4 });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeFloat, { typeFloat, 32 });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeVector, { typeV2Float, typeFloat, 2 });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeVector, { typeV3Float, typeFloat, 3 });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeVector, { typeV4Float, typeFloat, 4 });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeInt, { typeInt, 32, 1 });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeVector, {typeV4Int,typeInt,4});
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeInt, { typeUInt, 32, 0 });

    /* Pointer Types */
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrFunctionV4Float, SpvStorageClassFunction, typeV4Float });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrInputV4Float, SpvStorageClassInput, typeV4Float });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrOutputV4Float, SpvStorageClassOutput, typeV4Float });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, {ptrOutputFloat, SpvStorageClassOutput, typeFloat});
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrInputBool, SpvStorageClassInput, typeBool });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrFunctionV4Bool, SpvStorageClassFunction, typeV4Bool });
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrFunctionInt, SpvStorageClassFunction, typeInt });

    /* Scalar & Vector Float Constants */
    union { float f; uint32_t u; } f2u;
    f2u.f = 0.0f; b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeFloat, const0_f, f2u.u });
    f2u.f = 1.0f; b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeFloat, const1_f, f2u.u });
    f2u.f = 0.5f; b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeFloat, constHalf_f, f2u.u });
    f2u.f = 2.0f; b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeFloat, const2_f, f2u.u });
    f2u.f = -1.0f; b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeFloat, constNeg1_f, f2u.u });

    b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, { typeV4Float, const0_v4, const0_f, const0_f, const0_f, const0_f });
    b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, { typeV4Float, const1_v4, const1_f, const1_f, const1_f, const1_f });
    b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, { typeV4Float, constNeg1_v4, constNeg1_f, constNeg1_f, constNeg1_f, constNeg1_f });
    /* vPos bias: SVGA hardware vPos is the integer pixel coordinate;
     * Vulkan FragCoord is the pixel center (index + 0.5). Guest shaders
     * (e.g. Mesa's SM3 output) add their own +0.5 to reach the center,
     * so vPos must be delivered as FragCoord - (0.5, 0.5, 0, 0). */
    b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, { typeV4Float, constVPosBias_v4, constHalf_f, constHalf_f, const0_f, const0_f });

    /* Bool constants (predicate registers) and integer zero (loop state) */
    b.emitInst(b.typesConstantsGlobals, SpvOpConstantFalse, { typeBool, constFalse_b });
    b.emitInst(b.typesConstantsGlobals, SpvOpConstantTrue, { typeBool, constTrue_b });
    b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, { typeV4Bool, constFalse_v4b, constFalse_b, constFalse_b, constFalse_b, constFalse_b });
    b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeInt, const0_i, 0 });

    /* Integer constants 0, 1, 2, 3 for vector extraction */
    uint32_t intConsts[4];
    for (uint32_t i = 0; i < 4; ++i) {
        intConsts[i] = b.allocId();
        b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeInt, intConsts[i], i });
    }

    if (!isVS) {
        for (uint32_t i = 0; i < 8; ++i) {
            const_u[i] = b.allocId();
            b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeUInt, const_u[i], i });
        }
        b.emitInst(b.typesConstantsGlobals, SpvOpSpecConstant, { typeUInt, specAlphaTestEnable, 0 });
        b.emitInst(b.typesConstantsGlobals, SpvOpSpecConstant, { typeUInt, specAlphaFunc, 8 }); // default ALWAYS
        f2u.f = 0.0f;
        b.emitInst(b.typesConstantsGlobals, SpvOpSpecConstant, { typeFloat, specAlphaRef, f2u.u }); // default 0.0f
    }

    /* UBO Type: vec4 c[256] */
    uint32_t const256_u = b.allocId();
    b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeUInt, const256_u, kShaderConstantVectors });
    uint32_t array256V4Float = b.allocId();
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeArray, { array256V4Float, typeV4Float, const256_u });
    b.emitInst(b.annotations, SpvOpDecorate, { array256V4Float, SpvDecorationArrayStride, 16 });

    /* UBO struct type */
    b.emitInst(b.typesConstantsGlobals, SpvOpTypeStruct, { uboStructType, array256V4Float });
    uint32_t ptrUniformUbo = b.allocId();
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrUniformUbo, SpvStorageClassUniform, uboStructType });
    uint32_t ptrUniformV4Float = b.allocId();
    b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrUniformV4Float, SpvStorageClassUniform, typeV4Float });

    /* UBO Variable */
    b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrUniformUbo, uboBlockVar, SpvStorageClassUniform });

    /* Interface Variables Definition */
    uint32_t ptrOutputPerVertex = 0;
    if (isVS) {
        for (const auto &pair : vsInRegs) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrInputV4Float, pair.second.varId, SpvStorageClassInput });
        }

        /* gl_PerVertex struct { vec4 gl_Position; float gl_PointSize; } */
        b.emitInst(b.typesConstantsGlobals, SpvOpTypeStruct, { perVertexStructType, typeV4Float, typeFloat });
        ptrOutputPerVertex = b.allocId();
        b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, { ptrOutputPerVertex, SpvStorageClassOutput, perVertexStructType });
        b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrOutputPerVertex, vsGlPerVertex, SpvStorageClassOutput });

        for (int c = 0; c < 4; ++c) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrOutputV4Float, vsOutColor[c], SpvStorageClassOutput });
        }
        for (int t = 0; t < 8; ++t) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrOutputV4Float, vsOutTexCoords[t], SpvStorageClassOutput });
        }
    } else {
        for (int c = 0; c < 4; ++c) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrInputV4Float, psInColor[c], SpvStorageClassInput });
        }
        for (int t = 0; t < 8; ++t) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrInputV4Float, psInTexCoords[t], SpvStorageClassInput });
        }
        for (uint32_t i = 0; i < 4; ++i) if (psOutColor[i])
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrOutputV4Float, psOutColor[i], SpvStorageClassOutput });
        if (psOutDepth) b.emitInst(b.typesConstantsGlobals, SpvOpVariable, {ptrOutputFloat, psOutDepth, SpvStorageClassOutput});
        if (psInFragCoord) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrInputV4Float, psInFragCoord, SpvStorageClassInput });
        }
        if (psInFrontFacing) {
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable, { ptrInputBool, psInFrontFacing, SpvStorageClassInput });
        }

        /* Sampler Types: OpTypeImage, OpTypeSampledImage.
         * Depth images must be declared with Depth=1. Sampling a depth image
         * through an Unknown/color image type is illegal and faults the driver. */
        std::map<std::pair<uint32_t, bool>, std::pair<uint32_t, uint32_t>> sampleTypes;
        for (uint32_t i = 0; i < 16; ++i) {
            const bool depth = (depthSamplerMask & (1u << i)) != 0;
            const auto key = std::make_pair(samplerDimensions[i], depth);
            auto found = sampleTypes.find(key);
            if (found == sampleTypes.end()) {
                const uint32_t imageType = b.allocId(), sampledType = b.allocId(), pointerType = b.allocId();
                const uint32_t dimension = samplerDimensions[i] == 3 ? SpvDimCube :
                    (samplerDimensions[i] == 4 ? SpvDim3D : SpvDim2D);
                b.emitInst(b.typesConstantsGlobals, SpvOpTypeImage,
                    {imageType, typeFloat, dimension, depth ? 1u : 0u, 0, 0, 1, 0});
                b.emitInst(b.typesConstantsGlobals, SpvOpTypeSampledImage, {sampledType, imageType});
                b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer,
                    {pointerType, SpvStorageClassUniformConstant, sampledType});
                found = sampleTypes.emplace(key, std::make_pair(sampledType, pointerType)).first;
            }
            samplerTypes[i] = found->second.first;
            b.emitInst(b.typesConstantsGlobals, SpvOpVariable,
                {found->second.second, samplerVars[i], SpvStorageClassUniformConstant});
        }
    }

    /* Function Definition */
    b.emitInst(b.functionDefinitions, SpvOpFunction, { typeVoid, mainFuncId, 0, typeFunc });
    uint32_t labelEntry = b.allocId();
    b.emitInst(b.functionDefinitions, SpvOpLabel, { labelEntry });

    if (pointCoord) {
        b.emitInst(b.typesConstantsGlobals, SpvOpTypePointer, {pointPtr, SpvStorageClassInput, typeV2Float});
        b.emitInst(b.typesConstantsGlobals, SpvOpVariable, {pointPtr, pointCoord, SpvStorageClassInput});
    }
    /* Temporary Register Allocation: r0..r31 as Function local vec4 pointers */
    uint32_t rVars[32];
    for (int i = 0; i < 32; ++i) {
        rVars[i] = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionV4Float, rVars[i], SpvStorageClassFunction, const0_v4 });
    }

    uint32_t addressVar = b.allocId();
    b.emitInst(b.functionDefinitions, SpvOpVariable, {ptrFunctionV4Float, addressVar, SpvStorageClassFunction, const0_v4});

    /* Output Registers Function locals */
    uint32_t outPosVar = b.allocId();
    uint32_t outPointSizeVar = isVS ? b.allocId() : 0;
    uint32_t outDepthVar = writesDepth ? b.allocId() : 0;
    uint32_t outColorVar[4] = { b.allocId(), b.allocId(), b.allocId(), b.allocId() };
    uint32_t outTexCoordVar[8];
    for (int t = 0; t < 8; ++t) outTexCoordVar[t] = b.allocId();

    b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionV4Float, outPosVar, SpvStorageClassFunction, const0_v4 });
    /* PSIZE plus a per-lane "written" flag. If the shader never writes
     * PSIZE.x the POINTSIZE render state applies; any written value,
     * including zero or negative, is clamped instead. The flag follows
     * masked and predicated writes exactly. */
    const uint32_t pointWrittenVar = isVS ? b.allocId() : 0;
    uint32_t constTrue_v4b = 0;
    if (outPointSizeVar) {
        constTrue_v4b = b.allocId();
        b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, {typeV4Bool, constTrue_v4b, constTrue_b, constTrue_b, constTrue_b, constTrue_b});
        b.emitInst(b.functionDefinitions, SpvOpVariable, {ptrFunctionV4Float, outPointSizeVar, SpvStorageClassFunction, const1_v4});
        b.emitInst(b.functionDefinitions, SpvOpVariable, {ptrFunctionV4Bool, pointWrittenVar, SpvStorageClassFunction, constFalse_v4b});
    }
    if (outDepthVar) b.emitInst(b.functionDefinitions, SpvOpVariable, {ptrFunctionV4Float, outDepthVar, SpvStorageClassFunction, const0_v4});
    for (int c = 0; c < 4; ++c)
        b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionV4Float, outColorVar[c], SpvStorageClassFunction, const1_v4 });
    for (int t = 0; t < 8; ++t) {
        b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionV4Float, outTexCoordVar[t], SpvStorageClassFunction, const0_v4 });
    }

    /* Predicate registers p0..p3 (v4bool) and loop state (counter + index)
     * for up to 8 nested loops. All Function-storage variables must live in
     * the entry block, so the pool is allocated up front; structured control
     * flow then needs no SSA phi nodes — values flow through these variables
     * and the temporaries exactly as loads/stores already do. */
    uint32_t predVars[4];
    for (int i = 0; i < 4; ++i) {
        predVars[i] = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionV4Bool, predVars[i], SpvStorageClassFunction, constFalse_v4b });
    }
    uint32_t loopCtrVars[8];
    uint32_t loopIdxVars[8];
    for (int i = 0; i < 8; ++i) {
        loopCtrVars[i] = b.allocId();
        loopIdxVars[i] = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionInt, loopCtrVars[i], SpvStorageClassFunction, const0_i });
        b.emitInst(b.functionDefinitions, SpvOpVariable, { ptrFunctionInt, loopIdxVars[i], SpvStorageClassFunction, const0_i });
    }

    /* Fail-closed operand validation: the emit helpers below set transError
     * (and outError) on out-of-range indices, unsupported register classes,
     * or unimplemented source modifiers. The translation loop checks the
     * flag once per instruction and aborts. */
    bool transError = false;
    Svga3VlknStatus transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;

    /* Structured control-flow state for pass 2. Pass 1 already proved the
     * LOOP/IF nesting is balanced; frames here carry the SPIR-V block labels
     * and, for loops, the DEFI constants and state variables. */
    struct CtrlFrame {
        bool isLoop = false;
        uint32_t headerLabel = 0;
        uint32_t mergeLabel = 0;
        uint32_t continueLabel = 0; /* loops only */
        uint32_t elseLabel = 0;     /* ifs only */
        bool elseSeen = false;
        uint32_t ctrVar = 0;        /* loops: aL counter variable */
        uint32_t idxVar = 0;        /* loops: iteration index variable */
        uint32_t countId=0, startId=0, stepId=0;
    };
    std::vector<CtrlFrame> ctrlStack;

    /* On-demand signed-int constants (loop bounds/steps come from DEFI). */
    std::map<int32_t, uint32_t> intConstCache;
    auto intConst = [&](int32_t v) -> uint32_t {
        auto it = intConstCache.find(v);
        if (it != intConstCache.end()) return it->second;
        uint32_t id = b.allocId();
        b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeInt, id, (uint32_t)v });
        intConstCache[v] = id;
        return id;
    };

    /* D3D9 comparison function (instruction-token bits 16-19) -> SPIR-V op.
     * Returns 0 for reserved values (fail-closed at the call site). */
    auto relopVecOp = [&](uint32_t rel) -> SpvOp {
        switch (rel) {
            case 1: return SpvOpFOrdGreaterThan;
            case 2: return SpvOpFOrdEqual;
            case 3: return SpvOpFOrdGreaterThanEqual;
            case 4: return SpvOpFOrdLessThan;
            case 5: return SpvOpFOrdNotEqual;
            case 6: return SpvOpFOrdLessThanEqual;
            default: return SpvOpNop;
        }
    };

    /* Helper: load source register into vec4 value with swizzle and modifier */
    auto emitIntegerConstant=[&](uint32_t reg,bool boolean=false) -> uint32_t {
        if (reg>=16) { outError="Integer/bool constant index out of range"; transError=true; reg=0; }
        if (!boolean) {
            auto def=defIntConstants.find(reg);
            if (def!=defIntConstants.end()) {
                uint32_t result=b.allocId();
                b.emitInst(b.typesConstantsGlobals,SpvOpConstantComposite,{typeV4Int,result,
                    intConst(def->second.values[0]),intConst(def->second.values[1]),intConst(def->second.values[2]),intConst(def->second.values[3])});
                return result;
            }
        }
        uint32_t pointer=b.allocId(),value=b.allocId(),result=b.allocId();
        b.emitInst(b.functionDefinitions,SpvOpAccessChain,{ptrUniformV4Float,pointer,uboBlockVar,intConsts[0],intConst((boolean?kShaderBoolOffset:kShaderIntOffset)+reg)});
        b.emitInst(b.functionDefinitions,SpvOpLoad,{typeV4Float,value,pointer});
        b.emitInst(b.functionDefinitions,SpvOpBitcast,{typeV4Int,result,value});
        return result;
    };

    auto emitLoadSrc = [&](const ParsedSrc &src) -> uint32_t {
        /* Only None / Negate / Abs / AbsNeg source modifiers are implemented. */
        if (src.srcMod != 0 && src.srcMod != 1 && src.srcMod != 11 && src.srcMod != 12) {
            std::ostringstream ss;
            ss << "Unsupported D3D9 source modifier: " << src.srcMod;
            outError = ss.str();
            transError = true;
            transErrorCode = SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
            return const0_v4;
        }

        uint32_t baseVal = 0;

        if (src.regType == D3DSPR_TEMP) {
            if (src.regNum >= 32) {
                outError = "Temporary register index out of range (r0-r31 supported)";
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                return const0_v4;
            }
            baseVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, baseVal, rVars[src.regNum] });
        } else if (src.regType == D3DSPR_INPUT || src.regType == D3DSPR_TEXTURE) {
            baseVal = b.allocId();
            if (isVS) {
                auto it = vsInRegs.find(src.regNum);
                if (it != vsInRegs.end()) {
                    b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, baseVal, it->second.varId });
                } else {
                    baseVal = const0_v4;
                }
            } else {
                uint32_t inVar = 0;
                auto it = inputRegToSemantic.find((src.regType<<16)|src.regNum);
                if (it != inputRegToSemantic.end()) {
                    if (it->second.usage == 10) {
                        inVar = psInColor[it->second.usageIndex < 4 ? it->second.usageIndex : 0];
                    } else if (it->second.usage == 5) {
                        inVar = psInTexCoords[it->second.usageIndex < 8 ? it->second.usageIndex : 0];
                    } else {
                        inVar = psInColor[0];
                    }
                } else {
                    if (src.regType == D3DSPR_INPUT) {
                        inVar = psInColor[src.regNum < 2 ? src.regNum : 0];
                    } else if (src.regType == D3DSPR_TEXTURE) {
                        inVar = psInTexCoords[src.regNum < 8 ? src.regNum : 0];
                    } else {
                        inVar = psInColor[0];
                    }
                }
                if (pointCoord && inVar == psInTexCoords[0]) {
                    const auto uv = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV2Float, uv, pointCoord});
                    b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, {typeV4Float, baseVal, uv, const0_f, const1_f});
                } else if (inVar != 0) {
                    b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, baseVal, inVar });
                } else {
                    baseVal = const0_v4;
                }
            }
        } else if (src.regType == D3DSPR_CONST) {
            if (src.regNum >= 256) {
                outError = "Constant register index out of range (c0-c255 supported)";
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                return const0_v4;
            }
            if (src.relativeToken) {
                /* Cap SPIR-V expansion when combining relative constant reads with DEF constants:
                 * each relative read iterates over all DEF constants, which could otherwise
                 * produce quadratic O(N_DEF * N_rel) SPIR-V output from a small guest shader. */
                static const size_t MAX_SPIRV_FUNCTION_WORDS = 65536;
                if (!defConstants.empty() &&
                    b.functionDefinitions.size() + defConstants.size() * 20 > MAX_SPIRV_FUNCTION_WORDS) {
                    outError = "Relative constant addressing with DEF constants exceeds instruction budget";
                    transError = true;
                    transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                    return const0_v4;
                }
                ParsedSrc address; parseSrc(src.relativeToken, address);
                uint32_t offset = 0;
                if (address.regType == D3DSPR_LOOP) {
                    for (auto frame = ctrlStack.rbegin(); frame != ctrlStack.rend(); ++frame) {
                        if (frame->isLoop) {
                            offset = b.allocId();
                            b.emitInst(b.functionDefinitions, SpvOpLoad, {typeInt, offset, frame->ctrVar});
                            break;
                        }
                    }
                    if (!offset) { outError = "Relative aL read outside LOOP"; transError = true; return const0_v4; }
                } else {
                    uint32_t vec = b.allocId(), component = b.allocId(); offset = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, vec, addressVar});
                    b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, component, vec, address.swizzle[0]});
                    // Clamp before float->integer conversion, including large guest values.
                    uint32_t bounded = b.allocId(), low = b.allocId(), high = b.allocId();
                    b.emitInst(b.typesConstantsGlobals, SpvOpConstant, {typeFloat, low, 0xc7800000u}); // -65536
                    b.emitInst(b.typesConstantsGlobals, SpvOpConstant, {typeFloat, high, 0x47800000u});
                    b.emitInst(b.functionDefinitions, SpvOpExtInst, {typeFloat, bounded, glslSetId, GLSLstd450FClamp, component, low, high});
                    b.emitInst(b.functionDefinitions, SpvOpConvertFToS, {typeInt, offset, bounded});
                }
                uint32_t index = b.allocId(), bounded = b.allocId(), pointer = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpIAdd, {typeInt, index, offset, intConst(src.regNum)});
                b.emitInst(b.functionDefinitions, SpvOpExtInst, {typeInt, bounded, glslSetId, GLSLstd450SClamp, index, intConst(0), intConst(255)});
                b.emitInst(b.functionDefinitions, SpvOpAccessChain, {ptrUniformV4Float, pointer, uboBlockVar, intConsts[0], bounded});
                baseVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, baseVal, pointer});
                for (const auto &definition : defConstants) {
                    uint32_t components[4];
                    for (int c = 0; c < 4; ++c) {
                        uint32_t bits; memcpy(&bits, &definition.second.values[c], 4); components[c] = b.allocId();
                        b.emitInst(b.typesConstantsGlobals, SpvOpConstant, {typeFloat, components[c], bits});
                    }
                    uint32_t literal = b.allocId(), equal = b.allocId(), condition = b.allocId(), selected = b.allocId();
                    b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, {typeV4Float, literal, components[0], components[1], components[2], components[3]});
                    b.emitInst(b.functionDefinitions, SpvOpIEqual, {typeBool, equal, index, intConst(definition.first)});
                    b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, {typeV4Bool, condition, equal, equal, equal, equal});
                    b.emitInst(b.functionDefinitions, SpvOpSelect, {typeV4Float, selected, condition, literal, baseVal});
                    baseVal = selected;
                }
                uint32_t valid = b.allocId(), condition = b.allocId(), selected = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpIEqual, {typeBool, valid, index, bounded});
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, {typeV4Bool, condition, valid, valid, valid, valid});
                b.emitInst(b.functionDefinitions, SpvOpSelect, {typeV4Float, selected, condition, baseVal, const0_v4});
                baseVal = selected;
            } else {
            /* Check if defined by DEF */
            auto it = defConstants.find(src.regNum);
            if (it != defConstants.end()) {
                /* Create constant composite */
                uint32_t cf[4];
                for (int c = 0; c < 4; ++c) {
                    cf[c] = b.allocId();
                    union { float f; uint32_t u; } cv;
                    cv.f = it->second.values[c];
                    b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeFloat, cf[c], cv.u });
                }
                baseVal = b.allocId();
                b.emitInst(b.typesConstantsGlobals, SpvOpConstantComposite, { typeV4Float, baseVal, cf[0], cf[1], cf[2], cf[3] });
            } else {
                /* Load from UBO */
                uint32_t regConstId = b.allocId();
                b.emitInst(b.typesConstantsGlobals, SpvOpConstant, { typeInt, regConstId, src.regNum });
                uint32_t elemPtr = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpAccessChain, { ptrUniformV4Float, elemPtr, uboBlockVar, intConsts[0], regConstId });
                baseVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, baseVal, elemPtr });
            }
            }
        } else if (src.regType == D3DSPR_MISCTYPE) {
            /* SVGA3D misc registers (PS only): 0 = vPos (gl_FragCoord),
             * 1 = vFace (gl_FrontFacing, +1 front / -1 back per D3D
             * convention). Mesa emits these for FRAGCOORD/FACE system
             * values; without this case every FragCoord-reading shader
             * failed translation and aborted its whole FIFO batch. */
            if (isVS) {
                outError = "MISCTYPE source register has no vertex-shader representation";
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                return const0_v4;
            }
            if (src.regNum == 0) {
                if (!psInFragCoord) {
                    outError = "vPos read was not recorded during validation";
                    transError = true;
                    transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                    return const0_v4;
                }
                uint32_t fcVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, fcVal, psInFragCoord });
                /* Deliver SVGA vPos semantics (integer pixel coords):
                 * FragCoord holds pixel centers, so subtract the half
                 * texel; guest position fixups add it back themselves. */
                baseVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFSub, { typeV4Float, baseVal, fcVal, constVPosBias_v4 });
            } else if (src.regNum == 1) {
                if (!psInFrontFacing) {
                    outError = "vFace read was not recorded during validation";
                    transError = true;
                    transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                    return const0_v4;
                }
                uint32_t faceBool = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, { typeBool, faceBool, psInFrontFacing });
                uint32_t faceVec = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Bool, faceVec, faceBool, faceBool, faceBool, faceBool });
                baseVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSelect, { typeV4Float, baseVal, faceVec, const1_v4, constNeg1_v4 });
            } else {
                std::ostringstream ss;
                ss << "Unsupported MISCTYPE source register: " << src.regNum;
                outError = ss.str();
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                return const0_v4;
            }
        } else if (src.regType == D3DSPR_PREDICATE) {
            /* Predicate register read as float: 1.0 where true, else 0.0. */
            if (src.regNum >= 4) {
                outError = "Predicate register index out of range (p0-p3 supported)";
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                return const0_v4;
            }
            uint32_t predVec = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Bool, predVec, predVars[src.regNum] });
            baseVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpSelect, { typeV4Float, baseVal, predVec, const1_v4, const0_v4 });
        } else if (src.regType == D3DSPR_LOOP) {
            /* Loop register aL of the innermost enclosing loop:
             * aL.x = current counter (start + index*step), aL.y = remaining
             * iterations, per the D3D9 loop-register definition. */
            const CtrlFrame *loopFrame = nullptr;
            for (auto it = ctrlStack.rbegin(); it != ctrlStack.rend(); ++it) {
                if (it->isLoop) { loopFrame = &(*it); break; }
            }
            if (!loopFrame) {
                outError = "Loop register read outside any loop body";
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                return const0_v4;
            }
            uint32_t ctrVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeInt, ctrVal, loopFrame->ctrVar });
            uint32_t idxVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeInt, idxVal, loopFrame->idxVar });
            uint32_t remVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpISub, { typeInt, remVal, loopFrame->countId, idxVal });
            uint32_t ctrF = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpConvertSToF, { typeFloat, ctrF, ctrVal });
            uint32_t remF = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpConvertSToF, { typeFloat, remF, remVal });
            baseVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, baseVal, ctrF, remF, const0_f, const0_f });
        } else if (src.regType==D3DSPR_CONSTINT || src.regType==D3DSPR_CONSTBOOL) {
            uint32_t integer=emitIntegerConstant(src.regNum,src.regType==D3DSPR_CONSTBOOL);
            baseVal=b.allocId();
            b.emitInst(b.functionDefinitions,SpvOpConvertSToF,{typeV4Float,baseVal,integer});
        } else {
            /* ADDR-as-source is handled by the TEXTURE branch above; anything
             * reaching here (bool constants, sampler-as-source, output
             * registers) has no representation. */
            std::ostringstream ss;
            ss << "Unsupported D3D9 source register type: " << src.regType;
            outError = ss.str();
            transError = true;
            transErrorCode = SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
            return const0_v4;
        }

        /* Swizzle */
        uint32_t swizVal = baseVal;
        if (src.swizzle[0] != 0 || src.swizzle[1] != 1 || src.swizzle[2] != 2 || src.swizzle[3] != 3) {
            swizVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {
                typeV4Float, swizVal, baseVal, baseVal,
                src.swizzle[0], src.swizzle[1], src.swizzle[2], src.swizzle[3]
            });
        }

        /* Source Modifier */
        uint32_t modVal = swizVal;
        if (src.srcMod == 1) { /* Negate */
            modVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpFNegate, { typeV4Float, modVal, swizVal });
        } else if (src.srcMod == 11) { /* Abs */
            modVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, modVal, glslSetId, GLSLstd450FAbs, swizVal });
        } else if (src.srcMod == 12) { /* AbsNeg */
            uint32_t absVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, absVal, glslSetId, GLSLstd450FAbs, swizVal });
            modVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpFNegate, { typeV4Float, modVal, absVal });
        }

        return modVal;
    };

    /* Helper: store vec4 value into destination register with write mask */
    auto emitStoreDest = [&](const ParsedDest &dst, uint32_t val, uint32_t predicate = 0) {
        uint32_t dstVar = 0;
        /* Mesa's SVGA backend can encode a DCL-declared output destination as
         * TEMP. Only apply this compatibility fallback if the shader never
         * explicitly writes that OUTPUT register: TEMP and OUTPUT register
         * numbers are independent, and real shaders commonly use both r0 and o0. */
        bool isDclOutput = (isVS && major >= 3 && dst.regType == D3DSPR_TEMP &&
                            outputRegToSemantic.find(dst.regNum) != outputRegToSemantic.end() &&
                            explicitVsOutputRegs.find(dst.regNum) == explicitVsOutputRegs.end());
        /* SM 3.0 VS without output DCLs: implicit outputs o0=position, o1=color.
         * Mesa encodes these as TEMP in MOV dst tokens. Treat reg 0 as
         * position, reg 1 as color — but only when the shader does not write
         * oPos explicitly (otherwise r0/r1 are genuine temporaries and o0 is
         * a real texcoord; see writesExplicitPosition). */
        bool isImplicitVsOutput = (isVS && major >= 3 && outputRegToSemantic.empty() &&
                                   !writesExplicitPosition &&
                                   dst.regType == D3DSPR_TEMP &&
                                   (dst.regNum == 0 || dst.regNum == 1) &&
                                   explicitVsOutputRegs.find(dst.regNum) == explicitVsOutputRegs.end());
        uint32_t effectiveRegType = (isDclOutput || isImplicitVsOutput) ? 6 : dst.regType;
        if (effectiveRegType == D3DSPR_TEMP) {
            if (dst.regNum >= 32) {
                outError = "Temporary register index out of range (r0-r31 supported)";
                transError = true;
                transErrorCode = SVGA3_VLKN_ERROR_INVALID_PARAM;
                return;
            }
            dstVar = rVars[dst.regNum];
        } else if (!isVS && effectiveRegType == D3DSPR_DEPTHOUT) {
            dstVar = outDepthVar;
        } else if (effectiveRegType == D3DSPR_RASTOUT) {
            dstVar = dst.regNum == 0 ? outPosVar : (dst.regNum == 2 ? outPointSizeVar : 0);
        } else if (effectiveRegType == D3DSPR_ATTROUT || effectiveRegType == D3DSPR_COLOROUT) {
            dstVar = outColorVar[dst.regNum < 4 ? dst.regNum : 0];
        } else if (effectiveRegType == 6) { /* D3DSPR_TEXCRDOUT (SM 1/2) or D3DSPR_OUTPUT (SM 3) */
            if (isVS) {
                if (major >= 3 && !outputRegToSemantic.empty()) {
                    auto it = outputRegToSemantic.find(dst.regNum);
                    if (it != outputRegToSemantic.end()) {
                        if (it->second.usage == 0 || it->second.usage == 9) { /* POSITION or POSITIONT */
                            dstVar = outPosVar;
                        } else if (it->second.usage == 4) { /* PSIZE */
                            dstVar = outPointSizeVar;
                        } else if (it->second.usage == 10) { /* COLOR */
                            dstVar = outColorVar[it->second.usageIndex < 4 ? it->second.usageIndex : 0];
                        } else if (it->second.usage == 5) { /* TEXCOORD */
                            dstVar = outTexCoordVar[it->second.usageIndex < 8 ? it->second.usageIndex : 0];
                        } else {
                            dstVar = outTexCoordVar[0];
                        }
                    } else {
                        dstVar = (dst.regNum == 0) ? outPosVar : (dst.regNum == 1 ? outColorVar[0] : outTexCoordVar[(dst.regNum >= 2 && dst.regNum - 2 < 8) ? (dst.regNum - 2) : 0]);
                    }
                } else if (isVS && major >= 3 && !writesExplicitPosition && dst.regNum <= 1) {
                    /* DCL-less SM 3.0 VS without an explicit oPos write:
                     * o0=position, o1=color (Mesa convention), whether encoded
                     * as TEMP (implicit outputs) or OUTPUT. If oPos IS written
                     * elsewhere, regtype-6 outputs are real texcoords (e.g.
                     * oT0) and keep the texcoord routing below.
                     * The old code routed these to texcoord shadows, so the
                     * Position/color outputs kept only their decorations while
                     * the actual values went to Location 2/3. */
                    dstVar = (dst.regNum == 0) ? outPosVar : outColorVar[0];
                } else {
                    dstVar = outTexCoordVar[dst.regNum < 8 ? dst.regNum : 0];
                }
            } else {
                dstVar = outColorVar[0];
            }
        }

        if (!dstVar) return;

        uint32_t finalVal = val;
        if ((dst.dstMod & 1) != 0) { /* _SAT (saturate: clamp float values to [0.0, 1.0]) */
            uint32_t satVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, satVal, glslSetId, GLSLstd450FClamp, val, const0_v4, const1_v4 });
            finalVal = satVal;
        }

        if (predicate) {
            uint32_t oldVal = b.allocId(), selected = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, oldVal, dstVar});
            b.emitInst(b.functionDefinitions, SpvOpSelect,
                {typeV4Float, selected, predicate, finalVal, oldVal});
            finalVal = selected;
        }

        if (dst.writeMask != 0x0F) {
            /* Masked write: shuffle old value and new value */
            uint32_t oldVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, oldVal, dstVar });

            uint32_t comps[4];
            for (int i = 0; i < 4; ++i) {
                if (dst.writeMask & (1 << i)) {
                    comps[i] = 4 + i; /* from finalVal */
                } else {
                    comps[i] = i;     /* from oldVal */
                }
            }
            uint32_t maskedVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {
                typeV4Float, maskedVal, oldVal, finalVal, comps[0], comps[1], comps[2], comps[3]
            });
            finalVal = maskedVal;
        }

        /* Direct3D 9 rasterizer clamps vertex shader color outputs (oD0/oD1) to [0.0, 1.0] */
        if (isVS && (dstVar == outColorVar[0] || dstVar == outColorVar[1] || dstVar == outColorVar[2] || dstVar == outColorVar[3])) {
            uint32_t satVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, satVal, glslSetId, GLSLstd450FClamp, finalVal, const0_v4, const1_v4 });
            finalVal = satVal;
        }

        if (dstVar == outPointSizeVar && (dst.writeMask & 1)) {
            uint32_t written = constTrue_v4b;
            if (predicate) {
                const uint32_t oldFlag = b.allocId();
                written = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Bool, oldFlag, pointWrittenVar});
                b.emitInst(b.functionDefinitions, SpvOpLogicalOr, {typeV4Bool, written, oldFlag, predicate});
            }
            b.emitInst(b.functionDefinitions, SpvOpStore, {pointWrittenVar, written});
        }

        b.emitInst(b.functionDefinitions, SpvOpStore, { dstVar, finalVal });
    };

    /* Instruction Translation Loop */
    pc = 1;
    while (pc < numTokens) {
        uint32_t instToken = tokens[pc];
        uint32_t op = instToken & 0xFFFF;

        if (op == D3DSIO_END) break;

        if (op == D3DSIO_COMMENT) {
            uint32_t count = (instToken >> 16) & 0x7FFF;
            if (1 + count > numTokens - pc) {
                outError = "Truncated D3DSIO_COMMENT instruction";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            pc += 1 + count;
            continue;
        }

        if (op == D3DSIO_DEF) {
            pc += 6;
            continue;
        }

        if (op == D3DSIO_DEFI) {
            pc += 6;
            continue;
        }

        if (op == D3DSIO_DCL) {
            pc += 3;
            continue;
        }

        uint32_t instLen = (instToken >> 24) & 0x0F;

        /* Fail-closed instruction sizing: determine how many parameter tokens
         * this instruction reads and verify they are all present before the
         * translation switch touches them. */
        uint32_t paramCount = instLen;
        bool destOnlyTex = (op == D3DSIO_TEX) && isDestOnlyTex(tokens, pc, numTokens, instLen);
        if (destOnlyTex) {
            paramCount = 1; /* SM 1.x dest-only `tex t#`: destination only */
        } else if (op == D3DSIO_TEX) {
            if (instLen == 0) {
                paramCount = 3; /* dest + coord + sampler */
            } else if (instLen == 1) {
                paramCount = 2; /* dest + coord, sampler implied by dest */
            } else {
                paramCount = 3; /* dest + coord + sampler */
            }
        } else if (paramCount == 0) {
            /* SM 1.x fallback parameter counts (length field is 0). */
            switch (op) {
                case D3DSIO_NOP:
                case D3DSIO_ELSE: case D3DSIO_ENDIF:
                case D3DSIO_ENDLOOP: case D3DSIO_BREAK: paramCount = 0; break;
                case D3DSIO_TEXKILL: case D3DSIO_IF: paramCount = 1; break;
                case D3DSIO_MOVA: case D3DSIO_MOV:
                case D3DSIO_RCP:
                case D3DSIO_RSQ:
                case D3DSIO_ABS:
                case D3DSIO_EXP:
                case D3DSIO_SINCOS:
                case D3DSIO_LOOP:
                case D3DSIO_IFC:
                case D3DSIO_FRC: paramCount = 2; break;
                case D3DSIO_ADD:
                case D3DSIO_SUB:
                case D3DSIO_MUL:
                case D3DSIO_DP3:
                case D3DSIO_DP4:
                case D3DSIO_MIN:
                case D3DSIO_MAX:
                case D3DSIO_SLT: case D3DSIO_SGE:
                case D3DSIO_SETP:
                case D3DSIO_POW:
                case D3DSIO_M4x4: paramCount = 3; break;
                case D3DSIO_MAD:
                case D3DSIO_LRP:
                case D3DSIO_CMP: paramCount = 4; break;
                default: paramCount = 0; break;
            }
        }
        if (paramCount >= numTokens - pc) {
            outError = "Truncated shader instruction: parameter tokens exceed bytecode length";
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        /* Declared-length vs consumed-operand-count mismatch: the switch
         * below consumes the opcode's NATURAL operand count, but paramCount
         * above is the DECLARED length. If declared < natural (e.g. ADD
         * with instLen=1), the switch would read past the validated range.
         * Validate the max of both. */
        uint32_t naturalCount = 0;
        switch (op) {
            case D3DSIO_NOP:
            case D3DSIO_ELSE: case D3DSIO_ENDIF:
            case D3DSIO_ENDLOOP: case D3DSIO_BREAK: naturalCount = 0; break;
            case D3DSIO_TEXKILL: case D3DSIO_IF: naturalCount = 1; break;
            case D3DSIO_MOVA: case D3DSIO_MOV:
            case D3DSIO_RCP:
            case D3DSIO_RSQ:
            case D3DSIO_ABS:
            case D3DSIO_EXP:
            case D3DSIO_LOOP:
            case D3DSIO_IFC:
            case D3DSIO_FRC: naturalCount = 2; break;
            case D3DSIO_SINCOS: naturalCount = major == 2 ? 4 : 2; break;
            case D3DSIO_ADD:
            case D3DSIO_SUB:
            case D3DSIO_MUL:
            case D3DSIO_DP3:
            case D3DSIO_DP4:
            case D3DSIO_MIN:
            case D3DSIO_MAX:
            case D3DSIO_SLT: case D3DSIO_SGE:
            case D3DSIO_SETP:
            case D3DSIO_POW:
            case D3DSIO_TEXLDL:
            case D3DSIO_M4x4: naturalCount = 3; break;
            case D3DSIO_MAD:
            case D3DSIO_LRP:
            case D3DSIO_CMP: naturalCount = 4; break;
            case D3DSIO_TEX: naturalCount = paramCount; break;
            default: naturalCount = paramCount; break;
        }
        /* A predicated instruction carries one extra operand token (the
         * predicate, right after the destination); pass 1 already verified
         * the declared length includes it. */
        if (instToken & (1u << 28)) {
            naturalCount += 1;
        }
        uint32_t checkCount = (naturalCount > paramCount) ? naturalCount : paramCount;
        if (checkCount >= numTokens - pc) {
            outError = "Truncated shader instruction: parameter tokens exceed bytecode length";
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        /* Operand tokens must carry the parameter-token high bit; otherwise
         * parseDest/parseSrc would leave the parsed struct uninitialized. */
        for (uint32_t k = 1; k <= checkCount; ++k) {
            if ((tokens[pc + k] & 0x80000000) == 0) {
                outError = "Malformed shader operand token";
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
        }

        switch (op) {
            case D3DSIO_MOVA: {
                ParsedDest dst; ParsedSrc src;
                if (!isVS || !parseDest(tokens[pc + 1], dst) || dst.regType != D3DSPR_ADDR || dst.regNum != 0 || dst.dstMod) {
                    outError = "MOVA requires vertex address register a0";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                parseOperand(pc + 2, src);
                uint32_t value = emitLoadSrc(src), rounded = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, {typeV4Float, rounded, glslSetId, GLSLstd450RoundEven, value});
                uint32_t oldValue = b.allocId(), masked = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, oldValue, addressVar});
                b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {typeV4Float, masked, oldValue, rounded,
                    (dst.writeMask & 1) ? 4u : 0u, (dst.writeMask & 2) ? 5u : 1u,
                    (dst.writeMask & 4) ? 6u : 2u, (dst.writeMask & 8) ? 7u : 3u});
                b.emitInst(b.functionDefinitions, SpvOpStore, {addressVar, masked});
                break;
            }
            case D3DSIO_MOV: {
                ParsedDest dst;
                parseDest(tokens[pc + 1], dst);
                uint32_t val, predicate = 0;
                if (instToken & (1u << 28)) {
                    /* Predicated MOV: operands are [dst, predicate, src].
                     * Pass 1 verified the predicate token names p0..p3.
                     * The destination keeps its old value in every component
                     * whose predicate component is false. Output shadow
                     * registers preserve their previous values as well. */
                    ParsedSrc pred, src;
                    parseOperand(pc + 2, pred);
                    parseOperand(pc + 3, src);
                    const bool writable = dst.regType == D3DSPR_TEMP ||
                        (isVS && (dst.regType == D3DSPR_OUTPUT || dst.regType == D3DSPR_RASTOUT || dst.regType == D3DSPR_ATTROUT)) ||
                        (!isVS && dst.regType == D3DSPR_COLOROUT && dst.regNum == 0);
                    if (!writable) {
                        outError = "Invalid predicated MOV destination";
                        return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                    }
                    uint32_t predVec = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Bool, predVec, predVars[pred.regNum] });
                    if (pred.swizzle[0] != 0 || pred.swizzle[1] != 1 ||
                        pred.swizzle[2] != 2 || pred.swizzle[3] != 3) {
                        uint32_t shuf = b.allocId();
                        b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {
                            typeV4Bool, shuf, predVec, predVec,
                            pred.swizzle[0], pred.swizzle[1], pred.swizzle[2], pred.swizzle[3] });
                        predVec = shuf;
                    }
                    if (tokens[pc + 2] & (1u << 13)) {
                        uint32_t neg = b.allocId();
                        b.emitInst(b.functionDefinitions, SpvOpLogicalNot, { typeV4Bool, neg, predVec });
                        predVec = neg;
                    }
                    val = emitLoadSrc(src);
                    predicate = predVec;
                } else {
                    ParsedSrc src;
                    parseOperand(pc + 2, src);
                    val = emitLoadSrc(src);
                }
                emitStoreDest(dst, val, predicate);
                break;
            }
            case D3DSIO_SETP: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                if (dst.regType != D3DSPR_PREDICATE || dst.regNum >= 4) {
                    outError = "SETP destination is not a supported predicate register";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                SpvOp cmpOp = relopVecOp((instToken >> 16) & 0xF);
                if (cmpOp == SpvOpNop) {
                    outError = "Unsupported SETP comparison function";
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                }
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t cmp = b.allocId();
                b.emitInst(b.functionDefinitions, cmpOp, { typeV4Bool, cmp, v0, v1 });
                if (dst.writeMask == 0x0F) {
                    b.emitInst(b.functionDefinitions, SpvOpStore, { predVars[dst.regNum], cmp });
                } else {
                    uint32_t oldVal = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Bool, oldVal, predVars[dst.regNum] });
                    uint32_t comps[4];
                    for (int i = 0; i < 4; ++i) {
                        comps[i] = (dst.writeMask & (1 << i)) ? (uint32_t)(4 + i) : (uint32_t)i;
                    }
                    uint32_t merged = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {
                        typeV4Bool, merged, oldVal, cmp, comps[0], comps[1], comps[2], comps[3] });
                    b.emitInst(b.functionDefinitions, SpvOpStore, { predVars[dst.regNum], merged });
                }
                break;
            }
            case D3DSIO_LOOP: {
                ParsedDest aL;
                ParsedSrc iSrc;
                parseDest(tokens[pc + 1], aL);
                parseOperand(pc + 2, iSrc);
                (void)aL;
                if (iSrc.regType != D3DSPR_CONSTINT) {
                    outError = "LOOP operand is not an integer-constant register";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                if (iSrc.regNum>=16) { outError="LOOP integer constant index out of range"; return SVGA3_VLKN_ERROR_INVALID_PARAM; }
                uint32_t depth = 0;
                for (const auto &f : ctrlStack) {
                    if (f.isLoop) ++depth;
                }
                if (depth >= 8) {
                    outError = "LOOP nesting deeper than 8 is not supported";
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                }
                CtrlFrame fr;
                fr.isLoop = true;
                auto defiIt=defIntConstants.find(iSrc.regNum);
                if (defiIt!=defIntConstants.end() && defiIt->second.values[0]>0 && defiIt->second.values[2]==0) {
                    outError="LOOP has zero step"; return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                uint32_t parameters=emitIntegerConstant(iSrc.regNum);
                fr.countId=b.allocId(); fr.startId=b.allocId(); fr.stepId=b.allocId();
                b.emitInst(b.functionDefinitions,SpvOpCompositeExtract,{typeInt,fr.countId,parameters,0});
                b.emitInst(b.functionDefinitions,SpvOpCompositeExtract,{typeInt,fr.startId,parameters,1});
                b.emitInst(b.functionDefinitions,SpvOpCompositeExtract,{typeInt,fr.stepId,parameters,2});
                fr.ctrVar = loopCtrVars[depth];
                fr.idxVar = loopIdxVars[depth];
                fr.headerLabel = b.allocId();
                fr.mergeLabel = b.allocId();
                fr.continueLabel = b.allocId();
                uint32_t bodyLabel = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpStore, { fr.ctrVar, fr.startId });
                b.emitInst(b.functionDefinitions, SpvOpStore, { fr.idxVar, const0_i });
                b.emitInst(b.functionDefinitions, SpvOpBranch, { fr.headerLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { fr.headerLabel });
                /* The loop condition is evaluated at the top of the header
                 * block, BEFORE OpLoopMerge: the merge instruction must be
                 * the second-to-last instruction of its block, and the
                 * continue block's back-edge must target this header. */
                uint32_t idxVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, { typeInt, idxVal, fr.idxVar });
                uint32_t cond = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSLessThan, { typeBool, cond, idxVal, fr.countId });
                b.emitInst(b.functionDefinitions, SpvOpLoopMerge, { fr.mergeLabel, fr.continueLabel, 0 });
                b.emitInst(b.functionDefinitions, SpvOpBranchConditional, { cond, bodyLabel, fr.mergeLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { bodyLabel });
                ctrlStack.push_back(fr);
                break;
            }
            case D3DSIO_ENDLOOP: {
                if (ctrlStack.empty() || !ctrlStack.back().isLoop) {
                    outError = "ENDLOOP without a matching LOOP";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                CtrlFrame fr = ctrlStack.back();
                ctrlStack.pop_back();
                b.emitInst(b.functionDefinitions, SpvOpBranch, { fr.continueLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { fr.continueLabel });
                uint32_t ctrVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, { typeInt, ctrVal, fr.ctrVar });
                uint32_t ctrNext = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpIAdd, { typeInt, ctrNext, ctrVal, fr.stepId });
                b.emitInst(b.functionDefinitions, SpvOpStore, { fr.ctrVar, ctrNext });
                uint32_t idxVal = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, { typeInt, idxVal, fr.idxVar });
                uint32_t idxNext = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpIAdd, { typeInt, idxNext, idxVal, intConst(1) });
                b.emitInst(b.functionDefinitions, SpvOpStore, { fr.idxVar, idxNext });
                b.emitInst(b.functionDefinitions, SpvOpBranch, { fr.headerLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { fr.mergeLabel });
                break;
            }
            case D3DSIO_TEXKILL: {
                if (outHasBytecodeKill) *outHasBytecodeKill = true;
                ParsedDest dst;
                parseDest(tokens[pc + 1], dst);
                if (isVS || major < 2 ||
                    (dst.regType != D3DSPR_TEMP && dst.regType != D3DSPR_TEXTURE)) {
                    outError = "TEXKILL requires a pixel shader temporary or texture register";
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                }
                ParsedSrc src{};
                src.regType = dst.regType;
                src.regNum = dst.regNum;
                for (uint32_t i = 0; i < 4; ++i) src.swizzle[i] = i;
                uint32_t value = emitLoadSrc(src);
                uint32_t negatives = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFOrdLessThan,
                    {typeV4Bool, negatives, value, const0_v4});
                // texkill tests the first three components, not the write mask.
                // https://learn.microsoft.com/windows/win32/direct3dhlsl/texkill---ps
                uint32_t cond = 0;
                for (uint32_t i = 0; i < 3; ++i) {
                    uint32_t component = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpCompositeExtract,
                        {typeBool, component, negatives, i});
                    if (!cond) cond = component;
                    else {
                        uint32_t combined = b.allocId();
                        b.emitInst(b.functionDefinitions, SpvOpLogicalOr,
                            {typeBool, combined, cond, component});
                        cond = combined;
                    }
                }
                uint32_t killLabel = b.allocId(), mergeLabel = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSelectionMerge, {mergeLabel, 0});
                b.emitInst(b.functionDefinitions, SpvOpBranchConditional,
                    {cond, killLabel, mergeLabel});
                b.emitInst(b.functionDefinitions, SpvOpLabel, {killLabel});
                b.emitInst(b.functionDefinitions, SpvOpKill, {});
                b.emitInst(b.functionDefinitions, SpvOpLabel, {mergeLabel});
                break;
            }
            case D3DSIO_IFC: {
                ParsedSrc s0, s1;
                parseOperand(pc + 1, s0);
                parseOperand(pc + 2, s1);
                SpvOp cmpOp = relopVecOp((instToken >> 16) & 0xF);
                if (cmpOp == SpvOpNop) {
                    outError = "Unsupported IFC comparison function";
                    return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                }
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                /* IFC compares one component (post-swizzle component 0) of
                 * each operand as a scalar condition. */
                uint32_t cmpVec = b.allocId();
                b.emitInst(b.functionDefinitions, cmpOp, { typeV4Bool, cmpVec, v0, v1 });
                uint32_t cond = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeBool, cond, cmpVec, 0 });
                CtrlFrame fr;
                fr.isLoop = false;
                fr.mergeLabel = b.allocId();
                fr.elseLabel = b.allocId();
                uint32_t thenLabel = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSelectionMerge, { fr.mergeLabel, 0 });
                b.emitInst(b.functionDefinitions, SpvOpBranchConditional, { cond, thenLabel, fr.elseLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { thenLabel });
                ctrlStack.push_back(fr);
                break;
            }
            case D3DSIO_IF: {
                ParsedSrc s0;
                parseOperand(pc + 1, s0);
                uint32_t cond=b.allocId();
                if (s0.regType==D3DSPR_CONSTBOOL && s0.regNum<16) {
                    uint32_t values=emitIntegerConstant(s0.regNum,true),value=b.allocId();
                    b.emitInst(b.functionDefinitions,SpvOpCompositeExtract,{typeInt,value,values,s0.swizzle[0]});
                    b.emitInst(b.functionDefinitions,SpvOpINotEqual,{typeBool,cond,value,const0_i});
                    if (s0.srcMod==13) {
                        uint32_t inverse=b.allocId(); b.emitInst(b.functionDefinitions,SpvOpLogicalNot,{typeBool,inverse,cond}); cond=inverse;
                    } else if (s0.srcMod) { outError="Unsupported boolean modifier"; return SVGA3_VLKN_ERROR_INVALID_PARAM; }
                } else if (s0.regType==D3DSPR_PREDICATE && s0.regNum<4) {
                    uint32_t predVec=b.allocId();
                    b.emitInst(b.functionDefinitions,SpvOpLoad,{typeV4Bool,predVec,predVars[s0.regNum]});
                    b.emitInst(b.functionDefinitions,SpvOpCompositeExtract,{typeBool,cond,predVec,s0.swizzle[0]});
                } else {
                    outError="IF requires a predicate or boolean constant"; return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                }
                CtrlFrame fr;
                fr.isLoop = false;
                fr.mergeLabel = b.allocId();
                fr.elseLabel = b.allocId();
                uint32_t thenLabel = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSelectionMerge, { fr.mergeLabel, 0 });
                b.emitInst(b.functionDefinitions, SpvOpBranchConditional, { cond, thenLabel, fr.elseLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { thenLabel });
                ctrlStack.push_back(fr);
                break;
            }
            case D3DSIO_ELSE: {
                if (ctrlStack.empty() || ctrlStack.back().isLoop || ctrlStack.back().elseSeen) {
                    outError = "ELSE without a matching IF";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                CtrlFrame &fr = ctrlStack.back();
                b.emitInst(b.functionDefinitions, SpvOpBranch, { fr.mergeLabel });
                b.emitInst(b.functionDefinitions, SpvOpLabel, { fr.elseLabel });
                fr.elseSeen = true;
                break;
            }
            case D3DSIO_ENDIF: {
                if (ctrlStack.empty() || ctrlStack.back().isLoop) {
                    outError = "ENDIF without a matching IF";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                CtrlFrame fr = ctrlStack.back();
                ctrlStack.pop_back();
                b.emitInst(b.functionDefinitions, SpvOpBranch, { fr.mergeLabel });
                if (!fr.elseSeen) {
                    /* The branch-conditional's false edge targeted elseLabel;
                     * with no ELSE body it is an empty fall-through block. */
                    b.emitInst(b.functionDefinitions, SpvOpLabel, { fr.elseLabel });
                    b.emitInst(b.functionDefinitions, SpvOpBranch, { fr.mergeLabel });
                }
                b.emitInst(b.functionDefinitions, SpvOpLabel, { fr.mergeLabel });
                break;
            }
            case D3DSIO_BREAK: {
                uint32_t mergeLabel = 0;
                for (auto it = ctrlStack.rbegin(); it != ctrlStack.rend(); ++it) {
                    if (it->isLoop) { mergeLabel = it->mergeLabel; break; }
                }
                if (mergeLabel == 0) {
                    outError = "BREAK outside any loop";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                b.emitInst(b.functionDefinitions, SpvOpBranch, { mergeLabel });
                /* Anything up to the enclosing construct's close is
                 * unreachable; it still needs a well-formed block. */
                uint32_t deadLabel = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLabel, { deadLabel });
                break;
            }
            case D3DSIO_ADD: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFAdd, { typeV4Float, res, v0, v1 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_SUB: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFSub, { typeV4Float, res, v0, v1 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_MUL: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFMul, { typeV4Float, res, v0, v1 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_MAD: {
                ParsedDest dst;
                ParsedSrc s0, s1, s2;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                parseOperand(pc + 4, s2);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t v2 = emitLoadSrc(s2);
                uint32_t mul = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFMul, { typeV4Float, mul, v0, v1 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFAdd, { typeV4Float, res, mul, v2 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_DP3: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t v0_xyz = b.allocId();
                uint32_t v1_xyz = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, { typeV3Float, v0_xyz, v0, v0, 0, 1, 2 });
                b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, { typeV3Float, v1_xyz, v1, v1, 0, 1, 2 });
                uint32_t dot = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpDot, { typeFloat, dot, v0_xyz, v1_xyz });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, dot, dot, dot, dot });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_DP4: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t dot = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpDot, { typeFloat, dot, v0, v1 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, dot, dot, dot, dot });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_M4x4: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t vec = emitLoadSrc(s0);

                uint32_t dots[4];
                for (uint32_t r = 0; r < 4; ++r) {
                    ParsedSrc rowSrc = s1;
                    rowSrc.regNum = s1.regNum + r;
                    uint32_t rowVal = emitLoadSrc(rowSrc);
                    dots[r] = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpDot, { typeFloat, dots[r], vec, rowVal });
                }
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, dots[0], dots[1], dots[2], dots[3] });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_MIN: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, res, glslSetId, GLSLstd450FMin, v0, v1 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_MAX: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, res, glslSetId, GLSLstd450FMax, v0, v1 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_RCP: {
                ParsedDest dst;
                ParsedSrc s0;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t x0 = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, x0, v0, 0 });
                uint32_t rcp = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFDiv, { typeFloat, rcp, const1_f, x0 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, rcp, rcp, rcp, rcp });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_RSQ: {
                ParsedDest dst;
                ParsedSrc s0;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t x0 = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, x0, v0, 0 });
                uint32_t absolute = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, {typeFloat, absolute, glslSetId, GLSLstd450FAbs, x0});
                uint32_t rsq = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeFloat, rsq, glslSetId, GLSLstd450InverseSqrt, absolute });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, rsq, rsq, rsq, rsq });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_ABS: {
                ParsedDest dst;
                ParsedSrc s0;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, res, glslSetId, GLSLstd450FAbs, v0 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_LRP: {
                ParsedDest dst;
                ParsedSrc s0, s1, s2;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                parseOperand(pc + 4, s2);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t v2 = emitLoadSrc(s2);
                /* D3D LRP: dest = src0 * (src1 - src2) + src2 == mix(src2, src1, src0) */
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, res, glslSetId, GLSLstd450FMix, v2, v1, v0 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_FRC: {
                ParsedDest dst;
                ParsedSrc s0;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeV4Float, res, glslSetId, GLSLstd450Fract, v0 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_CMP: {
                ParsedDest dst;
                ParsedSrc s0, s1, s2;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                parseOperand(pc + 4, s2);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                uint32_t v2 = emitLoadSrc(s2);
                /* dest = (src0 >= 0.0) ? src1 : src2 */
                uint32_t cmp = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpFOrdGreaterThanEqual, { typeV4Bool, cmp, v0, const0_v4 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSelect, { typeV4Float, res, cmp, v1, v2 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_SLT: case D3DSIO_SGE: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                /* Ordered component comparisons produce 1.0 or 0.0. */
                uint32_t cmp = b.allocId();
                b.emitInst(b.functionDefinitions, op == D3DSIO_SLT ? SpvOpFOrdLessThan : SpvOpFOrdGreaterThanEqual, { typeV4Bool, cmp, v0, v1 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpSelect, { typeV4Float, res, cmp, const1_v4, const0_v4 });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_EXP: {
                ParsedDest dst;
                ParsedSrc s0;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                uint32_t v0 = emitLoadSrc(s0);
                /* D3D EXP: 2^(src.x), replicated to all components */
                uint32_t x0 = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, x0, v0, 0 });
                uint32_t ex = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeFloat, ex, glslSetId, GLSLstd450Exp2, x0 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, ex, ex, ex, ex });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_POW: {
                ParsedDest dst;
                ParsedSrc s0, s1;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                parseOperand(pc + 3, s1);
                uint32_t v0 = emitLoadSrc(s0);
                uint32_t v1 = emitLoadSrc(s1);
                /* D3D POW: (src0.x)^(src1.x), replicated to all components */
                uint32_t x0 = b.allocId();
                uint32_t x1 = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, x0, v0, 0 });
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, x1, v1, 0 });
                uint32_t absolute = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, {typeFloat, absolute, glslSetId, GLSLstd450FAbs, x0});
                uint32_t pw = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeFloat, pw, glslSetId, GLSLstd450Pow, absolute, x1 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, pw, pw, pw, pw });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_SINCOS: {
                ParsedDest dst;
                ParsedSrc s0;
                parseDest(tokens[pc + 1], dst);
                parseOperand(pc + 2, s0);
                uint32_t v0 = emitLoadSrc(s0);
                /* SM3 SINCOS: dest.x = cos(src.x), dest.y = sin(src.x);
                 * z/w follow TGSI SCS (0.0, 1.0); the dest write mask
                 * merge in emitStoreDest decides what actually lands. */
                uint32_t x0 = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, x0, v0, 0 });
                uint32_t cv = b.allocId();
                uint32_t sv = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeFloat, cv, glslSetId, GLSLstd450Cos, x0 });
                b.emitInst(b.functionDefinitions, SpvOpExtInst, { typeFloat, sv, glslSetId, GLSLstd450Sin, x0 });
                uint32_t res = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, res, cv, sv, const0_f, const1_f });
                emitStoreDest(dst, res);
                break;
            }
            case D3DSIO_TEX: case D3DSIO_TEXLDL: {
                ParsedDest dst;
                parseDest(tokens[pc + 1], dst);

                uint32_t coord;
                uint32_t samplerIdx;
                if (destOnlyTex) {
                    /* SM 1.x `tex t#`: sample the stage with the interpolator
                     * texture coordinates; there is no source operand. */
                    if (isVS) {
                        outError = "Dest-only tex is not supported in vertex shaders";
                        return SVGA3_VLKN_ERROR_UNSUPPORTED_SHADER;
                    }
                    samplerIdx = (dst.regNum < 8) ? dst.regNum : 0;
                    coord = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, coord, psInTexCoords[samplerIdx] });
                } else {
                    ParsedSrc s0;
                    parseOperand(pc + 2, s0);
                    coord = emitLoadSrc(s0);
                    if (instLen >= 2) {
                        ParsedSrc s1;
                        parseOperand(pc + 3, s1);
                        samplerIdx = (s1.regNum < 16) ? s1.regNum : 0;
                    } else {
                        samplerIdx = (dst.regNum < 8) ? dst.regNum : 0;
                    }
                }
                const uint32_t controls = (tokens[pc] >> 16) & 0xFF;
                const bool explicitLod = op == D3DSIO_TEXLDL;
                if (controls > (explicitLod ? 0u : 2u)) {
                    outError = "Invalid TEX sampling controls";
                    return SVGA3_VLKN_ERROR_INVALID_PARAM;
                }
                uint32_t coordW = 0;
                if (controls || explicitLod) {
                    coordW = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, coordW, coord, 3});
                }
                if (controls == 1) {
                    const uint32_t denominator = b.allocId(), projected = b.allocId();
                    b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct,
                        {typeV4Float, denominator, coordW, coordW, coordW, coordW});
                    b.emitInst(b.functionDefinitions, SpvOpFDiv, {typeV4Float, projected, coord, denominator});
                    coord = projected;
                }
                const uint32_t uv = b.allocId();
                if (samplerDimensions[samplerIdx] == 2)
                    b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {typeV2Float, uv, coord, coord, 0, 1});
                else
                    b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, {typeV3Float, uv, coord, coord, 0, 1, 2});
                const uint32_t sampledImage = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpLoad, {samplerTypes[samplerIdx], sampledImage, samplerVars[samplerIdx]});
                auto sample = [&](uint32_t result) {
                    if (explicitLod)
                        b.emitInst(b.functionDefinitions, SpvOpImageSampleExplicitLod,
                            {typeV4Float, result, sampledImage, uv, 2, coordW}); /* Image Operands: Lod */
                    else if (controls == 2)
                        b.emitInst(b.functionDefinitions, SpvOpImageSampleImplicitLod,
                            {typeV4Float, result, sampledImage, uv, 1, coordW}); /* Image Operands: Bias */
                    else
                        b.emitInst(b.functionDefinitions, SpvOpImageSampleImplicitLod,
                            {typeV4Float, result, sampledImage, uv});
                };
                uint32_t sampled = b.allocId();
                if (depthSamplerMask & (1u << samplerIdx)) {
                    const uint32_t depthSample = b.allocId(), depth = b.allocId();
                    sample(depthSample);
                    b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, depth, depthSample, 0});
                    b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct,
                        {typeV4Float, sampled, depth, depth, depth, const1_f});
                } else sample(sampled);
                emitStoreDest(dst, sampled);
                break;
            }
            default:
                break;
        }

        /* Fail-closed: operand validation errors abort translation. */
        if (transError) {
            return transErrorCode;
        }

        /* Advance PC exactly as validated in pass 1. */
        uint32_t advance;
        if (instLen > 0) {
            advance = 1 + instLen;
        } else {
            switch (op) {
                case D3DSIO_NOP: advance = 1; break;
                case D3DSIO_SETP: advance = 4; break;
                case D3DSIO_LOOP:
                case D3DSIO_IFC: advance = 3; break;
                case D3DSIO_TEXKILL: case D3DSIO_IF: advance = 2; break;
                case D3DSIO_MOVA: case D3DSIO_MOV:
                case D3DSIO_RCP:
                case D3DSIO_RSQ:
                case D3DSIO_ABS:
                case D3DSIO_EXP:
                case D3DSIO_SINCOS:
                case D3DSIO_FRC: advance = 3; break;
                case D3DSIO_ADD:
                case D3DSIO_SUB:
                case D3DSIO_MUL:
                case D3DSIO_DP3:
                case D3DSIO_DP4:
                case D3DSIO_MIN:
                case D3DSIO_MAX:
                case D3DSIO_SLT: case D3DSIO_SGE:
                case D3DSIO_POW:
                case D3DSIO_TEXLDL:
                case D3DSIO_M4x4: advance = 4; break;
                case D3DSIO_TEX:
                    advance = destOnlyTex ? 2 : 4;
                    break;
                case D3DSIO_MAD:
                case D3DSIO_LRP:
                case D3DSIO_CMP: advance = 5; break;
                default: advance = 1; break;
            }
        }
        if (advance > numTokens - pc) {
            outError = "Truncated shader instruction: parameter tokens exceed bytecode length";
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        pc += advance;
    }

    /* Epilogue: copy outputs */
    if (isVS) {
        /* Store gl_Position = outPos */
        uint32_t posVal = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, posVal, outPosVar });

        /* Y-flip for Vulkan coordinate space: pos.y = -pos.y */
        uint32_t negPos = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpVectorShuffle, { typeV4Float, negPos, posVal, posVal, 0, 1, 2, 3 });
        uint32_t yVal = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, yVal, posVal, 1 });
        uint32_t negY = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFNegate, { typeFloat, negY, yVal });

        uint32_t xVal = b.allocId();
        uint32_t zVal = b.allocId();
        uint32_t wVal = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, xVal, posVal, 0 });
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, zVal, posVal, 2 });
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, wVal, posVal, 3 });

        uint32_t flippedPos = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpCompositeConstruct, { typeV4Float, flippedPos, xVal, negY, zVal, wVal });

        uint32_t posPtr = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpAccessChain, { ptrOutputV4Float, posPtr, vsGlPerVertex, intConsts[0] });
        b.emitInst(b.functionDefinitions, SpvOpStore, { posPtr, flippedPos });

        /* D3D9 point size: the shader's PSIZE output if written, otherwise the
         * POINTSIZE render state, clamped to [POINTSIZEMIN, POINTSIZEMAX]. */
        const uint32_t shaderSizeV = b.allocId(), shaderSize = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, shaderSizeV, outPointSizeVar});
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, shaderSize, shaderSizeV, 0});
        const uint32_t statePtr = b.allocId(), stateV = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpAccessChain, {ptrUniformV4Float, statePtr, uboBlockVar, intConsts[0], intConst(kShaderPointOffset)});
        b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, stateV, statePtr});
        const uint32_t stateSize = b.allocId(), minSize = b.allocId(), maxSize = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, stateSize, stateV, 0});
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, minSize, stateV, 1});
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, maxSize, stateV, 2});
        const uint32_t writtenV = b.allocId(), written = b.allocId(), chosen = b.allocId(), clamped = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Bool, writtenV, pointWrittenVar});
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeBool, written, writtenV, 0});
        b.emitInst(b.functionDefinitions, SpvOpSelect, {typeFloat, chosen, written, shaderSize, stateSize});
        /* Replace NaN/Inf before clamping. Test the exponent bits with integer
         * ops: float NaN checks may be optimised away without
         * SignedZeroInfNanPreserve, and FClamp of NaN is undefined. */
        const uint32_t expMask = b.allocId(), bits = b.allocId(), exponent = b.allocId(), nonFinite = b.allocId(), finite = b.allocId();
        b.emitInst(b.typesConstantsGlobals, SpvOpConstant, {typeUInt, expMask, 0x7f800000u});
        b.emitInst(b.functionDefinitions, SpvOpBitcast, {typeUInt, bits, chosen});
        b.emitInst(b.functionDefinitions, SpvOpBitwiseAnd, {typeUInt, exponent, bits, expMask});
        b.emitInst(b.functionDefinitions, SpvOpIEqual, {typeBool, nonFinite, exponent, expMask});
        b.emitInst(b.functionDefinitions, SpvOpSelect, {typeFloat, finite, nonFinite, minSize, chosen});
        b.emitInst(b.functionDefinitions, SpvOpExtInst, {typeFloat, clamped, glslSetId, GLSLstd450FClamp, finite, minSize, maxSize});
        /* The host makes min == max when only one size is valid (no
         * largePoints); emit it directly. */
        const uint32_t fixed = b.allocId(), pointSize = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdEqual, {typeBool, fixed, minSize, maxSize});
        b.emitInst(b.functionDefinitions, SpvOpSelect, {typeFloat, pointSize, fixed, minSize, clamped});
        uint32_t pointPtr = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpAccessChain, {ptrOutputFloat, pointPtr, vsGlPerVertex, intConsts[1]});
        b.emitInst(b.functionDefinitions, SpvOpStore, {pointPtr, pointSize});

        /* Store front and back color interpolants. */
        for (int c = 0; c < 4; ++c) {
            uint32_t colVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, colVal, outColorVar[c] });
            b.emitInst(b.functionDefinitions, SpvOpStore, { vsOutColor[c], colVal });
        }

        /* Store out_texcoord[0..7] */
        for (int t = 0; t < 8; ++t) {
            uint32_t texVal = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, texVal, outTexCoordVar[t] });
            b.emitInst(b.functionDefinitions, SpvOpStore, { vsOutTexCoords[t], texVal });
        }
    } else {
        /* Store out_color */
        uint32_t colVal = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpLoad, { typeV4Float, colVal, outColorVar[0] });

        /* Fixed-function alpha test emulation via specialization constants */
        uint32_t alphaVal = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, { typeFloat, alphaVal, colVal, 3 });

        uint32_t cmpLess = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdLessThan, { typeBool, cmpLess, alphaVal, specAlphaRef });
        uint32_t cmpEqual = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdEqual, { typeBool, cmpEqual, alphaVal, specAlphaRef });
        uint32_t cmpGreater = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdGreaterThan, { typeBool, cmpGreater, alphaVal, specAlphaRef });
        uint32_t cmpLessEqual = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdLessThanEqual, { typeBool, cmpLessEqual, alphaVal, specAlphaRef });
        uint32_t cmpGreaterEqual = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdGreaterThanEqual, { typeBool, cmpGreaterEqual, alphaVal, specAlphaRef });
        uint32_t cmpNotEqual = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpFOrdNotEqual, { typeBool, cmpNotEqual, alphaVal, specAlphaRef });

        uint32_t isFunc1 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc1, specAlphaFunc, const_u[1] });
        uint32_t isFunc2 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc2, specAlphaFunc, const_u[2] });
        uint32_t isFunc3 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc3, specAlphaFunc, const_u[3] });
        uint32_t isFunc4 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc4, specAlphaFunc, const_u[4] });
        uint32_t isFunc5 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc5, specAlphaFunc, const_u[5] });
        uint32_t isFunc6 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc6, specAlphaFunc, const_u[6] });
        uint32_t isFunc7 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpIEqual, { typeBool, isFunc7, specAlphaFunc, const_u[7] });

        uint32_t pass7 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, pass7, isFunc7, cmpGreaterEqual, constTrue_b });
        uint32_t pass6 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, pass6, isFunc6, cmpNotEqual, pass7 });
        uint32_t pass5 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, pass5, isFunc5, cmpGreater, pass6 });
        uint32_t pass4 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, pass4, isFunc4, cmpLessEqual, pass5 });
        uint32_t pass3 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, pass3, isFunc3, cmpEqual, pass4 });
        uint32_t pass2 = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, pass2, isFunc2, cmpLess, pass3 });
        uint32_t passVal = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelect, { typeBool, passVal, isFunc1, constFalse_b, pass2 });

        uint32_t testFail = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpLogicalNot, { typeBool, testFail, passVal });

        uint32_t isAlphaTestEnabled = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpINotEqual, { typeBool, isAlphaTestEnabled, specAlphaTestEnable, const_u[0] });

        uint32_t doKill = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpLogicalAnd, { typeBool, doKill, isAlphaTestEnabled, testFail });

        uint32_t killLabel = b.allocId(), mergeLabel = b.allocId();
        b.emitInst(b.functionDefinitions, SpvOpSelectionMerge, { mergeLabel, 0 });
        b.emitInst(b.functionDefinitions, SpvOpBranchConditional, { doKill, killLabel, mergeLabel });
        b.emitInst(b.functionDefinitions, SpvOpLabel, { killLabel });
        b.emitInst(b.functionDefinitions, SpvOpKill, {});
        b.emitInst(b.functionDefinitions, SpvOpLabel, { mergeLabel });

        for (uint32_t i = 0; i < 4; ++i) if (psOutColor[i]) {
            const uint32_t value = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, value, outColorVar[i]});
            uint32_t stored = value;
            if (alphaTargetMask & (1u << i)) {
                // ALPHA8 is backed by R8; preserve the shader's logical alpha.
                stored = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpVectorShuffle,
                    {typeV4Float, stored, value, value, 3, 3, 3, 3});
            } else if (alphaTargetMask & (1u << (4 + i))) {
                // LUMINANCE8_ALPHA8 is backed by R8G8: L from red, A in green.
                stored = b.allocId();
                b.emitInst(b.functionDefinitions, SpvOpVectorShuffle,
                    {typeV4Float, stored, value, value, 0, 3, 2, 3});
            }
            b.emitInst(b.functionDefinitions, SpvOpStore, {psOutColor[i], stored});
        }
        if (psOutDepth) {
            const uint32_t depthVector = b.allocId(), depth = b.allocId();
            b.emitInst(b.functionDefinitions, SpvOpLoad, {typeV4Float, depthVector, outDepthVar});
            b.emitInst(b.functionDefinitions, SpvOpCompositeExtract, {typeFloat, depth, depthVector, 0});
            b.emitInst(b.functionDefinitions, SpvOpStore, {psOutDepth, depth});
        }
    }

    b.emitInst(b.functionDefinitions, SpvOpReturn, {});
    b.emitInst(b.functionDefinitions, SpvOpFunctionEnd, {});

    outSpirv = b.assemble(b.getBound());
    /* Debug: dump SPIR-V to /tmp if SVGA3_VLKN_DUMP_SPIRV is set.
     * Useful for validating with spirv-val/spirv-dis. */
    if (getenv("SVGA3_VLKN_DUMP_SPIRV")) {
        char path[256];
        static int dumpIdx = 0;
        int idx = __sync_fetch_and_add(&dumpIdx, 1);
        snprintf(path, sizeof(path), "/tmp/spirv_dump_%d_%s.spv",
                 idx, isVS ? "vs" : "ps");
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(outSpirv.data(), sizeof(uint32_t), outSpirv.size(), f);
            fclose(f);
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

} // namespace svga3_vlkn
