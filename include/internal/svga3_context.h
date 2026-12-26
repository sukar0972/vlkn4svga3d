/*
 * SVGA3=VLKN - SVGA3D Context & Vulkan Pipeline State Tracker
 */

#ifndef ___SVGA3_CONTEXT_H___
#define ___SVGA3_CONTEXT_H___

#include <deque>
#include "svga3_vlkn.h"
#include "vlkn_backend.h"
#include "svga3_surface.h"
#include <unordered_map>
#include <vector>
#include <array>
#include <bitset>
#include <functional>
#include <map>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>

namespace svga3_vlkn {

/* Max stages and render targets supported by SVGA3D */
constexpr uint32_t SVGA3_MAX_RENDER_TARGETS = 4;
constexpr uint32_t SVGA3_MAX_TEXTURE_STAGES = 16;
constexpr uint32_t SVGA3_MAX_VERTEX_DECLS   = 32;
/* Security caps for guest-controlled draw parameters. */
constexpr uint32_t SVGA3_MAX_PRIMITIVES_PER_DRAW = 1u << 24; /* 16M primitives */
constexpr uint32_t SVGA3_MAX_VERTICES_PER_DRAW   = 1u << 24; /* 16M vertices */
constexpr uint32_t SVGA3_MAX_DECL_USAGE_INDEX    = 16;
constexpr size_t   SVGA3_MAX_SHADERS_PER_CONTEXT = 4096;
constexpr uint32_t SVGA3_MAX_CONTEXTS = 256;   /* vmwgfx allows 256 GB contexts */
constexpr uint32_t SVGA3_MAX_PRIMITIVE_RANGES = 4096;

struct RenderTargetBinding {
    uint32_t sid;
    uint32_t face;
    uint32_t mipmap;
};

struct TextureStageState {
    uint32_t sid;
    uint32_t addressU;
    uint32_t addressV;
    uint32_t addressW;
    uint32_t minFilter;
    uint32_t magFilter;
    uint32_t mipFilter;
    uint32_t maxAnisotropy;
    uint32_t minMipLevel;
    bool combinerEnabled;
    bool srgb;
    uint32_t borderColor;
    float    mipLodBias;
    VkSampler sampler;
    bool     samplerDirty;
};

struct Svga3Shader {
    uint32_t shid;
    SVGA3dShaderType type;
    std::vector<uint32_t> bytecode;
    VkShaderModule module;
    uint32_t inputLocationMask;
    bool hasFragmentSideEffects = true;
    bool hasBytecodeKill = false;
    bool writesDepth = false;
    std::array<uint32_t, 16> samplerDimensions = {};
    /* Pixel shaders are recompiled per depth-sampler mask. Bit N means stage N
     * was a depth texture when that variant was built. */
    std::unordered_map<uint32_t, VkShaderModule> depthVariants;
};

struct ShaderConstantBank {
    float floatConsts[256][4];
    int32_t intConsts[16][4];
    uint32_t boolConsts;
};

struct PipelineKey {
    uint32_t topology;
    uint32_t pretransformed;
    uint32_t fillMode;
    uint32_t depthClamp;
    uint32_t depthBiasEnable;
    uint32_t lineWidthBits;
    uint32_t cullMode;
    uint32_t depthTestEnable;
    uint32_t depthWriteEnable;
    uint32_t depthFunc;
    uint32_t blendEnable;
    uint32_t srcColorBlend;
    uint32_t dstColorBlend;
    uint32_t colorBlendEq;
    uint32_t srcAlphaBlend;
    uint32_t dstAlphaBlend;
    uint32_t alphaBlendEq;
    uint32_t stencilEnable;
    uint32_t stencilFunc;
    uint32_t stencilFail;
    uint32_t stencilZFail;
    uint32_t stencilPass;
    uint32_t stencilRef;
    uint32_t stencilMask;
    uint32_t stencilWriteMask;
    uint32_t stencil2Sided;
    uint32_t ccwStencilFunc;
    uint32_t ccwStencilFail;
    uint32_t ccwStencilZFail;
    uint32_t ccwStencilPass;
    uint32_t ccwStencilRef;
    uint32_t ccwStencilMask;
    uint32_t ccwStencilWriteMask;
    uint32_t colorWriteMask[4];
    uint32_t numVertexDecls;
    VkRenderPass renderPass;
    uint64_t vertexDeclHash;
    std::array<uint64_t, SVGA3_MAX_VERTEX_DECLS> vertexDecls;
    uint32_t boundVS;
    uint32_t boundPS;
    uint32_t ffTextureStage0;
    uint32_t depthSamplerMask;
    uint32_t alphaTargetMask;
    uint32_t opaqueTargetMask;
    uint32_t alphaTestEnable;
    uint32_t alphaFunc;
    uint32_t alphaRef;
    uint32_t pointSprite;

    bool operator==(const PipelineKey &other) const {
        return memcmp(this, &other, sizeof(PipelineKey)) == 0;
    }
};

static_assert(sizeof(PipelineKey) % sizeof(uint64_t) == 0, "PipelineKey size must be multiple of 8");

struct PipelineKeyHasher {
    size_t operator()(const PipelineKey &k) const {
        const uint64_t *ptr = reinterpret_cast<const uint64_t*>(&k);
        size_t h = 0xcbf29ce484222325ULL;
        for (size_t i = 0; i < sizeof(PipelineKey) / sizeof(uint64_t); ++i) {
            h = (h ^ ptr[i]) * 0x100000001b3ULL;
        }
        return h;
    }
};

struct FramebufferKey {
    std::array<uint32_t, 4> colorSid;
    uint32_t depthSid;
    VkRenderPass renderPass;
    std::array<VkImageView, 4> colorView;
    VkImageView depthView;
    uint32_t width;
    uint32_t height;

    bool operator==(const FramebufferKey &o) const {
        return colorSid == o.colorSid && depthSid == o.depthSid &&
               renderPass == o.renderPass &&
               colorView == o.colorView &&
               depthView == o.depthView &&
               width == o.width &&
               height == o.height;
    }
};

struct FramebufferKeyHasher {
    size_t operator()(const FramebufferKey &k) const {
        size_t h = 0xcbf29ce484222325ULL;
        h = (h ^ reinterpret_cast<uintptr_t>(k.renderPass)) * 0x100000001b3ULL;
        for (auto view : k.colorView) h = (h ^ reinterpret_cast<uintptr_t>(view)) * 0x100000001b3ULL;
        h = (h ^ reinterpret_cast<uintptr_t>(k.depthView)) * 0x100000001b3ULL;
        h = (h ^ (static_cast<size_t>(k.width) | (static_cast<size_t>(k.height) << 32))) * 0x100000001b3ULL;
        return h;
    }
};

class VlknContext {
public:
    VlknContext(VlknBackend *backend, VlknSurfaceManager *surfaceMgr, uint32_t cid);
    ~VlknContext();

    uint32_t cid() const { return m_cid; }
    bool isValid() const { return m_initValid; }

    /* Render States */
    Svga3VlknStatus setRenderState(SVGA3dRenderStateName state, uint32_t value);
    Svga3VlknStatus getRenderState(SVGA3dRenderStateName state, uint32_t *outValue) const;

    /* Render Targets */
    Svga3VlknStatus setRenderTarget(SVGA3dRenderTargetType type, uint32_t sid, uint32_t face, uint32_t mipmap);
    const RenderTargetBinding* getRenderTarget(SVGA3dRenderTargetType type) const;

    /* Texture Stages & Samplers */
    Svga3VlknStatus setTexture(uint32_t stage, uint32_t sid);
    Svga3VlknStatus setTextureStageState(uint32_t stage, SVGA3dTextureStateName name, uint32_t value);
    /* Guest-visible state as legacy SVGA3D command packets (id, size, body;
     * body cid set to 0), for saving a guest-backed context into its MOB.
     * Replaying them through the FIFO restores the state. */
    /* isGlobalShader names device-wide (guest-backed) shaders: those are
     * saved by ID only, never as a context-local copy. */
    void exportStateCommands(std::vector<uint32_t> &words,
                             const std::function<bool(uint32_t, SVGA3dShaderType)> &isGlobalShader) const;
    uint32_t getTexture(uint32_t stage) const {
        if (stage < SVGA3_MAX_TEXTURE_STAGES) return m_stages[stage].sid;
        return SVGA3D_INVALID_ID;
    }

    /* Viewport & Scissor */
    Svga3VlknStatus setViewport(const SVGA3dRect *rect);
    Svga3VlknStatus setScissorRect(const SVGA3dRect *rect);
private:
    Svga3VlknStatus setTextureImpl(uint32_t stage, uint32_t sid);
    Svga3VlknStatus setTextureStageStateImpl(uint32_t stage, SVGA3dTextureStateName name, uint32_t value);
    Svga3VlknStatus setViewportImpl(const SVGA3dRect *rect);
    Svga3VlknStatus setScissorRectImpl(const SVGA3dRect *rect);
    /* Raw guest values behind derived state, kept for exportStateCommands. */
    std::map<uint32_t, uint32_t> m_textureStateLog[SVGA3_MAX_TEXTURE_STAGES];
    bool m_viewportRectSet = false, m_scissorRectSet = false;
    SVGA3dRect m_viewportRect{}, m_scissorRect{};
public:
    const VkViewport& getViewport() const { return m_viewport; }
    /* Viewport actually submitted to Vulkan for rasterization.
     * SVGA3D's raster grid is anchored half a pixel off Vulkan's:
     * the guest emits D3D9 positions that assume fragment inputs are
     * evaluated at window points offset by (+0.5,-0.5) px (GL
     * orientation) from Vulkan pixel centers -- the same convention
     * that makes SVGA vPos integer pixel indices rather than centers.
     * Real SVGA hardware evaluates on that offset grid; Vulkan does
     * not, so unmodified positions land half a pixel off and every
     * varying (and coverage edge) is sampled at the wrong point.
     * Translating the viewport by (+0.5,+0.5) framebuffer px moves
     * geometry by the complementary amount, putting evaluation back
     * on the guest's grid. The shift is expressed in Vulkan's Y-down
     * framebuffer coordinates: the guest's GL-orientation -0.5 Y offset
     * appears as +0.5 here because this viewport keeps a positive
     * height (no negative-height Y-flip). If a Y-flip is ever
     * introduced, this shift and the translator's vPos subtract must
     * change together or the correction double-applies. m_viewport
     * itself keeps guest values:
     * scissor fallbacks and clear rects are integer pixel regions
     * in guest surface space and must not shift. */
    VkViewport rasterViewport() const {
        VkViewport v = m_viewport;
        v.x += 0.5f;
        v.y += 0.5f;
        return v;
    }
    const VkRect2D& getScissor() const { return m_scissor; }

    /* Transforms & Geometry */
    Svga3VlknStatus setTransform(SVGA3dTransformType type, const float matrix[16]);
    Svga3VlknStatus getTransform(SVGA3dTransformType type, float outMatrix[16]) const;

    /* ZRange */
    Svga3VlknStatus setZRange(const SVGA3dZRange *zRange);
    const SVGA3dZRange& getZRange() const { return m_zRange; }

    /* Clip Planes */
    Svga3VlknStatus setClipPlane(uint32_t index, const float plane[4]);
    Svga3VlknStatus getClipPlane(uint32_t index, float outPlane[4]) const;

    /* Materials & Lights */
    Svga3VlknStatus setMaterial(SVGA3dFace face, const SVGA3dMaterial *mat);
    const SVGA3dMaterial* getMaterial(SVGA3dFace face) const;
    Svga3VlknStatus setLightData(uint32_t index, const SVGA3dLightData *data);
    Svga3VlknStatus setLightEnabled(uint32_t index, uint32_t enabled);
    bool isLightEnabled(uint32_t index) const;

    /* Shaders */
    Svga3VlknStatus defineShader(uint32_t shid, SVGA3dShaderType type, const uint32_t *bytecode, uint32_t numDwords);
    Svga3VlknStatus destroyShader(uint32_t shid, SVGA3dShaderType type);
    Svga3VlknStatus setShader(SVGA3dShaderType type, uint32_t shid);
    Svga3VlknStatus setShaderConst(uint32_t reg, SVGA3dShaderType type, SVGA3dShaderConstType ctype, const uint32_t values[4]);
    Svga3VlknStatus getShaderConst(uint32_t reg, SVGA3dShaderType type, SVGA3dShaderConstType ctype, uint32_t outValues[4]) const;
    uint32_t getBoundShader(SVGA3dShaderType type) const;
    bool hasShader(uint32_t shid, SVGA3dShaderType type) const;

    /* Clear */
    Svga3VlknStatus clear(SVGA3dClearFlag flags,
                          uint32_t colorRGBA,
                          float depth,
                          uint32_t stencil,
                          const SVGA3dRect *rects,
                          uint32_t numRects);

    /* Draw */
    Svga3VlknStatus draw(SVGA3dPrimitiveType primitiveType,
                         const SVGA3dVertexDecl *decls,
                         uint32_t numDecls,
                         const SVGA3dPrimitiveRange *ranges,
                         uint32_t numRanges);

    /* Occlusion / Hardware Queries */
    Svga3VlknStatus beginQuery(SVGA3dQueryType type);
    Svga3VlknStatus endQuery(SVGA3dQueryType type);
    Svga3VlknStatus waitForQuery(SVGA3dQueryType type, uint32_t *outResult);
    bool isQueryActive(SVGA3dQueryType type) const;

    /* Stats */
    uint64_t drawCount() const { return m_drawCount; }
    uint64_t vertexCount() const { return m_vertexCount; }
    uint64_t clearCount() const { return m_clearCount; }

    /* Window Surface Tracking */
    uint32_t lastDrawnWindowSid() const { return m_lastDrawnWindowSid; }
    bool hasDrawnToWindow() const { return m_hasDrawnToWindow; }
    /* Keep the surface id. The guest reads the window back before the fence
     * that should present it, so clearing the id here drops the frame. */
    void resetDrawnToWindow() { m_hasDrawnToWindow = false; }
    void markWindowDrawn(uint32_t sid) {
        m_lastDrawnWindowSid = sid;
        m_hasDrawnToWindow = true;
    }

    void endRenderPassIfActive();
    Svga3VlknStatus invalidateSurface(uint32_t sid);

private:
    void initDefaultRenderStates();
    std::array<float, 16> getTransformOrDefault(SVGA3dTransformType type) const;
    VkSampler getOrCreateSampler(uint32_t stage);
    void clearDescriptorSetCache();
    void retireDescriptorSetCache();   // deferred free, safe with pending draws
    VkPipeline getOrCreatePipeline(SVGA3dPrimitiveType primitiveType,
                                   const SVGA3dVertexDecl *decls,
                                   uint32_t numDecls,
                                   VkRenderPass renderPass);
    Svga3VlknStatus ensureRenderPassActive(uint32_t clearFlags = 0, uint32_t clearColor = 0,
                                         float clearDepth = 0, uint32_t clearStencil = 0);

    VlknBackend *m_backend;
    VlknSurfaceManager *m_surfaceMgr;
    uint32_t m_cid;

    /* State tables */
    // State names are a bounded protocol enum. Preserve absent-state behavior
    // (including independent color-mask fallback) without hashing every draw.
    uint32_t &renderState(uint32_t state) {
        m_renderStatesPresent.set(state);
        return m_renderStates[state];
    }
    std::array<uint32_t, SVGA3D_RS_MAX> m_renderStates{};
    std::bitset<SVGA3D_RS_MAX> m_renderStatesPresent;
    RenderTargetBinding m_renderTargets[SVGA3_MAX_RENDER_TARGETS];
    RenderTargetBinding m_depthStencilTarget;
    TextureStageState m_stages[SVGA3_MAX_TEXTURE_STAGES];
    // Draw snapshots stay alive until recorded descriptors have completed.
    std::unordered_map<uint32_t, std::shared_ptr<VlknSurface>> m_feedbackSnapshots;

    VkViewport m_viewport;
    bool m_viewportExplicit = false;
    VkRect2D m_scissor;
    bool m_scissorExplicit = false;

    /* Fixed-function transforms and geometry */
    std::unordered_map<uint32_t, std::array<float, 16>> m_transforms;
    SVGA3dZRange m_zRange;
    struct ClipPlane {
        float plane[4];
        bool enabled;
    };
    ClipPlane m_clipPlanes[6];

    /* Material and Lighting */
    SVGA3dMaterial m_materials[2];
    struct LightEntry {
        SVGA3dLightData data;
        bool enabled;
    };
    LightEntry m_lights[8];

    /* Shader Subsystem */
    std::unordered_map<uint32_t, Svga3Shader> m_vertexShaders;
    std::unordered_map<uint32_t, Svga3Shader> m_pixelShaders;
    uint32_t m_boundVS;
    uint32_t m_boundPS;
    ShaderConstantBank m_vsConsts;
    ShaderConstantBank m_psConsts;

    /* Current Active Framebuffer / RenderPass */
    VkFramebuffer m_activeFramebuffer;
    VkRenderPass m_activeRenderPass;
    bool m_inRenderPass;
    uint64_t m_renderPassRecordingSerial;
    std::unordered_map<FramebufferKey, VkFramebuffer, FramebufferKeyHasher> m_framebufferCache;

    /* Pipeline Cache */
    std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHasher> m_pipelineCache;
    VkPipelineLayout m_defaultPipelineLayout;
    VkShaderModule m_defaultVS;
    VkShaderModule m_defaultPositionTVS;
    VkShaderModule m_defaultFS;
    VkShaderModule m_defaultFSTex;
    VkShaderModule m_defaultFSTexPure;
    /* Built-in pixel shader tokens, indexed like PipelineKey::ffTextureStage0
     * (0 = vertex color, 1 = texture * color, 2 = texture only), and their
     * output-remapped variants keyed by (kind << 8) | remap bits. */
    std::array<std::vector<uint32_t>, 3> m_defaultPsTokens;
    std::unordered_map<uint32_t, VkShaderModule> m_defaultFsVariants;
    VkShaderModule defaultFragmentVariant(uint32_t kind, uint32_t remapMask);

    /* Descriptors and Constant Buffers */
    VkDescriptorSetLayout m_descriptorSetLayout;
    VkDescriptorSet m_descriptorSet;
    std::map<std::array<uint64_t, SVGA3_MAX_TEXTURE_STAGES * 2>, VkDescriptorSet> m_descriptorSetCache;
    std::map<std::array<uint32_t, 11>, VkSampler> m_samplerCache;
    bool m_descriptorSetInitialized;
    bool m_descriptorSetDirty;
    bool m_constantsDirty;
    bool m_vsConstsUploadedForFf;
    std::array<float, 16> m_lastFfMvp;
    VkBuffer m_constantRingBuffer;
    VkDeviceMemory m_constantRingMemory;
    void *m_constantRingMapped;
    size_t m_constantRingSize;
    size_t m_constantRingCursor;
    size_t m_constantRingStride;
    uint32_t m_vsConstDynamicOffset;
    uint32_t m_psConstDynamicOffset;
    uint64_t m_constantRingSubmissionSerial;   // serial of the newest slice
    /* In-use ring ranges, oldest first: (command serial, end offset). A range
     * is free once its serial completes; m_constantRingTail is where the
     * oldest in-use range starts. */
    std::deque<std::pair<uint64_t, size_t>> m_constantRingMarks;
    size_t m_constantRingTail = 0;
    bool allocateConstantSlice(size_t size, size_t *offset);

    /* Dummy 1x1 textures. Unbound stages and missing views sample white (1,1,1,1)
       so multitexture modulate operations preserve identity. */
    VkImage m_dummyImage;
    VkDeviceMemory m_dummyMemory;
    VkImageView m_dummyView;
    VkImage m_whiteImage;
    VkDeviceMemory m_whiteMemory;
    VkImageView m_whiteView;
    VkImage m_whiteCubeImage = VK_NULL_HANDLE;
    VkDeviceMemory m_whiteCubeMemory = VK_NULL_HANDLE;
    VkImageView m_whiteCubeView = VK_NULL_HANDLE;
    VkImage m_white3DImage = VK_NULL_HANDLE;
    VkDeviceMemory m_white3DMemory = VK_NULL_HANDLE;
    VkImageView m_white3DView = VK_NULL_HANDLE;
    VkSampler m_dummySampler;
    bool m_initValid = false;

    /* Query Pool */
    VkQueryPool m_queryPool;
    bool m_queryActive;
    bool m_queryEnded;
    uint32_t m_querySlotCount = 0;
    uint64_t m_queryAccumulated = 0;
    Svga3VlknStatus m_queryFailure = SVGA3_VLKN_SUCCESS;
    uint32_t m_lastQueryResult;

    /* Execution stats */
    uint64_t m_drawCount;
    uint64_t m_vertexCount;
    uint64_t m_clearCount;

    /* Window Surface Tracking */
    uint32_t m_lastDrawnWindowSid;
    bool m_hasDrawnToWindow;

    /* Dummy Vertex Buffer for Missing Vertex Attributes */
    VkBuffer m_dummyVb;
    VkDeviceMemory m_dummyVbMemory;
    uint32_t m_defaultVsInputMask;

    /* Cached Framebuffer Bindings */
    uint32_t m_fbColorSid;
    uint32_t m_fbColorMip;
    uint32_t m_fbColorFace;
    VkImageView m_fbColorView;
    uint32_t m_fbDepthSid;
    uint32_t m_fbDepthMip;
    uint32_t m_fbDepthFace;
    VkImageView m_fbDepthView;
    uint32_t m_fbWidth;
    uint32_t m_fbHeight;

    /* Cached Texture Stage ImageViews & Samplers */
    VkImageView m_boundImageViews[SVGA3_MAX_TEXTURE_STAGES];
    VkSampler m_boundSamplers[SVGA3_MAX_TEXTURE_STAGES];
};

class VlknContextManager {
public:
    VlknContextManager(VlknBackend *backend, VlknSurfaceManager *surfaceMgr, uint32_t capacity = SVGA3_MAX_CONTEXTS);
    ~VlknContextManager();

    Svga3VlknStatus createContext(uint32_t cid);
    Svga3VlknStatus destroyContext(uint32_t cid);
    VlknContext* getContext(uint32_t cid);
    bool exists(uint32_t cid) const;
    void clear();
    size_t count() const;
    uint32_t capacity() const { return m_capacity; }
    void endAllRenderPasses();
    void endAllRenderPassesExcept(uint32_t cid);
    void clearPendingWindowPresents();
    Svga3VlknStatus invalidateSurface(uint32_t sid);

private:
    VlknBackend *m_backend;
    VlknSurfaceManager *m_surfaceMgr;
    uint32_t m_capacity;
    std::unordered_map<uint32_t, std::unique_ptr<VlknContext>> m_contexts;
    mutable std::recursive_mutex m_mutex;
};

} // namespace svga3_vlkn

#endif /* ___SVGA3_CONTEXT_H___ */
