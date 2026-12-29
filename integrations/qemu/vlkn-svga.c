/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "ui/console.h"
#if __has_include("system/address-spaces.h")
#include "system/address-spaces.h"   /* QEMU 10+ */
#else
#include "exec/address-spaces.h"
#endif
#include "migration/blocker.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/rcu.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/memalign.h"
#include <poll.h>
#ifdef __linux__
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#endif
#include "vlkn-svga.h"
#include "trace.h"
#undef PCI_VENDOR_ID_VMWARE
#include <svga3_vlkn.h>
#include <vmsvga/svga3d_caps.h>

#define VLKN_SVGA_MAX_PENDING_FENCES 64
#define VLKN_SVGA_FENCE_IRQS (SVGA_IRQFLAG_ANY_FENCE | SVGA_IRQFLAG_FENCE_GOAL)

/* Guest-backed object registers and capability (VMware svga_reg.h). */
#define VLKN_CAP_COMMAND_BUFFERS           0x01000000u
#define VLKN_CAP_GBOBJECTS                 0x08000000u
#define VLKN_CAP_DX                        0x10000000u
#define VLKN_CAP_CAP2_REGISTER             0x80000000u
#define VLKN_CAP2_INTRA_SURFACE_COPY      0x00000002u
#define VLKN_CAP2_DX2                     0x00000004u
#define VLKN_DEVCAP_DXCONTEXT             95u
#define VLKN_REG_CAP2                     59u
#define VLKN_REG_COMMAND_LOW               48
#define VLKN_REG_COMMAND_HIGH              49
#define VLKN_REG_MAX_PRIMARY_MEM           50
#define VLKN_REG_SUGGESTED_GBOBJECT_MEM_KB 51
#define VLKN_REG_DEV_CAP                   52
#define VLKN_REG_SCREENTARGET_MAX_WIDTH    55
#define VLKN_REG_SCREENTARGET_MAX_HEIGHT   56
#define VLKN_REG_MOB_MAX_SIZE              57
#define VLKN_CMD_DEFINE_GB_SCREENTARGET    1124
#define VLKN_CMD_DESTROY_GB_SCREENTARGET   1125
#define VLKN_CMD_DX_DESTROY_CONTEXT        1144
#define VLKN_SCREENTARGET_MAX              8192

/* vmwgfx/device_include/svga_reg.h: physical command buffer transport. */
enum {
    VLKN_CB_CONTEXT_MASK = 0x3f,
    VLKN_CB_DEVICE_CONTEXT = 0x3f,
    VLKN_CB_FLAG_NO_IRQ = 1 << 0,
    VLKN_CB_FLAG_DX_CONTEXT = 1 << 1,
    VLKN_CB_COMPLETED = 1,
    VLKN_CB_COMMAND_ERROR = 3,
    VLKN_CB_HEADER_ERROR = 4,
    VLKN_CB_SUBMISSION_ERROR = 6,
    VLKN_IRQ_COMMAND_BUFFER = 1 << 3,
    VLKN_IRQ_COMMAND_ERROR = 1 << 4,
    VLKN_DC_START_STOP_CONTEXT = 1,
    VLKN_DC_PREEMPT = 2,
};

struct VlknSvga {
    Svga3VlknDevice *device;
    PCIDevice *pci;
    QemuConsole *console;
    MemoryRegion *vram;
    Error *migration_blocker;
    VlknSvgaSetMode *set_mode;
    void *mode_opaque;
    /* Screen Object 2 state. Only the primary screen is supported. Backed by
     * VRAM at offset 0 it maps onto QEMU's console surface; elsewhere in VRAM
     * it is shown from scanout_mem, because offset 0 then belongs to another
     * guest buffer (newer vmwgfx keeps the kernel console there). */
    bool screen_active;
    bool screen_private;   /* scanout_mem shows a screen object */
    uint32_t screen_width, screen_height;
    bool gmrfb_defined;
    SVGAFifoCmdDefineGMRFB gmrfb;
    /* Asynchronous fences. FENCE submits GPU work and queues the guest value
     * with a sync_file for that work. Queued work completes in order, so only
     * the oldest file is watched; SVGA_FIFO_FENCE is written and the fence
     * interrupt raised from the main loop once it is readable. */
    bool async_fences;
    uint32_t *fifo;
    uint32_t irq_mask, irq_status;
    uint32_t completed_fence;
    bool has_completed_fence;
    struct { int fd; uint32_t value; uint64_t queries; } fences[VLKN_SVGA_MAX_PENDING_FENCES];
    unsigned fence_head, fence_count;
    int watched_fd;
    /* vmwgfx re-reads FIFO_FENCE when a fence interrupt arrives. Re-arm
     * interrupts while an enabled waiter can use the completed value. */
    QEMUTimer *fence_rearm;
    /* DX query results are written when their work finishes: before the next
     * guest fence is signalled, or from this timer if no fence follows. */
    QEMUTimer *query_poll;
    /* Some guests sleep on each query result right after submitting it. An
     * interrupt and wakeup then cost more than waiting here for a moment.
     * Set when the guest does that; counts down so that it has to repeat it. */
    unsigned query_waits;
    /* Guest-backed objects (vlkn-dx): the guest reads 3D caps through
     * SVGA_REG_DEV_CAP and scans out through screen targets. */
    bool guest_backed;
    bool fence_fault;
    uint32_t dev_cap_index;
    uint32_t command_high;
    bool command_context_enabled;
    /* Screen targets are shown from a host-owned buffer, not guest VRAM:
     * the guest keeps its own buffers in VRAM (vmwgfx places its front
     * buffer at offset 0), and real screen targets never scan VRAM out. */
    void *scanout_mem;
    pixman_image_t *scanout_image;
    size_t scanout_size;
    uint32_t scanout_width, scanout_height;
};

#define VLKN_SVGA_FENCE_REARM_MS 20
#define VLKN_FENCE_TIMEOUT_MS 2000
#define VLKN_QUERY_POLL_NS (1 * SCALE_MS)
#define VLKN_QUERY_WAIT_NS (500 * SCALE_US)
#define VLKN_QUERY_WAITS 32

/* Callbacks run under the BQL. Only ordinary RAM is accessible: routing a
 * guest-supplied GMR through MMIO could reenter this device under core locks.
 * Preflight the complete range before copying, so a bad tail writes nothing. */
static bool guest_transfer(VlknSvga *s, uint64_t gpa, void *data, size_t size, bool write)
{
    if (size && gpa > UINT64_MAX - (size - 1)) return false;
    RCU_READ_LOCK_GUARD();
    for (unsigned pass = 0; pass < (data ? 2 : 1); ++pass) {
        size_t done = 0;
        while (done < size) {
            hwaddr offset, length = size - done;
            MemoryRegion *mr = address_space_translate(pci_get_address_space(s->pci),
                gpa + done, &offset, &length, write, MEMTXATTRS_UNSPECIFIED);
            if (!length || !memory_region_is_ram(mr) || (write && memory_region_is_rom(mr))) return false;
            /* A single translation preflights the whole DX transfer when
             * the command buffer or MOB page fits in one RAM region. */
            const bool contiguous = s->guest_backed && length == size;
            if (data && (pass || contiguous)) {
                uint8_t *ram = memory_region_get_ram_ptr(mr);
                if (write) {
                    memcpy(ram + offset, (uint8_t *)data + done, length);
                    memory_region_set_dirty(mr, offset, length);
                } else memcpy((uint8_t *)data + done, ram + offset, length);
                if (contiguous) return true;
            }
            if (!data && contiguous) return true;
            done += length;
        }
    }
    return true;
}

static bool guest_read(void *opaque, uint64_t gpa, void *dst, size_t size)
{
    return guest_transfer(opaque, gpa, dst, size, false);
}

static bool guest_write(void *opaque, uint64_t gpa, const void *src, size_t size)
{
    return guest_transfer(opaque, gpa, (void *)src, size, true);
}

/* Used for query results, which race with the guest restarting the query. */
static bool guest_compare_exchange(void *opaque, uint64_t gpa, uint32_t expected, uint32_t desired)
{
    VlknSvga *s = opaque;
    RCU_READ_LOCK_GUARD();
    hwaddr offset, length = sizeof(uint32_t);
    MemoryRegion *mr = address_space_translate(pci_get_address_space(s->pci),
        gpa, &offset, &length, true, MEMTXATTRS_UNSPECIFIED);
    if (length < sizeof(uint32_t) || !memory_region_is_ram(mr) || memory_region_is_rom(mr)) return false;
    uint32_t *word = (uint32_t *)((uint8_t *)memory_region_get_ram_ptr(mr) + offset);
    if (!QEMU_PTR_IS_ALIGNED(word, sizeof(*word))) return false;
    const uint32_t old = cpu_to_le32(expected);
    if (qatomic_cmpxchg(word, old, cpu_to_le32(desired)) != old) return false;
    memory_region_set_dirty(mr, offset, sizeof(*word));
    return true;
}

static void *guest_map_readonly(void *opaque, uint64_t gpa, size_t size, bool write)
{
    VlknSvga *s = opaque;
    if (write || !size || gpa > UINT64_MAX - (size - 1)) return NULL;
    RCU_READ_LOCK_GUARD();
    hwaddr offset, length = size;
    MemoryRegion *mr = address_space_translate(pci_get_address_space(s->pci),
        gpa, &offset, &length, false, MEMTXATTRS_UNSPECIFIED);
    if (length < size || !memory_region_is_ram(mr)) return NULL;
    /* The caller holds the BQL until the copy finishes. */
    return (uint8_t *)memory_region_get_ram_ptr(mr) + offset;
}

static void display_update(void *opaque, int32_t x, int32_t y,
                           int32_t width, int32_t height)
{
    VlknSvga *s = opaque;
    if (trace_event_get_state_backends(TRACE_VLKN_DISPLAY_DAMAGE)) {
        DisplaySurface *surface = qemu_console_surface(s->console);
        if (surface)
            trace_vlkn_display_damage(x, y, width, height, surface_width(surface), surface_height(surface));
    }
    if (!vlkn_svga_owns_display(s)) {
        memory_region_set_dirty(s->vram, 0, memory_region_size(s->vram));
    }
    dpy_gfx_update(s->console, x, y, width, height);
}

static void set_guest_adapter(VlknSvga *s)
{
    const Svga3HostAdapter adapter = {
        .opaque = s, .guestRamRead = guest_read, .guestRamWrite = guest_write,
        .guestRamMap = s->guest_backed ? guest_map_readonly : NULL,
        .displayUpdate = display_update,
    };
    svga3_vlkn_device_set_host_adapter(s->device, &adapter);
}

static void update_irq(VlknSvga *s)
{
    /* The interrupt pin exists only with asynchronous fences. */
    if (!s->async_fences) return;
    pci_set_irq(s->pci, (s->irq_status & s->irq_mask) != 0);
}

static void raise_irq(VlknSvga *s, uint32_t flags)
{
    s->irq_status |= flags;
    update_irq(s);
}

static uint32_t reached_goal_irq(const VlknSvga *s)
{
    /* Wrap-safe comparison. Use the device's value rather than trusting
     * guest-writable FIFO_FENCE when re-arming an interrupt. */
    if (s->fifo && s->has_completed_fence &&
        (int32_t)(s->completed_fence - ldl_le_p(&s->fifo[SVGA_FIFO_FENCE_GOAL])) >= 0) {
        return SVGA_IRQFLAG_FENCE_GOAL;
    }
    return 0;
}

static void signal_fence(VlknSvga *s, uint32_t value)
{
    if (s->fifo) {
        s->completed_fence = value;
        s->has_completed_fence = true;
        stl_le_p(&s->fifo[SVGA_FIFO_FENCE], value);
        smp_wmb();
    }
    raise_irq(s, SVGA_IRQFLAG_ANY_FENCE | reached_goal_irq(s));
}

static void fence_ready(void *opaque);

static void fence_rearm(void *opaque)
{
    VlknSvga *s = opaque;
    uint32_t mask = s->irq_mask & VLKN_SVGA_FENCE_IRQS;
    if (!mask || s->fence_fault) return;
    uint32_t flags = mask & (SVGA_IRQFLAG_ANY_FENCE | reached_goal_irq(s));
    if (flags) raise_irq(s, flags);
    timer_mod(s->fence_rearm, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + VLKN_SVGA_FENCE_REARM_MS);
}

static void watch_oldest_fence(VlknSvga *s)
{
    int fd = s->fence_count ? s->fences[s->fence_head].fd : -1;
    if (fd == s->watched_fd) return;
    if (s->watched_fd >= 0) qemu_set_fd_handler(s->watched_fd, NULL, NULL, NULL);
    s->watched_fd = fd;
    if (fd >= 0) qemu_set_fd_handler(fd, fence_ready, NULL, s);
}

static void discard_fences(VlknSvga *s);

static void fence_fault(VlknSvga *s, const char *reason)
{
    if (!s->fence_fault) {
        error_report("SVGA3D: %s; disabling command processing until reset", reason);
        s->fence_fault = true;
        discard_fences(s);
    }
    raise_irq(s, VLKN_IRQ_COMMAND_ERROR);
}

/* Readable sync files may carry a GPU error. Only status 1 proves completion. */
static bool sync_file_completed(int fd)
{
#ifdef __linux__
    struct sync_file_info info = { 0 };
    return ioctl(fd, SYNC_IOC_FILE_INFO, &info) == 0 && info.status == 1;
#else
    return false;
#endif
}

/* The guest reads query results once their fence has passed. */
static bool complete_queries(VlknSvga *s, uint64_t serial)
{
    if (!serial || svga3_vlkn_device_complete_queries(s->device, serial) == SVGA3_VLKN_SUCCESS) return true;
    fence_fault(s, "query results could not be read");
    return false;
}

static bool queries_need_poll(VlknSvga *s)
{
    if (!s->query_poll || s->fence_fault) return false;
    const uint64_t pending = svga3_vlkn_device_pending_query_serial(s->device);
    if (!pending) return false;
    const unsigned newest = (s->fence_head + s->fence_count - 1) % VLKN_SVGA_MAX_PENDING_FENCES;
    return !s->fence_count || s->fences[newest].queries < pending;
}

static void poll_queries(void *opaque)
{
    VlknSvga *s = opaque;
    if (!queries_need_poll(s)) return;
    if (svga3_vlkn_device_complete_queries(s->device, 0) != SVGA3_VLKN_SUCCESS) {
        fence_fault(s, "query results could not be read");
        return;
    }
    if (queries_need_poll(s))
        timer_mod(s->query_poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VLKN_QUERY_POLL_NS);
}

static void watch_queries(VlknSvga *s)
{
    if (queries_need_poll(s) && !timer_pending(s->query_poll))
        timer_mod(s->query_poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + VLKN_QUERY_POLL_NS);
}

typedef enum VlknFenceWait {
    VLKN_FENCE_POLL,
    VLKN_FENCE_WAIT_ONE,
    VLKN_FENCE_WAIT_ALL,
} VlknFenceWait;

static void retire_fences(VlknSvga *s, VlknFenceWait mode)
{
    bool wait = mode != VLKN_FENCE_POLL;
    bool retired = false;
    uint32_t value = 0;
    const int64_t deadline = wait ?
        qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + VLKN_FENCE_TIMEOUT_MS : 0;
    while (s->fence_count) {
        int fd = s->fences[s->fence_head].fd;
        struct pollfd request = { .fd = fd, .events = POLLIN };
        int ready;
        do {
            const int timeout = wait ? MAX(0, deadline - qemu_clock_get_ms(QEMU_CLOCK_REALTIME)) : 0;
            ready = poll(&request, 1, timeout);
        } while (ready < 0 && errno == EINTR && wait &&
                 qemu_clock_get_ms(QEMU_CLOCK_REALTIME) < deadline);
        if (ready < 0 && errno == EINTR && !wait) break;
        if (ready == 0 && !wait) break;
        if (ready <= 0 || request.revents != POLLIN || !sync_file_completed(fd)) {
            fence_fault(s, ready == 0 ? "fence timed out" : "fence completion could not be verified");
            break;
        }
        wait = mode == VLKN_FENCE_WAIT_ALL;
        if (fd == s->watched_fd) {
            qemu_set_fd_handler(fd, NULL, NULL, NULL);
            s->watched_fd = -1;
        }
        close(fd);
        const uint64_t queries = s->fences[s->fence_head].queries;
        value = s->fences[s->fence_head].value;
        s->fence_head = (s->fence_head + 1) % VLKN_SVGA_MAX_PENDING_FENCES;
        s->fence_count--;
        if (!complete_queries(s, queries)) break;
        retired = true;
    }
    if (retired) signal_fence(s, value);
    watch_oldest_fence(s);
}

static void fence_ready(void *opaque)
{
    retire_fences(opaque, VLKN_FENCE_POLL);
}

static void discard_fences(VlknSvga *s)
{
    while (s->fence_count) {
        int fd = s->fences[s->fence_head].fd;
        if (fd == s->watched_fd) {
            qemu_set_fd_handler(fd, NULL, NULL, NULL);
            s->watched_fd = -1;
        }
        close(fd);
        s->fence_head = (s->fence_head + 1) % VLKN_SVGA_MAX_PENDING_FENCES;
        s->fence_count--;
    }
    s->fence_head = 0;
}

static bool queue_fence(VlknSvga *s, uint32_t value)
{
    if (s->fence_count == VLKN_SVGA_MAX_PENDING_FENCES) {
        retire_fences(s, VLKN_FENCE_WAIT_ONE);
        if (s->fence_fault) return false;
    }
    if (s->query_waits && svga3_vlkn_device_pending_query_serial(s->device)) {
        const bool finished = svga3_vlkn_device_finishes_within(s->device, VLKN_QUERY_WAIT_NS);
        s->query_waits = finished ? s->query_waits - 1 : 0;
    }
    int fd = -1;
    if (svga3_vlkn_device_export_completion_fd(s->device, &fd) != SVGA3_VLKN_SUCCESS) {
        fence_fault(s, "fence export failed");
        return false;
    }
    const uint64_t queries = svga3_vlkn_device_pending_query_serial(s->device);
    if (fd < 0) {
        // Older empty export submissions may still be pending even after
        // all tracked rendering slots finish. Verify them under one deadline.
        retire_fences(s, VLKN_FENCE_WAIT_ALL);
        if (s->fence_fault || !complete_queries(s, queries)) return false;
        signal_fence(s, value);
        return true;
    }
    unsigned tail = (s->fence_head + s->fence_count) % VLKN_SVGA_MAX_PENDING_FENCES;
    s->fences[tail].fd = fd;
    s->fences[tail].value = value;
    s->fences[tail].queries = queries;
    s->fence_count++;
    watch_oldest_fence(s);
    return true;
}

void vlkn_svga_set_async_fences(VlknSvga *s, bool enabled)
{
    if (!s) return;
    if (svga3_vlkn_device_set_async_fences(s->device, enabled) != SVGA3_VLKN_SUCCESS) {
        error_report("SVGA3D asynchronous fences unavailable");
        enabled = false;
    }
    s->async_fences = enabled;
    if (enabled && !s->fence_rearm)
        s->fence_rearm = timer_new_ms(QEMU_CLOCK_VIRTUAL, fence_rearm, s);
    if (enabled && !s->query_poll)
        s->query_poll = timer_new_ns(QEMU_CLOCK_VIRTUAL, poll_queries, s);
    if (svga3_vlkn_device_set_deferred_queries(s->device, enabled ? guest_compare_exchange : NULL, s) !=
            SVGA3_VLKN_SUCCESS)
        fence_fault(s, "could not change query completion");
}

uint32_t vlkn_svga_irq_status(VlknSvga *s)
{
    return s ? s->irq_status : 0;
}

void vlkn_svga_irq_ack(VlknSvga *s, uint32_t flags)
{
    if (!s) return;
    s->irq_status &= ~flags;
    update_irq(s);
}

static void submit_command_buffer(VlknSvga *s, uint32_t low);

void vlkn_svga_reg_write(VlknSvga *s, uint32_t reg, uint32_t value)
{
    if (!s) return;
    if (reg == VLKN_REG_COMMAND_HIGH || reg == VLKN_REG_COMMAND_LOW) {
        if (s->guest_backed) {
            if (reg == VLKN_REG_COMMAND_HIGH) s->command_high = value;
            else submit_command_buffer(s, value);
        }
        return;
    }
    if (reg == VLKN_REG_DEV_CAP) {
        s->dev_cap_index = value;
        return;
    }
    if (reg == SVGA_REG_IRQMASK) {
        uint32_t newly_enabled = value & ~s->irq_mask;
        /* With one fence outstanding, that is the one the guest waits for. */
        if ((newly_enabled & VLKN_SVGA_FENCE_IRQS) && s->fence_count == 1 && s->fences[s->fence_head].queries)
            s->query_waits = VLKN_QUERY_WAITS;
        s->irq_mask = value;
        /* A fence can retire before vmwgfx acknowledges stale status and
         * enables its goal interrupt. Re-evaluate the goal on enable. */
        s->irq_status |= newly_enabled & reached_goal_irq(s);
        update_irq(s);
        if (s->fence_rearm) {
            if (value & VLKN_SVGA_FENCE_IRQS) {
                if (!timer_pending(s->fence_rearm))
                    timer_mod(s->fence_rearm, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                              VLKN_SVGA_FENCE_REARM_MS);
            } else {
                timer_del(s->fence_rearm);
            }
        }
    }
}

VlknSvga *vlkn_svga_new(PCIDevice *pci, QemuConsole *console,
                       MemoryRegion *vram, VlknSvgaSetMode *set_mode,
                       void *mode_opaque, Error **errp)
{
    VlknSvga *s = g_new0(VlknSvga, 1);
    s->set_mode = set_mode;
    s->mode_opaque = mode_opaque;
    s->watched_fd = -1;
    Svga3VlknConfigV1 config;
    char diagnostic[256];
    svga3_vlkn_config_init(&config);
    config.device.appName = "QEMU SVGA3D";
    config.device.enableValidationLayers = g_strcmp0(g_getenv("SVGA3_VLKN_VALIDATE"), "1") == 0;
    s->pci = pci;
    s->console = console;
    s->vram = vram;
    if (svga3_vlkn_device_create_ex(&config, &s->device, diagnostic,
                                  sizeof(diagnostic)) != SVGA3_VLKN_SUCCESS) {
        error_setg(errp, "SVGA3D initialization failed: %s", diagnostic);
        g_free(s);
        return NULL;
    }
    svga3_vlkn_device_enable_bounded_waits(s->device);
    set_guest_adapter(s);
    error_setg(&s->migration_blocker,
               "SVGA3D Vulkan state cannot be migrated or snapshotted");
    if (migrate_add_blocker(&s->migration_blocker, errp) < 0) {
        svga3_vlkn_device_destroy(s->device);
        g_free(s);
        return NULL;
    }
    return s;
}

static void free_scanout_pixels(pixman_image_t *image, void *pixels)
{
    (void)image;
    qemu_vfree(pixels);
}

/* Drop the GPU's reference before detaching the console. Display listeners
 * can retain a Pixman reference after the console switches surfaces. */
static bool release_scanout(VlknSvga *s, bool show_vram)
{
    if (!s->scanout_image) return true;
    const uint32_t width = s->scanout_width, height = s->scanout_height;
    void *vram = memory_region_get_ram_ptr(s->vram);
    if (svga3_vlkn_device_set_framebuffer(s->device, vram, pci_get_bar_addr(s->pci, 1),
            memory_region_size(s->vram), width, height, width * 4, 32) != SVGA3_VLKN_SUCCESS)
        return false;

    DisplaySurface *current = qemu_console_surface(s->console);
    if (current && current->image == s->scanout_image) {
        DisplaySurface *replacement = show_vram ?
            qemu_create_displaysurface_from(width, height, PIXMAN_x8r8g8b8, width * 4, vram) : NULL;
        dpy_gfx_replace_surface(s->console, replacement);
    }
    pixman_image_unref(s->scanout_image);
    s->scanout_image = NULL;
    s->scanout_mem = NULL;
    s->scanout_width = s->scanout_height = 0;
    s->scanout_size = 0;
    s->screen_private = false;
    return true;
}

void vlkn_svga_free(VlknSvga *s)
{
    if (!s) {
        return;
    }
    discard_fences(s);
    if (s->fence_rearm) timer_free(s->fence_rearm);
    if (s->query_poll) timer_free(s->query_poll);
    migrate_del_blocker(&s->migration_blocker);
    if (!release_scanout(s, false)) {
        /* Keep the renderer's Pixman reference if a timed-out submission
         * may still access the import. The console can detach independently. */
        DisplaySurface *current = qemu_console_surface(s->console);
        if (current && current->image == s->scanout_image)
            dpy_gfx_replace_surface(s->console, NULL);
    }
    svga3_vlkn_device_destroy(s->device);
    g_free(s);
}

void vlkn_svga_reset(VlknSvga *s)
{
    if (!s) return;
    s->screen_active = false;
    s->gmrfb_defined = false;
    s->dev_cap_index = 0;
    s->command_high = 0;
    s->command_context_enabled = false;
    discard_fences(s);
    if (s->fence_rearm) timer_del(s->fence_rearm);
    if (s->query_poll) timer_del(s->query_poll);
    s->irq_mask = s->irq_status = 0;
    s->has_completed_fence = false;
    s->query_waits = 0;
    update_irq(s);
    if (svga3_vlkn_device_reset(s->device) == SVGA3_VLKN_SUCCESS &&
        release_scanout(s, true)) {
        s->fence_fault = false;
    } else {
        fence_fault(s, "reset failed; restart QEMU to recreate the Vulkan device");
    }
}

/* Device capability as the guest sees it: display formats also advertise
 * the scanout bits Mesa's legacy screen setup expects. */
static uint32_t devcap_value(VlknSvga *s, uint32_t cap, bool *supported)
{
    uint32_t value = 0;
    *supported = svga3_vlkn_query_cap(s->device, cap, &value);
    if (*supported &&
        (cap == SVGA3D_DEVCAP_SURFACEFMT_X8R8G8B8 ||
         cap == SVGA3D_DEVCAP_SURFACEFMT_R5G6B5 ||
         cap == SVGA3D_DEVCAP_SURFACEFMT_X1R5G5B5) &&
        (value & SVGA3DFORMAT_OP_OFFSCREEN_RENDERTARGET))
        value |= SVGA3DFORMAT_OP_DISPLAYMODE | SVGA3DFORMAT_OP_3DACCELERATION
            | SVGA3DFORMAT_OP_MEMBEROFGROUP_ARGB | SVGA3DFORMAT_OP_CONVERT_TO_ARGB;
    return value;
}

/* Give the console a page-aligned host buffer (GPU-importable) for the
 * primary screen target. The previous buffer is freed once replaced. */
static bool show_screen_target(VlknSvga *s, uint32_t width, uint32_t height)
{
    if (s->scanout_mem && s->scanout_width == width && s->scanout_height == height) {
        return true;
    }
    const size_t bytes = ROUND_UP((size_t)width * height * 4, qemu_real_host_page_size());
    void *mem = qemu_memalign(qemu_real_host_page_size(), bytes);
    memset(mem, 0, bytes);
    /* Complete writes into the old scanout and release its Vulkan import
     * before replacing the console surface and freeing the allocation. */
    if (svga3_vlkn_device_set_framebuffer(s->device, mem, 0, bytes, width, height, width * 4, 32) !=
            SVGA3_VLKN_SUCCESS) {
        qemu_vfree(mem);
        return false;
    }
    DisplaySurface *ds = qemu_create_displaysurface_from(width, height, PIXMAN_x8r8g8b8,
                                                         width * 4, mem);
    pixman_image_set_destroy_function(ds->image, free_scanout_pixels, mem);
    pixman_image_t *old_image = s->scanout_image;
    s->scanout_image = pixman_image_ref(ds->image);
    dpy_gfx_replace_surface(s->console, ds);
    if (old_image) pixman_image_unref(old_image);
    s->scanout_mem = mem;
    s->scanout_size = bytes;
    s->scanout_width = width;
    s->scanout_height = height;
    s->screen_active = false;
    dpy_gfx_update_full(s->console);
    return true;
}

bool vlkn_svga_owns_display(VlknSvga *s)
{
    return s && s->scanout_mem && s->scanout_width;
}

bool vlkn_svga_set_legacy_framebuffer(VlknSvga *s, uint32_t width, uint32_t height,
                                     uint32_t pitch, uint32_t bpp)
{
    if (s->fence_fault) return false;
    /* Framebuffer registration drains pending writes and discards old-mode
     * damage before changing the geometry. The caller still owns the old console. */
    const Svga3VlknStatus status = svga3_vlkn_device_set_framebuffer(s->device,
        memory_region_get_ram_ptr(s->vram), pci_get_bar_addr(s->pci, 1),
        memory_region_size(s->vram), width, height, pitch, bpp);
    if (status == SVGA3_VLKN_ERROR_DEVICE_LOST)
        fence_fault(s, "could not finish old framebuffer work");
    if (status != SVGA3_VLKN_SUCCESS) return false;
    return svga3_vlkn_device_set_vram(s->device, NULL, 0, 0) == SVGA3_VLKN_SUCCESS;
}

void vlkn_svga_deliver_presents(VlknSvga *s)
{
    if (s && !s->fence_fault) svga3_vlkn_device_deliver_presents(s->device);
}

void vlkn_svga_finish_presents(VlknSvga *s)
{
    if (s && !s->fence_fault &&
        svga3_vlkn_device_finish_presents(s->device) != SVGA3_VLKN_SUCCESS)
        fence_fault(s, "Vulkan screen present did not complete");
}

void vlkn_svga_set_guest_backed(VlknSvga *s, bool enabled)
{
    if (!s) return;
    if (enabled) {
        /* Without DX contexts the guest would get guest-backed objects but
         * only the VGPU9 protocol. Give it the ordinary VGPU9 device. */
        uint32_t dx_contexts = 0;
        svga3_vlkn_device_set_guest_backed(s->device, true);
        enabled = svga3_vlkn_query_cap(s->device, VLKN_DEVCAP_DXCONTEXT, &dx_contexts) && dx_contexts;
        if (!enabled) {
            warn_report("vmware-svga: the Vulkan device lacks features needed by vlkn-dx; using VGPU9");
        }
    }
    s->guest_backed = enabled;
    set_guest_adapter(s);
    svga3_vlkn_device_set_guest_backed(s->device, enabled);
    /* Screen targets present every frame; let the GPU write the host scanout directly. */
    svga3_vlkn_device_set_framebuffer_import(s->device, enabled);
}

void vlkn_svga_fifo_init(VlknSvga *s, uint32_t *fifo)
{
    s->fifo = fifo;
    /* The capability record occupies FIFO registers, before FIFO_MIN. */
    stl_le_p(&fifo[SVGA_FIFO_CAPABILITIES], SVGA_FIFO_CAP_FENCE | SVGA_FIFO_CAP_PITCHLOCK |
             SVGA_FIFO_CAP_SCREEN_OBJECT_2);
    stl_le_p(&fifo[SVGA_FIFO_3D_HWVERSION], SVGA3D_HWVERSION_WS8_B1);
    stl_le_p(&fifo[SVGA_FIFO_FENCE], 0);
    uint32_t count = 0;
    for (uint32_t cap = 0; cap < SVGA3D_DEVCAP_MAX; ++cap) {
        bool supported;
        uint32_t value = devcap_value(s, cap, &supported);
        if (!supported) {
            continue;
        }
        stl_le_p(&fifo[34 + 2 * count], cap);
        stl_le_p(&fifo[35 + 2 * count++], value);
    }
    stl_le_p(&fifo[32], 2 + 2 * count);
    stl_le_p(&fifo[33], SVGA3DCAPS_RECORD_DEVCAPS);
    stl_le_p(&fifo[34 + 2 * count], 0);
}

uint32_t vlkn_svga_reg(VlknSvga *s, uint32_t reg)
{
    switch (reg) {
    case SVGA_REG_CAPABILITIES:
        /* vmwgfx refuses to probe without PITCHLOCK; QEMU already accepts
         * SVGA_REG_PITCHLOCK writes and reads it back as 0 (no fixed pitch). */
        return SVGA_CAP_3D | SVGA_CAP_EXTENDED_FIFO | SVGA_CAP_GMR2 |
               SVGA_CAP_PITCHLOCK | SVGA_CAP_SCREEN_OBJECT_2 |
               (s->async_fences ? SVGA_CAP_IRQMASK : 0) |
               (s->guest_backed ? VLKN_CAP_GBOBJECTS | VLKN_CAP_COMMAND_BUFFERS |
                                  VLKN_CAP_DX | VLKN_CAP_CAP2_REGISTER : 0);
    case SVGA_REG_IRQMASK: return s->irq_mask;
    case SVGA_REG_MEM_REGS: return 1024;
    case SVGA_REG_GMR_MAX_IDS: return 1024;
    case SVGA_REG_GMR_MAX_DESCRIPTOR_LENGTH: return 2048;
    case SVGA_REG_GMRS_MAX_PAGES: return 1048576;
    case SVGA_REG_MEMORY_SIZE: return 256 * MiB;
    /* One primary display in either mode. vmwgfx marks every output
     * disconnected when this reads 0. */
    case SVGA_REG_NUM_DISPLAYS: return 1;
    default: break;
    }
    if (!s->guest_backed) return 0;
    switch (reg) {
    case VLKN_REG_CAP2: return VLKN_CAP2_INTRA_SURFACE_COPY | VLKN_CAP2_DX2;
    case VLKN_REG_DEV_CAP: {
        bool supported;
        uint32_t value = devcap_value(s, s->dev_cap_index, &supported);
        return supported ? value : 0;
    }
    case VLKN_REG_SUGGESTED_GBOBJECT_MEM_KB: return 1024 * 1024;   /* 1 GiB of MOBs */
    case VLKN_REG_MOB_MAX_SIZE: return 1024 * MiB;
    case VLKN_REG_MAX_PRIMARY_MEM: return (uint32_t)memory_region_size(s->vram);
    case VLKN_REG_SCREENTARGET_MAX_WIDTH:
    case VLKN_REG_SCREENTARGET_MAX_HEIGHT: return VLKN_SCREENTARGET_MAX;
    default: return 0;
    }
}

typedef struct BlitImage {
    uint8_t *mem;
    uint64_t size, base;
    uint32_t pitch;
} BlitImage;

static BlitImage gmrfb_image(VlknSvga *s)
{
    return (BlitImage){ memory_region_get_ram_ptr(s->vram), memory_region_size(s->vram),
                        s->gmrfb.ptr.offset, s->gmrfb.bytesPerLine };
}

static BlitImage screen_image(VlknSvga *s)
{
    if (s->screen_private)
        return (BlitImage){ s->scanout_mem, s->scanout_size, 0, s->screen_width * 4 };
    return (BlitImage){ memory_region_get_ram_ptr(s->vram), memory_region_size(s->vram),
                        0, s->screen_width * 4 };
}

/* Copy a clipped rectangle between the screen and a VRAM image. Every row is
 * validated before anything is written, and rows are staged because source and
 * destination may overlap with different pitches. */
static bool screen_blit(VlknSvga *s, BlitImage from, int64_t sx, int64_t sy,
                        BlitImage to, int64_t dx, int64_t dy, int64_t w, int64_t h)
{
    const uint32_t src_pitch = from.pitch, dst_pitch = to.pitch;
    if (w <= 0 || h <= 0) return true;
    if (sx < 0 || sy < 0 || dx < 0 || dy < 0 || !src_pitch || !dst_pitch) return false;
    const uint64_t row = (uint64_t)w * 4;
    if ((uint64_t)sx * 4 + row > src_pitch || (uint64_t)dx * 4 + row > dst_pitch) return false;
    const uint64_t src = from.base + (uint64_t)sy * src_pitch + (uint64_t)sx * 4;
    const uint64_t dst = to.base + (uint64_t)dy * dst_pitch + (uint64_t)dx * 4;
    if (from.base >= from.size || to.base >= to.size || src >= from.size || dst >= to.size ||
        (uint64_t)(h - 1) > (from.size - src) / src_pitch ||
        (uint64_t)(h - 1) > (to.size - dst) / dst_pitch ||
        row > from.size - (src + (uint64_t)(h - 1) * src_pitch) ||
        row > to.size - (dst + (uint64_t)(h - 1) * dst_pitch)) return false;
    g_autofree uint8_t *stage = g_try_malloc(row * h);
    if (!stage) return false;
    for (int64_t y = 0; y < h; ++y)
        memcpy(stage + y * row, from.mem + src + y * src_pitch, row);
    for (int64_t y = 0; y < h; ++y)
        memcpy(to.mem + dst + y * dst_pitch, stage + y * row, row);
    if (to.mem != s->scanout_mem)
        memory_region_set_dirty(s->vram, 0, to.size);
    return true;
}

static bool gmrfb_usable(VlknSvga *s)
{
    return s->gmrfb_defined && s->gmrfb.ptr.gmrId == SVGA_GMR_FRAMEBUFFER &&
           s->gmrfb.format.s.bitsPerPixel == 32 && s->gmrfb.format.s.colorDepth == 24;
}

/* Highest 32-bit word each handler reads, including the opcode word. */
static size_t screen_command_min_size(uint32_t cmd)
{
    switch (cmd) {
    case SVGA_CMD_DEFINE_SCREEN: return 11 * 4;
    case SVGA_CMD_DESTROY_SCREEN: return 2 * 4;
    case SVGA_CMD_DEFINE_GMRFB: return 5 * 4;
    case SVGA_CMD_BLIT_GMRFB_TO_SCREEN:
    case SVGA_CMD_BLIT_SCREEN_TO_GMRFB: return 8 * 4;
    default: return 4;
    }
}

static bool deactivate_screen(VlknSvga *s)
{
    s->screen_active = false;
    if (s->screen_private && !release_scanout(s, true)) {
        fence_fault(s, "could not release the screen");
        return false;
    }
    return true;
}

static bool screen_command(VlknSvga *s, uint32_t cmd, const uint8_t *p, size_t size)
{
    const uint32_t *w = (const uint32_t *)p;  /* p is a g_malloc'd copy */
#define W(i) ldl_le_p(&w[i])
    if (size < screen_command_min_size(cmd)) {
        error_report_once("SVGA3D: truncated screen command %u", cmd);
        return false;
    }
    switch (cmd) {
    case SVGA_CMD_DEFINE_SCREEN: {
        /* A screen target owns the console. */
        if (vlkn_svga_owns_display(s) && !s->screen_private) return false;
        const uint32_t id = W(2), flags = W(3), width = W(4), height = W(5);
        const uint32_t gmr = W(8), offset = W(9), pitch = W(10);
        if (id != 0) {
            error_report_once("SVGA3D: only the primary screen is supported (id %u)", id);
            return false;
        }
        if (flags & SVGA_SCREEN_DEACTIVATE || !width || !height) {
            return deactivate_screen(s);
        }
        const uint64_t vram_size = memory_region_size(s->vram);
        if (gmr != SVGA_GMR_FRAMEBUFFER || width > 8192 || height > 8192 ||
            pitch != width * 4 || (uint64_t)pitch * height > vram_size ||
            offset > vram_size - (uint64_t)pitch * height) {
            error_report_once("SVGA3D: unsupported screen backing gmr=%u offset=%u pitch=%u %ux%u",
                              gmr, offset, pitch, width, height);
            return false;
        }
        if (offset) {
            if (!show_screen_target(s, width, height)) return false;
            s->screen_private = true;
        } else {
            if (!release_scanout(s, true)) {
                fence_fault(s, "could not release the previous screen");
                return false;
            }
            s->set_mode(s->mode_opaque, width, height);
        }
        s->screen_width = width;
        s->screen_height = height;
        s->screen_active = true;
        dpy_gfx_update(s->console, 0, 0, width, height);
        return true;
    }
    case SVGA_CMD_DESTROY_SCREEN:
        return W(1) == 0 && deactivate_screen(s);
    case SVGA_CMD_DEFINE_GMRFB:
        s->gmrfb.ptr.gmrId = W(1);
        s->gmrfb.ptr.offset = W(2);
        s->gmrfb.bytesPerLine = W(3);
        s->gmrfb.format.value = W(4);
        s->gmrfb_defined = true;
        return true;
    case SVGA_CMD_BLIT_GMRFB_TO_SCREEN:
    case SVGA_CMD_BLIT_SCREEN_TO_GMRFB: {
        const bool to_screen = cmd == SVGA_CMD_BLIT_GMRFB_TO_SCREEN;
        const int64_t ox = (int32_t)W(1), oy = (int32_t)W(2);
        int64_t left = (int32_t)W(3), top = (int32_t)W(4);
        int64_t right = (int32_t)W(5), bottom = (int32_t)W(6);
        if (!s->screen_active || W(7) != 0 || !gmrfb_usable(s)) {
            error_report_once("SVGA3D: screen blit needs the primary screen and a 32-bpp VRAM GMRFB");
            return false;
        }
        /* Clip to the screen; clipping the screen side moves the GMRFB origin. */
        const int64_t x0 = MAX(left, 0), y0 = MAX(top, 0);
        const int64_t x1 = MIN(right, (int64_t)s->screen_width);
        const int64_t y1 = MIN(bottom, (int64_t)s->screen_height);
        if (x1 <= x0 || y1 <= y0) return true;
        const int64_t gx = ox + (x0 - left), gy = oy + (y0 - top);
        bool ok;
        if (to_screen) {
            /* A GPU present must not land on top of the blit. */
            ok = svga3_vlkn_device_finish_presents(s->device) == SVGA3_VLKN_SUCCESS;
            if (!ok) fence_fault(s, "Vulkan screen present did not complete");
            if (ok) {
                ok = screen_blit(s, gmrfb_image(s), gx, gy, screen_image(s), x0, y0,
                                 x1 - x0, y1 - y0);
            }
            if (ok) dpy_gfx_update(s->console, x0, y0, x1 - x0, y1 - y0);
        } else {
            /* 3D presents write the screen on the GPU; finish them first. */
            ok = svga3_vlkn_device_wait_idle(s->device) == SVGA3_VLKN_SUCCESS;
            if (!ok) fence_fault(s, "Vulkan screen readback did not complete");
            if (ok)
                ok = screen_blit(s, screen_image(s), x0, y0, gmrfb_image(s), gx, gy,
                                 x1 - x0, y1 - y0);
        }
        if (!ok) error_report_once("SVGA3D: rejected out-of-bounds screen blit");
        return ok;
    }
    default:
        return true;  /* annotations are hints and may be ignored */
    }
#undef W
}

static bool is_screen_command(uint32_t cmd)
{
    return cmd == SVGA_CMD_DEFINE_SCREEN || cmd == SVGA_CMD_DESTROY_SCREEN ||
           cmd == SVGA_CMD_DEFINE_GMRFB || cmd == SVGA_CMD_BLIT_GMRFB_TO_SCREEN ||
           cmd == SVGA_CMD_BLIT_SCREEN_TO_GMRFB || cmd == SVGA_CMD_ANNOTATION_FILL ||
           cmd == SVGA_CMD_ANNOTATION_COPY;
}

static int execute_packet(VlknSvga *s, uint8_t *fifo, const uint8_t *packet,
                          size_t packet_size, uint32_t dx_context, size_t *error_offset)
{
    const bool command_buffer = error_offset != NULL;
    if (error_offset) *error_offset = 0;
    const uint32_t cmd = ldl_le_p(packet);
    if (s->fence_fault) return -1;
    if (is_screen_command(cmd)) {
        if (!screen_command(s, cmd, packet, packet_size) && command_buffer) return -1;
        return (int)packet_size;
    }
    /* The primary screen target becomes the console mode before the library
     * presents into VRAM. Body: stid, width, height, xRoot, yRoot, ... */
    uint32_t primary_width = 0, primary_height = 0;   /* applied once accepted */
    if (s->guest_backed && cmd == VLKN_CMD_DEFINE_GB_SCREENTARGET) {
        /* Validate the whole body first; a primary target the console cannot
         * show is dropped so the renderer never presents to a stale mode. */
        if (packet_size < 8 + 7 * 4 || ldl_le_p(packet + 4) < 7 * 4) {
            return command_buffer ? -1 : (int)packet_size;
        }
        const uint32_t stid = ldl_le_p(packet + 8), width = ldl_le_p(packet + 12);
        const uint32_t height = ldl_le_p(packet + 16);
        const int32_t x = (int32_t)ldl_le_p(packet + 20), y = (int32_t)ldl_le_p(packet + 24);
        if (stid == 0) {
            if (x != 0 || y != 0 || !width || !height ||
                width > VLKN_SCREENTARGET_MAX || height > VLKN_SCREENTARGET_MAX ||
                (uint64_t)width * height * 4 > memory_region_size(s->vram)) {
                error_report_once("SVGA3D: unsupported primary screen target %ux%u at %d,%d",
                                  width, height, x, y);
                return command_buffer ? -1 : (int)packet_size;
            }
            primary_width = width;
            primary_height = height;
        }
    }
    if (vlkn_svga_owns_display(s)) {
        const uint32_t pitch = s->scanout_width * 4;
        if (svga3_vlkn_device_set_framebuffer(s->device, s->scanout_mem, 0,
                s->scanout_size, s->scanout_width, s->scanout_height,
                pitch, 32) != SVGA3_VLKN_SUCCESS ||
            svga3_vlkn_device_set_vram(s->device, memory_region_get_ram_ptr(s->vram),
                pci_get_bar_addr(s->pci, 1), memory_region_size(s->vram)) != SVGA3_VLKN_SUCCESS) {
            return -1;
        }
    } else {
        DisplaySurface *surface = qemu_console_surface(s->console);
        if (!surface) {
            return -1;
        }
        if (!vlkn_svga_set_legacy_framebuffer(s, surface_width(surface), surface_height(surface),
                                              surface_stride(surface), surface_bits_per_pixel(surface))) {
            return -1;
        }
    }
    size_t consumed = 0;
    Svga3VlknStatus status = command_buffer ?
        svga3_vlkn_command_buffer_execute(s->device, dx_context, packet, packet_size, &consumed) :
        svga3_vlkn_fifo_execute(s->device, packet, packet_size, &consumed);
    if (status == SVGA3_VLKN_ERROR_DEVICE_LOST)
        fence_fault(s, "Vulkan command execution failed");
    if (status != SVGA3_VLKN_SUCCESS) {
        uint32_t failed = cmd;
        if (command_buffer && consumed < packet_size) {
            *error_offset = consumed;
            if (packet_size - consumed >= sizeof(failed)) {
                failed = ldl_le_p(packet + consumed);
            }
        }
        if (g_getenv("SVGA3_VLKN_TRACE_FIFO")) {
            error_report("SVGA3D command %u failed: %d", failed, status);
        } else {
            error_report_once("SVGA3D command %u failed: %d", failed, status);
        }
    } else if (s->guest_backed && cmd == VLKN_CMD_DESTROY_GB_SCREENTARGET &&
               packet_size >= 12 && ldl_le_p(packet + 8) == 0) {
        if (!release_scanout(s, true)) {
            fence_fault(s, "could not release the primary screen target");
            return -1;
        }
    } else if (primary_width) {
        if (!show_screen_target(s, primary_width, primary_height)) {
            return -1;
        }
        s->screen_private = s->screen_active = false;
        s->screen_width = primary_width;
        s->screen_height = primary_height;
    }
    if (cmd == SVGA_CMD_FENCE) {
        if (status != SVGA3_VLKN_SUCCESS || consumed != packet_size) {
            return -1;
        }
        if (s->async_fences) {
            if (!queue_fence(s, ldl_le_p(packet + 4))) return -1;
        } else if (fifo) {
            stl_le_p(fifo + SVGA_FIFO_FENCE * 4, ldl_le_p(packet + 4));
        }
    }
    if (command_buffer && status != SVGA3_VLKN_SUCCESS) return -1;
    if (consumed == 0 || consumed > packet_size) {
        return -1;
    }
    return (int)consumed;
}

int vlkn_svga_dispatch(VlknSvga *s, uint8_t *fifo, uint32_t min,
                       uint32_t max, uint32_t next, uint32_t stop)
{
    if (s->fence_fault) return -1;
    if (min < 4 * (SVGA_FIFO_STOP + 1) || min >= max ||
        stop < min || stop >= max || next < min || next >= max ||
        ((min | max | stop | next) & 3) != 0) {
        return -1;
    }
    uint32_t available = next >= stop ? next - stop : max - stop + next - min;
    uint8_t header[32];
    uint32_t header_avail = MIN(available, (uint32_t)sizeof(header));
    uint32_t header_tail = MIN(header_avail, max - stop);
    if (header_avail < 4) return -1;
    /* FIFO RAM is guest-writable at any time: classify, frame and execute
     * from private copies, never from a second read of the shared ring. */
    memcpy(header, fifo + stop, header_tail);
    memcpy(header + header_tail, fifo + min, header_avail - header_tail);
    uint32_t cmd = ldl_le_p(header);
    if (!(cmd >= SVGA_3D_CMD_BASE && cmd < SVGA_3D_CMD_FUTURE_MAX) &&
        cmd != SVGA_CMD_FENCE && cmd != SVGA_CMD_DEFINE_GMR2 &&
        cmd != SVGA_CMD_REMAP_GMR2 && !is_screen_command(cmd)) {
        return 0;
    }
    size_t packet_size = 0;
    if (svga3_vlkn_fifo_packet_size(header, available, &packet_size) != SVGA3_VLKN_SUCCESS) {
        return -1;
    }
    g_autofree uint8_t *packet = g_malloc(packet_size);
    uint32_t tail = MIN((uint32_t)packet_size, max - stop);
    memcpy(packet, fifo + stop, tail);
    memcpy(packet + tail, fifo + min, packet_size - tail);
    if (packet_size < 4 || ldl_le_p(packet) != cmd) {
        return -1;   /* rewritten while being copied */
    }
    return execute_packet(s, fifo, packet, packet_size, SVGA3D_INVALID_ID, NULL);
}

static bool execute_device_command(VlknSvga *s, const uint8_t *commands, uint32_t length)
{
    /* The transport executes synchronously, so PREEMPT has no queued work. */
    if (length != 12) return false;
    uint32_t command = ldl_le_p(commands);
    uint32_t first = ldl_le_p(commands + 4);
    uint32_t second = ldl_le_p(commands + 8);
    if (command == VLKN_DC_START_STOP_CONTEXT && first <= 1 && second == 0) {
        s->command_context_enabled = first != 0;
        return true;
    }
    return command == VLKN_DC_PREEMPT && first == 0 && second <= 1;
}

static bool batchable_command(uint32_t cmd)
{
    return cmd >= SVGA_3D_CMD_BASE && cmd < SVGA_3D_CMD_FUTURE_MAX &&
           cmd != VLKN_CMD_DEFINE_GB_SCREENTARGET && cmd != VLKN_CMD_DESTROY_GB_SCREENTARGET &&
           cmd != VLKN_CMD_DX_DESTROY_CONTEXT;
}

static void submit_command_buffer(VlknSvga *s, uint32_t low)
{
    uint32_t context = low & VLKN_CB_CONTEXT_MASK;
    uint64_t address = ((uint64_t)s->command_high << 32) | (low & ~VLKN_CB_CONTEXT_MASK);
    uint8_t header[64];
    if (!guest_read(s, address, header, sizeof(header)) ||
        !guest_transfer(s, address, NULL, 2 * sizeof(uint32_t), true)) {
        error_report_once("SVGA3D command buffer header lacks readable and writable completion memory");
        raise_irq(s, VLKN_IRQ_COMMAND_ERROR);
        return;
    }

    uint32_t flags = ldl_le_p(header + 16);
    uint32_t length = ldl_le_p(header + 20);
    uint64_t commands_address = ldq_le_p(header + 24);
    uint32_t offset = ldl_le_p(header + 32);
    uint32_t dx_context = (flags & VLKN_CB_FLAG_DX_CONTEXT) ?
        ldl_le_p(header + 36) : SVGA3D_INVALID_ID;
    uint32_t status = VLKN_CB_HEADER_ERROR;

    /* Only physical buffers in queue 0 and the device context are supported. */
    if (s->fence_fault) {
        status = VLKN_CB_SUBMISSION_ERROR;
    } else if (!ldl_le_p(header) && !(flags & ~(VLKN_CB_FLAG_NO_IRQ | VLKN_CB_FLAG_DX_CONTEXT)) &&
        length && length <= 512 * KiB && !(length & 3) && !offset &&
        !(commands_address & 3) && !ldq_le_p(header + 40) &&
        !ldq_le_p(header + 48) && !ldq_le_p(header + 56) &&
        (!(flags & VLKN_CB_FLAG_DX_CONTEXT) || dx_context != SVGA3D_INVALID_ID)) {
        if ((context == 0 && s->command_context_enabled) ||
            (context == VLKN_CB_DEVICE_CONTEXT && !(flags & VLKN_CB_FLAG_DX_CONTEXT))) {
            g_autofree uint8_t *commands = g_malloc(length);
            if (guest_read(s, commands_address, commands, length)) {
                status = VLKN_CB_COMMAND_ERROR;
                if (context == VLKN_CB_DEVICE_CONTEXT) {
                    if (execute_device_command(s, commands, length)) status = VLKN_CB_COMPLETED;
                } else {
                    while (offset < length) {
                        size_t batch_size;
                        if (svga3_vlkn_fifo_packet_size(commands + offset, length - offset,
                                                       &batch_size) != SVGA3_VLKN_SUCCESS) {
                            break;
                        }
                        /* Split at commands that change the console, signal a fence or
                         * destroy the context validated at the start of each core call. */
                        if (batchable_command(ldl_le_p(commands + offset))) {
                            while (offset + batch_size + sizeof(uint32_t) <= length) {
                                const uint8_t *next = commands + offset + batch_size;
                                size_t next_size;
                                if (!batchable_command(ldl_le_p(next)) ||
                                    svga3_vlkn_fifo_packet_size(next, length - offset - batch_size,
                                                               &next_size) != SVGA3_VLKN_SUCCESS) {
                                    break;
                                }
                                batch_size += next_size;
                            }
                        }
                        size_t error_offset;
                        if (execute_packet(s, (uint8_t *)s->fifo, commands + offset, batch_size,
                                           dx_context, &error_offset) != (int)batch_size) {
                            offset += error_offset;
                            break;
                        }
                        offset += batch_size;
                    }
                    if (s->fence_fault) {
                        status = VLKN_CB_SUBMISSION_ERROR;
                    } else {
                        if (offset == length) status = VLKN_CB_COMPLETED;
                        if (svga3_vlkn_device_submit(s->device) != SVGA3_VLKN_SUCCESS) {
                            fence_fault(s, "Vulkan command buffer submission failed");
                            status = VLKN_CB_SUBMISSION_ERROR;
                        }
                        watch_queries(s);
                        vlkn_svga_deliver_presents(s);
                    }
                }
            }
        } else {
            status = VLKN_CB_SUBMISSION_ERROR;
        }
    }

    uint32_t completion;
    stl_le_p(&completion, status == VLKN_CB_COMMAND_ERROR ? offset : 0);
    if (!guest_write(s, address + 4, &completion, sizeof(completion)))
        status = VLKN_CB_SUBMISSION_ERROR;

    /* The guest may poll status from another vCPU before the interrupt. */
    smp_wmb();
    stl_le_p(&completion, status);
    if (!guest_write(s, address, &completion, sizeof(completion)))
        status = VLKN_CB_SUBMISSION_ERROR;
    if (status == VLKN_CB_SUBMISSION_ERROR)
        error_report_once("SVGA3D command buffer submission or completion failed");
    if (status != VLKN_CB_COMPLETED) raise_irq(s, VLKN_IRQ_COMMAND_ERROR);
    else if (!(flags & VLKN_CB_FLAG_NO_IRQ)) raise_irq(s, VLKN_IRQ_COMMAND_BUFFER);
}

void vlkn_svga_submit(VlknSvga *s, uint8_t *fifo, uint32_t min)
{
    if (!s) return;
    if (!s->fence_fault && svga3_vlkn_device_submit(s->device) != SVGA3_VLKN_SUCCESS)
        fence_fault(s, "Vulkan FIFO submission failed");
    /* vmwgfx rings SVGA_REG_SYNC only after it wins a 0->1 swap of FIFO_BUSY,
     * and expects the device to clear it once the batch is consumed. Without
     * this the guest stops pinging and its fence waits sleep until the next
     * display refresh, which may never come without a viewer. */
    if (fifo && min > SVGA_FIFO_BUSY * 4) {
        smp_mb();
        stl_le_p(fifo + SVGA_FIFO_BUSY * 4, 0);
    }
    if (s->async_fences) {
        retire_fences(s, VLKN_FENCE_POLL);
        raise_irq(s, SVGA_IRQFLAG_FIFO_PROGRESS);
    }
    vlkn_svga_deliver_presents(s);
}
