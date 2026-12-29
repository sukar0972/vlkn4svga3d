/* DX wire dispatch. DX capabilities are not yet advertised.
 * IDs follow VMware's svga3d_cmd.h; context payloads follow svga3d_dx.h:
 * https://github.com/torvalds/linux/tree/master/drivers/gpu/drm/vmwgfx/device_include
 * Context IDs have separate bookkeeping from legacy D3D9 contexts.
 */
#ifndef SVGA3_DX_H
#define SVGA3_DX_H
#include "svga3_vlkn.h"
#include "svga3_dx_shader.h"
#include <array>
#include <deque>
#include <list>
#include <unordered_map>
#define SVGA_3D_CMD_DX_BASE 1143
#define SVGA_3D_CMD_DX_DEFINE_CONTEXT 1143
#define SVGA_3D_CMD_DX_DESTROY_CONTEXT 1144
#define SVGA_3D_CMD_DX_BIND_CONTEXT 1145
#define SVGA_3D_CMD_DX_SET_CONSTANT_BUFFER 1148
#define SVGA_3D_CMD_DX_SET_SHADER_RESOURCES 1149
#define SVGA_3D_CMD_DX_SET_SHADER 1150
#define SVGA_3D_CMD_DX_SET_SAMPLERS 1151
#define SVGA_3D_CMD_DX_DRAW 1152
#define SVGA_3D_CMD_DX_DRAW_INDEXED 1153
#define SVGA_3D_CMD_DX_DRAW_INSTANCED 1154
#define SVGA_3D_CMD_DX_DRAW_INDEXED_INSTANCED 1155
#define SVGA_3D_CMD_DX_DRAW_AUTO 1156
#define SVGA_3D_CMD_DX_SET_INPUT_LAYOUT 1157
#define SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS 1158
#define SVGA_3D_CMD_DX_SET_INDEX_BUFFER 1159
#define SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_V2 1284
#define SVGA_3D_CMD_DX_SET_INDEX_BUFFER_V2 1285
#define SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS_OFFSET_AND_SIZE 1286
#define SVGA_3D_CMD_DX_SET_INDEX_BUFFER_OFFSET_AND_SIZE 1287
#define SVGA_3D_CMD_DX_SET_TOPOLOGY 1160
#define SVGA_3D_CMD_DX_SET_RENDER_TARGETS 1161
#define SVGA_3D_CMD_DX_SET_BLEND_STATE 1162
#define SVGA_3D_CMD_DX_SET_DEPTH_STENCIL_STATE 1163
#define SVGA_3D_CMD_DX_SET_RASTERIZER_STATE 1164
#define SVGA_3D_CMD_DX_DEFINE_QUERY 1165
#define SVGA_3D_CMD_DX_DESTROY_QUERY 1166
#define SVGA_3D_CMD_DX_BIND_QUERY 1167
#define SVGA_3D_CMD_DX_SET_QUERY_OFFSET 1168
#define SVGA_3D_CMD_DX_BEGIN_QUERY 1169
#define SVGA_3D_CMD_DX_END_QUERY 1170
#define SVGA_3D_CMD_DX_READBACK_QUERY 1171
#define SVGA_3D_CMD_DX_SET_PREDICATION 1172
#define SVGA_3D_CMD_DX_SET_SOTARGETS 1173
#define SVGA_3D_CMD_DX_SET_VIEWPORTS 1174
#define SVGA_3D_CMD_DX_SET_SCISSOR_RECTS 1175
#define SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW 1176
#define SVGA_3D_CMD_DX_CLEAR_DEPTH_STENCIL_VIEW 1177
#define SVGA_3D_CMD_DX_PRED_COPY_REGION 1178
#define SVGA_3D_CMD_DX_PRED_COPY 1179
#define SVGA_3D_CMD_DX_GEN_MIPS 1181
#define SVGA_3D_CMD_DX_UPDATE_SUBRESOURCE 1182
#define SVGA_3D_CMD_DX_READBACK_SUBRESOURCE 1183
#define SVGA_3D_CMD_DX_INVALIDATE_SUBRESOURCE 1184
#define SVGA_3D_CMD_DX_DEFINE_SHADER_RESOURCE_VIEW 1185
#define SVGA_3D_CMD_DX_DESTROY_SHADER_RESOURCE_VIEW 1186
#define SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW 1187
#define SVGA_3D_CMD_DX_DESTROY_RENDER_TARGET_VIEW 1188
#define SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_VIEW 1189
#define SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_VIEW 1190
#define SVGA_3D_CMD_DX_DEFINE_ELEMENT_LAYOUT 1191
#define SVGA_3D_CMD_DX_DESTROY_ELEMENT_LAYOUT 1192
#define SVGA_3D_CMD_DX_DEFINE_BLEND_STATE 1193
#define SVGA_3D_CMD_DX_DESTROY_BLEND_STATE 1194
#define SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_STATE 1195
#define SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_STATE 1196
#define SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE 1197
#define SVGA_3D_CMD_DX_DESTROY_RASTERIZER_STATE 1198
#define SVGA_3D_CMD_DX_DEFINE_SAMPLER 1199
#define SVGA_3D_CMD_DX_DESTROY_SAMPLER 1200
#define SVGA_3D_CMD_DX_DEFINE_RASTERIZER_STATE_V2 1288
#define SVGA_3D_CMD_DX_DEFINE_SHADER 1201
#define SVGA_3D_CMD_DX_DESTROY_SHADER 1202
#define SVGA_3D_CMD_DX_BIND_SHADER 1203
#define SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT 1204
#define SVGA_3D_CMD_DX_DESTROY_STREAMOUTPUT 1205
#define SVGA_3D_CMD_DX_SET_STREAMOUTPUT 1206
#define SVGA_3D_CMD_DX_SET_COTABLE 1207
#define SVGA_3D_CMD_DX_READBACK_COTABLE 1208
#define SVGA_3D_CMD_DX_GROW_COTABLE 1237
#define SVGA_3D_CMD_INTRA_SURFACE_COPY 1238
#define SVGA_3D_CMD_DX_DEFINE_STREAMOUTPUT_WITH_MOB 1273
#define SVGA_3D_CMD_DX_BIND_STREAMOUTPUT 1275
#define SVGA_3D_CMD_DX_BUFFER_COPY 1209
#define SVGA_3D_CMD_DX_TRANSFER_FROM_BUFFER 1210
#define SVGA_3D_CMD_DX_PRED_TRANSFER_FROM_BUFFER 1215
#define SVGA_3D_CMD_DX_BUFFER_UPDATE 1219
#define SVGA_3D_CMD_DX_SET_VS_CONSTANT_BUFFER_OFFSET 1220
#define SVGA_3D_CMD_DX_SET_CS_CONSTANT_BUFFER_OFFSET 1225
#define SVGA_3D_CMD_DX_BIND_ALL_QUERY 1213
#define SVGA_3D_CMD_DX_READBACK_ALL_QUERY 1214
// Upper bound covers the current extended protocol, including later DX opcodes.
#define SVGA_3D_CMD_DX_MAX 1304
struct SVGA3dCmdDXDefineContext { uint32_t cid; };
struct SVGA3dCmdDXDestroyContext { uint32_t cid; };
struct SVGA3dCmdDXBindContext { uint32_t cid, mobid, validContents; };
struct SVGA3dCmdDXPredCopyRegion {
    uint32_t dstSid, dstSubresource, srcSid, srcSubresource;
    SVGA3dCopyBox box;
};
struct SVGA3dCmdDXBufferCopy { uint32_t dstSid, srcSid, dstOffset, srcOffset, width; };
namespace svga3_vlkn {
class VlknBackend;
DxComponentType svga3_dx_component_type(uint32_t format);
bool svga3_dx_supports_vertex_format(VlknBackend &backend, uint32_t format);
void svga3_dx_forget_surface(::Svga3VlknDevice *dev, uint32_t sid);
struct DxViewport {
    float x, y, width, height, minDepth, maxDepth;
};

struct DxScissorRect {
    int32_t left, top, right, bottom;
};

struct DxRenderTargetView {
    uint32_t sid, mip, firstLayer, layerCount;
    uint32_t format, dimension;
    bool srgb = false;
};

struct DxShaderResourceView {
    uint32_t sid, firstMip, mipCount, firstLayer, layerCount;
    uint32_t format, dimension;
    bool srgb = false;
};

struct DxDepthStencilView {
    DxRenderTargetView target;
    uint32_t readOnly;
};

struct DxInputElement {
    uint32_t slot, offset, format, classification, stepRate, location;
};

struct DxVertexBuffer {
    uint32_t sid = SVGA3D_INVALID_ID;
    uint32_t stride = 0, offset = 0, size = UINT32_MAX;
};

struct DxConstantBuffer {
    uint32_t sid = SVGA3D_INVALID_ID;
    uint32_t offset = 0, size = 0;
};

struct DxStreamTarget {
    uint32_t sid = SVGA3D_INVALID_ID;
    uint32_t offset = 0, size = 0, start = 0, stride = 0;
};

struct DxIndexBuffer {
    uint32_t sid = SVGA3D_INVALID_ID;
    uint32_t format = 0, offset = 0, size = UINT32_MAX;
};

struct DxDraw {
    uint32_t count;
    uint32_t first;
    int32_t baseVertex = 0;
    uint32_t instances = 1;
    uint32_t firstInstance = 0;
    bool indexed = false;
};

struct DxGeometryInfo {
    uint32_t inputVertices = 0;
    uint32_t maxOutputVertices = 0;
    uint32_t verticesPerPrimitive = 0;
    uint32_t primitivesPerInvocation = 0;
};

struct DxShader {
    uint32_t type, bytes;
    DxShaderCode code;
    std::vector<uint32_t> words;
    DxGeometryInfo geometry;
    uint64_t generation = 0;
    uint32_t mobid = SVGA3D_INVALID_ID, offset = 0;
};

struct DxRasterizerState {
    VkPipelineRasterizationStateCreateInfo state{};
    bool scissorEnabled = true;
    bool provokingVertexLast = false;
};

struct DxBlendState {
    std::array<VkPipelineColorBlendAttachmentState, 8> targets{};
    bool alphaToCoverage = false;
};

struct DxQuery {
    uint32_t type;
    uint32_t mobid = SVGA3D_INVALID_ID, offset = 0;
    uint64_t value = 0, streamPrimitivesNeeded = 0;
    bool active = false, finished = false;
    bool pending = false;       // ended, but its draws may still be running
    uint64_t generation = 0;    // changes on every BEGIN
    std::array<uint64_t, 11> pipelineCounts{};
};

/* Occlusion queries share one Vulkan query per draw. The Vulkan queries form a
 * ring in submission order, and `samples` is the running total of every draw
 * resolved so far, so a query's result is the difference between the totals at
 * its BEGIN and END markers. */
struct DxOcclusionStream {
    static constexpr uint32_t slots = 1024;
    static constexpr size_t maxMarkers = 4096;
    struct Marker {
        uint64_t slot;          // applies once all earlier slots are resolved
        uint64_t generation;    // stale if the query was restarted or destroyed
        uint32_t id;
        bool end;
    };
    uint64_t head = 0, tail = 0, samples = 0, generation = 0;
    std::array<uint64_t, slots> serials{};   // submission of each unresolved draw
    std::deque<Marker> markers;
};

/* Vulkan queries used by one draw: occlusion, then pipeline statistics. */
struct DxDrawQueries {
    std::array<VkQueryPool, 2> pools{};
    std::array<uint32_t, 2> slots{};
};

struct DxSampler {
    VkSamplerCreateInfo info{};
    std::array<float, 4> border{};
    std::array<uint8_t, 40> cotableEntry{};
    VkSampler handle{};
    uint64_t serial = 0;
};

/* Pipelines of all contexts, unreachable ones first, then least recently used.
 * The bounds are device-wide, so more contexts do not hold more host memory. */
class DxPipelineCache {
public:
    // Starts with the context address, then the generations of its three shaders.
    using Key = std::vector<uint64_t>;
    struct Entry {
        const Key *key;  // owned by the index
        VkPipeline pipeline{};
        VkPipelineLayout layout{};
        VkRenderPass renderPass{};
        VkDescriptorSetLayout pushLayout{};
        size_t shaderBytes = 0;
        uint64_t serial = 0;  // last submission that uses the entry
        bool unreachable = false;
    };
    // A typical pipeline takes 15 to 80 KiB of host memory on hardware drivers and 250 KiB
    // on lavapipe. Long shaders take 2 to 4 times their SPIR-V size, 16 times on lavapipe.
    static constexpr size_t maxPipelines = 1024;
    static constexpr size_t maxShaderBytes = 32 * 1024 * 1024;
    // Drivers reuse code of live pipelines, so a few help when a program is compiled again.
    static constexpr size_t maxUnreachable = 16;

    /* Marks the entry as most recently used. The next call can invalidate the result. */
    Entry *find(const Key &key);
    /* Takes the handles unless it throws. */
    Entry &insert(VlknBackend &backend, const Key &key, Entry entry);
    /* Retires all pipelines of a context. */
    void release(VlknBackend &backend, const struct DxContext &context);
    /* Generations are not reused, so pipelines of a replaced shader cannot be found again. */
    void releaseShader(VlknBackend &backend, const struct DxContext &context, uint64_t generation);
    const std::list<Entry> &entries() const { return m_entries; }

private:
    struct Hash {
        size_t operator()(const Key &key) const;
    };
    std::list<Entry>::iterator erase(VlknBackend &backend, std::list<Entry>::iterator entry);

    std::list<Entry> m_entries;
    std::unordered_map<Key, std::list<Entry>::iterator, Hash> m_index;
    size_t m_shaderBytes = 0, m_unreachable = 0;
};

/* Object tables have 16-bit ids. Objects that own more memory are also counted. */
constexpr uint32_t maxDxTableIds = UINT16_MAX - 2;
constexpr size_t maxDxObjects = 4096;

struct DxContext {
    std::array<uint32_t, 11> cotableMobs{};
    // Table entries of blend, depth/stencil, rasterizer and stream-output objects.
    std::array<std::unordered_map<uint32_t, std::vector<uint8_t>>, 11> definitions;
    uint64_t shaderGeneration = 0;

    std::unordered_map<uint32_t, DxQuery> queries;
    std::array<VkQueryPool, 2> drawQueryPools{};
    VkQueryPool streamOutputPool = VK_NULL_HANDLE;
    VkQueryPool timestampPool = VK_NULL_HANDLE;
    uint64_t lastTimestamp = 0, timestampEpoch = 0;
    DxOcclusionStream occlusion;
    uint32_t statisticsSlots = 0, queryMob = SVGA3D_INVALID_ID;
    uint32_t predicate = SVGA3D_INVALID_ID;
    bool predicateValue = false;

    std::unordered_map<uint32_t, DxRasterizerState> rasterizerStates;
    std::unordered_map<uint32_t, DxBlendState> blendStates;
    uint32_t rasterizerState = SVGA3D_INVALID_ID;
    uint32_t blendState = SVGA3D_INVALID_ID;
    std::array<float, 4> blendFactor{};
    uint32_t sampleMask = UINT32_MAX;

    std::unordered_map<uint32_t, DxStreamOutput> streamOutputs;
    std::array<DxStreamTarget, 4> streamTargets{};
    uint32_t streamOutput = SVGA3D_INVALID_ID;

    std::unordered_map<uint32_t, DxShader> shaders;
    std::array<uint32_t, 3> activeShaders{SVGA3D_INVALID_ID, SVGA3D_INVALID_ID, SVGA3D_INVALID_ID};
    std::unordered_map<uint32_t, std::vector<DxInputElement>> inputLayouts;
    std::array<DxVertexBuffer, 32> vertexBuffers{};
    DxIndexBuffer indexBuffer;
    uint32_t inputLayout = SVGA3D_INVALID_ID;

    static constexpr size_t maxRenderTargetViews = 4096;
    std::unordered_map<uint32_t, DxRenderTargetView> renderTargetViews;
    std::array<uint32_t, 8> renderTargets;
    std::unordered_map<uint32_t, DxDepthStencilView> depthStencilViews;
    uint32_t depthStencilTarget = SVGA3D_INVALID_ID;
    std::unordered_map<uint32_t, VkPipelineDepthStencilStateCreateInfo> depthStencilStates;
    uint32_t depthStencilState = SVGA3D_INVALID_ID;
    uint32_t stencilReference = 0;

    std::unordered_map<uint32_t, DxShaderResourceView> shaderResourceViews;
    std::array<std::array<uint32_t, 128>, 6> shaderResources;
    std::array<std::array<DxConstantBuffer, 16>, 6> constantBuffers{};
    std::unordered_map<uint32_t, DxSampler> samplers;
    std::vector<DxSampler *> residentSamplers;
    std::array<std::array<uint32_t, 16>, 6> activeSamplers;

    DxContext()
    {
        cotableMobs.fill(SVGA3D_INVALID_ID);
        renderTargets.fill(SVGA3D_INVALID_ID);
        for (auto &stage : shaderResources) stage.fill(SVGA3D_INVALID_ID);
        for (auto &stage : activeSamplers) stage.fill(SVGA3D_INVALID_ID);
    }

    uint32_t mobid = SVGA3D_INVALID_ID;
    uint32_t topology = SVGA3D_PRIMITIVE_INVALID;
    std::array<DxViewport, 16> viewports{};
    std::array<DxScissorRect, 16> scissors{};
    size_t viewportCount = 0;
    size_t scissorCount = 0;
};

static_assert(sizeof(DxViewport) == 24);
static_assert(sizeof(DxScissorRect) == 16);


void svga3_dx_release_samplers(::Svga3VlknDevice *dev, DxContext &context);
Svga3VlknStatus svga3_dx_sampler_cotable_transfer(::Svga3VlknDevice *dev, DxContext &context,
                                                   uint32_t mob, uint32_t bytes, bool readback);
Svga3VlknStatus svga3_dx_render_state(::Svga3VlknDevice *dev, DxContext &context, uint32_t cmd,
                                     const uint8_t *payload, size_t size);
Svga3VlknStatus svga3_dx_query_cotable_transfer(::Svga3VlknDevice *dev, DxContext &context,
                                               uint32_t mob, uint32_t bytes, bool readback);
Svga3VlknStatus svga3_dx_query_command(::Svga3VlknDevice *dev, DxContext &context,
                                      uint32_t cmd, const uint8_t *payload, size_t size);
void svga3_dx_accumulate_stream_output(DxContext &context, uint64_t written, uint64_t needed);
Svga3VlknStatus svga3_dx_prepare_query_draw(::Svga3VlknDevice *dev, DxContext &context, DxDrawQueries &draw);
void svga3_dx_finish_query_draw(::Svga3VlknDevice *dev, DxContext &context, const DxDrawQueries &draw);
/* Deliver the results whose draws have finished, without waiting. */
Svga3VlknStatus svga3_dx_resolve_queries(::Svga3VlknDevice *dev, DxContext &context);
/* Submit, wait for every query draw of the context and deliver all results. */
Svga3VlknStatus svga3_dx_drain_queries(::Svga3VlknDevice *dev, DxContext &context);
/* Deliver results bound for a MOB before the MOB changes. */
Svga3VlknStatus svga3_dx_drain_mob_queries(::Svga3VlknDevice *dev, uint32_t mobid);
bool svga3_dx_should_render(const DxContext &context);
void svga3_dx_release_queries(::Svga3VlknDevice *dev, DxContext &context);
void svga3_dx_release_draw_resources(::Svga3VlknDevice *dev, DxContext &context);
Svga3VlknStatus svga3_dx_draw(::Svga3VlknDevice *dev, DxContext &context,
                             const DxDraw &draw);
Svga3VlknStatus svga3_dx_dispatch(::Svga3VlknDevice *dev, uint32_t cmd,
                                const uint8_t *payload, size_t payloadSize,
                                size_t *bytesRead, uint32_t dxContext = SVGA3D_INVALID_ID);
}
#endif
