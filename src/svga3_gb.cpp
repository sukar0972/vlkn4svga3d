/* Guest-backed objects: MOBs, GB surfaces, contexts, shaders, queries and
 * screen targets. Each command is mapped onto the existing VGPU9 machinery:
 * MOBs are GMR page lists under SVGA3_MOB_GMR_TAG, image transfers are
 * surface DMAs addressed into the backing MOB, and contexts, shaders and
 * queries reuse the legacy command handlers. Wire layouts: svga3_gb.h. */
#include "svga3_gb.h"
#include "svga3_device.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" void log_msg(const char *fmt, ...);

namespace svga3_vlkn {
namespace {

constexpr uint32_t kMaxGbShaderBytes = 1u << 20;      /* one shader */
constexpr size_t kMaxGbShaderTotal = 64u << 20;        /* all bound bytecode */
constexpr size_t kMaxGbShaders = 65536;
constexpr size_t kMaxScreenTargets = 16;
constexpr uint64_t kContextStateMagic = 0x31585443584E4B4CULL;  /* "LKNXCTX1" */
/* Legacy commands a saved context may contain; each carries the cid first. */
constexpr uint64_t kMaxSavedContextBytes = 64u << 10;
bool savedStateCommand(uint32_t cmd);

/* A saved context blob, fully validated: every packet is an allowed state
 * command whose body starts with a cid and fits the blob exactly. Empty when
 * absent or malformed. */
std::vector<uint32_t> readSavedContext(GuestMemoryManager &mem, uint32_t mobid) {
    uint64_t header[2] = {};   /* magic, payload bytes */
    const size_t size = mem.mobSize(mobid);
    if (size < sizeof(header) ||
        mem.readGuest(GuestMemoryManager::mobPtr(mobid, 0), header, sizeof(header)) != SVGA3_VLKN_SUCCESS ||
        header[0] != kContextStateMagic || !header[1] || header[1] > kMaxSavedContextBytes ||
        header[1] > size - sizeof(header) || header[1] % 4)
        return {};
    std::vector<uint32_t> words(size_t(header[1] / 4));
    if (mem.readGuest(GuestMemoryManager::mobPtr(mobid, sizeof(header)), words.data(), size_t(header[1])) !=
        SVGA3_VLKN_SUCCESS)
        return {};
    for (size_t at = 0; at < words.size();) {
        if (words.size() - at < 3) return {};
        const uint32_t id = words[at], bytes = words[at + 1];
        if (!savedStateCommand(id) || bytes < 4 || bytes % 4 || bytes / 4 > words.size() - at - 2) return {};
        at += 2 + bytes / 4;
    }
    return words;
}

/* Index of the object ID a binding command carries, for restoring it as
 * unbound when that object was destroyed while the context was evicted. */
size_t bindingIdWord(uint32_t id, uint32_t bytes, const uint32_t *body) {
    if (id == SVGA_3D_CMD_SET_SHADER && bytes == 12) return 2;            /* cid, type, shid */
    if (id == SVGA_3D_CMD_SETRENDERTARGET && bytes == 20) return 2;       /* cid, type, sid, ... */
    /* A one-state SETTEXTURESTATE is a binding only if the state is BIND_TEXTURE. */
    if (id == SVGA_3D_CMD_SETTEXTURESTATE && bytes == 16 && body[2] == SVGA3D_TS_BIND_TEXTURE) return 3;
    return 0;
}

/* Restore into a fresh context so the result is exactly the saved state. A
 * binding whose object no longer exists is restored as unbound; any other
 * rejected command leaves the fresh context rather than a partial mix. */
Svga3VlknStatus restoreContext(::Svga3VlknDevice *dev, uint32_t cid, std::vector<uint32_t> &words) {
    auto fresh = [&]() {
        svga3_gb_forget_context(dev, cid);
        dev->contextMgr->destroyContext(cid);
        return dev->contextMgr->createContext(cid);
    };
    Svga3VlknStatus st = fresh();
    if (st != SVGA3_VLKN_SUCCESS) return st;
    for (size_t at = 0; at < words.size();) {
        const uint32_t id = words[at], bytes = words[at + 1];
        uint32_t *body = &words[at + 2];
        body[0] = cid;
        /* Surfaces destroyed while the context was evicted restore as unbound
         * (the setters accept IDs that do not exist yet). */
        const size_t ref = bindingIdWord(id, bytes, body);
        if (ref && id != SVGA_3D_CMD_SET_SHADER && body[ref] != SVGA3D_INVALID_ID &&
            !dev->surfaceMgr->getSurface(body[ref]))
            body[ref] = SVGA3D_INVALID_ID;
        size_t consumed = 0;
        Svga3VlknStatus applied = processFifoPacket(dev, id, reinterpret_cast<const uint8_t *>(body), bytes, &consumed);
        if (applied != SVGA3_VLKN_SUCCESS) {
            if (ref && body[ref] != SVGA3D_INVALID_ID) {
                body[ref] = SVGA3D_INVALID_ID;
                applied = processFifoPacket(dev, id, reinterpret_cast<const uint8_t *>(body), bytes, &consumed);
            }
        }
        if (applied != SVGA3_VLKN_SUCCESS) {
            log_msg("[libqemu_svga3d] GB context %u: saved state rejected; starting fresh\n", cid);
            return fresh();
        }
        at += 2 + bytes / 4;
    }
    return SVGA3_VLKN_SUCCESS;
}

bool savedStateCommand(uint32_t cmd) {
    switch (cmd) {
    case SVGA_3D_CMD_SETRENDERSTATE: case SVGA_3D_CMD_SETTEXTURESTATE:
    case SVGA_3D_CMD_SETRENDERTARGET: case SVGA_3D_CMD_SETVIEWPORT:
    case SVGA_3D_CMD_SETSCISSORRECT: case SVGA_3D_CMD_SETZRANGE:
    case SVGA_3D_CMD_SETTRANSFORM: case SVGA_3D_CMD_SET_SHADER_CONST:
    case SVGA_3D_CMD_SET_SHADER: case SVGA_3D_CMD_SHADER_DEFINE:
        return true;
    default:
        return false;
    }
}

template <typename T>
bool readCmd(const uint8_t *payload, size_t size, T &out) {
    if (size < sizeof(T)) return false;
    memcpy(&out, payload, sizeof(T));
    return true;
}

/* Re-dispatch a legacy command built from a guest-backed one. */
template <typename T>
Svga3VlknStatus legacy(::Svga3VlknDevice *dev, uint32_t cmd, const T &body) {
    size_t consumed = 0;
    return processFifoPacket(dev, cmd, reinterpret_cast<const uint8_t *>(&body), sizeof(body), &consumed);
}

/* Tightly packed GB image layout (vmw_surface_get_image_offset): faces are
 * outermost, each holding its full mip chain; rows are whole blocks. */
struct ImageLayout { uint64_t offset = 0, rowPitch = 0, slicePitch = 0; uint32_t width = 1, height = 1, depth = 1; };

bool imageLayout(const GbSurface &s, uint32_t face, uint32_t mip, ImageLayout &out) {
    if (face >= s.faces || mip >= s.mipLevels) return false;
    const auto format = static_cast<SVGA3dSurfaceFormat>(s.format);
    const bool buffer = format == SVGA3D_BUFFER;
    const bool compressed = !buffer && svga3_format_is_compressed(format);
    const uint32_t block = compressed ? 4 : 1;
    const uint64_t bytes = buffer ? 1 : svga3_format_bytes_per_pixel(format);
    uint64_t chain = 0, before = 0;
    for (uint32_t i = 0; i < s.mipLevels; ++i) {
        const uint32_t w = std::max(1u, s.width >> i), h = std::max(1u, s.height >> i), d = std::max(1u, s.depth >> i);
        const uint64_t row = (uint64_t(w) + block - 1) / block * bytes;
        const uint64_t slice = row * ((uint64_t(h) + block - 1) / block);
        const uint64_t image = slice * d;
        if (i == mip) {
            out.rowPitch = row; out.slicePitch = slice;
            out.width = w; out.height = h; out.depth = d;
            before = chain;
        }
        chain += image;
    }
    out.offset = chain * face + before;
    return out.offset <= UINT32_MAX;
}

/* Move one image region between the surface and its MOB, a depth slice at a
 * time: GB slices are a full mip image apart, while SURFACE_DMA derives the
 * slice pitch from the box height. */
/* Bytes a MOB must hold to back the whole surface. */
uint64_t backingBytes(const GbSurface &s) {
    ImageLayout last;
    if (!imageLayout(s, s.faces - 1, s.mipLevels - 1, last)) return UINT64_MAX;
    return last.offset + last.slicePitch * last.depth;
}

/* `mobOverride` transfers against a MOB the surface is not yet bound to. */
Svga3VlknStatus transferImage(::Svga3VlknDevice *dev, uint32_t sid, uint32_t face, uint32_t mip,
                              const Svga3GbBox *box, SVGA3dTransferType transfer,
                              const uint32_t *mobOverride = nullptr) {
    auto it = dev->gbSurfaces.find(sid);
    if (it == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    GbSurface s = it->second;
    if (mobOverride) s.mobid = *mobOverride;
    if (s.mobid == SVGA3D_MOBID_INVALID) return SVGA3_VLKN_SUCCESS;  /* nothing backs it yet */
    ImageLayout layout;
    if (!imageLayout(s, face, mip, layout)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    Svga3GbBox b = box ? *box : Svga3GbBox{0, 0, 0, layout.width, layout.height, layout.depth};
    if (b.x >= layout.width || b.y >= layout.height || b.z >= layout.depth) return SVGA3_VLKN_SUCCESS;
    b.w = std::min(b.w, layout.width - b.x);
    b.h = std::min(b.h, layout.height - b.y);
    b.d = std::min(std::max(b.d, 1u), layout.depth - b.z);
    if (!b.w || !b.h) return SVGA3_VLKN_SUCCESS;
    SVGA3dSurfaceImageId host{};
    host.sid = sid; host.face = face; host.mipmap = mip;
    /* Large images go in bands of rows: one DMA is capped well below the
     * largest image a MOB can back. Bands stay block-aligned. */
    const auto format = static_cast<SVGA3dSurfaceFormat>(s.format);
    const uint32_t block = format != SVGA3D_BUFFER && svga3_format_is_compressed(format) ? 4 : 1;
    const uint64_t rowsPerBand = std::max<uint64_t>(block,
        (uint64_t(64) << 20) / std::max<uint64_t>(layout.rowPitch, 1) * block);
    for (uint32_t z = b.z; z < b.z + b.d; ++z) {
        const uint64_t offset = layout.offset + uint64_t(z) * layout.slicePitch;
        if (offset > UINT32_MAX) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        for (uint64_t y = b.y; y < uint64_t(b.y) + b.h; y += rowsPerBand) {
            const uint32_t h = uint32_t(std::min<uint64_t>(rowsPerBand, uint64_t(b.y) + b.h - y));
            SVGA3dGuestImage guest{};
            guest.ptr = GuestMemoryManager::mobPtr(s.mobid, uint32_t(offset));
            guest.pitch = uint32_t(std::min<uint64_t>(layout.rowPitch, UINT32_MAX));
            SVGA3dCopyBox copy{};
            copy.x = b.x; copy.y = uint32_t(y); copy.z = z; copy.w = b.w; copy.h = h; copy.d = 1;
            copy.srcx = b.x; copy.srcy = uint32_t(y); copy.srcz = 0;
            Svga3VlknStatus st = dev->surfaceMgr->surfaceDMA(guest, host, transfer, &copy, 1, dev->guestMem.get());
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus transferSurface(::Svga3VlknDevice *dev, uint32_t sid, SVGA3dTransferType transfer,
                                const uint32_t *mobOverride = nullptr) {
    auto it = dev->gbSurfaces.find(sid);
    if (it == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const GbSurface s = it->second;
    for (uint32_t face = 0; face < s.faces; ++face)
        for (uint32_t mip = 0; mip < s.mipLevels; ++mip) {
            Svga3VlknStatus st = transferImage(dev, sid, face, mip, nullptr, transfer, mobOverride);
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus defineSurface(::Svga3VlknDevice *dev, uint32_t sid, uint32_t flags, uint32_t format,
                              uint32_t mips, uint32_t samples, uint32_t filter,
                              const Svga3GbSize &size, uint32_t arraySize) {
    const bool cube = (flags & SVGA3D_SURFACE_CUBEMAP) != 0;
    const uint32_t layers = cube ? 6 : std::max(1u, arraySize);
    if (layers > dev->backend->properties().limits.maxImageArrayLayers ||
        (!cube && layers > 1 && (size.depth > 1 || format == SVGA3D_BUFFER)) ||
        (cube && arraySize > 1 && arraySize != 6))
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    if (flags & (1u << 24)) flags |= SVGA3D_SURFACE_HINT_RENDERTARGET;
    if (flags & (1u << 25)) flags |= SVGA3D_SURFACE_HINT_DEPTHSTENCIL;
    // Mesa declares storage for these depth textures as typeless and selects
    // the concrete Vulkan-compatible depth format in the attachment view.
    if (flags & SVGA3D_SURFACE_HINT_DEPTHSTENCIL) {
        if (format == SVGA3D_R16_TYPELESS) format = SVGA3D_D16_UNORM;
        if (format == SVGA3D_R32_TYPELESS) format = SVGA3D_D32_FLOAT;
        if (format == SVGA3D_R32G8X24_TYPELESS) format = SVGA3D_D32_FLOAT_S8X24_UINT;
    }
    mips = std::max(mips, 1u);
    if (mips > SVGA3_MAX_MIP_LEVELS || !size.width || !size.height) return SVGA3_VLKN_ERROR_INVALID_PARAM;
    const uint32_t faces = cube ? 6 : 1;
    std::vector<SVGA3dSize> sizes;
    sizes.reserve(size_t(faces) * mips);
    for (uint32_t f = 0; f < faces; ++f)
        for (uint32_t m = 0; m < mips; ++m) {
            SVGA3dSize s{};
            s.width = std::max(1u, size.width >> m);
            s.height = std::max(1u, size.height >> m);
            s.depth = std::max(1u, std::max(size.depth, 1u) >> m);
            sizes.push_back(s);
        }
    Svga3VlknStatus st = dev->surfaceMgr->defineSurfaceV2(sid, flags, static_cast<SVGA3dSurfaceFormat>(format),
        samples, static_cast<SVGA3dTextureFilter>(filter), sizes.data(), uint32_t(sizes.size()), layers);
    if (st != SVGA3_VLKN_SUCCESS) return st;   /* a failed redefine keeps the old state */
    svga3_gb_forget_surface(dev, sid);
    dev->stats.surfacesCreated++;
    GbSurface rec;
    rec.format = format; rec.width = size.width; rec.height = size.height;
    rec.depth = std::max(size.depth, 1u); rec.mipLevels = mips; rec.faces = layers;
    dev->gbSurfaces[sid] = rec;
    return SVGA3_VLKN_SUCCESS;
}

void forgetShaderEverywhere(::Svga3VlknDevice *dev, uint32_t shid, uint32_t type) {
    for (auto it = dev->gbShadersLoaded.begin(); it != dev->gbShadersLoaded.end();) {
        if (uint32_t(it->first) == shid) {
            if (VlknContext *ctx = dev->contextMgr->getContext(uint32_t(it->first >> 32)))
                if (ctx->hasShader(shid, static_cast<SVGA3dShaderType>(type)))
                    ctx->destroyShader(shid, static_cast<SVGA3dShaderType>(type));
            it = dev->gbShadersLoaded.erase(it);
        } else {
            ++it;
        }
    }
}

Svga3VlknStatus updateScreenTarget(::Svga3VlknDevice *dev, const Svga3GbUpdateScreenTarget &cmd, bool deferPresent) {
    auto it = dev->screenTargets.find(cmd.stid);
    if (it == dev->screenTargets.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const GbScreenTarget &t = it->second;
    /* Only the primary target is scanned out; it sits at the console origin. */
    if (t.xRoot != 0 || t.yRoot != 0) return SVGA3_VLKN_SUCCESS;
    const int64_t x0 = std::max<int64_t>(cmd.x, 0), y0 = std::max<int64_t>(cmd.y, 0);
    const int64_t x1 = std::min<int64_t>(int64_t(cmd.x) + cmd.w, t.width);
    const int64_t y1 = std::min<int64_t>(int64_t(cmd.y) + cmd.h, t.height);
    if (x1 <= x0 || y1 <= y0) return SVGA3_VLKN_SUCCESS;
    if (!t.bound) {
        /* An unbound target is blank: clear the region (vmwgfx blanks a
         * disabled plane by binding SVGA3D_INVALID_ID and updating). */
        const auto &fb = dev->guestMem->getFramebuffer();
        if (!fb.hva || fb.bpp != 4) return SVGA3_VLKN_SUCCESS;
        const size_t pitch = fb.pitch ? fb.pitch : size_t(fb.width) * 4;
        const int64_t cx1 = std::min<int64_t>(x1, fb.width), cy1 = std::min<int64_t>(y1, fb.height);
        if (cx1 <= x0 || cy1 <= y0 || uint64_t(cy1 - 1) * pitch + uint64_t(cx1) * 4 > fb.scanoutSize())
            return SVGA3_VLKN_SUCCESS;
        if (dev->backend) {   /* earlier GPU presents must land first */
            Svga3VlknStatus wait = dev->backend->waitIdle();
            if (wait != SVGA3_VLKN_SUCCESS) return wait;
        }
        dev->surfaceMgr->forgetScreenContents();
        for (int64_t y = y0; y < cy1; ++y)
            memset(fb.scanoutHva() + size_t(y) * pitch + size_t(x0) * 4, 0, size_t(cx1 - x0) * 4);
        dev->guestMem->notifyDisplayUpdate(int32_t(x0), int32_t(y0), int32_t(cx1 - x0), int32_t(cy1 - y0));
        return SVGA3_VLKN_SUCCESS;
    }
    SVGA3dSurfaceImageId image{};
    image.sid = t.sid; image.face = t.face; image.mipmap = t.mip;
    SVGASignedRect rect{};
    rect.left = int32_t(x0); rect.top = int32_t(y0); rect.right = int32_t(x1); rect.bottom = int32_t(y1);
    if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
    auto *surface = dev->surfaceMgr->getSurface(t.sid);
    if (surface && surface->isScanoutImage()) {
        const auto &fb = dev->guestMem->getFramebuffer();
        dev->surfaceMgr->forgetScreenContents();   /* drawn straight into the screen */
        const SVGA3dCopyRect region{uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0),
                                    uint32_t(x0), uint32_t(y0)};
        return dev->surfaceMgr->presentScanoutImage(*surface, fb, region, deferPresent);
    }
    return dev->surfaceMgr->blitSurfaceToScreen(image, rect, 0, rect, nullptr, 0, dev->guestMem.get());
}

/* Only plain 2D render targets, whose single image one clear or copy can
 * replace. The rest gain nothing from waiting. */
bool uploadCanWait(::Svga3VlknDevice *dev, uint32_t sid, const GbSurface &s) {
    constexpr uint32_t target = SVGA3D_SURFACE_HINT_RENDERTARGET | SVGA3D_SURFACE_HINT_DEPTHSTENCIL;
    const auto *surface = dev->surfaceMgr->getSurface(sid);
    return surface && surface->image() && !surface->buffer() && !surface->isScanoutImage() &&
           !surface->isVolumeImage() && (surface->flags() & target) && s.mipLevels == 1 && s.faces == 1 && s.depth == 1;
}

} // namespace

bool svga3_gb_allows_pending_uploads(uint32_t cmd) {
    switch (cmd) {
    /* These handle the surface or MOB they name. */
    case SVGA_3D_CMD_DEFINE_GB_MOB: case SVGA_3D_CMD_DEFINE_GB_MOB64:
    case SVGA_3D_CMD_DEFINE_GB_SURFACE: case SVGA_3D_CMD_DEFINE_GB_SURFACE_V2:
    case SVGA_3D_CMD_DEFINE_GB_SURFACE_V3: case SVGA_3D_CMD_DEFINE_GB_SURFACE_V4:
    case SVGA_3D_CMD_DESTROY_GB_SURFACE: case SVGA_3D_CMD_SURFACE_DESTROY:
    case SVGA_3D_CMD_BIND_GB_SURFACE: case SVGA_3D_CMD_UPDATE_GB_IMAGE:
    case SVGA_3D_CMD_DX_UPDATE_SUBRESOURCE: case SVGA_3D_CMD_DX_PRED_COPY_REGION:
    case SVGA_3D_CMD_DX_CLEAR_RENDER_TARGET_VIEW: case SVGA_3D_CMD_DX_CLEAR_DEPTH_STENCIL_VIEW:
    /* These do nothing here. */
    case SVGA_3D_CMD_NOP:
    case SVGA_3D_CMD_INVALIDATE_GB_IMAGE: case SVGA_3D_CMD_INVALIDATE_GB_SURFACE:
    /* These only change context state or read a surface's description. */
    case SVGA_3D_CMD_DX_SET_CONSTANT_BUFFER: case SVGA_3D_CMD_DX_SET_SHADER_RESOURCES:
    case SVGA_3D_CMD_DX_SET_SHADER: case SVGA_3D_CMD_DX_SET_SAMPLERS:
    case SVGA_3D_CMD_DX_SET_INPUT_LAYOUT: case SVGA_3D_CMD_DX_SET_VERTEX_BUFFERS:
    case SVGA_3D_CMD_DX_SET_INDEX_BUFFER: case SVGA_3D_CMD_DX_SET_TOPOLOGY:
    case SVGA_3D_CMD_DX_SET_RENDER_TARGETS: case SVGA_3D_CMD_DX_SET_BLEND_STATE:
    case SVGA_3D_CMD_DX_SET_DEPTH_STENCIL_STATE: case SVGA_3D_CMD_DX_SET_RASTERIZER_STATE:
    case SVGA_3D_CMD_DX_SET_VIEWPORTS: case SVGA_3D_CMD_DX_SET_SCISSOR_RECTS:
    case SVGA_3D_CMD_DX_DEFINE_SHADER_RESOURCE_VIEW: case SVGA_3D_CMD_DX_DESTROY_SHADER_RESOURCE_VIEW:
    case SVGA_3D_CMD_DX_DEFINE_RENDER_TARGET_VIEW: case SVGA_3D_CMD_DX_DESTROY_RENDER_TARGET_VIEW:
    case SVGA_3D_CMD_DX_DEFINE_DEPTH_STENCIL_VIEW: case SVGA_3D_CMD_DX_DESTROY_DEPTH_STENCIL_VIEW:
        return true;
    default:
        return false;
    }
}

bool svga3_gb_upload_pending(const ::Svga3VlknDevice *dev, uint32_t sid) {
    const auto &pending = dev->pendingUploads;
    return std::find(pending.begin(), pending.end(), sid) != pending.end();
}

Svga3VlknStatus svga3_gb_finish_upload_outside(::Svga3VlknDevice *dev, uint32_t sid,
                                             uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    auto &pending = dev->pendingUploads;
    const auto it = std::find(pending.begin(), pending.end(), sid);
    if (it == pending.end()) return SVGA3_VLKN_SUCCESS;
    pending.erase(it);
    const auto surface = dev->gbSurfaces.find(sid);
    if (surface == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const uint32_t width = surface->second.width, height = surface->second.height;
    x = std::min(x, width); w = std::min(w, width - x);
    y = std::min(y, height); h = std::min(h, height - y);
    const Svga3GbBox bands[] = {{0, 0, 0, width, y, 1}, {0, y + h, 0, width, height - y - h, 1},
                                {0, y, 0, x, h, 1}, {x + w, y, 0, width - x - w, h, 1}};
    for (const auto &band : bands) {
        if (!band.w || !band.h) continue;
        const auto status = transferImage(dev, sid, 0, 0, &band, SVGA3D_WRITE_HOST_VRAM);
        if (status != SVGA3_VLKN_SUCCESS) return status;
    }
    return SVGA3_VLKN_SUCCESS;
}

Svga3VlknStatus svga3_gb_finish_upload(::Svga3VlknDevice *dev, uint32_t sid) {
    return svga3_gb_finish_upload_outside(dev, sid, 0, 0, 0, 0);
}

Svga3VlknStatus svga3_gb_finish_uploads(::Svga3VlknDevice *dev) {
    Svga3VlknStatus result = SVGA3_VLKN_SUCCESS;
    while (!dev->pendingUploads.empty()) {
        const auto status = svga3_gb_finish_upload(dev, dev->pendingUploads.front());
        if (result == SVGA3_VLKN_SUCCESS) result = status;
    }
    return result;
}

Svga3VlknStatus svga3_gb_detach_scanout(::Svga3VlknDevice *dev)
{
    /* Every caller is about to change the screen, its memory or its source. */
    if (dev->surfaceMgr) dev->surfaceMgr->forgetScreenContents();
    auto target = dev->screenTargets.find(0);
    if (target == dev->screenTargets.end() || !target->second.bound) return SVGA3_VLKN_SUCCESS;
    auto *surface = dev->surfaceMgr->getSurface(target->second.sid);
    if (!surface || !surface->isScanoutImage()) return SVGA3_VLKN_SUCCESS;
    if (dev->contextMgr) {
        const auto status = dev->contextMgr->invalidateSurface(surface->sid());
        if (status != SVGA3_VLKN_SUCCESS) return status;
        dev->contextMgr->endAllRenderPasses();
    }
    return surface->detachScanout();
}

void svga3_gb_forget_context(::Svga3VlknDevice *dev, uint32_t cid) {
    if (!dev) return;
    dev->gbContextMob.erase(cid);
    for (auto it = dev->gbShadersLoaded.begin(); it != dev->gbShadersLoaded.end();)
        it = (it->first >> 32) == cid ? dev->gbShadersLoaded.erase(it) : std::next(it);
}

void svga3_gb_forget_surface(::Svga3VlknDevice *dev, uint32_t sid) {
    if (!dev) return;
    dev->gbSurfaces.erase(sid);
    auto &pending = dev->pendingUploads;
    pending.erase(std::remove(pending.begin(), pending.end(), sid), pending.end());
    svga3_dx_forget_surface(dev, sid);
    for (auto &[stid, t] : dev->screenTargets)
        if (t.bound && t.sid == sid) t.bound = false;
}

bool svga3_gb_is_command(uint32_t cmd) {
    return (cmd >= SVGA_3D_CMD_SET_OTABLE_BASE && cmd <= SVGA_3D_CMD_NOP_ERROR) ||
           cmd == SVGA_3D_CMD_GROW_OTABLE || cmd == SVGA_3D_CMD_DEFINE_GB_SURFACE_V3 ||
           cmd == SVGA_3D_CMD_DEFINE_GB_SURFACE_V4;
}

Svga3VlknStatus svga3_gb_prepare_shader(::Svga3VlknDevice *dev, uint32_t cid, uint32_t type, uint32_t shid) {
    if (!dev->guestBacked) return SVGA3_VLKN_SUCCESS;
    auto it = dev->gbShaders.find(shid);
    if (it == dev->gbShaders.end() || it->second.type != type || it->second.code.empty())
        return SVGA3_VLKN_SUCCESS;   /* legacy shader, or SET_SHADER reports the error */
    VlknContext *ctx = dev->contextMgr->getContext(cid);
    if (!ctx) return SVGA3_VLKN_ERROR_NOT_FOUND;
    const uint64_t key = (uint64_t(cid) << 32) | shid;
    auto loaded = dev->gbShadersLoaded.find(key);
    if (loaded != dev->gbShadersLoaded.end() && loaded->second == it->second.generation &&
        ctx->hasShader(shid, static_cast<SVGA3dShaderType>(type)))
        return SVGA3_VLKN_SUCCESS;
    if (ctx->hasShader(shid, static_cast<SVGA3dShaderType>(type)))
        ctx->destroyShader(shid, static_cast<SVGA3dShaderType>(type));
    Svga3VlknStatus st = ctx->defineShader(shid, static_cast<SVGA3dShaderType>(type),
        it->second.code.data(), uint32_t(it->second.code.size()));
    if (st == SVGA3_VLKN_SUCCESS) dev->gbShadersLoaded[key] = it->second.generation;
    return st;
}

Svga3VlknStatus svga3_gb_dispatch(::Svga3VlknDevice *dev, uint32_t cmd, const uint8_t *payload,
                                size_t payloadSize, size_t *bytesRead, bool commandBuffer) {
    if (!svga3_gb_is_command(cmd)) return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    if (!dev || !bytesRead || (!payload && payloadSize) || !dev->guestMem || !dev->surfaceMgr || !dev->contextMgr)
        return SVGA3_VLKN_ERROR_INVALID_PARAM;
    *bytesRead = payloadSize;   /* every GB command is bounded by its 3D header */
    static const bool trace = std::getenv("SVGA3_VLKN_TRACE_GB") != nullptr;
    if (trace) {
        uint32_t w[6] = {};
        memcpy(w, payload, std::min(payloadSize, sizeof(w)));
        log_msg("[gb] cmd=%u %u %u %u %u %u %u\n", cmd, w[0], w[1], w[2], w[3], w[4], w[5]);
    }
    auto &mem = *dev->guestMem;
#define READ(T, name) T name; if (!readCmd(payload, payloadSize, name)) return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER

    switch (cmd) {
    /* Object tables hold the guest's own copy of object state; this device
     * keeps state host-side and never reads them. */
    case SVGA_3D_CMD_SET_OTABLE_BASE:
    case SVGA_3D_CMD_SET_OTABLE_BASE64:
    case SVGA_3D_CMD_GROW_OTABLE:
    case SVGA_3D_CMD_NOP:
    case SVGA_3D_CMD_NOP_ERROR:
        return SVGA3_VLKN_SUCCESS;

    case SVGA_3D_CMD_DEFINE_GB_MOB: {
        READ(Svga3GbDefineMob, c);
        if (mem.hasMob(c.mobid)) {   /* a pending upload may still need the old pages */
            const auto status = svga3_gb_finish_uploads(dev);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        const auto status = svga3_dx_drain_mob_queries(dev, c.mobid);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        return mem.defineMob(c.mobid, c.ptDepth, c.base, c.sizeInBytes);
    }
    case SVGA_3D_CMD_DEFINE_GB_MOB64: {
        READ(Svga3GbDefineMob64, c);
        if (mem.hasMob(c.mobid)) {
            const auto status = svga3_gb_finish_uploads(dev);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        const auto status = svga3_dx_drain_mob_queries(dev, c.mobid);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        return mem.defineMob(c.mobid, c.ptDepth, c.base, c.sizeInBytes);
    }
    case SVGA_3D_CMD_DESTROY_GB_MOB: {
        READ(Svga3GbMobId, c);
        /* The guest reuses the pages at once, so nothing may touch them after
         * this. No GPU wait is needed for that: the GPU never sees MOB pages.
         * Every user copies them with readGuest/writeGuest on the CPU before
         * its own command returns: surface uploads (through host staging) and
         * readbacks (which wait for their copy), shader code, COTables, saved
         * contexts, and query results (which wait for the draws). Stream
         * output and presents write host buffers and the framebuffer. Uploads
         * still pending from a bind were finished before this command. Code
         * that defers a MOB access past its command must complete it here. */
        if (dev->backend) dev->backend->reclaimRetired();
        /* On failure the loop below unbinds the queries, so nothing is written later. */
        svga3_dx_drain_mob_queries(dev, c.mobid);
        for (auto &[sid, s] : dev->gbSurfaces)
            if (s.mobid == c.mobid) s.mobid = SVGA3D_MOBID_INVALID;
        for (auto it = dev->gbContextMob.begin(); it != dev->gbContextMob.end();)
            it = it->second == c.mobid ? dev->gbContextMob.erase(it) : std::next(it);
        for (auto &[cid, context] : dev->dxContexts) {
            if (context.mobid == c.mobid) context.mobid = SVGA3D_MOBID_INVALID;
            if (context.queryMob == c.mobid) context.queryMob = SVGA3D_MOBID_INVALID;
            for (auto &table : context.cotableMobs) {
                if (table == c.mobid) table = SVGA3D_MOBID_INVALID;
            }
            for (auto &[id, shader] : context.shaders) {
                if (shader.mobid == c.mobid) {
                    shader.mobid = SVGA3D_MOBID_INVALID;
                    shader.offset = 0;
                }
            }
            for (auto &[id, query] : context.queries) {
                if (query.mobid == c.mobid) query.mobid = SVGA3D_MOBID_INVALID;
            }
        }
        Svga3VlknStatus st = mem.destroyMob(c.mobid);
        return st == SVGA3_VLKN_ERROR_NOT_FOUND ? SVGA3_VLKN_SUCCESS : st;
    }

    case SVGA_3D_CMD_DEFINE_GB_SURFACE: {
        READ(Svga3GbDefineSurface, c);
        return defineSurface(dev, c.sid, c.surfaceFlags, c.format, c.numMipLevels, c.multisampleCount,
                             c.autogenFilter, c.size, 1);
    }
    case SVGA_3D_CMD_DEFINE_GB_SURFACE_V2: {
        READ(Svga3GbDefineSurfaceV2, c);
        return defineSurface(dev, c.sid, c.surfaceFlags, c.format, c.numMipLevels, c.multisampleCount,
                             c.autogenFilter, c.size, c.arraySize);
    }
    case SVGA_3D_CMD_DEFINE_GB_SURFACE_V3:
    case SVGA_3D_CMD_DEFINE_GB_SURFACE_V4: {   /* v4 appends bufferByteStride */
        if (cmd == SVGA_3D_CMD_DEFINE_GB_SURFACE_V4 && payloadSize < sizeof(Svga3GbDefineSurfaceV3) + 4)
            return SVGA3_VLKN_ERROR_INVALID_COMMAND_BUFFER;
        READ(Svga3GbDefineSurfaceV3, c);
        if (c.surfaceFlags >> 32) {
            log_msg("[libqemu_svga3d] GB surface %u: DX-only flags 0x%llx\n", c.sid,
                    (unsigned long long)c.surfaceFlags);
            return SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
        }
        return defineSurface(dev, c.sid, uint32_t(c.surfaceFlags), c.format, c.numMipLevels,
                             c.multisampleCount, c.autogenFilter, c.size, c.arraySize);
    }
    case SVGA_3D_CMD_DESTROY_GB_SURFACE: {
        READ(Svga3GbSid, c);
        SVGA3dCmdDestroySurface legacyCmd{};
        legacyCmd.sid = c.sid;
        return legacy(dev, SVGA_3D_CMD_SURFACE_DESTROY, legacyCmd);
    }
    case SVGA_3D_CMD_BIND_GB_SURFACE: {
        READ(Svga3GbBindSurface, c);
        auto it = dev->gbSurfaces.find(c.sid);
        if (it == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (c.mobid == SVGA3D_MOBID_INVALID) {
            const auto status = svga3_gb_finish_upload(dev, c.sid);
            it->second.mobid = c.mobid;
            return status;
        }
        if (!mem.hasMob(c.mobid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (mem.mobSize(c.mobid) < backingBytes(it->second) || !mem.mobReadable(c.mobid, backingBytes(it->second)))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;   /* checked first: a failed bind changes nothing */
        /* Binding adopts the MOB's contents: Mesa writes a fresh backing
         * store through a CPU map and rebinds instead of sending updates.
         * Command buffers are run whole before their fence, so there the
         * upload can wait to see whether anything needs it. */
        if (commandBuffer && uploadCanWait(dev, c.sid, it->second)) {
            it->second.mobid = c.mobid;
            if (!svga3_gb_upload_pending(dev, c.sid)) dev->pendingUploads.push_back(c.sid);
            return SVGA3_VLKN_SUCCESS;
        }
        /* Commit the binding only once the upload succeeded. */
        Svga3VlknStatus st = transferSurface(dev, c.sid, SVGA3D_WRITE_HOST_VRAM, &c.mobid);
        if (st == SVGA3_VLKN_SUCCESS) dev->gbSurfaces[c.sid].mobid = c.mobid;
        return st;
    }
    case SVGA_3D_CMD_COND_BIND_GB_SURFACE: {
        READ(Svga3GbCondBindSurface, c);
        auto it = dev->gbSurfaces.find(c.sid);
        if (it == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (it->second.mobid != c.testMobid) return SVGA3_VLKN_SUCCESS;
        const bool update = (c.flags & SVGA3D_COND_BIND_GB_SURFACE_FLAG_UPDATE) && c.mobid != SVGA3D_MOBID_INVALID;
        if (c.mobid != SVGA3D_MOBID_INVALID && !mem.hasMob(c.mobid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        /* Validate before any transfer so a rejected command changes nothing. */
        if (c.mobid != SVGA3D_MOBID_INVALID &&
            (mem.mobSize(c.mobid) < backingBytes(it->second) || !mem.mobReadable(c.mobid, backingBytes(it->second))))
            return SVGA3_VLKN_ERROR_INVALID_PARAM;
        /* READBACK saves the current contents into the old MOB first;
         * UPDATE loads the new MOB's contents afterwards. */
        if ((c.flags & SVGA3D_COND_BIND_GB_SURFACE_FLAG_READBACK) && it->second.mobid != SVGA3D_MOBID_INVALID) {
            Svga3VlknStatus st = transferSurface(dev, c.sid, SVGA3D_READ_HOST_VRAM);
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
        if (update) {
            Svga3VlknStatus st = transferSurface(dev, c.sid, SVGA3D_WRITE_HOST_VRAM, &c.mobid);
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
        dev->gbSurfaces[c.sid].mobid = c.mobid;
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_UPDATE_GB_IMAGE: {
        READ(Svga3GbImageBox, c);
        if (svga3_gb_upload_pending(dev, c.image.sid)) {
            const auto status = svga3_gb_finish_upload(dev, c.image.sid);
            /* That loaded the only image, this box included. */
            if (status != SVGA3_VLKN_SUCCESS || (!c.image.face && !c.image.mipmap)) return status;
        }
        return transferImage(dev, c.image.sid, c.image.face, c.image.mipmap, &c.box, SVGA3D_WRITE_HOST_VRAM);
    }
    case SVGA_3D_CMD_UPDATE_GB_SURFACE: {
        READ(Svga3GbSid, c);
        return transferSurface(dev, c.sid, SVGA3D_WRITE_HOST_VRAM);
    }
    case SVGA_3D_CMD_READBACK_GB_IMAGE: {
        READ(Svga3GbImage, c);
        return transferImage(dev, c.sid, c.face, c.mipmap, nullptr, SVGA3D_READ_HOST_VRAM);
    }
    case SVGA_3D_CMD_READBACK_GB_IMAGE_PARTIAL: {
        READ(Svga3GbImageBoxInvert, c);
        if (!c.invertBox)
            return transferImage(dev, c.image.sid, c.image.face, c.image.mipmap, &c.box, SVGA3D_READ_HOST_VRAM);
        /* Inverted: read back everything outside the box, as the bands
         * before/after it in z, above/below it in y, and left/right in x. */
        auto it = dev->gbSurfaces.find(c.image.sid);
        if (it == dev->gbSurfaces.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        ImageLayout l;
        if (!imageLayout(it->second, c.image.face, c.image.mipmap, l)) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        const uint64_t x0 = std::min<uint64_t>(c.box.x, l.width), x1 = std::min<uint64_t>(uint64_t(c.box.x) + c.box.w, l.width);
        const uint64_t y0 = std::min<uint64_t>(c.box.y, l.height), y1 = std::min<uint64_t>(uint64_t(c.box.y) + c.box.h, l.height);
        const uint64_t z0 = std::min<uint64_t>(c.box.z, l.depth), z1 = std::min<uint64_t>(uint64_t(c.box.z) + std::max(c.box.d, 1u), l.depth);
        const Svga3GbBox bands[6] = {
            {0, 0, 0, l.width, l.height, uint32_t(z0)},
            {0, 0, uint32_t(z1), l.width, l.height, uint32_t(l.depth - z1)},
            {0, 0, uint32_t(z0), l.width, uint32_t(y0), uint32_t(z1 - z0)},
            {0, uint32_t(y1), uint32_t(z0), l.width, uint32_t(l.height - y1), uint32_t(z1 - z0)},
            {0, uint32_t(y0), uint32_t(z0), uint32_t(x0), uint32_t(y1 - y0), uint32_t(z1 - z0)},
            {uint32_t(x1), uint32_t(y0), uint32_t(z0), uint32_t(l.width - x1), uint32_t(y1 - y0), uint32_t(z1 - z0)},
        };
        for (const auto &band : bands) {
            if (!band.w || !band.h || !band.d) continue;
            Svga3VlknStatus st = transferImage(dev, c.image.sid, c.image.face, c.image.mipmap, &band, SVGA3D_READ_HOST_VRAM);
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_READBACK_GB_SURFACE: {
        READ(Svga3GbSid, c);
        return transferSurface(dev, c.sid, SVGA3D_READ_HOST_VRAM);
    }
    /* Invalidation only says the contents are no longer needed. */
    case SVGA_3D_CMD_INVALIDATE_GB_IMAGE:
    case SVGA_3D_CMD_INVALIDATE_GB_IMAGE_PARTIAL:
    case SVGA_3D_CMD_INVALIDATE_GB_SURFACE:
        return SVGA3_VLKN_SUCCESS;

    case SVGA_3D_CMD_DEFINE_GB_CONTEXT: {
        READ(Svga3GbCid, c);
        SVGA3dCmdDefineContext legacyCmd{};
        legacyCmd.cid = c.cid;
        return legacy(dev, SVGA_3D_CMD_CONTEXT_DEFINE, legacyCmd);
    }
    case SVGA_3D_CMD_DESTROY_GB_CONTEXT: {
        READ(Svga3GbCid, c);
        SVGA3dCmdDestroyContext legacyCmd{};
        legacyCmd.cid = c.cid;
        return legacy(dev, SVGA_3D_CMD_CONTEXT_DESTROY, legacyCmd);
    }
    /* The context MOB is a save area. READBACK writes the guest-visible
     * state as legacy state commands; BIND with validContents replays them
     * through the normal validated handlers, so a guest-written blob can do
     * no more than the guest could by sending those commands itself. */
    case SVGA_3D_CMD_BIND_GB_CONTEXT: {
        READ(Svga3GbBindContext, c);
        if (!dev->contextMgr->getContext(c.cid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (c.mobid == SVGA3D_MOBID_INVALID) { dev->gbContextMob.erase(c.cid); return SVGA3_VLKN_SUCCESS; }
        if (!mem.hasMob(c.mobid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        std::vector<uint32_t> words;
        if (c.validContents) words = readSavedContext(mem, c.mobid);
        if (!words.empty()) {
            Svga3VlknStatus st = restoreContext(dev, c.cid, words);
            if (st != SVGA3_VLKN_SUCCESS) return st;   /* context could not be recreated */
        }
        dev->gbContextMob[c.cid] = c.mobid;
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_READBACK_GB_CONTEXT: {
        READ(Svga3GbCid, c);
        VlknContext *ctx = dev->contextMgr->getContext(c.cid);
        auto mob = dev->gbContextMob.find(c.cid);
        if (!ctx || mob == dev->gbContextMob.end()) return SVGA3_VLKN_SUCCESS;
        std::vector<uint32_t> words;
        ctx->exportStateCommands(words, [dev](uint32_t shid, SVGA3dShaderType type) {
            auto it = dev->gbShaders.find(shid);
            return it != dev->gbShaders.end() && it->second.type == uint32_t(type);
        });
        uint64_t header[2] = {kContextStateMagic, uint64_t(words.size()) * 4};
        const size_t size = mem.mobSize(mob->second);
        if (header[1] > kMaxSavedContextBytes || size < sizeof(header) + header[1]) {
            /* Invalidate any older save so it is never restored as current. */
            log_msg("[libqemu_svga3d] GB context %u: state does not fit its MOB\n", c.cid);
            if (size < sizeof(header)) return SVGA3_VLKN_SUCCESS;
            header[0] = header[1] = 0;
            return mem.writeGuest(GuestMemoryManager::mobPtr(mob->second, 0), header, sizeof(header));
        }
        Svga3VlknStatus st = mem.writeGuest(GuestMemoryManager::mobPtr(mob->second, sizeof(header)), words.data(), size_t(header[1]));
        if (st == SVGA3_VLKN_SUCCESS)
            st = mem.writeGuest(GuestMemoryManager::mobPtr(mob->second, 0), header, sizeof(header));
        return st;
    }
    case SVGA_3D_CMD_INVALIDATE_GB_CONTEXT:
        return SVGA3_VLKN_SUCCESS;

    case SVGA_3D_CMD_DEFINE_GB_SHADER: {
        READ(Svga3GbDefineShader, c);
        if (c.type != SVGA3D_SHADERTYPE_VS && c.type != SVGA3D_SHADERTYPE_PS) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (!c.sizeInBytes || c.sizeInBytes > kMaxGbShaderBytes || c.sizeInBytes % 4) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        auto old = dev->gbShaders.find(c.shid);
        if (old == dev->gbShaders.end() && dev->gbShaders.size() >= kMaxGbShaders) return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        if (old != dev->gbShaders.end()) {
            forgetShaderEverywhere(dev, c.shid, old->second.type);
            dev->gbShaderBytes -= old->second.code.size() * 4;
        }
        GbShader rec;
        rec.type = c.type; rec.sizeInBytes = c.sizeInBytes;
        rec.generation = ++dev->gbShaderGeneration;
        dev->gbShaders[c.shid] = std::move(rec);
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_BIND_GB_SHADER: {
        READ(Svga3GbBindShader, c);
        auto it = dev->gbShaders.find(c.shid);
        if (it == dev->gbShaders.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        GbShader &s = it->second;
        std::vector<uint32_t> code;
        if (c.mobid != SVGA3D_MOBID_INVALID) {
            if (!mem.hasMob(c.mobid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
            if (dev->gbShaderBytes - s.code.size() * 4 + s.sizeInBytes > kMaxGbShaderTotal)
                return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
            code.resize(s.sizeInBytes / 4);
            Svga3VlknStatus st = mem.readGuest(GuestMemoryManager::mobPtr(c.mobid, c.offsetInBytes),
                                               code.data(), s.sizeInBytes);
            if (st != SVGA3_VLKN_SUCCESS) return st;
        }
        forgetShaderEverywhere(dev, c.shid, s.type);
        dev->gbShaderBytes = dev->gbShaderBytes - s.code.size() * 4 + code.size() * 4;
        s.code = std::move(code);
        s.generation = ++dev->gbShaderGeneration;
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DESTROY_GB_SHADER: {
        READ(Svga3GbShid, c);
        auto it = dev->gbShaders.find(c.shid);
        if (it == dev->gbShaders.end()) return SVGA3_VLKN_SUCCESS;
        forgetShaderEverywhere(dev, c.shid, it->second.type);
        dev->gbShaderBytes -= it->second.code.size() * 4;
        dev->gbShaders.erase(it);
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_SET_GB_SHADERCONSTS_INLINE: {
        size_t consumed = 0;   /* same layout as SET_SHADER_CONST */
        return processFifoPacket(dev, SVGA_3D_CMD_SET_SHADER_CONST, payload, payloadSize, &consumed);
    }

    case SVGA_3D_CMD_BEGIN_GB_QUERY: {
        READ(Svga3GbBeginQuery, c);
        SVGA3dCmdBeginQuery legacyCmd{};
        legacyCmd.cid = c.cid; legacyCmd.type = static_cast<SVGA3dQueryType>(c.type);
        return legacy(dev, SVGA_3D_CMD_BEGIN_QUERY, legacyCmd);
    }
    case SVGA_3D_CMD_END_GB_QUERY:
    case SVGA_3D_CMD_WAIT_FOR_GB_QUERY: {
        READ(Svga3GbQueryResultAt, c);
        if (!mem.hasMob(c.mobid)) return SVGA3_VLKN_ERROR_NOT_FOUND;
        const SVGAGuestPtr result = GuestMemoryManager::mobPtr(c.mobid, c.offset);
        if (cmd == SVGA_3D_CMD_END_GB_QUERY) {
            SVGA3dCmdEndQuery legacyCmd{};
            legacyCmd.cid = c.cid; legacyCmd.type = static_cast<SVGA3dQueryType>(c.type);
            legacyCmd.guestResult = result;
            return legacy(dev, SVGA_3D_CMD_END_QUERY, legacyCmd);
        }
        SVGA3dCmdWaitForQuery legacyCmd{};
        legacyCmd.cid = c.cid; legacyCmd.type = static_cast<SVGA3dQueryType>(c.type);
        legacyCmd.guestResult = result;
        return legacy(dev, SVGA_3D_CMD_WAIT_FOR_QUERY, legacyCmd);
    }

    case SVGA_3D_CMD_DEFINE_GB_SCREENTARGET: {
        READ(Svga3GbDefineScreenTarget, c);
        if (!c.width || !c.height || c.width > 8192 || c.height > 8192) return SVGA3_VLKN_ERROR_INVALID_PARAM;
        if (!dev->screenTargets.count(c.stid) && dev->screenTargets.size() >= kMaxScreenTargets)
            return SVGA3_VLKN_ERROR_OUT_OF_MEMORY;
        if (c.stid != 0 || c.xRoot != 0 || c.yRoot != 0) {
            /* One console: only the primary target (vmwgfx uses the display
             * unit number as stid) at the origin can be shown. */
            static bool warned = false;
            if (!warned) { warned = true; log_msg("[libqemu_svga3d] screen target %u at %d,%d: only one display is supported\n", c.stid, c.xRoot, c.yRoot); }
            return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
        }
        const auto status = svga3_gb_detach_scanout(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        GbScreenTarget t;
        t.width = c.width; t.height = c.height; t.xRoot = c.xRoot; t.yRoot = c.yRoot;
        dev->screenTargets[c.stid] = t;
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_DESTROY_GB_SCREENTARGET: {
        READ(Svga3GbStid, c);
        if (!c.stid) {
            const auto status = svga3_gb_detach_scanout(dev);
            if (status != SVGA3_VLKN_SUCCESS) return status;
        }
        dev->screenTargets.erase(c.stid);
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_BIND_GB_SCREENTARGET: {
        READ(Svga3GbBindScreenTarget, c);
        auto it = dev->screenTargets.find(c.stid);
        if (it == dev->screenTargets.end()) return SVGA3_VLKN_ERROR_NOT_FOUND;
        GbScreenTarget &t = it->second;
        auto *surface = c.image.sid == SVGA3D_INVALID_ID ? nullptr : dev->surfaceMgr->getSurface(c.image.sid);
        if (c.image.sid != SVGA3D_INVALID_ID && !surface) return SVGA3_VLKN_ERROR_NOT_FOUND;
        if (t.bound && t.sid == c.image.sid && t.face == c.image.face && t.mip == c.image.mipmap)
            return SVGA3_VLKN_SUCCESS;
        const auto status = svga3_gb_detach_scanout(dev);
        if (status != SVGA3_VLKN_SUCCESS) return status;
        t.bound = surface != nullptr;
        t.sid = c.image.sid; t.face = c.image.face; t.mip = c.image.mipmap;
        const auto &fb = dev->guestMem->getFramebuffer();
        if (!c.stid && surface && !t.face && !t.mip && t.width == fb.width && t.height == fb.height &&
            fb.hva != dev->guestMem->getVram().hva) {
            if (dev->contextMgr) dev->contextMgr->endAllRenderPasses();
            surface->attachScanout(fb);
        }
        return SVGA3_VLKN_SUCCESS;
    }
    case SVGA_3D_CMD_UPDATE_GB_SCREENTARGET: {
        READ(Svga3GbUpdateScreenTarget, c);
        return updateScreenTarget(dev, c, commandBuffer);
    }
    default:
        /* Recognised but unused by VGPU9 guests (GART, screen DMA, MOB fences). */
        log_msg("[libqemu_svga3d] guest-backed command %u is not implemented\n", cmd);
        return SVGA3_VLKN_ERROR_UNSUPPORTED_COMMAND;
    }
#undef READ
}

} // namespace svga3_vlkn
