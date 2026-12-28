/*
 * SVGA3=VLKN - Guest Memory & GMR Management Subsystem
 *
 * Header: svga3_guest_mem.h
 * Description: Real Guest Physical Address (GPA) to Host Virtual Address (HVA)
 *              translation, GMR descriptor tables, multi-page boundary crossing,
 *              noncontiguous physical page scatter-gather, and safe bounds validation.
 */

#ifndef ___SVGA3_GUEST_MEM_H___
#define ___SVGA3_GUEST_MEM_H___

#include "svga3_vlkn.h"
#include <vector>
#include <unordered_map>
#include <mutex>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <algorithm>

namespace svga3_vlkn {

constexpr size_t SVGA3_PAGE_SHIFT = 12;
constexpr size_t SVGA3_PAGE_SIZE  = (1ULL << SVGA3_PAGE_SHIFT); /* 4096 bytes */
constexpr size_t SVGA3_PAGE_MASK  = (SVGA3_PAGE_SIZE - 1);
constexpr uint32_t SVGA3_MAX_GMR_IDS = 1024;
constexpr uint32_t SVGA3_MAX_GMR_PAGES = 1048576; /* Up to 4GB total GMR pages */
constexpr uint32_t SVGA3_MAX_DESCRIPTOR_CHAIN = 2048;
/* Guest-backed memory objects share the GMR page table under this tag, so
 * every guest transfer path addresses them as SVGAGuestPtr{kMobTag|mobid}. */
constexpr uint32_t SVGA3_MOB_GMR_TAG = 0x40000000u;
constexpr uint32_t SVGA3_MAX_MOB_ID = 0x3FFFFFFFu;
constexpr uint64_t SVGA3_MAX_MOB_PAGES = 1048576; /* 4 GiB across all MOBs */
constexpr uint32_t SVGA3_MAX_MOB_BYTES = 1u << 30;  /* advertised SVGA_REG_MOB_MAX_SIZE */
constexpr size_t SVGA3_MAX_MOBS = 262144;            /* includes empty MOBs */

struct RamBlock {
    uint64_t gpaBase;
    uint8_t *hvaBase;
    size_t   size;
};

struct GuestMemoryRegion {
    uint32_t gmrId = 0;
    uint32_t numPages = 0;
    std::vector<uint64_t> ppns;
    bool isDefined = false;
};

struct FramebufferInfo {
    uint8_t *hva = nullptr;
    uint64_t gpa = 0;
    size_t   size = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;
    uint32_t bpp = 4;
    uint32_t scanoutOffset = 0;

    uint8_t* scanoutHva() const {
        return (hva && scanoutOffset < size) ? (hva + scanoutOffset) : hva;
    }
    size_t scanoutSize() const {
        return (size > scanoutOffset) ? (size - scanoutOffset) : size;
    }
};

class GuestMemoryManager {
public:
    GuestMemoryManager();
    ~GuestMemoryManager();

    /* RAM Block Registration (for testbeds or direct host RAM mappings) */
    Svga3VlknStatus registerRamBlock(uint64_t gpaBase, void *hvaBase, size_t size);
    Svga3VlknStatus unregisterRamBlock(uint64_t gpaBase);
    void clearRamBlocks();
    void clear();

    /* Host Adapter (replaces the old QEMU-specific callbacks) */
    void setAdapter(const Svga3HostAdapter *adapter);
    void notifyDisplayUpdate(int32_t x, int32_t y, int32_t w, int32_t h);

    /* Framebuffer Mapping (BAR1) */
    Svga3VlknStatus setFramebuffer(void *hva,
                                  uint64_t gpa,
                                  size_t size,
                                  uint32_t width,
                                  uint32_t height,
                                  uint32_t pitch,
                                  uint32_t bpp,
                                  uint32_t scanoutOffset = 0);
    Svga3VlknStatus setScanoutOffset(uint32_t offset);
    const FramebufferInfo& getFramebuffer() const { return m_fb; }
    /* Guest VRAM, when it is not also the scanout (guest-backed screens show
     * a host-owned buffer). SVGA_GMR_FRAMEBUFFER pointers and guest physical
     * addresses inside VRAM use it; without it they use the framebuffer. */
    Svga3VlknStatus setVram(void *hva, uint64_t gpa, size_t size);
    const FramebufferInfo& getVram() const { return m_vram.hva ? m_vram : m_fb; }

    /* GMR Management */
    Svga3VlknStatus defineGMR2(uint32_t gmrId, uint32_t numPages);
    Svga3VlknStatus remapGMR2(uint32_t gmrId,
                             uint32_t flags,
                             uint32_t offsetPages,
                             uint32_t numPages,
                             const void *descriptors,
                             size_t descriptorBytes,
                             size_t *outBytesConsumed = nullptr);
    Svga3VlknStatus registerLegacyGMR(uint32_t gmrId, uint32_t descriptorPPN);
    Svga3VlknStatus destroyGMR(uint32_t gmrId);
    bool hasGMR(uint32_t gmrId) const;
    /* Guest-backed memory objects. ptDepth is an SVGAMobFormat; base is a PPN
     * (data page, page table or range start, depending on the format). */
    Svga3VlknStatus defineMob(uint32_t mobid, uint32_t ptDepth, uint64_t base, uint32_t sizeInBytes);
    Svga3VlknStatus destroyMob(uint32_t mobid);
    bool hasMob(uint32_t mobid) const;
    size_t mobSize(uint32_t mobid) const;
    /* True if the first `bytes` of the MOB are backed by readable guest RAM,
     * so a transfer from it cannot fail halfway on a bad page. */
    bool mobReadable(uint32_t mobid, uint64_t bytes);
    static SVGAGuestPtr mobPtr(uint32_t mobid, uint32_t offset) {
        SVGAGuestPtr ptr; ptr.gmrId = SVGA3_MOB_GMR_TAG | mobid; ptr.offset = offset; return ptr;
    }
    size_t getGMRNumPages(uint32_t gmrId) const;

    /* Scatter-gather transfer across page boundaries & noncontiguous physical pages */
    Svga3VlknStatus readGuest(const SVGAGuestPtr &ptr, void *dstHost, size_t size);
    Svga3VlknStatus writeGuest(const SVGAGuestPtr &ptr, const void *srcHost, size_t size);
    /* Atomically replace an aligned word of a MOB if it still holds `expected`.
     * Returns false if it did not, or if the word is not guest RAM. */
    bool compareExchangeMob(uint32_t mobid, uint32_t offset, uint32_t expected, uint32_t desired);
    void setCompareExchange(Svga3VlknCompareExchange callback, void *opaque);

    /* Direct Physical Memory Access (GPA to HVA) */
    bool readPhysical(uint64_t gpa, void *dstHost, size_t size);
    bool writePhysical(uint64_t gpa, const void *srcHost, size_t size);
    void* gpaToHva(uint64_t gpa, size_t size, bool isWrite);

private:
    bool readPhysicalLocked(uint64_t gpa, void *dstHost, size_t size);
    uint64_t regionBytesLocked(uint32_t gmrId, const GuestMemoryRegion &region) const;
    bool writePhysicalLocked(uint64_t gpa, const void *srcHost, size_t size);

    mutable std::mutex m_mutex;
    std::vector<RamBlock> m_ramBlocks;
    std::unordered_map<uint32_t, GuestMemoryRegion> m_gmrs;
    uint64_t m_totalGmrPages = 0;
    uint64_t m_totalMobPages = 0;
    std::unordered_map<uint32_t, uint32_t> m_mobBytes;
    FramebufferInfo m_fb;
    FramebufferInfo m_vram;   /* only hva, gpa and size are used */

    Svga3HostAdapter m_adapter{};
    bool m_hasAdapter = false;
    Svga3VlknCompareExchange m_compareExchange = nullptr;
    void *m_compareExchangeOpaque = nullptr;
};

} // namespace svga3_vlkn

#endif /* ___SVGA3_GUEST_MEM_H___ */
