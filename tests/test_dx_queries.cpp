/* Deferred DX occlusion results: when they reach guest memory, and when they
 * must not. The mock backend runs work only when something waits for it, so a
 * poll never completes a submission and every GPU wait can be counted. */
#include "svga3_device.h"
#include "svga3_dx.h"
#include "svga3_gb.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

static unsigned failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

namespace {
using Words = std::vector<uint32_t>;
constexpr uint32_t context = 7, otherContext = 8, mob = 3, otherMob = 4;
constexpr uint32_t firstPage = 16, resultPage = 20, otherPage = 21, tablePage = 22;
constexpr uint64_t samplesPerDraw = 1920 * 1080;   // what the mock reports
constexpr uint32_t pending = SVGA3D_QUERYSTATE_PENDING, succeeded = SVGA3D_QUERYSTATE_SUCCEEDED;
constexpr uint32_t restarted = SVGA3D_QUERYSTATE_NEW, untouched = 0xcdcdcdcd;

unsigned waits;
VkResult waitResult;
PFN_vkWaitForFences realWait;
VkResult VKAPI_CALL countWait(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
    ++waits;
    return waitResult == VK_SUCCESS ? realWait(device, count, fences, all, timeout) : waitResult;
}

struct Guest {
    std::vector<uint8_t> ram = std::vector<uint8_t>(16 * 4096, 0xcd);
    bool restartInExchange = false;   // the guest wins the race for the state word
    Svga3VlknDevice *dev = nullptr;

    uint8_t *at(uint64_t gpa, size_t size)
    {
        const uint64_t base = firstPage * 4096;
        return gpa >= base && gpa - base + size <= ram.size() ? ram.data() + (gpa - base) : nullptr;
    }
    uint32_t word(uint32_t page, uint32_t offset)
    {
        uint32_t value;
        memcpy(&value, at(page * 4096 + offset, 4), 4);
        return value;
    }
    void set(uint32_t page, uint32_t offset, uint32_t value) { memcpy(at(page * 4096 + offset, 4), &value, 4); }

    static bool read(void *opaque, uint64_t gpa, void *dst, size_t size)
    {
        const auto *from = static_cast<Guest *>(opaque)->at(gpa, size);
        if (from) memcpy(dst, from, size);
        return from;
    }
    static bool write(void *opaque, uint64_t gpa, const void *src, size_t size)
    {
        auto *to = static_cast<Guest *>(opaque)->at(gpa, size);
        if (to) memcpy(to, src, size);
        return to;
    }
    static bool compareExchange(void *opaque, uint64_t gpa, uint32_t expected, uint32_t desired)
    {
        auto *guest = static_cast<Guest *>(opaque);
        auto *word = reinterpret_cast<uint32_t *>(guest->at(gpa, 4));
        if (guest->restartInExchange) *word = restarted;
        return word && __atomic_compare_exchange_n(word, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }

    Svga3VlknStatus run(const Words &words, uint32_t cid = context)
    {
        size_t offset = 0;
        const auto status = svga3_vlkn_command_buffer_execute(dev, cid, words.data(), words.size() * 4, &offset);
        svga3_vlkn_device_submit(dev);   // what a host does at the end of a command buffer
        return status;
    }
    Svga3VlknStatus complete()
    {
        return svga3_vlkn_device_complete_queries(dev, svga3_vlkn_device_pending_query_serial(dev));
    }

    explicit Guest(bool deferred = true)
    {
        Svga3VlknConfig config{};
        config.forceMockBackend = true;
        dev = svga3_vlkn_device_create(&config);
        auto &dispatch = dev->backend->dispatch();
        realWait = dispatch.vkWaitForFences;
        dispatch.vkWaitForFences = countWait;
        waitResult = VK_SUCCESS;
        Svga3HostAdapter adapter{};
        adapter.opaque = this;
        adapter.guestRamRead = read;
        adapter.guestRamWrite = write;
        svga3_vlkn_device_set_host_adapter(dev, &adapter);
        svga3_vlkn_device_enable_bounded_waits(dev);
        CHECK(svga3_vlkn_device_set_guest_backed(dev, true) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_set_async_fences(dev, true) == SVGA3_VLKN_SUCCESS);
        if (deferred)
            CHECK(svga3_vlkn_device_set_deferred_queries(dev, compareExchange, this) == SVGA3_VLKN_SUCCESS);

        // Constant position, no pixel shader, one 16x16 render target.
        const uint32_t shader[] = {
            0x10040, 15, 0x04000067, 0x001020f2, 0, 1,
            0x08000036, 0x001020f2, 0, 0x00004002, 0, 0, 0, 0x3f800000, 0x0100003e,
        };
        memcpy(at((firstPage + 1) * 4096, sizeof(shader)), shader, sizeof(shader));
        const auto define = [&](uint32_t cid) {
            size_t used = 0;
            const uint32_t words[] = {1143, 4, cid};
            CHECK(svga3_vlkn_fifo_execute(dev, words, sizeof(words), &used) == SVGA3_VLKN_SUCCESS);
        };
        define(context);
        define(otherContext);
        CHECK(run({1093, 16, 2, SVGA3D_MOBFMT_RANGE, firstPage + 1, 4096}) == SVGA3_VLKN_SUCCESS);
        CHECK(run({1093, 16, mob, SVGA3D_MOBFMT_RANGE, resultPage, 4096}) == SVGA3_VLKN_SUCCESS);
        CHECK(run({1093, 16, otherMob, SVGA3D_MOBFMT_RANGE, otherPage, 4096}) == SVGA3_VLKN_SUCCESS);
        const SVGA3dSize extent{16, 16, 1};
        CHECK(svga3_vlkn_surface_define(dev, 1, SVGA3D_SURFACE_HINT_RENDERTARGET, SVGA3D_A8R8G8B8, &extent, 1) ==
              SVGA3_VLKN_SUCCESS);
        for (uint32_t cid : {context, otherContext}) {
            CHECK(run({1201, 12, 1, 1, sizeof(shader), 1203, 16, cid, 1, 2, 0, 1150, 8, 1, 1,
                       1187, 28, 1, 1, SVGA3D_A8R8G8B8, 3, 0, 0, 1, 1161, 8, SVGA3D_INVALID_ID, 1,
                       1160, 4, SVGA3D_PRIMITIVE_TRIANGLELIST,
                       1174, 28, 0, 0, 0, 0x41800000, 0x41800000, 0, 0x3f800000}, cid) == SVGA3_VLKN_SUCCESS);
            // Query 1 is a 64-bit count at offset 0, query 2 a predicate at 64.
            const uint32_t base = cid == context ? 0 : 1024;
            CHECK(run({1165, 12, 1, 7, 0, 1165, 12, 2, 4, 0, 1213, 8, cid, mob,
                       1168, 8, 1, base, 1168, 8, 2, base + 64}, cid) == SVGA3_VLKN_SUCCESS);
        }
        waits = 0;
    }
    ~Guest() { svga3_vlkn_device_destroy(dev); }

    /* BEGIN, some draws, END. */
    Svga3VlknStatus query(uint32_t id, unsigned draws = 1, uint32_t cid = context)
    {
        Words words{1169, 4, id};
        for (unsigned i = 0; i < draws; ++i) words.insert(words.end(), {1152, 8, 3, 0});
        words.insert(words.end(), {1170, 4, id});
        return run(words, cid);
    }
    bool holds(uint32_t page, uint32_t offset, uint64_t value)
    {
        return word(page, offset) == succeeded && word(page, offset + 4) == uint32_t(value) &&
               word(page, offset + 8) == uint32_t(value >> 32);
    }
};

void checkDelivery()
{
    Guest guest;
    CHECK(guest.query(1, 2) == SVGA3_VLKN_SUCCESS);
    CHECK(waits == 0);                                   // END does not wait for the GPU
    CHECK(guest.word(resultPage, 0) == pending);
    CHECK(svga3_vlkn_device_complete_queries(guest.dev, 0) == SVGA3_VLKN_SUCCESS);
    CHECK(waits == 0 && guest.word(resultPage, 0) == pending);   // polling is not completion
    const uint64_t serial = svga3_vlkn_device_pending_query_serial(guest.dev);
    CHECK(serial == guest.dev->backend->lastSubmittedSerial());
    CHECK(svga3_vlkn_device_complete_queries(guest.dev, serial + 1) == SVGA3_VLKN_ERROR_INVALID_PARAM);
    CHECK(svga3_vlkn_device_complete_queries(guest.dev, serial) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, 2 * samplesPerDraw));
    CHECK(guest.word(resultPage, 12) == untouched);
    CHECK(svga3_vlkn_device_pending_query_serial(guest.dev) == 0);

    // Work after the fence is not waited for, and does not hold up the result.
    CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
    const uint64_t fence = svga3_vlkn_device_pending_query_serial(guest.dev);
    CHECK(guest.query(2) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_vlkn_device_complete_queries(guest.dev, fence) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, samplesPerDraw) && guest.word(resultPage, 64) == pending);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(resultPage, 64) == succeeded && guest.word(resultPage, 68) == 1);
    CHECK(svga3_vlkn_device_finishes_within(guest.dev, 1000));

    // Overlapping queries, and one that saw no draws at all.
    CHECK(guest.run({1169, 4, 1, 1152, 8, 3, 0, 1169, 4, 2, 1170, 4, 2, 1152, 8, 3, 0, 1170, 4, 1}) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, 2 * samplesPerDraw));
    CHECK(guest.word(resultPage, 64) == succeeded && guest.word(resultPage, 68) == 0);

    // An unusable address fails at END, as it does without deferral.
    CHECK(guest.run({1093, 16, 9, SVGA3D_MOBFMT_RANGE, 4000, 4096, 1167, 8, 1, 9}) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.query(1) != SVGA3_VLKN_SUCCESS);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
}

void checkRestart()
{
    Guest guest;
    // The guest reset the state on its CPU; the BEGIN has not arrived yet.
    CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
    guest.set(resultPage, 0, restarted);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(resultPage, 0) == restarted && guest.word(resultPage, 4) == 0);

    // The same between the device's check and its write.
    CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
    guest.restartInExchange = true;
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(resultPage, 0) == restarted);
    guest.restartInExchange = false;

    // A BEGIN abandons the old result even if the guest left the state alone.
    CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.run({1169, 4, 1, 1152, 8, 3, 0}) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(resultPage, 0) == pending);
    CHECK(guest.run({1152, 8, 3, 0, 1152, 8, 3, 0, 1170, 4, 1}) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, 3 * samplesPerDraw));

    // A destroyed and redefined ID is a different query.
    CHECK(guest.run({1169, 4, 1, 1152, 8, 3, 0, 1166, 4, 1, 1165, 12, 1, 7, 0, 1168, 8, 1, 128,
                     1169, 4, 1, 1170, 4, 1}) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 128, 0));
}

void checkMoves()
{
    // Each command moves or drops the destination; the result must already be there.
    const Words moves[] = {
        {1167, 8, 1, otherMob}, {1167, 8, 1, SVGA3D_INVALID_ID}, {1168, 8, 1, 256},
        {1213, 8, context, otherMob}, {1213, 8, context, SVGA3D_INVALID_ID},
        {1166, 4, 1}, {1094, 4, mob}, {1093, 16, mob, SVGA3D_MOBFMT_RANGE, otherPage, 4096},
        {1171, 4, 1}, {1214, 4, context}, {1207, 16, context, otherMob, 9, 0},
    };
    for (const auto &move : moves) {
        Guest guest;
        CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
        CHECK(guest.word(resultPage, 0) == pending);
        CHECK(guest.run(move) == SVGA3_VLKN_SUCCESS);
        CHECK(guest.holds(resultPage, 0, samplesPerDraw));
        // The guest may now reuse that memory.
        for (uint32_t offset = 0; offset < 12; offset += 4) guest.set(resultPage, offset, pending);
        guest.run({1160, 4, SVGA3D_PRIMITIVE_TRIANGLELIST, 1152, 8, 3, 0});
        CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
        CHECK(guest.word(resultPage, 0) == pending && guest.word(resultPage, 4) == pending);
        CHECK(guest.word(otherPage, 0) == untouched && guest.word(otherPage, 256) == untouched);
    }

    // Binding the same place again is not a move. Mesa does this in every batch.
    Guest guest;
    CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.run({1167, 8, 1, mob, 1168, 8, 1, 0, 1213, 8, context, mob}) == SVGA3_VLKN_SUCCESS);
    CHECK(waits == 0 && guest.word(resultPage, 0) == pending);

    // Another context's results do not depend on this one.
    CHECK(guest.query(1, 2, otherContext) == SVGA3_VLKN_SUCCESS);
    size_t used = 0;
    const uint32_t destroy[] = {1144, 4, context};
    CHECK(svga3_vlkn_fifo_execute(guest.dev, destroy, sizeof(destroy), &used) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, samplesPerDraw));
    CHECK(guest.word(resultPage, 1024) == pending);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 1024, 2 * samplesPerDraw));

    // Saving the query table records the final state.
    CHECK(guest.run({1093, 16, 5, SVGA3D_MOBFMT_RANGE, tablePage, 4096, 1207, 16, otherContext, 5, 9, 0}, otherContext) ==
          SVGA3_VLKN_SUCCESS);
    CHECK(guest.run({1165, 12, 1, 7, 0, 1167, 8, 1, mob}, otherContext) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.query(1, 1, otherContext) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.run({1208, 8, otherContext, 9}, otherContext) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(tablePage, 16) >> 24 == 3 && guest.holds(resultPage, 0, samplesPerDraw));
}

void checkPredication()
{
    using svga3_vlkn::svga3_dx_should_render;
    Guest guest;
    const auto &state = guest.dev->dxContexts.at(context);
    CHECK(guest.query(2) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(resultPage, 64) == pending);
    CHECK(guest.run({1172, 8, 2, 1}) == SVGA3_VLKN_SUCCESS);   // skip if the result is 1
    CHECK(!svga3_dx_should_render(state));
    // The predicate query runs again without being selected again.
    CHECK(guest.query(2, 0) == SVGA3_VLKN_SUCCESS);
    CHECK(svga3_dx_should_render(state));
    CHECK(guest.word(resultPage, 64) == succeeded && guest.word(resultPage, 68) == 0);
    CHECK(guest.query(2, 1) == SVGA3_VLKN_SUCCESS);
    CHECK(!svga3_dx_should_render(state));
    CHECK(guest.word(resultPage, 64) == succeeded && guest.word(resultPage, 68) == 1);
    CHECK(guest.run({1172, 8, SVGA3D_INVALID_ID, 0}) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.query(2, 1) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.run({1172, 8, 2, 1}) == SVGA3_VLKN_SUCCESS);
    CHECK(!svga3_dx_should_render(state));
}

void checkLimits()
{
    Guest guest;
    const auto &stream = guest.dev->dxContexts.at(context).occlusion;
    // More draws than Vulkan queries, spread over the end of the ring.
    for (unsigned round = 0; round < 3; ++round) {
        guest.set(resultPage, 0, restarted);
        CHECK(guest.query(1, 2500) == SVGA3_VLKN_SUCCESS);
        CHECK(stream.head - stream.tail <= svga3_vlkn::DxOcclusionStream::slots);   // none reused early
        CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
        CHECK(guest.holds(resultPage, 0, 2500 * samplesPerDraw));
    }
    // A guest that never lets results drain cannot grow the queue.
    CHECK(guest.run({1169, 4, 1, 1152, 8, 3, 0}) == SVGA3_VLKN_SUCCESS);
    for (unsigned i = 0; i < 20000; ++i) guest.run({1169, 4, 2, 1170, 4, 2});
    CHECK(stream.markers.size() <= svga3_vlkn::DxOcclusionStream::maxMarkers);
    CHECK(guest.run({1170, 4, 1}) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.complete() == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, samplesPerDraw));
}

void checkResetAndLoss()
{
    {
        Guest guest;
        CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_reset(guest.dev) == SVGA3_VLKN_SUCCESS);
        CHECK(svga3_vlkn_device_pending_query_serial(guest.dev) == 0);
        CHECK(svga3_vlkn_device_complete_queries(guest.dev, 0) == SVGA3_VLKN_SUCCESS);
        CHECK(guest.word(resultPage, 0) == pending);   // the memory may already have a new owner
    }
    for (const auto loss : {VK_TIMEOUT, VK_ERROR_DEVICE_LOST}) {
        Guest guest;
        CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
        waitResult = loss;
        CHECK(!svga3_vlkn_device_finishes_within(guest.dev, 1000));
        CHECK(guest.dev->backend->isDeviceLost() == (loss == VK_ERROR_DEVICE_LOST));
        CHECK(guest.complete() == SVGA3_VLKN_ERROR_DEVICE_LOST);
        CHECK(guest.dev->backend->isDeviceLost());
        guest.run({1094, 4, mob});
        CHECK(guest.complete() == SVGA3_VLKN_ERROR_DEVICE_LOST);
        CHECK(guest.word(resultPage, 0) == pending && guest.word(resultPage, 4) == 0);
    }
}

void checkSynchronousHosts()
{
    // Asynchronous fences alone do not promise that the host completes queries.
    Guest guest(false);
    CHECK(guest.query(1, 20) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, 20 * samplesPerDraw));
    CHECK(svga3_vlkn_device_pending_query_serial(guest.dev) == 0);
    // Turning deferral off delivers what is still pending.
    CHECK(svga3_vlkn_device_set_deferred_queries(guest.dev, Guest::compareExchange, &guest) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.query(1) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.word(resultPage, 0) == pending);
    CHECK(svga3_vlkn_device_set_deferred_queries(guest.dev, nullptr, nullptr) == SVGA3_VLKN_SUCCESS);
    CHECK(guest.holds(resultPage, 0, samplesPerDraw));
}
}

int main()
{
    checkDelivery();
    checkRestart();
    checkMoves();
    checkPredication();
    checkLimits();
    checkResetAndLoss();
    checkSynchronousHosts();
    printf("Deferred DX occlusion queries: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
