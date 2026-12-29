/*
 * SVGA3=VLKN - Guest Memory & GMR Management Subsystem Implementation
 *
 * Source: svga3_guest_mem.cpp
 */

#include "svga3_guest_mem.h"
#include <algorithm>
#include <iostream>
#include <new>

extern "C" void log_msg(const char *fmt, ...);

namespace svga3_vlkn {

/* Overflow-safe range containment: [gpa, gpa+size) \subseteq [base, base+extent).
 * Structured so that no addition can wrap: gpa and size are guest-controlled.
 * All-unsigned; the subtractions are safe because of the preceding comparisons. */
static bool rangeWithin(uint64_t gpa, size_t size, uint64_t base, uint64_t extent)
{
    if (gpa < base) {
        return false;
    }
    uint64_t off = gpa - base; /* safe: gpa >= base */
    if (off > extent) {
        return false;
    }
    /* safe: off <= extent, so extent - off cannot wrap */
    return static_cast<uint64_t>(size) <= extent - off;
}

static size_t contiguousMobBytes(const GuestMemoryRegion &region, size_t index,
                                 size_t pageOffset, size_t bytesLeft)
{
    const size_t firstPageBytes = SVGA3_PAGE_SIZE - pageOffset;
    size_t bytes = std::min(bytesLeft, firstPageBytes);
    // Some host adapters translate only part of a physically contiguous run.
    const size_t limit = std::min(bytesLeft, size_t(256 * 1024));
    while (bytes < limit && index + 1 < region.ppns.size() &&
           region.ppns[index] < (UINT64_MAX >> SVGA3_PAGE_SHIFT) &&
           region.ppns[index + 1] == region.ppns[index] + 1) {
        ++index;
        bytes += std::min(limit - bytes, size_t(SVGA3_PAGE_SIZE));
    }
    return bytes;
}

GuestMemoryManager::GuestMemoryManager() {
    m_fb = FramebufferInfo{};
    m_vram = FramebufferInfo{};
}

GuestMemoryManager::~GuestMemoryManager() {
    clearRamBlocks();
}

Svga3VlknStatus GuestMemoryManager::registerRamBlock(uint64_t gpaBase, void *hvaBase, size_t size) {
    if (!hvaBase || size == 0) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    /* Reject a wrapping [gpaBase, gpaBase+size) range outright: every range
     * check below assumes block extents do not wrap. */
    if (size > UINT64_MAX - gpaBase) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    std::lock_guard<std::mutex> lock(m_mutex);

    /* Check for overlapping blocks */
    for (const auto &b : m_ramBlocks) {
        uint64_t bEnd = b.gpaBase + b.size; /* safe: existing blocks never wrap */
        uint64_t newEnd = gpaBase + size;   /* safe: checked above */
        if (gpaBase < bEnd && newEnd > b.gpaBase) {
            return SVGA3_VLKN_ERROR_ALREADY_EXISTS;
        }
    }

    RamBlock block;
    block.gpaBase = gpaBase;
    block.hvaBase = reinterpret_cast<uint8_t*>(hvaBase);
    block.size = size;
    m_ramBlocks.push_back(block);
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::unregisterRamBlock(uint64_t gpaBase) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_ramBlocks.begin(); it != m_ramBlocks.end(); ++it) {
        if (it->gpaBase == gpaBase) {
            m_ramBlocks.erase(it);
            return SVGA3_VLKN_SUCCESS;
        }
    }
    return SVGA3_VLKN_ERROR_NOT_FOUND;
}

void GuestMemoryManager::clearRamBlocks() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ramBlocks.clear();
}

void GuestMemoryManager::clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ramBlocks.clear();
    m_gmrs.clear();
    m_totalGmrPages = 0;
    m_totalMobPages = 0;
    m_mobBytes.clear();
    m_fb = FramebufferInfo{};
    m_vram = FramebufferInfo{};
}

/* MOBs are bounded by their declared byte size, not their last page. */
uint64_t GuestMemoryManager::regionBytesLocked(uint32_t gmrId, const GuestMemoryRegion &region) const {
    if (gmrId & SVGA3_MOB_GMR_TAG) {
        auto it = m_mobBytes.find(gmrId & SVGA3_MAX_MOB_ID);
        return it == m_mobBytes.end() ? 0 : it->second;
    }
    return static_cast<uint64_t>(region.numPages) * SVGA3_PAGE_SIZE;
}

Svga3VlknStatus GuestMemoryManager::defineMob(uint32_t mobid, uint32_t ptDepth, uint64_t base,
                                              uint32_t sizeInBytes) {
    if (mobid > SVGA3_MAX_MOB_ID || sizeInBytes > SVGA3_MAX_MOB_BYTES) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint64_t pages = (uint64_t(sizeInBytes) + SVGA3_PAGE_SIZE - 1) >> SVGA3_PAGE_SHIFT;
    if (base > (UINT64_MAX >> SVGA3_PAGE_SHIFT)) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    std::lock_guard<std::mutex> lock(m_mutex);
    const uint32_t key = SVGA3_MOB_GMR_TAG | mobid;
    auto existing = m_gmrs.find(key);
    const uint64_t oldPages = existing != m_gmrs.end() ? existing->second.numPages : 0;
    if (m_totalMobPages - oldPages + pages > SVGA3_MAX_MOB_PAGES) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    if (existing == m_gmrs.end() && m_mobBytes.size() >= SVGA3_MAX_MOBS) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;

    std::vector<uint64_t> ppns;
    try { ppns.reserve(size_t(pages)); } catch (const std::bad_alloc &) { return SVGA3_VLKN_ERROR_OUT_OF_MEMORY; }
    /* Read `count` page-table entries of `entryBytes` each from page `ppn`. */
    auto readEntries = [&](uint64_t ppn, uint64_t count, uint32_t entryBytes, std::vector<uint64_t> &out) {
        if (!ppn || ppn > (UINT64_MAX >> SVGA3_PAGE_SHIFT) || count * entryBytes > SVGA3_PAGE_SIZE) return false;
        uint8_t page[SVGA3_PAGE_SIZE];
        if (!readPhysicalLocked(ppn << SVGA3_PAGE_SHIFT, page, size_t(count * entryBytes))) return false;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t entry = 0;
            memcpy(&entry, page + i * entryBytes, entryBytes);
            out.push_back(entry);
        }
        return true;
    };
    const uint32_t entryBytes = ptDepth >= 4u ? 8u : 4u;
    const uint64_t perPage = SVGA3_PAGE_SIZE / entryBytes;
    switch (ptDepth) {
    case 0: case 4:   /* PT_0, PT64_0: base is the only data page */
        if (pages > 1) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (pages) ppns.push_back(base);
        break;
    case 3:           /* RANGE: physically contiguous pages */
        for (uint64_t i = 0; i < pages; ++i) ppns.push_back(base + i);
        break;
    case 1: case 5:   /* PT_1, PT64_1: base page lists the data pages */
        if (pages > perPage || !readEntries(base, pages, entryBytes, ppns))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        break;
    case 2: case 6: { /* PT_2, PT64_2: base page lists page-table pages */
        const uint64_t tables = (pages + perPage - 1) / perPage;
        std::vector<uint64_t> level1;
        if (tables > perPage || !readEntries(base, tables, entryBytes, level1))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        for (uint64_t t = 0; t < tables; ++t) {
            const uint64_t count = std::min(perPage, pages - t * perPage);
            if (!readEntries(level1[size_t(t)], count, entryBytes, ppns))
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        break;
    }
    case 7:           /* EMPTY */
        if (pages) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        break;
    default:
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    for (uint64_t ppn : ppns)
        if (!ppn || ppn > (UINT64_MAX >> SVGA3_PAGE_SHIFT)) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    /* Insert both entries before mutating either, so a failed allocation
     * leaves no half-defined MOB and no uncharged pages behind. */
    const bool hadSize = m_mobBytes.count(mobid) != 0;
    try {
        m_mobBytes.reserve(m_mobBytes.size() + 1);
        m_gmrs.reserve(m_gmrs.size() + 1);
    } catch (const std::bad_alloc &) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    try {
        GuestMemoryRegion &region = m_gmrs[key];
        region.gmrId = key;
        region.numPages = uint32_t(pages);
        region.ppns = std::move(ppns);
        region.isDefined = true;
        m_mobBytes[mobid] = sizeInBytes;
    } catch (const std::bad_alloc &) {
        if (existing == m_gmrs.end()) m_gmrs.erase(key);
        if (!hadSize) m_mobBytes.erase(mobid);
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    m_totalMobPages = m_totalMobPages - oldPages + pages;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::destroyMob(uint32_t mobid) {
    if (mobid > SVGA3_MAX_MOB_ID) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_gmrs.find(SVGA3_MOB_GMR_TAG | mobid);
    if (it == m_gmrs.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    m_totalMobPages -= it->second.numPages;
    m_gmrs.erase(it);
    m_mobBytes.erase(mobid);
    return SVGA3_VLKN_SUCCESS;
}

bool GuestMemoryManager::mobReadable(uint32_t mobid, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_gmrs.find(SVGA3_MOB_GMR_TAG | mobid);
    if (mobid > SVGA3_MAX_MOB_ID || it == m_gmrs.end() || bytes > regionBytesLocked(it->first, it->second))
        return false;
    const auto &region = it->second;
    const size_t pages = (bytes + SVGA3_PAGE_SIZE - 1) >> SVGA3_PAGE_SHIFT;
    for (size_t i = 0; i < pages && i < region.ppns.size();) {
        const uint64_t base = region.ppns[i] << SVGA3_PAGE_SHIFT;
        if (m_hasAdapter && m_adapter.guestRamMap) {
            const size_t chunk = contiguousMobBytes(region, i, 0, (pages - i) * SVGA3_PAGE_SIZE);
            if (m_adapter.guestRamMap(m_adapter.opaque, base, chunk, false)) {
                i += chunk >> SVGA3_PAGE_SHIFT;
                continue;
            }
        }
        uint8_t probe;
        if (!readPhysicalLocked(base, &probe, 1) || !readPhysicalLocked(base + SVGA3_PAGE_SIZE - 1, &probe, 1))
            return false;
        ++i;
    }
    return true;
}

bool GuestMemoryManager::hasMob(uint32_t mobid) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return mobid <= SVGA3_MAX_MOB_ID && m_mobBytes.count(mobid) != 0;
}

size_t GuestMemoryManager::mobSize(uint32_t mobid) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_mobBytes.find(mobid);
    return it == m_mobBytes.end() ? 0 : it->second;
}

void GuestMemoryManager::setAdapter(const Svga3HostAdapter *adapter)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (adapter) {
        m_adapter = *adapter;
        m_hasAdapter = true;
    } else {
        m_adapter = Svga3HostAdapter{};
        m_hasAdapter = false;
    }
}

void GuestMemoryManager::notifyDisplayUpdate(int32_t x, int32_t y, int32_t w, int32_t h)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_hasAdapter && m_adapter.displayUpdate && w > 0 && h > 0) {
        m_adapter.displayUpdate(m_adapter.opaque, x, y, w, h);
    }
}

Svga3VlknStatus GuestMemoryManager::setFramebuffer(void *hva,
                                                  uint64_t gpa,
                                                  size_t size,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t pitch,
                                                  uint32_t bpp,
                                                  uint32_t scanoutOffset)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    /* Validate before accepting: the blit/present paths do raw pointer
     * arithmetic against these fields, so inconsistent values would be a
     * host-side out-of-bounds write. A zero bpp is rejected outright rather
     * than defaulted. All products are computed in 64-bit; with 32-bit
     * inputs they cannot wrap. */
    if (bpp == 0) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    uint32_t bytesPerPixel = (bpp > 8) ? (bpp / 8) : bpp;
    if (!hva || width == 0 || height == 0 || pitch == 0 ||
        bytesPerPixel == 0 || size == 0) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    uint64_t rowBytes = static_cast<uint64_t>(width) * bytesPerPixel;
    if (pitch < rowBytes) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    uint64_t fbBytes = static_cast<uint64_t>(pitch) * height;
    if (scanoutOffset >= size || fbBytes > (size - scanoutOffset)) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }
    m_fb.hva = reinterpret_cast<uint8_t*>(hva);
    m_fb.gpa = gpa;
    m_fb.size = size;
    m_fb.width = width;
    m_fb.height = height;
    m_fb.pitch = pitch;
    m_fb.bpp = bytesPerPixel;
    m_fb.scanoutOffset = scanoutOffset;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::setVram(void *hva, uint64_t gpa, size_t size) {
    if (hva && !size) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = FramebufferInfo{};
    m_vram.hva = static_cast<uint8_t *>(hva);
    m_vram.gpa = gpa;
    m_vram.size = hva ? size : 0;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::setScanoutOffset(uint32_t offset) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint64_t footprint = uint64_t(m_fb.pitch) * m_fb.height;
    if (!m_fb.hva || offset >= m_fb.size || footprint > m_fb.size - offset)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    m_fb.scanoutOffset = offset;
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::defineGMR2(uint32_t gmrId, uint32_t numPages) {
    if (gmrId >= SVGA3_MAX_GMR_IDS || numPages > SVGA3_MAX_GMR_PAGES) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto existing = m_gmrs.find(gmrId);
    const uint64_t oldPages = (existing != m_gmrs.end()) ? existing->second.numPages : 0;
    if (m_totalGmrPages - oldPages + numPages > SVGA3_MAX_GMR_PAGES) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }

    try {
        std::vector<uint64_t> newPpns(numPages, 0);
        GuestMemoryRegion &region = m_gmrs[gmrId];
        region.gmrId = gmrId;
        region.numPages = numPages;
        region.ppns = std::move(newPpns);
        region.isDefined = true;
        m_totalGmrPages = m_totalGmrPages - oldPages + numPages;
    } catch (const std::bad_alloc&) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::remapGMR2(uint32_t gmrId,
                                             uint32_t flags,
                                             uint32_t offsetPages,
                                             uint32_t numPages,
                                             const void *descriptors,
                                             size_t descriptorBytes,
                                             size_t *outBytesConsumed)
{
    if (outBytesConsumed) *outBytesConsumed = 0;
    if (gmrId >= SVGA3_MAX_GMR_IDS) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_gmrs.find(gmrId);
    if (it == m_gmrs.end() || !it->second.isDefined) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    GuestMemoryRegion &region = it->second;
    if (offsetPages > region.numPages || numPages > (region.numPages - offsetPages)) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (numPages == 0) {
        return SVGA3_VLKN_SUCCESS;
    }

    if (!descriptors) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    constexpr uint64_t maxPpn = UINT64_MAX >> SVGA3_PAGE_SHIFT;
    bool isPPN64 = (flags & SVGA_REMAP_GMR2_PPN64) != 0;
    bool isSinglePPN = (flags & SVGA_REMAP_GMR2_SINGLE_PPN) != 0;
    bool isViaGMR = (flags & SVGA_REMAP_GMR2_VIA_GMR) != 0;
    if (isViaGMR && isSinglePPN) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (isSinglePPN) {
        uint64_t singlePpn = 0;
        if (isPPN64) {
            if (descriptorBytes < sizeof(uint64_t)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            singlePpn = *reinterpret_cast<const uint64_t*>(descriptors);
            if (outBytesConsumed) *outBytesConsumed = sizeof(uint64_t);
        } else {
            if (descriptorBytes < sizeof(uint32_t)) {
                return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
            }
            singlePpn = *reinterpret_cast<const uint32_t*>(descriptors);
            if (outBytesConsumed) *outBytesConsumed = sizeof(uint32_t);
        }

        const uint64_t limit = isPPN64 ? maxPpn : UINT32_MAX;
        if (singlePpn > limit || numPages - 1 > limit - singlePpn)
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        for (uint32_t i = 0; i < numPages; ++i) {
            region.ppns[offsetPages + i] = singlePpn + i;
        }
        return SVGA3_VLKN_SUCCESS;
    }

    if (isViaGMR) {
        if (descriptorBytes < sizeof(SVGAGuestPtr)) {
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        }
        const auto &srcPtr = *reinterpret_cast<const SVGAGuestPtr*>(descriptors);
        if (outBytesConsumed) *outBytesConsumed = sizeof(SVGAGuestPtr);

        if (isPPN64) {
            std::vector<uint64_t> pageList;
            try {
                pageList.resize(numPages);
            } catch (const std::bad_alloc&) {
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            }
            size_t bytesToRead = numPages * sizeof(uint64_t);
            size_t bytesLeft = bytesToRead;
            size_t curOffset = srcPtr.offset;
            uint8_t *curDst = reinterpret_cast<uint8_t*>(pageList.data());

            auto srcIt = m_gmrs.find(srcPtr.gmrId);
            if (srcIt == m_gmrs.end() || !srcIt->second.isDefined) {
                return SVGA3_VLKN_ERROR_NOT_FOUND;
            }
            const auto &srcRegion = srcIt->second;
            if ((uint64_t)srcPtr.offset + bytesToRead > (uint64_t)srcRegion.numPages * SVGA3_PAGE_SIZE) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }

            while (bytesLeft > 0) {
                uint32_t pIdx = curOffset / SVGA3_PAGE_SIZE;
                uint32_t pOff = curOffset % SVGA3_PAGE_SIZE;
                uint64_t ppn = srcRegion.ppns[pIdx];
                if (ppn == 0 || ppn > (UINT64_MAX >> SVGA3_PAGE_SHIFT)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                size_t chunk = std::min(bytesLeft, static_cast<size_t>(SVGA3_PAGE_SIZE - pOff));
                uint64_t gpa = (ppn << SVGA3_PAGE_SHIFT) + pOff;
                if (!readPhysicalLocked(gpa, curDst, chunk)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                bytesLeft -= chunk;
                curOffset += chunk;
                curDst += chunk;
            }

            for (auto ppn : pageList)
                if (ppn > maxPpn) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            for (uint32_t i = 0; i < numPages; ++i) {
                region.ppns[offsetPages + i] = pageList[i];
            }
        } else {
            std::vector<uint32_t> pageList;
            try {
                pageList.resize(numPages);
            } catch (const std::bad_alloc&) {
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            }
            size_t bytesToRead = numPages * sizeof(uint32_t);
            size_t bytesLeft = bytesToRead;
            size_t curOffset = srcPtr.offset;
            uint8_t *curDst = reinterpret_cast<uint8_t*>(pageList.data());

            auto srcIt = m_gmrs.find(srcPtr.gmrId);
            if (srcIt == m_gmrs.end() || !srcIt->second.isDefined) {
                return SVGA3_VLKN_ERROR_NOT_FOUND;
            }
            const auto &srcRegion = srcIt->second;
            if ((uint64_t)srcPtr.offset + bytesToRead > (uint64_t)srcRegion.numPages * SVGA3_PAGE_SIZE) {
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }

            while (bytesLeft > 0) {
                uint32_t pIdx = curOffset / SVGA3_PAGE_SIZE;
                uint32_t pOff = curOffset % SVGA3_PAGE_SIZE;
                uint64_t ppn = srcRegion.ppns[pIdx];
                if (ppn == 0 || ppn > (UINT64_MAX >> SVGA3_PAGE_SHIFT)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                size_t chunk = std::min(bytesLeft, static_cast<size_t>(SVGA3_PAGE_SIZE - pOff));
                uint64_t gpa = (ppn << SVGA3_PAGE_SHIFT) + pOff;
                if (!readPhysicalLocked(gpa, curDst, chunk)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
                bytesLeft -= chunk;
                curOffset += chunk;
                curDst += chunk;
            }

            for (auto ppn : pageList)
                if (ppn > maxPpn) return SVGA3_VLKN_ERROR_INVALID_PARAM;
            for (uint32_t i = 0; i < numPages; ++i) {
                region.ppns[offsetPages + i] = pageList[i];
            }
        }
        return SVGA3_VLKN_SUCCESS;
    }

    /* Direct PPN array in command buffer */
    if (isPPN64) {
        size_t requiredBytes = numPages * sizeof(uint64_t);
        if (descriptorBytes < requiredBytes) {
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        }
        const auto *ppnArray = reinterpret_cast<const uint64_t*>(descriptors);
        for (uint32_t i = 0; i < numPages; ++i)
            if (ppnArray[i] > maxPpn) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        for (uint32_t i = 0; i < numPages; ++i) {
            region.ppns[offsetPages + i] = ppnArray[i];
        }
        if (outBytesConsumed) *outBytesConsumed = requiredBytes;
    } else {
        size_t requiredBytes = numPages * sizeof(uint32_t);
        if (descriptorBytes < requiredBytes) {
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        }
        const auto *ppnArray = reinterpret_cast<const uint32_t*>(descriptors);
        for (uint32_t i = 0; i < numPages; ++i) {
            region.ppns[offsetPages + i] = ppnArray[i];
        }
        if (outBytesConsumed) *outBytesConsumed = requiredBytes;
    }

    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::registerLegacyGMR(uint32_t gmrId, uint32_t descriptorPPN) {
    if (gmrId >= SVGA3_MAX_GMR_IDS) {
        log_msg("[libqemu_svga3d] registerLegacyGMR error: gmrId=%u >= max %u\n", gmrId, SVGA3_MAX_GMR_IDS);
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto existing = m_gmrs.find(gmrId);
    const uint64_t oldPages = (existing != m_gmrs.end()) ? existing->second.numPages : 0;

    if (descriptorPPN == 0) {
        if (existing != m_gmrs.end()) {
            m_totalGmrPages -= oldPages;
            m_gmrs.erase(existing);
        }
        log_msg("[libqemu_svga3d] GMR id=%u unregistered\n", gmrId);
        return SVGA3_VLKN_SUCCESS;
    }

    const uint64_t maxAllowedPages = SVGA3_MAX_GMR_PAGES - (m_totalGmrPages - oldPages);
    constexpr uint64_t maxPpn = UINT64_MAX >> SVGA3_PAGE_SHIFT;
    uint64_t curGpa = static_cast<uint64_t>(descriptorPPN) << SVGA3_PAGE_SHIFT;
    std::vector<uint64_t> ppns;
    uint32_t descCount = 0;

    while (descCount < SVGA3_MAX_DESCRIPTOR_CHAIN) {
        SVGAGuestMemDescriptor desc = {};
        if (!readPhysicalLocked(curGpa, &desc, sizeof(desc))) {
            log_msg("[libqemu_svga3d] registerLegacyGMR error: readPhysicalLocked failed at GPA 0x%lx (gmrId=%u, descCount=%u)\n",
                    (unsigned long)curGpa, gmrId, descCount);
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        curGpa += sizeof(desc);
        descCount++;

        if (desc.ppn == 0 && desc.numPages == 0) {
            break; /* End of descriptor list */
        }

        if (desc.ppn != 0 && desc.numPages != 0) {
            if (desc.numPages > maxAllowedPages || ppns.size() > maxAllowedPages - desc.numPages ||
                static_cast<uint64_t>(desc.ppn) + (desc.numPages - 1) > maxPpn) {
                log_msg("[libqemu_svga3d] registerLegacyGMR error: descriptor pages %u exceed max %llu (gmrId=%u)\n",
                        desc.numPages, (unsigned long long)maxAllowedPages, gmrId);
                return SVGA3_VLKN_ERROR_INVALID_PARAM;
            }
            try {
                ppns.reserve(ppns.size() + desc.numPages);
                for (uint32_t p = 0; p < desc.numPages; ++p) {
                    ppns.push_back(static_cast<uint64_t>(desc.ppn) + p);
                }
            } catch (const std::bad_alloc&) {
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            }
            /* The SVGA device will never automatically cross a page boundary.
             * If curGpa reaches a 4KB page boundary, we must terminate unless
             * an explicit jump descriptor redirect was encountered. */
            if ((curGpa & (SVGA3_PAGE_SIZE - 1)) == 0) {
                break;
            }
        } else if (desc.ppn != 0 && desc.numPages == 0) {
            /* PPN points to the next page of descriptors */
            curGpa = static_cast<uint64_t>(desc.ppn) << SVGA3_PAGE_SHIFT;
        } else {
            /* Invalid or terminating descriptor (ppn == 0 && numPages != 0), terminate */
            log_msg("[libqemu_svga3d] registerLegacyGMR: invalid descriptor ppn=0, numPages=%u, terminating chain\n",
                    desc.numPages);
            break;
        }
    }

    try {
        GuestMemoryRegion &region = m_gmrs[gmrId];
        region.gmrId = gmrId;
        region.numPages = static_cast<uint32_t>(ppns.size());
        region.ppns = std::move(ppns);
        region.isDefined = true;
        m_totalGmrPages = m_totalGmrPages - oldPages + region.numPages;
        log_msg("[libqemu_svga3d] GMR id=%u registered: %u pages (%zu KB), %u descs parsed\n",
                gmrId, region.numPages, (size_t)region.numPages * 4, descCount);
    } catch (const std::bad_alloc&) {
        return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::destroyGMR(uint32_t gmrId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_gmrs.find(gmrId);
    if (it != m_gmrs.end()) {
        m_totalGmrPages -= it->second.numPages;
        m_gmrs.erase(it);
        return SVGA3_VLKN_SUCCESS;
    }
    return SVGA3_VLKN_ERROR_NOT_FOUND;
}

bool GuestMemoryManager::hasGMR(uint32_t gmrId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_gmrs.find(gmrId);
    return (it != m_gmrs.end() && it->second.isDefined);
}

size_t GuestMemoryManager::getGMRNumPages(uint32_t gmrId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_gmrs.find(gmrId);
    if (it != m_gmrs.end() && it->second.isDefined) {
        return it->second.numPages;
    }
    return 0;
}

Svga3VlknStatus GuestMemoryManager::readGuest(const SVGAGuestPtr &ptr, void *dstHost, size_t size) {
    if (size == 0) return SVGA3_VLKN_SUCCESS;
    if (!dstHost) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    std::lock_guard<std::mutex> lock(m_mutex);

    if (ptr.gmrId == SVGA_GMR_NULL) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (ptr.gmrId == SVGA_GMR_FRAMEBUFFER) {
        const FramebufferInfo &vram = getVram();
        if (!vram.hva || ptr.offset >= vram.size || size > (vram.size - ptr.offset)) {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        memcpy(dstHost, vram.hva + ptr.offset, size);
        return SVGA3_VLKN_SUCCESS;
    }

    auto it = m_gmrs.find(ptr.gmrId);
    if (it == m_gmrs.end() || !it->second.isDefined) {
        static uint32_t not_found_cnt = 0;
        if (++not_found_cnt <= 10) {
            log_msg("[libqemu_svga3d] readGuest error: GMR id=%u not found or not defined\n", ptr.gmrId);
        }
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    const auto &region = it->second;
    uint64_t totalBytes = regionBytesLocked(ptr.gmrId, region);
    if (ptr.offset > totalBytes || size > totalBytes - ptr.offset) {
        static uint32_t oob_cnt = 0;
        if (++oob_cnt <= 10) {
            log_msg("[libqemu_svga3d] readGuest error: GMR id=%u offset %u + size %zu > totalBytes %lu\n",
                    ptr.gmrId, ptr.offset, size, (unsigned long)totalBytes);
        }
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    size_t bytesLeft = size;
    size_t curOffset = ptr.offset;
    uint8_t *curDst = reinterpret_cast<uint8_t*>(dstHost);

    while (bytesLeft > 0) {
        uint32_t pageIndex = static_cast<uint32_t>(curOffset / SVGA3_PAGE_SIZE);
        uint32_t pageOffset = static_cast<uint32_t>(curOffset % SVGA3_PAGE_SIZE);
        if (pageIndex >= region.ppns.size()) {
            static uint32_t page_idx_err_cnt = 0;
            if (++page_idx_err_cnt <= 10) {
                log_msg("[libqemu_svga3d] readGuest error: pageIndex %u >= ppns.size() %zu\n",
                        pageIndex, region.ppns.size());
            }
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }

        uint64_t ppn = region.ppns[pageIndex];
        if (ppn == 0 || ppn > (UINT64_MAX >> SVGA3_PAGE_SHIFT)) {
            static uint32_t ppn_zero_cnt = 0;
            if (++ppn_zero_cnt <= 10) {
                log_msg("[libqemu_svga3d] readGuest error: ppn is 0 at pageIndex %u\n", pageIndex);
            }
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }

        size_t chunk = std::min(bytesLeft, static_cast<size_t>(SVGA3_PAGE_SIZE - pageOffset));
        uint64_t gpa = (ppn << SVGA3_PAGE_SHIFT) + pageOffset;

        bool transferred = false;
        if (ptr.gmrId & SVGA3_MOB_GMR_TAG) {
            const size_t span = contiguousMobBytes(region, pageIndex, pageOffset, bytesLeft);
            transferred = span > chunk && readPhysicalLocked(gpa, curDst, span);
            if (transferred) chunk = span;
        }
        if (!transferred && !readPhysicalLocked(gpa, curDst, chunk)) {
            static uint32_t read_phys_err_cnt = 0;
            if (++read_phys_err_cnt <= 10) {
                log_msg("[libqemu_svga3d] readGuest error: readPhysicalLocked failed for GPA 0x%lx\n",
                        (unsigned long)gpa);
            }
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }

        bytesLeft -= chunk;
        curOffset += chunk;
        curDst += chunk;
    }

    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus GuestMemoryManager::writeGuest(const SVGAGuestPtr &ptr, const void *srcHost, size_t size) {
    if (size == 0) return SVGA3_VLKN_SUCCESS;
    if (!srcHost) return SVGA3_VLKN_ERROR_INVALID_PARAM;

    std::lock_guard<std::mutex> lock(m_mutex);

    if (ptr.gmrId == SVGA_GMR_NULL) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    if (ptr.gmrId == SVGA_GMR_FRAMEBUFFER) {
        const FramebufferInfo &vram = getVram();
        if (!vram.hva || ptr.offset >= vram.size || size > (vram.size - ptr.offset)) {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }
        memcpy(vram.hva + ptr.offset, srcHost, size);
        return SVGA3_VLKN_SUCCESS;
    }

    auto it = m_gmrs.find(ptr.gmrId);
    if (it == m_gmrs.end() || !it->second.isDefined) {
        return SVGA3_VLKN_ERROR_NOT_FOUND;
    }

    const auto &region = it->second;
    uint64_t totalBytes = regionBytesLocked(ptr.gmrId, region);
    if (ptr.offset > totalBytes || size > totalBytes - ptr.offset) {
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    }

    size_t bytesLeft = size;
    size_t curOffset = ptr.offset;
    const uint8_t *curSrc = reinterpret_cast<const uint8_t*>(srcHost);

    while (bytesLeft > 0) {
        uint32_t pageIndex = static_cast<uint32_t>(curOffset / SVGA3_PAGE_SIZE);
        uint32_t pageOffset = static_cast<uint32_t>(curOffset % SVGA3_PAGE_SIZE);
        if (pageIndex >= region.ppns.size()) {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }

        uint64_t ppn = region.ppns[pageIndex];
        if (ppn == 0 || ppn > (UINT64_MAX >> SVGA3_PAGE_SHIFT)) {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }

        size_t chunk = std::min(bytesLeft, static_cast<size_t>(SVGA3_PAGE_SIZE - pageOffset));
        uint64_t gpa = (ppn << SVGA3_PAGE_SHIFT) + pageOffset;

        bool transferred = false;
        if (ptr.gmrId & SVGA3_MOB_GMR_TAG) {
            const size_t span = contiguousMobBytes(region, pageIndex, pageOffset, bytesLeft);
            transferred = span > chunk && writePhysicalLocked(gpa, curSrc, span);
            if (transferred) chunk = span;
        }
        if (!transferred && !writePhysicalLocked(gpa, curSrc, chunk)) {
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        }

        bytesLeft -= chunk;
        curOffset += chunk;
        curSrc += chunk;
    }

    return SVGA3_VLKN_SUCCESS;
}

void GuestMemoryManager::setCompareExchange(Svga3VlknCompareExchange callback, void *opaque) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_compareExchange = callback;
    m_compareExchangeOpaque = opaque;
}

bool GuestMemoryManager::compareExchangeMob(uint32_t mobid, uint32_t offset, uint32_t expected, uint32_t desired) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_gmrs.find(SVGA3_MOB_GMR_TAG | mobid);
    if (mobid > SVGA3_MAX_MOB_ID || it == m_gmrs.end() || offset % sizeof(uint32_t)) return false;
    const auto &region = it->second;
    const size_t pageIndex = offset / SVGA3_PAGE_SIZE;
    if (uint64_t(offset) + sizeof(uint32_t) > regionBytesLocked(it->first, region) ||
        pageIndex >= region.ppns.size()) return false;
    const uint64_t gpa = (region.ppns[pageIndex] << SVGA3_PAGE_SHIFT) + offset % SVGA3_PAGE_SIZE;

    // The same lookup order as writePhysicalLocked.
    uint8_t *host = nullptr;
    for (const auto &block : m_ramBlocks) {
        if (rangeWithin(gpa, sizeof(uint32_t), block.gpaBase, block.size)) {
            host = block.hvaBase + (gpa - block.gpaBase);
            break;
        }
    }
    const FramebufferInfo &vram = getVram();
    if (!host && vram.hva && rangeWithin(gpa, sizeof(uint32_t), vram.gpa, vram.size))
        host = vram.hva + (gpa - vram.gpa);
    if (!host) return m_compareExchange && m_compareExchange(m_compareExchangeOpaque, gpa, expected, desired);
    if (reinterpret_cast<uintptr_t>(host) % sizeof(uint32_t)) return false;
    return __atomic_compare_exchange_n(reinterpret_cast<uint32_t *>(host), &expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

bool GuestMemoryManager::readPhysical(uint64_t gpa, void *dstHost, size_t size) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return readPhysicalLocked(gpa, dstHost, size);
}

bool GuestMemoryManager::writePhysical(uint64_t gpa, const void *srcHost, size_t size) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return writePhysicalLocked(gpa, srcHost, size);
}

bool GuestMemoryManager::readPhysicalLocked(uint64_t gpa, void *dstHost, size_t size) {
    if (size == 0) return true;

    /* 1. Direct RAM block lookup */
    for (const auto &block : m_ramBlocks) {
        if (rangeWithin(gpa, size, block.gpaBase, block.size)) {
            memcpy(dstHost, block.hvaBase + (gpa - block.gpaBase), size);
            return true;
        }
    }

    /* 2. Framebuffer range */
    const FramebufferInfo &vram = getVram();
    if (vram.hva && rangeWithin(gpa, size, vram.gpa, vram.size)) {
        memcpy(dstHost, vram.hva + (gpa - vram.gpa), size);
        return true;
    }

    /* 3. Host adapter translation */
    if (m_hasAdapter && m_adapter.guestRamMap) {
        void *hva = m_adapter.guestRamMap(m_adapter.opaque, gpa, size, false);
        if (hva) {
            memcpy(dstHost, hva, size);
            return true;
        }
    }

    /* 4. Host adapter direct read */
    if (m_hasAdapter && m_adapter.guestRamRead) {
        return m_adapter.guestRamRead(m_adapter.opaque, gpa, dstHost, size);
    }

    return false;
}

bool GuestMemoryManager::writePhysicalLocked(uint64_t gpa, const void *srcHost, size_t size) {
    if (size == 0) return true;

    /* 1. Direct RAM block lookup */
    for (const auto &block : m_ramBlocks) {
        if (rangeWithin(gpa, size, block.gpaBase, block.size)) {
            memcpy(block.hvaBase + (gpa - block.gpaBase), srcHost, size);
            return true;
        }
    }

    /* 2. Framebuffer range */
    const FramebufferInfo &vram = getVram();
    if (vram.hva && rangeWithin(gpa, size, vram.gpa, vram.size)) {
        memcpy(vram.hva + (gpa - vram.gpa), srcHost, size);
        return true;
    }

    /* 3. Host adapter translation */
    if (m_hasAdapter && m_adapter.guestRamMap) {
        void *hva = m_adapter.guestRamMap(m_adapter.opaque, gpa, size, true);
        if (hva) {
            memcpy(hva, srcHost, size);
            return true;
        }
    }

    /* 4. Host adapter direct write */
    if (m_hasAdapter && m_adapter.guestRamWrite) {
        return m_adapter.guestRamWrite(m_adapter.opaque, gpa, srcHost, size);
    }

    return false;
}

void* GuestMemoryManager::gpaToHva(uint64_t gpa, size_t size, bool isWrite) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto &block : m_ramBlocks) {
        if (rangeWithin(gpa, size, block.gpaBase, block.size)) {
            return block.hvaBase + (gpa - block.gpaBase);
        }
    }
    if (m_fb.hva && rangeWithin(gpa, size, m_fb.gpa, m_fb.size)) {
        return m_fb.hva + (gpa - m_fb.gpa);
    }
    if (m_hasAdapter && m_adapter.guestRamMap) {
        return m_adapter.guestRamMap(m_adapter.opaque, gpa, size, isWrite);
    }
    return nullptr;
}

} // namespace svga3_vlkn
