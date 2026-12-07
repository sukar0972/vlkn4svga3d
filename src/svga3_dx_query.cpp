#include "svga3_dx.h"
#include "svga3_device.h"

#include <algorithm>
#include <cstring>

namespace svga3_vlkn {
namespace {

constexpr uint32_t occlusion = 0, occlusionPredicate = 4, occlusion64 = 7;
constexpr uint32_t slotsPerPool = 16;
constexpr size_t maxQueries = 64;

bool resultFits(::Svga3VlknDevice *dev, uint32_t mob, uint32_t offset, uint32_t type)
{
    const size_t bytes = type == occlusion64 ? 12 : 8;
    return mob == SVGA3D_INVALID_ID ||
        (!(offset % sizeof(uint32_t)) && uint64_t(offset) + bytes <= dev->guestMem->mobSize(mob));
}

Svga3VlknStatus writeResult(::Svga3VlknDevice *dev, const DxQuery &query)
{
    if (query.mobid == SVGA3D_INVALID_ID) return SVGA3_VLKN_SUCCESS;
    const auto ptr = GuestMemoryManager::mobPtr(query.mobid, query.offset);
    const uint32_t result[] = {
        SVGA3D_QUERYSTATE_SUCCEEDED,
        query.type == occlusionPredicate ? uint32_t(query.samples != 0) : uint32_t(query.samples),
        uint32_t(query.samples >> 32),
    };
    return dev->guestMem->writeGuest(ptr, result, query.type == occlusion64 ? 12 : 8);
}

Svga3VlknStatus collect(::Svga3VlknDevice *dev, DxContext &context)
{
    if (!context.querySlots) return SVGA3_VLKN_SUCCESS;
    auto &backend = *dev->backend;
    const auto status = backend.flushCommandBuffer();
    if (status != SVGA3_VLKN_SUCCESS) return status;

    uint64_t results[slotsPerPool]{};
    const VkResult read = backend.dispatch().vkGetQueryPoolResults(backend.device(), context.occlusionPool,
        0, context.querySlots, sizeof(results), results, sizeof(results[0]), VK_QUERY_RESULT_64_BIT);
    if (read != VK_SUCCESS) return SVGA3_VLKN_ERROR_DEVICE_LOST;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < context.querySlots; ++i)
        sum += std::min(UINT64_MAX - sum, results[i]);
    for (auto &[id, query] : context.queries) {
        if (query.active) query.samples += std::min(UINT64_MAX - query.samples, sum);
    }
    context.querySlots = 0;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus createPool(::Svga3VlknDevice *dev, DxContext &context)
{
    if (context.occlusionPool) return SVGA3_VLKN_SUCCESS;
    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_OCCLUSION;
    info.queryCount = slotsPerPool;
    auto &backend = *dev->backend;
    if (backend.dispatch().vkCreateQueryPool(backend.device(), &info, nullptr, &context.occlusionPool) != VK_SUCCESS)
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    return SVGA3_VLKN_SUCCESS;
}
}

void svga3_dx_release_queries(::Svga3VlknDevice *dev, DxContext &context)
{
    if (!context.occlusionPool || !dev->backend) return;
    auto &backend = *dev->backend;
    backend.dispatch().vkDestroyQueryPool(backend.device(), context.occlusionPool, nullptr);
    context.occlusionPool = VK_NULL_HANDLE;
}

bool svga3_dx_should_render(const DxContext &context)
{
    const auto query = context.queries.find(context.predicate);
    return query == context.queries.end() || !query->second.finished ||
           (query->second.samples != 0) != context.predicateValue;
}

Svga3VlknStatus svga3_dx_prepare_query_draw(::Svga3VlknDevice *dev, DxContext &context, VkQueryPool &pool)
{
    const bool active = std::any_of(context.queries.begin(), context.queries.end(),
                                    [](const auto &entry) { return entry.second.active; });
    if (!active) return SVGA3_VLKN_SUCCESS;
    if (dev->backend->activeQueryPool()) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (context.querySlots == slotsPerPool) {
        const auto status = collect(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    pool = context.occlusionPool;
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
        if (type != occlusion && type != occlusionPredicate && type != occlusion64)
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
        if (query.type != occlusionPredicate && !dev->backend->features().occlusionQueryPrecise)
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        auto status = createPool(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        status = collect(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        query.active = true;
        query.finished = false;
        query.samples = 0;
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DX_END_QUERY: {
        if (!query.active) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const auto status = collect(dev, context);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        query.active = false;
        query.finished = true;
        return writeResult(dev, query);
    }
    case SVGA_3D_CMD_DX_READBACK_QUERY:
        return query.finished ? writeResult(dev, query) : SVGA3_VLKN_ERROR_INVALID_PARAM;
    case SVGA_3D_CMD_DX_SET_PREDICATION:
        if (query.type != occlusionPredicate || !query.finished || fields[1] > 1)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        context.predicate = id;
        context.predicateValue = fields[1] != 0;
        return SVGA3_VLKN_SUCCESS;
    case SVGA_3D_CMD_DX_DESTROY_QUERY:
        if (query.active) {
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
