#include "svga3_dx.h"
#include "svga3_device.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace svga3_vlkn {
namespace {

enum QueryType : uint32_t {
    occlusion = 0, timestamp = 1, timestampDisjoint = 2, pipelineStats = 3,
    occlusionPredicate = 4, streamOutputStats = 5, streamOverflow = 6,
    occlusion64 = 7, streamZeroStats = 8, streamZeroOverflow = 12,
};
constexpr uint32_t nanosecondsPerSecond = 1'000'000'000;

bool isStreamStats(uint32_t type)
{
    return type == streamOutputStats || type == streamZeroStats;
}

bool isStreamOverflow(uint32_t type)
{
    return type == streamOverflow || type == streamZeroOverflow;
}

bool drawsContribute(const DxQuery &query)
{
    return query.active && (query.type == occlusion || query.type == occlusion64 ||
                            query.type == occlusionPredicate || query.type == pipelineStats);
}

bool predicateResult(const DxQuery &query)
{
    return isStreamOverflow(query.type) ? query.streamPrimitivesNeeded > query.value : query.value != 0;
}

size_t resultSize(uint32_t type)
{
    if (type == pipelineStats) return 4 + 11 * sizeof(uint64_t);
    if (isStreamStats(type)) return 20;
    if (type == timestampDisjoint) return 16;
    if (type == occlusion64 || type == timestamp) return 12;
    return 8;
}
constexpr uint32_t slotsPerPool = 16;
constexpr size_t maxQueries = 1024;

bool resultFits(::Svga3VlknDevice *dev, uint32_t mob, uint32_t offset, uint32_t type)
{
    const size_t bytes = resultSize(type);
    return mob == SVGA3D_INVALID_ID ||
        (!(offset % sizeof(uint32_t)) && uint64_t(offset) + bytes <= dev->guestMem->mobSize(mob));
}

Svga3VlknStatus writeResult(::Svga3VlknDevice *dev, const DxQuery &query)
{
    if (query.mobid == SVGA3D_INVALID_ID) return SVGA3_VLKN_SUCCESS;
    const auto ptr = GuestMemoryManager::mobPtr(query.mobid, query.offset);
    if (query.type == pipelineStats) {
        const uint32_t state = SVGA3D_QUERYSTATE_SUCCEEDED;
        std::array<uint8_t, 4 + 11 * sizeof(uint64_t)> result{};
        memcpy(result.data(), &state, sizeof(state));
        memcpy(result.data() + sizeof(state), query.pipelineCounts.data(), sizeof(query.pipelineCounts));
        return dev->guestMem->writeGuest(ptr, result.data(), result.size());
    }
    const uint32_t result[] = {
        SVGA3D_QUERYSTATE_SUCCEEDED,
        query.type == occlusionPredicate || isStreamOverflow(query.type) ?
            uint32_t(predicateResult(query)) : uint32_t(query.value),
        uint32_t(query.value >> 32),
        uint32_t(query.streamPrimitivesNeeded),
        uint32_t(query.streamPrimitivesNeeded >> 32),
    };
    return dev->guestMem->writeGuest(ptr, result, resultSize(query.type));
}

std::array<VkQueryPool, 2> activePools(const DxContext &context)
{
    std::array<VkQueryPool, 2> pools{};
    for (const auto &[id, query] : context.queries) {
        if (!drawsContribute(query)) continue;
        const size_t index = query.type == pipelineStats;
        pools[index] = context.drawQueryPools[index];
    }
    return pools;
}

// Vulkan returns the enabled counters in flag-bit order.
constexpr size_t maxStatsFields = 8;
constexpr VkQueryPipelineStatisticFlags statsFlags =
    VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
    VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
    VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
    VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
    VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
    VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;

VkQueryPipelineStatisticFlags pipelineStatistics(const VlknBackend &backend)
{
    return statsFlags | (backend.hasGeometryShaders() ?
        VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT |
        VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT : 0);
}

Svga3VlknStatus collect(::Svga3VlknDevice *dev, DxContext &context)
{
    if (!context.querySlots) return SVGA3_VLKN_SUCCESS;
    auto &backend = *dev->backend;
    const auto status = backend.flushCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;

    const auto pools = activePools(context);
    const auto statistics = pipelineStatistics(backend);
    std::array<std::array<uint64_t, maxStatsFields>, 2> sums{};
    for (size_t pool = 0; pool < pools.size(); ++pool) {
        if (!pools[pool]) continue;
        const size_t fields = pool ? __builtin_popcount(statistics) : 1;
        uint64_t results[slotsPerPool * maxStatsFields]{};
        const VkResult read = backend.dispatch().vkGetQueryPoolResults(backend.device(), pools[pool],
            0, context.querySlots, sizeof(results), results, fields * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (read != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
        for (uint32_t slot = 0; slot < context.querySlots; ++slot) {
            for (size_t field = 0; field < fields; ++field) {
                auto &sum = sums[pool][field];
                sum += std::min(UINT64_MAX - sum, results[slot * fields + field]);
            }
        }
    }

    for (auto &[id, query] : context.queries) {
        if (!drawsContribute(query)) continue;
        if (query.type != pipelineStats) {
            query.value += std::min(UINT64_MAX - query.value, sums[0][0]);
            continue;
        }
        size_t index = 0;
        for (size_t field = 0; field < maxStatsFields; ++field) {
            if (!(statistics & (1u << field))) continue;
            auto &value = query.pipelineCounts[field];
            value += std::min(UINT64_MAX - value, sums[1][index++]);
        }
    }
    context.querySlots = 0;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus createPool(::Svga3VlknDevice *dev, DxContext &context, bool statistics)
{
    auto &pool = context.drawQueryPools[statistics];
    if (pool) return SVGA3_VLKN_SUCCESS;
    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = statistics ? VK_QUERY_TYPE_PIPELINE_STATISTICS : VK_QUERY_TYPE_OCCLUSION;
    info.queryCount = slotsPerPool;
    auto &backend = *dev->backend;
    info.pipelineStatistics = statistics ? pipelineStatistics(backend) : 0;
    if (backend.dispatch().vkCreateQueryPool(backend.device(), &info, nullptr, &pool) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus readTimestamp(::Svga3VlknDevice *dev, DxContext &context, uint64_t &value)
{
    auto &backend = *dev->backend;
    const uint32_t validBits = backend.timestampValidBits();
    if (!validBits) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (!context.timestampPool) {
        VkQueryPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 1;
        if (backend.dispatch().vkCreateQueryPool(backend.device(), &info, nullptr, &context.timestampPool) != VK_SUCCESS)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    dev->contextMgr->endAllRenderPasses();
    const auto cb = backend.getActiveCommandBuffer();
    if (!cb) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    const auto &vk = backend.dispatch();
    vk.vkCmdResetQueryPool(cb, context.timestampPool, 0, 1);
    vk.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, context.timestampPool, 0);
    const auto status = backend.flushCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;

    uint64_t ticks = 0;
    if (vk.vkGetQueryPoolResults(backend.device(), context.timestampPool, 0, 1, sizeof(ticks),
                                 &ticks, sizeof(ticks), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_DEVICE_LOST;
    if (validBits < 64) {
        const uint64_t period = uint64_t{1} << validBits;
        ticks &= period - 1;
        if (ticks < context.lastTimestamp)
            context.timestampEpoch += std::min(UINT64_MAX - context.timestampEpoch, period);
        context.lastTimestamp = ticks;
        ticks += std::min(UINT64_MAX - ticks, context.timestampEpoch);
    }
    const long double ns = static_cast<long double>(ticks) * backend.properties().limits.timestampPeriod;
    value = ns >= static_cast<long double>(UINT64_MAX) ? UINT64_MAX : uint64_t(ns);
    return SVGA3_VLKN_SUCCESS;
}

}

void svga3_dx_release_queries(::Svga3VlknDevice *dev, DxContext &context)
{
    if (!dev->backend || !dev->backend->device()) return;
    auto &backend = *dev->backend;
    for (auto &pool : context.drawQueryPools) {
        if (!pool) continue;
        backend.dispatch().vkDestroyQueryPool(backend.device(), pool, nullptr);
        pool = VK_NULL_HANDLE;
    }
    if (context.streamOutputPool) {
        backend.dispatch().vkDestroyQueryPool(backend.device(), context.streamOutputPool, nullptr);
        context.streamOutputPool = VK_NULL_HANDLE;
    }
    if (context.timestampPool) {
        backend.dispatch().vkDestroyQueryPool(backend.device(), context.timestampPool, nullptr);
        context.timestampPool = VK_NULL_HANDLE;
    }
}

bool svga3_dx_should_render(const DxContext &context)
{
    const auto query = context.queries.find(context.predicate);
    return query == context.queries.end() || !query->second.finished ||
           predicateResult(query->second) != context.predicateValue;
}

void svga3_dx_accumulate_stream_output(DxContext &context, uint64_t written, uint64_t needed)
{
    for (auto &[id, query] : context.queries) {
        if (!query.active || (!isStreamStats(query.type) && !isStreamOverflow(query.type))) continue;
        query.value += std::min(UINT64_MAX - query.value, written);
        query.streamPrimitivesNeeded += std::min(UINT64_MAX - query.streamPrimitivesNeeded, needed);
    }
}

Svga3VlknStatus svga3_dx_prepare_query_draw(::Svga3VlknDevice *dev, DxContext &context,
                                             std::array<VkQueryPool, 2> &pools)
{
    pools = activePools(context);
    if (pools[0] && dev->backend->activeQueryPool()) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    return context.querySlots == slotsPerPool ? collect(dev, context) : SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_dx_query_cotable_transfer(::Svga3VlknDevice *dev, DxContext &context,
                                               uint32_t mob, uint32_t bytes, bool readback)
{
    struct Entry { // SVGACOTableDXQueryEntry; the first pad byte marks a used entry
        uint8_t type, used, pad, state;
        uint32_t flags, mobid, offset;
    };
    static_assert(sizeof(Entry) == 16);
    constexpr uint8_t idle = 0, active = 1, finished = 3;
    if (bytes % sizeof(Entry) || bytes / sizeof(Entry) > UINT16_MAX + 1u) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::vector<Entry> table(bytes / sizeof(Entry));
    const auto ptr = GuestMemoryManager::mobPtr(mob, 0);
    if (readback) {
        for (const auto &[id, query] : context.queries) {
            if (id >= table.size()) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            table[id] = {uint8_t(query.type), 1, 0, query.active ? active : query.finished ? finished : idle,
                         0, query.mobid, query.offset};
        }
        return dev->guestMem->writeGuest(ptr, table.data(), bytes);
    }
    const auto read = dev->guestMem->readGuest(ptr, table.data(), bytes);
    if (read != SVGA3_VLKN_SUCCESS) return read;
    DxContext restored;
    for (uint32_t id = 0; id < table.size(); ++id) {
        const auto &entry = table[id];
        if (!entry.used) continue;
        const uint32_t define[] = {id, entry.type, 0};
        const auto status = svga3_dx_query_command(dev, restored, SVGA_3D_CMD_DX_DEFINE_QUERY,
                                                  reinterpret_cast<const uint8_t *>(define), sizeof(define));
        if (status != SVGA3_VLKN_SUCCESS) return status;
        auto &query = restored.queries.at(id);
        // The table has no room for counts, so a query that is still here keeps them.
        const auto current = context.queries.find(id);
        if (current != context.queries.end() && current->second.type == entry.type) query = current->second;
        else query.finished = entry.state == finished;
        const bool usable = dev->guestMem->hasMob(entry.mobid) &&
            resultFits(dev, entry.mobid, entry.offset, entry.type);
        query.mobid = usable ? entry.mobid : SVGA3D_INVALID_ID;
        query.offset = usable ? entry.offset : 0;
    }
    context.queries.swap(restored.queries);
    if (!context.queries.count(context.predicate)) context.predicate = SVGA3D_INVALID_ID;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_dx_query_command(::Svga3VlknDevice *dev, DxContext &context,
                                      uint32_t cmd, const uint8_t *payload, size_t size)
{
    size_t expected = 4;
    switch (cmd) {
    case SVGA_3D_CMD_DX_DEFINE_QUERY: expected = 12; break;
    case SVGA_3D_CMD_DX_BIND_QUERY:
    case SVGA_3D_CMD_DX_SET_QUERY_OFFSET:
    case SVGA_3D_CMD_DX_SET_PREDICATION:
    case SVGA_3D_CMD_DX_BIND_ALL_QUERY: expected = 8; break;
    default: break;
    }
    if (size != expected) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
    uint32_t fields[3]{};
    memcpy(fields, payload, size);
    const uint32_t id = fields[0];
    auto &queries = context.queries;

    if (cmd == SVGA_3D_CMD_DX_DEFINE_QUERY) {
        const uint32_t type = fields[1];
        if (id == SVGA3D_INVALID_ID || fields[2] & ~1u) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (type != occlusion && type != occlusionPredicate && type != occlusion64 &&
            type != timestamp && type != timestampDisjoint && type != pipelineStats &&
            !isStreamStats(type) && !isStreamOverflow(type))
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        if ((isStreamStats(type) || isStreamOverflow(type)) && !dev->backend->hasTransformFeedback())
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        if (type == pipelineStats && !dev->backend->features().pipelineStatisticsQuery)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        if ((type == timestamp || type == timestampDisjoint) && !dev->backend->timestampValidBits())
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        if (queries.count(id)) return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        if (queries.size() >= maxQueries) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        queries.emplace(id, DxQuery{type, context.queryMob});
        return SVGA3_VLKN_SUCCESS;
    }

    if (cmd == SVGA_3D_CMD_DX_BIND_ALL_QUERY) {
        const uint32_t mob = fields[1];
        if (mob != SVGA3D_INVALID_ID && !dev->guestMem->hasMob(mob))
            return SVGA3_VLKN_ERROR_NOT_FOUND;
        for (const auto &[queryId, query] : queries) {
            if (!resultFits(dev, mob, query.offset, query.type)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        for (auto &[queryId, query] : queries) query.mobid = mob;
        context.queryMob = mob;
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_READBACK_ALL_QUERY) {
        for (const auto &[queryId, query] : queries) {
            if (!query.finished) continue;
            const auto status = writeResult(dev, query);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        return SVGA3_VLKN_SUCCESS;
    }
    if (cmd == SVGA_3D_CMD_DX_SET_PREDICATION && id == SVGA3D_INVALID_ID) {
        context.predicate = id;
        return SVGA3_VLKN_SUCCESS;
    }

    const auto it = queries.find(id);
    if (it == queries.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    auto &query = it->second;
    switch (cmd) {
    case SVGA_3D_CMD_DX_BIND_QUERY:
        if (!resultFits(dev, fields[1], query.offset, query.type))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        query.mobid = fields[1];
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_SET_QUERY_OFFSET:
        if (fields[1] % sizeof(uint32_t) || !resultFits(dev, query.mobid, fields[1], query.type))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        query.offset = fields[1];
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_BEGIN_QUERY: {
        if (query.active) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (query.type == occlusion || query.type == occlusionPredicate ||
            query.type == occlusion64 || query.type == pipelineStats) {
            if (query.type != pipelineStats && query.type != occlusionPredicate &&
                !dev->backend->features().occlusionQueryPrecise)
                return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
            auto status = createPool(dev, context, query.type == pipelineStats);
            if (status != SVGA3_VLKN_SUCCESS) return status;
            status = collect(dev, context);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        query.active = true;
        query.finished = false;
        query.value = 0;
        query.streamPrimitivesNeeded = 0;
        query.pipelineCounts.fill(0);
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_END_QUERY: {
        if (!query.active && query.type != timestamp) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (query.type == timestamp) {
            const auto status = readTimestamp(dev, context, query.value);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        } else if (query.type == timestampDisjoint) {
            query.value = nanosecondsPerSecond;
        } else if (drawsContribute(query)) {
            const auto status = collect(dev, context);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        query.active = false;
        query.finished = true;
        return writeResult(dev, query);
    }
    case SVGA_3D_CMD_DX_READBACK_QUERY:
        return query.finished ? writeResult(dev, query) : SVGA3_VLKN_ERROR_INVALID_PARAM;
    case SVGA_3D_CMD_DX_SET_PREDICATION:
        if ((query.type != occlusionPredicate && !isStreamOverflow(query.type)) || !query.finished || fields[1] > 1)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        context.predicate = id;
        context.predicateValue = fields[1] != 0;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_DESTROY_QUERY:
        if (drawsContribute(query)) {
            const auto status = collect(dev, context);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        if (context.predicate == id) context.predicate = SVGA3D_INVALID_ID;
        queries.erase(it);
        return SVGA3_VLKN_SUCCESS;
    default:
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
}
}
