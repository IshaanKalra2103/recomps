// Direct3D 9 resources: surfaces, textures, buffers, declarations, shaders, queries.
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../com.h"
#include "../hle.h"
#include "device.h"

namespace d3d {
namespace {

std::mutex g_reg_lock;
std::unordered_map<uint32_t, Object*> g_objects;

inline uint32_t& M32(uint32_t a) { return *(uint32_t*)(g_mem + a); }

uint32_t host_page() {
    static uint32_t p = (uint32_t)getpagesize();
    return p;
}

}  // namespace

uint32_t guest_new(Object* o, uint32_t vtable) {
    uint32_t g = mem::galloc(16);
    M32(g) = vtable;
    M32(g + 4) = 1;
    M32(g + 8) = (uint32_t)o->kind;
    o->guest = g;
    std::lock_guard<std::mutex> l(g_reg_lock);
    g_objects[g] = o;
    return g;
}

Object* host_of(uint32_t g) {
    if (!g) return nullptr;
    std::lock_guard<std::mutex> l(g_reg_lock);
    auto it = g_objects.find(g);
    return it == g_objects.end() ? nullptr : it->second;
}

uint32_t add_ref(uint32_t g) { return __atomic_add_fetch((uint32_t*)(g_mem + g + 4), 1, __ATOMIC_SEQ_CST); }

static void destroy(Object* o) {
    switch (o->kind) {
        case Kind::Texture:
        case Kind::CubeTexture:
        case Kind::VolumeTexture: {
            auto* t = static_cast<Texture*>(o);
            for (Surface* s : t->surfaces) {
                if (s->lock_mem) mem::gfree(s->lock_mem);
                {
                    std::lock_guard<std::mutex> l(g_reg_lock);
                    g_objects.erase(s->guest);
                }
                mem::gfree(s->guest);
                delete s;
            }
            t->surfaces.clear();
            break;
        }
        case Kind::VertexBuffer:
        case Kind::IndexBuffer: {
            auto* b = static_cast<Buffer*>(o);
            if (b->mem) mem::virtual_free(b->mem, 0, mem::MEM_RELEASE_);
            for (auto& s : b->spare) mem::virtual_free(s.mem, 0, mem::MEM_RELEASE_);
            break;
        }
        case Kind::Surface: {
            auto* s = static_cast<Surface*>(o);
            if (s->lock_mem) mem::gfree(s->lock_mem);
            if (s->sysmem) mem::gfree(s->sysmem);
            break;
        }
        default:
            break;
    }
    delete o;
}

uint32_t release(uint32_t g) {
    uint32_t n = __atomic_sub_fetch((uint32_t*)(g_mem + g + 4), 1, __ATOMIC_SEQ_CST);
    if (n == 0) {
        Object* o;
        {
            std::lock_guard<std::mutex> l(g_reg_lock);
            auto it = g_objects.find(g);
            if (it == g_objects.end()) return 0;
            o = it->second;
            // Keep the device alive forever; textures' surfaces die with the texture.
            if (o->kind == Kind::Device || o->kind == Kind::Direct3D || o->kind == Kind::SwapChain) return 0;
            if (o->kind == Kind::Surface && static_cast<Surface*>(o)->container) return 0;
            if (o->kind == Kind::Surface && static_cast<Surface*>(o)->is_backbuffer) return 0;
            g_objects.erase(it);
        }
        Device* d = device();
        if (d) {
            std::lock_guard<std::recursive_mutex> l(d->lock);
            // Drop dangling references from device state.
            for (auto& t : d->st.tex)
                if (t == o) t = nullptr;
            for (auto& s : d->st.streams)
                if (s.buf == o) s.buf = nullptr;
            if (d->st.indices == o) d->st.indices = nullptr;
            if (d->st.decl == o) d->st.decl = nullptr;
            if (d->st.vs == o) d->st.vs = nullptr;
            if (d->st.ps == o) d->st.ps = nullptr;
            for (auto& r : d->st.rt)
                if (r == o) r = nullptr;
            if (d->st.ds == o) d->st.ds = nullptr;
            destroy(o);
        } else {
            destroy(o);
        }
        mem::gfree(g);
    }
    return n;
}

// ---- IUnknown / IDirect3DResource9 common methods -------------------------------------------
static void QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    add_ref(ARG(0));
    RET_STD(3, D3D_OK);
}
static void AddRef(Ctx* c) {
    Object* o = host_of(ARG(0));
    if (o && o->kind == Kind::Surface && static_cast<Surface*>(o)->container) {
        add_ref(static_cast<Surface*>(o)->container->guest);
    }
    RET_STD(1, add_ref(ARG(0)));
}
static void Release(Ctx* c) {
    Object* o = host_of(ARG(0));
    if (o && o->kind == Kind::Surface && static_cast<Surface*>(o)->container) {
        uint32_t cont = static_cast<Surface*>(o)->container->guest;
        __atomic_sub_fetch((uint32_t*)(g_mem + ARG(0) + 4), 1, __ATOMIC_SEQ_CST);
        RET_STD(1, release(cont));
    }
    RET_STD(1, release(ARG(0)));
}
static void GetDevice(Ctx* c) {
    Device* d = device();
    G32(ARG(1)) = d ? d->guest : 0;
    if (d) add_ref(d->guest);
    RET_STD(2, D3D_OK);
}
static void SetPrivateData(Ctx* c) { RET_STD(5, D3D_OK); }
static void GetPrivateData(Ctx* c) { RET_STD(4, D3DERR_NOTFOUND); }
static void FreePrivateData(Ctx* c) { RET_STD(2, D3D_OK); }
static void SetPriority(Ctx* c) { RET_STD(2, 0); }
static void GetPriority(Ctx* c) { RET_STD(1, 0); }
static void PreLoad(Ctx* c) { RET_STD(1, 0); }
static void GetTypeSurface(Ctx* c) { RET_STD(1, 1); }
static void GetTypeTexture(Ctx* c) { RET_STD(1, 3); }
static void GetTypeVolumeTexture(Ctx* c) { RET_STD(1, 4); }
static void GetTypeCube(Ctx* c) { RET_STD(1, 5); }
static void GetTypeVB(Ctx* c) { RET_STD(1, 6); }
static void GetTypeIB(Ctx* c) { RET_STD(1, 7); }

#define RESOURCE_METHODS(get_type)                                                                   \
    {"QueryInterface", QueryInterface}, {"AddRef", AddRef}, {"Release", Release},                     \
        {"GetDevice", GetDevice}, {"SetPrivateData", SetPrivateData}, {"GetPrivateData", GetPrivateData}, \
        {"FreePrivateData", FreePrivateData}, {"SetPriority", SetPriority}, {"GetPriority", GetPriority}, \
        {"PreLoad", PreLoad}, {"GetType", get_type}

// ---- textures ----------------------------------------------------------------------------
static uint32_t mip_dim(uint32_t v, uint32_t level) { return std::max(1u, v >> level); }

id<MTLTexture> sampling_view(Texture* t, bool srgb) {
    if (srgb && t->fi && t->fi->srgb_capable) {
        if (!t->srgb_view) {
            MTLPixelFormat f = srgb_variant(t->tex.pixelFormat);
            if (f != t->tex.pixelFormat) {
                if (t->fi->swizzled)
                    t->srgb_view = [t->tex newTextureViewWithPixelFormat:f textureType:t->tex.textureType
                                                                   levels:NSMakeRange(0, t->tex.mipmapLevelCount)
                                                                   slices:NSMakeRange(0, t->tex.arrayLength * (t->tex.textureType == MTLTextureTypeCube ? 6 : 1))
                                                                  swizzle:t->fi->swizzle];
                else
                    t->srgb_view = [t->tex newTextureViewWithPixelFormat:f];
            }
        }
        if (t->srgb_view) return t->srgb_view;
    }
    return t->tex;
}

static id<MTLTexture> create_mtl_texture(Device* d, MTLTextureType type, const FormatInfo* fi, uint32_t w,
                                          uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage) {
    MTLTextureDescriptor* desc = [MTLTextureDescriptor new];
    desc.textureType = type;
    desc.pixelFormat = fi->mtl;
    desc.width = w;
    desc.height = h;
    desc.depth = depth;
    desc.mipmapLevelCount = levels;
    bool rt = (usage & 0x1) || (usage & 0x2) || fi->depth;  // RENDERTARGET | DEPTHSTENCIL
    desc.usage = MTLTextureUsageShaderRead | (rt ? MTLTextureUsageRenderTarget : 0) | MTLTextureUsagePixelFormatView;
    desc.storageMode = rt ? MTLStorageModePrivate : MTLStorageModeShared;
    desc.hazardTrackingMode = MTLHazardTrackingModeTracked;
    if (fi->swizzled && !rt) desc.swizzle = fi->swizzle;
    id<MTLTexture> t = [d->mtl newTextureWithDescriptor:desc];
    return t;
}

static Texture* create_texture(Device* d, Kind kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                               uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t* hr) {
    const FormatInfo* fi = format_info(fmt);
    if (!fi || fi->mtl == MTLPixelFormatInvalid) {
        LOG("d3d9: unsupported texture format %s", format_name(fmt));
        *hr = D3DERR_INVALIDCALL;
        return nullptr;
    }
    uint32_t full = 1;
    uint32_t m = std::max(w, std::max(h, depth));
    while (m > 1) {
        m >>= 1;
        full++;
    }
    if (levels == 0 || levels > full) levels = (usage & 0x400) ? 1 : full;  // AUTOGENMIPMAP keeps 1 visible level
    auto* t = new Texture(kind);
    t->w = w;
    t->h = h;
    t->d = depth;
    t->levels = levels;
    t->usage = usage;
    t->fmt = fmt;
    t->pool = pool;
    t->fi = fi;
    t->depth = fi->depth;
    MTLTextureType type = kind == Kind::CubeTexture ? MTLTextureTypeCube
                        : kind == Kind::VolumeTexture ? MTLTextureType3D : MTLTextureType2D;
    uint32_t mtl_levels = (usage & 0x400) ? full : levels;
    // D3DPOOL_SYSTEMMEM textures live only in CPU memory (sources for UpdateTexture).
    if (pool != 2) t->tex = create_mtl_texture(d, type, fi, w, h, depth, mtl_levels, usage);
    if (!t->tex && pool != 2) {
        LOG("d3d9: texture creation failed (%ux%u %s)", w, h, format_name(fmt));
        delete t;
        *hr = D3DERR_OUTOFVIDEOMEMORY;
        return nullptr;
    }
    uint32_t faces = kind == Kind::CubeTexture ? 6 : 1;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < levels; l++) {
            auto* s = new Surface();
            s->container = t;
            s->level = l;
            s->face = f;
            s->tex = t->tex;
            s->fmt = fmt;
            s->w = mip_dim(w, l);
            s->h = mip_dim(h, l);
            s->usage = usage;
            s->pool = pool;
            guest_new(s, vt_surface());
            t->surfaces.push_back(s);
        }
    }
    *hr = D3D_OK;
    return t;
}

// Lock: hand the guest a staging copy of the level; unlock uploads it.
static bool is_sysmem(Surface* s) { return s->pool == 2; }

static uint32_t lock_surface(Device* d, Surface* s, uint32_t locked_rect, uint32_t rect, uint32_t flags) {
    if (s->locked && !is_sysmem(s)) {
        LOG("d3d9: surface already locked");
        return D3DERR_INVALIDCALL;
    }
    uint32_t pitch = pitch_for(s->fmt, s->w);
    uint32_t rows = rows_for(s->fmt, s->h);
    uint32_t size = pitch * rows;
    if (!s->lock_mem) s->lock_mem = mem::heap_alloc(mem::process_heap(), size + 16, false);
    s->lock_pitch = pitch;
    s->lock_x = 0;
    s->lock_y = 0;
    s->lock_w = (int32_t)s->w;
    s->lock_h = (int32_t)s->h;
    if (rect) {
        s->lock_x = (int32_t)G32(rect);
        s->lock_y = (int32_t)G32(rect + 4);
        s->lock_w = (int32_t)G32(rect + 8) - s->lock_x;
        s->lock_h = (int32_t)G32(rect + 12) - s->lock_y;
    }
    s->lock_readonly = flags & 0x10;
    const FormatInfo* fi = format_info(s->fmt);
    // Read back current contents unless the caller discards them.
    bool discard = flags & 0x2000;
    if (is_sysmem(s)) {
        // CPU storage is authoritative; nothing to read back.
    } else if (!discard && s->tex && s->tex.storageMode == MTLStorageModeShared && fi && fi->conv == Conv::None && !fi->depth) {
        MTLRegion r = MTLRegionMake2D(0, 0, s->w, s->h);
        [s->tex getBytes:g_mem + s->lock_mem bytesPerRow:pitch bytesPerImage:size fromRegion:r
             mipmapLevel:s->level slice:s->face];
    } else if (s->sysmem) {
        memcpy(g_mem + s->lock_mem, g_mem + s->sysmem, size);
    }
    uint32_t bx = s->lock_x, by = s->lock_y;
    uint32_t bpp_off;
    if (fi && fi->block > 1) bpp_off = (by / 4) * pitch + (bx / 4) * fi->bytes;
    else bpp_off = by * pitch + bx * (fi ? (fi->guest_bytes ? fi->guest_bytes : fi->bytes) : 4);
    G32(locked_rect) = pitch;
    G32(locked_rect + 4) = s->lock_mem + bpp_off;
    s->locked = true;
    return D3D_OK;
}

static void convert_rows(const FormatInfo* fi, const uint8_t* src, uint32_t src_pitch, uint8_t* dst, uint32_t dst_pitch,
                         uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* s = src + y * src_pitch;
        uint8_t* o = dst + y * dst_pitch;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = 0, g = 0, b = 0, a = 255;
            switch (fi->conv) {
                case Conv::RGB24_to_BGRA8:
                    o[4 * x + 0] = s[3 * x + 0];
                    o[4 * x + 1] = s[3 * x + 1];
                    o[4 * x + 2] = s[3 * x + 2];
                    o[4 * x + 3] = 255;
                    continue;
                case Conv::A1R5G5B5_to_RGBA8:
                case Conv::X1R5G5B5_to_RGBA8: {
                    uint16_t v = (uint16_t)(s[2 * x] | (s[2 * x + 1] << 8));
                    r = (uint8_t)(((v >> 10) & 31) * 255 / 31);
                    g = (uint8_t)(((v >> 5) & 31) * 255 / 31);
                    b = (uint8_t)((v & 31) * 255 / 31);
                    a = fi->conv == Conv::A1R5G5B5_to_RGBA8 ? ((v >> 15) ? 255 : 0) : 255;
                    break;
                }
                case Conv::A4R4G4B4_to_RGBA8: {
                    uint16_t v = (uint16_t)(s[2 * x] | (s[2 * x + 1] << 8));
                    a = (uint8_t)(((v >> 12) & 15) * 17);
                    r = (uint8_t)(((v >> 8) & 15) * 17);
                    g = (uint8_t)(((v >> 4) & 15) * 17);
                    b = (uint8_t)((v & 15) * 17);
                    break;
                }
                default:
                    break;
            }
            o[4 * x + 0] = r;
            o[4 * x + 1] = g;
            o[4 * x + 2] = b;
            o[4 * x + 3] = a;
        }
    }
}

void upload_surface(Device* d, Surface* s) {
    const FormatInfo* fi = format_info(s->fmt);
    if (!fi || !s->tex || !s->lock_mem) return;
    if (s->sysmem) memcpy(g_mem + s->sysmem, g_mem + s->lock_mem, s->lock_pitch * rows_for(s->fmt, s->h));
    if (fi->depth) return;
    if (s->tex.storageMode != MTLStorageModeShared) {
        // Private (render target) textures: upload through a blit.
        uint32_t size = s->lock_pitch * rows_for(s->fmt, s->h);
        uint32_t off;
        id<MTLBuffer> buf = upload(d, g_mem + s->lock_mem, size, &off);
        end_encoder(d);
        id<MTLBlitCommandEncoder> blit = [command_buffer(d) blitCommandEncoder];
        [blit copyFromBuffer:buf sourceOffset:off sourceBytesPerRow:s->lock_pitch
             sourceBytesPerImage:size sourceSize:MTLSizeMake(s->w, s->h, 1) toTexture:s->tex
                destinationSlice:s->face destinationLevel:s->level destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        return;
    }
    // Upload the whole level (sub-rect uploads of BC data need 4x4 alignment anyway).
    uint32_t x = 0, y = 0, w = s->w, h = s->h;
    if (fi->block == 1 && s->lock_w > 0 && s->lock_h > 0) {
        x = (uint32_t)s->lock_x;
        y = (uint32_t)s->lock_y;
        w = (uint32_t)s->lock_w;
        h = (uint32_t)s->lock_h;
    }
    MTLRegion region = MTLRegionMake2D(x, y, w, h);
    if (fi->conv != Conv::None) {
        std::vector<uint8_t> tmp((size_t)w * h * 4);
        uint32_t gb = fi->guest_bytes;
        convert_rows(fi, g_mem + s->lock_mem + y * s->lock_pitch + x * gb, s->lock_pitch, tmp.data(), w * 4, w, h);
        [s->tex replaceRegion:region mipmapLevel:s->level slice:s->face withBytes:tmp.data() bytesPerRow:w * 4
                bytesPerImage:w * 4 * h];
        return;
    }
    uint32_t off = fi->block > 1 ? 0 : y * s->lock_pitch + x * fi->bytes;
    uint32_t bpr = fi->block > 1 ? s->lock_pitch : s->lock_pitch;
    [s->tex replaceRegion:region mipmapLevel:s->level slice:s->face withBytes:g_mem + s->lock_mem + off
              bytesPerRow:bpr bytesPerImage:bpr * rows_for(s->fmt, h)];
}

// Copy CPU data (guest memory, D3D pitch) into a surface's Metal texture.
void upload_from(Device* d, Surface* dst, uint32_t src_mem, uint32_t src_pitch) {
    if (!dst->tex || !src_mem) return;
    uint32_t keep_mem = dst->lock_mem, keep_pitch = dst->lock_pitch;
    int32_t kx = dst->lock_x, ky = dst->lock_y, kw = dst->lock_w, kh = dst->lock_h;
    dst->lock_mem = src_mem;
    dst->lock_pitch = src_pitch;
    dst->lock_x = dst->lock_y = 0;
    dst->lock_w = (int32_t)dst->w;
    dst->lock_h = (int32_t)dst->h;
    uint32_t sys = dst->sysmem;
    dst->sysmem = 0;
    upload_surface(d, dst);
    dst->sysmem = sys;
    dst->lock_mem = keep_mem;
    dst->lock_pitch = keep_pitch;
    dst->lock_x = kx;
    dst->lock_y = ky;
    dst->lock_w = kw;
    dst->lock_h = kh;
}

uint32_t surface_cpu_storage(Surface* s, uint32_t* pitch) {
    *pitch = s->lock_pitch ? s->lock_pitch : pitch_for(s->fmt, s->w);
    return is_sysmem(s) ? s->lock_mem : 0;
}

void ensure_cpu_storage(Surface* s) {
    if (!s->lock_mem) {
        s->lock_pitch = pitch_for(s->fmt, s->w);
        s->lock_mem = mem::heap_alloc(mem::process_heap(), s->lock_pitch * rows_for(s->fmt, s->h) + 16, true);
    }
}

static uint32_t unlock_surface(Device* d, Surface* s) {
    if (is_sysmem(s)) {
        s->locked = false;
        return D3D_OK;
    }
    if (!s->locked) return D3DERR_INVALIDCALL;
    s->locked = false;
    if (!s->lock_readonly) upload_surface(d, s);
    // Keep staging for dynamic textures (locked every frame); free otherwise to save memory.
    if (!(s->usage & 0x200) && !s->lockable) {
        mem::heap_free(mem::process_heap(), s->lock_mem);
        s->lock_mem = 0;
    }
    return D3D_OK;
}

static void fill_desc(Surface* s, uint32_t o) {
    G32(o + 0) = s->fmt;
    G32(o + 4) = 1;  // D3DRTYPE_SURFACE
    G32(o + 8) = s->usage;
    G32(o + 12) = s->pool;
    G32(o + 16) = s->msaa;
    G32(o + 20) = 0;
    G32(o + 24) = s->w;
    G32(o + 28) = s->h;
}

// Texture methods
static Texture* tex_of(Ctx* c) { return as<Texture>(ARG(0)); }
static void Tex_SetLOD(Ctx* c) {
    Texture* t = tex_of(c);
    uint32_t old = t ? t->lod : 0;
    if (t) t->lod = ARG(1);
    RET_STD(2, old);
}
static void Tex_GetLOD(Ctx* c) { RET_STD(1, tex_of(c) ? tex_of(c)->lod : 0); }
static void Tex_GetLevelCount(Ctx* c) { RET_STD(1, tex_of(c) ? tex_of(c)->levels : 1); }
static void Tex_SetAutoGenFilterType(Ctx* c) { RET_STD(2, D3D_OK); }
static void Tex_GetAutoGenFilterType(Ctx* c) { RET_STD(1, 2); }
static void Tex_GenerateMipSubLevels(Ctx* c) {
    Texture* t = tex_of(c);
    Device* d = device();
    if (t && d && t->tex.mipmapLevelCount > 1) {
        std::lock_guard<std::recursive_mutex> l(d->lock);
        end_encoder(d);
        id<MTLBlitCommandEncoder> b = [command_buffer(d) blitCommandEncoder];
        [b generateMipmapsForTexture:t->tex];
        [b endEncoding];
    }
    RET_STD(1, 0);
}
static void Tex_GetLevelDesc(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= t->levels) RET_STD(3, D3DERR_INVALIDCALL);
    fill_desc(t->surfaces[ARG(1)], ARG(2));
    RET_STD(3, D3D_OK);
}
static void Tex_GetSurfaceLevel(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= t->levels) RET_STD(3, D3DERR_INVALIDCALL);
    G32(ARG(2)) = t->surfaces[ARG(1)]->guest;
    add_ref(t->guest);
    RET_STD(3, D3D_OK);
}
static void Tex_LockRect(Ctx* c) {
    // (this, Level, pLockedRect, pRect, Flags)
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= t->levels) RET_STD(5, D3DERR_INVALIDCALL);
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    RET_STD(5, lock_surface(d, t->surfaces[ARG(1)], ARG(2), ARG(3), ARG(4)));
}
static void Tex_UnlockRect(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= t->levels) RET_STD(2, D3DERR_INVALIDCALL);
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    RET_STD(2, unlock_surface(d, t->surfaces[ARG(1)]));
}
static void Tex_AddDirtyRect(Ctx* c) { RET_STD(2, D3D_OK); }

// Cube methods
static void Cube_GetLevelDesc(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= t->levels) RET_STD(3, D3DERR_INVALIDCALL);
    fill_desc(t->surfaces[ARG(1)], ARG(2));
    RET_STD(3, D3D_OK);
}
static void Cube_GetCubeMapSurface(Ctx* c) {
    // (this, FaceType, Level, ppCubeMapSurface)
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= 6 || ARG(2) >= t->levels) RET_STD(4, D3DERR_INVALIDCALL);
    G32(ARG(3)) = t->surfaces[ARG(1) * t->levels + ARG(2)]->guest;
    add_ref(t->guest);
    RET_STD(4, D3D_OK);
}
static void Cube_LockRect(Ctx* c) {
    // (this, FaceType, Level, pLockedRect, pRect, Flags)
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= 6 || ARG(2) >= t->levels) RET_STD(6, D3DERR_INVALIDCALL);
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    RET_STD(6, lock_surface(d, t->surfaces[ARG(1) * t->levels + ARG(2)], ARG(3), ARG(4), ARG(5)));
}
static void Cube_UnlockRect(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t || ARG(1) >= 6 || ARG(2) >= t->levels) RET_STD(3, D3DERR_INVALIDCALL);
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    RET_STD(3, unlock_surface(d, t->surfaces[ARG(1) * t->levels + ARG(2)]));
}
static void Cube_AddDirtyRect(Ctx* c) { RET_STD(3, D3D_OK); }

// Volume textures: rare in UE3; support creation and full-box locks.
static void Vol_GetLevelDesc(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t) RET_STD(3, D3DERR_INVALIDCALL);
    uint32_t o = ARG(2);
    G32(o + 0) = t->fmt;
    G32(o + 4) = 2;
    G32(o + 8) = t->usage;
    G32(o + 12) = t->pool;
    G32(o + 16) = mip_dim(t->w, ARG(1));
    G32(o + 20) = mip_dim(t->h, ARG(1));
    G32(o + 24) = mip_dim(t->d, ARG(1));
    RET_STD(3, D3D_OK);
}
static void Vol_GetVolumeLevel(Ctx* c) { RET_STD(3, D3DERR_INVALIDCALL); }
static std::unordered_map<uint64_t, uint32_t> g_vol_locks;
static void Vol_LockBox(Ctx* c) {
    // (this, Level, pLockedVolume, pBox, Flags)
    Texture* t = tex_of(c);
    if (!t) RET_STD(5, D3DERR_INVALIDCALL);
    uint32_t lvl = ARG(1);
    uint32_t w = mip_dim(t->w, lvl), h = mip_dim(t->h, lvl), dd = mip_dim(t->d, lvl);
    uint32_t pitch = pitch_for(t->fmt, w), slice = pitch * rows_for(t->fmt, h);
    uint32_t m = mem::heap_alloc(mem::process_heap(), slice * dd, true);
    g_vol_locks[((uint64_t)t->guest << 8) | lvl] = m;
    G32(ARG(2)) = pitch;
    G32(ARG(2) + 4) = slice;
    G32(ARG(2) + 8) = m;
    RET_STD(5, D3D_OK);
}
static void Vol_UnlockBox(Ctx* c) {
    Texture* t = tex_of(c);
    if (!t) RET_STD(2, D3DERR_INVALIDCALL);
    uint32_t lvl = ARG(1);
    auto it = g_vol_locks.find(((uint64_t)t->guest << 8) | lvl);
    if (it != g_vol_locks.end()) {
        uint32_t w = mip_dim(t->w, lvl), h = mip_dim(t->h, lvl), dd = mip_dim(t->d, lvl);
        uint32_t pitch = pitch_for(t->fmt, w), slice = pitch * rows_for(t->fmt, h);
        [t->tex replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, dd) mipmapLevel:lvl slice:0
                    withBytes:g_mem + it->second bytesPerRow:pitch bytesPerImage:slice];
        mem::heap_free(mem::process_heap(), it->second);
        g_vol_locks.erase(it);
    }
    RET_STD(2, D3D_OK);
}
static void Vol_AddDirtyBox(Ctx* c) { RET_STD(2, D3D_OK); }

// ---- surfaces ------------------------------------------------------------------------------
Surface* make_surface(Device* d, uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool, bool own) {
    auto* s = new Surface();
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    s->usage = usage;
    s->pool = pool;
    const FormatInfo* fi = format_info(fmt);
    if (own && pool != 2 && fi && fi->mtl != MTLPixelFormatInvalid) {
        s->tex = create_mtl_texture(d, MTLTextureType2D, fi, w, h, 1, 1, usage | (fi->depth ? 2 : 0));
    }
    guest_new(s, vt_surface());
    return s;
}
static Surface* surf_of(Ctx* c) { return as<Surface>(ARG(0)); }
static void Surf_GetContainer(Ctx* c) {
    Surface* s = surf_of(c);
    if (!s || !s->container) RET_STD(3, D3DERR_INVALIDCALL);
    G32(ARG(2)) = s->container->guest;
    add_ref(s->container->guest);
    RET_STD(3, D3D_OK);
}
static void Surf_GetDesc(Ctx* c) {
    Surface* s = surf_of(c);
    if (!s) RET_STD(2, D3DERR_INVALIDCALL);
    fill_desc(s, ARG(1));
    RET_STD(2, D3D_OK);
}
static void Surf_LockRect(Ctx* c) {
    // (this, pLockedRect, pRect, Flags)
    Surface* s = surf_of(c);
    if (!s) RET_STD(4, D3DERR_INVALIDCALL);
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    RET_STD(4, lock_surface(d, s, ARG(1), ARG(2), ARG(3)));
}
static void Surf_UnlockRect(Ctx* c) {
    Surface* s = surf_of(c);
    if (!s) RET_STD(1, D3DERR_INVALIDCALL);
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    RET_STD(1, unlock_surface(d, s));
}
static void Surf_GetDC(Ctx* c) { RET_STD(2, D3DERR_INVALIDCALL); }
static void Surf_ReleaseDC(Ctx* c) { RET_STD(2, D3DERR_INVALIDCALL); }

// ---- buffers -------------------------------------------------------------------------------
static bool alloc_backing(Device* d, Buffer* b, uint32_t* mem_out, uint32_t* size_out, __strong id<MTLBuffer>* mtl_out) {
    uint32_t hp = host_page();
    uint32_t size = (b->size + hp - 1) & ~(hp - 1);
    uint32_t m = mem::virtual_alloc(0, size, mem::MEM_RESERVE_ | mem::MEM_COMMIT_, 4);
    if (!m) return false;
    id<MTLBuffer> buf = [d->mtl newBufferWithBytesNoCopy:g_mem + m length:size options:MTLResourceStorageModeShared
                                             deallocator:nil];
    if (!buf) {
        LOG("d3d9: no-copy buffer creation failed (%u bytes)", size);
        mem::virtual_free(m, 0, mem::MEM_RELEASE_);
        return false;
    }
    *mem_out = m;
    *size_out = size;
    *mtl_out = buf;
    return true;
}

Buffer* create_buffer(Device* d, Kind kind, uint32_t length, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool,
                      uint32_t* hr) {
    auto* b = new Buffer(kind);
    b->size = std::max(length, 4u);
    b->usage = usage;
    b->pool = pool;
    if (kind == Kind::IndexBuffer) b->fmt = fmt_or_fvf;
    else b->fvf = fmt_or_fvf;
    if (!alloc_backing(d, b, &b->mem, &b->mem_size, &b->mtl)) {
        delete b;
        *hr = D3DERR_OUTOFVIDEOMEMORY;
        return nullptr;
    }
    *hr = D3D_OK;
    return b;
}

static void Buf_Lock(Ctx* c) {
    // (this, OffsetToLock, SizeToLock, ppbData, Flags)
    auto* b = as<Buffer>(ARG(0));
    if (!b) RET_STD(5, D3DERR_INVALIDCALL);
    Device* d = device();
    uint32_t flags = ARG(4);
    if ((flags & 0x2000) && b->last_use > d->completed.load()) {
        // DISCARD while the GPU may still read the old contents: rename the storage.
        std::lock_guard<std::recursive_mutex> l(d->lock);
        Buffer::Backing old{b->mem, b->mem_size, b->mtl, b->last_use};
        bool found = false;
        uint64_t done = d->completed.load();
        for (size_t i = 0; i < b->spare.size(); i++) {
            if (b->spare[i].last_use <= done) {
                b->mem = b->spare[i].mem;
                b->mem_size = b->spare[i].size;
                b->mtl = b->spare[i].mtl;
                b->spare.erase(b->spare.begin() + (long)i);
                found = true;
                break;
            }
        }
        if (!found && !alloc_backing(d, b, &b->mem, &b->mem_size, &b->mtl)) {
            b->mem = old.mem;  // out of memory: just reuse
        } else {
            b->spare.push_back(old);
        }
        b->last_use = 0;
    }
    G32(ARG(3)) = b->mem + ARG(1);
    b->locked = true;
    RET_STD(5, D3D_OK);
}
static void Buf_Unlock(Ctx* c) {
    auto* b = as<Buffer>(ARG(0));
    if (b) b->locked = false;
    RET_STD(1, D3D_OK);
}
static void VB_GetDesc(Ctx* c) {
    auto* b = as<Buffer>(ARG(0));
    uint32_t o = ARG(1);
    G32(o + 0) = 100;  // D3DFMT_VERTEXDATA
    G32(o + 4) = 6;
    G32(o + 8) = b->usage;
    G32(o + 12) = b->pool;
    G32(o + 16) = b->size;
    G32(o + 20) = b->fvf;
    RET_STD(2, D3D_OK);
}
static void IB_GetDesc(Ctx* c) {
    auto* b = as<Buffer>(ARG(0));
    uint32_t o = ARG(1);
    G32(o + 0) = b->fmt;
    G32(o + 4) = 7;
    G32(o + 8) = b->usage;
    G32(o + 12) = b->pool;
    G32(o + 16) = b->size;
    RET_STD(2, D3D_OK);
}

// ---- declarations / shaders / queries ------------------------------------------------------------
static void Decl_GetDeclaration(Ctx* c) {
    auto* v = as<VertexDecl>(ARG(0));
    uint32_t n = (uint32_t)v->elems.size() + 1;
    if (ARG(1)) memcpy(g_mem + ARG(1), g_mem + v->guest_copy, n * 8);
    G32(ARG(2)) = n;
    RET_STD(3, D3D_OK);
}
static void Shader_GetFunction(Ctx* c) {
    auto* s = as<Shader>(ARG(0));
    uint32_t bytes = (uint32_t)s->code.size() * 4;
    if (ARG(1)) memcpy(g_mem + ARG(1), s->code.data(), bytes);
    G32(ARG(2)) = bytes;
    RET_STD(3, D3D_OK);
}
static void Query_GetType(Ctx* c) { RET_STD(1, as<Query>(ARG(0))->type); }
static void Query_GetDataSize(Ctx* c) {
    uint32_t t = as<Query>(ARG(0))->type;
    RET_STD(1, (t == 10 || t == 12) ? 8 : 4);
}
static void Query_Issue(Ctx* c) {
    auto* q = as<Query>(ARG(0));
    if (ARG(1) & 1) {  // D3DISSUE_END
        q->issued = true;
        q->frame = device()->frame;
    }
    RET_STD(2, D3D_OK);
}
static void Query_GetData(Ctx* c) {
    // (this, pData, dwSize, dwGetDataFlags)
    auto* q = as<Query>(ARG(0));
    uint32_t out = ARG(1), size = ARG(2);
    if (!out || !size) RET_STD(4, D3D_OK);
    switch (q->type) {
        case 8:  // EVENT
            G32(out) = 1;
            break;
        case 9:  // OCCLUSION: report visible
            G32(out) = 1024;
            break;
        case 10: {  // TIMESTAMP
            uint64_t t = (uint64_t)(CACurrentMediaTime() * 1e9);
            memcpy(g_mem + out, &t, std::min<uint32_t>(size, 8));
            break;
        }
        case 11:  // TIMESTAMPDISJOINT
            G32(out) = 0;
            break;
        case 12: {  // TIMESTAMPFREQ
            uint64_t f = 1000000000ull;
            memcpy(g_mem + out, &f, std::min<uint32_t>(size, 8));
            break;
        }
        default:
            memset(g_mem + out, 0, size);
    }
    RET_STD(4, D3D_OK);
}

// ---- state blocks (full snapshots) ----------------------------------------------------------
struct StateBlockObj : Object {
    StateBlockObj() : Object(Kind::StateBlock) {}
    State snapshot;
};
static void SB_Capture(Ctx* c) {
    auto* sb = as<StateBlockObj>(ARG(0));
    sb->snapshot = device()->st;
    RET_STD(1, D3D_OK);
}
static void SB_Apply(Ctx* c) {
    auto* sb = as<StateBlockObj>(ARG(0));
    Device* d = device();
    std::lock_guard<std::recursive_mutex> l(d->lock);
    d->st = sb->snapshot;
    d->rt_dirty = true;
    RET_STD(1, D3D_OK);
}
uint32_t new_state_block() {
    auto* sb = new StateBlockObj();
    sb->snapshot = device()->st;
    return guest_new(sb, vt_stateblock());
}

// ---- vtables --------------------------------------------------------------------------------
uint32_t vt_surface() {
    static uint32_t vt = com::make_vtable("IDirect3DSurface9", {RESOURCE_METHODS(GetTypeSurface),
        {"GetContainer", Surf_GetContainer}, {"GetDesc", Surf_GetDesc}, {"LockRect", Surf_LockRect},
        {"UnlockRect", Surf_UnlockRect}, {"GetDC", Surf_GetDC}, {"ReleaseDC", Surf_ReleaseDC}});
    return vt;
}
#define BASETEX_METHODS                                                                             \
    {"SetLOD", Tex_SetLOD}, {"GetLOD", Tex_GetLOD}, {"GetLevelCount", Tex_GetLevelCount},           \
        {"SetAutoGenFilterType", Tex_SetAutoGenFilterType},                                         \
        {"GetAutoGenFilterType", Tex_GetAutoGenFilterType}, {"GenerateMipSubLevels", Tex_GenerateMipSubLevels}
uint32_t vt_texture() {
    static uint32_t vt = com::make_vtable("IDirect3DTexture9", {RESOURCE_METHODS(GetTypeTexture), BASETEX_METHODS,
        {"GetLevelDesc", Tex_GetLevelDesc}, {"GetSurfaceLevel", Tex_GetSurfaceLevel}, {"LockRect", Tex_LockRect},
        {"UnlockRect", Tex_UnlockRect}, {"AddDirtyRect", Tex_AddDirtyRect}});
    return vt;
}
uint32_t vt_cube() {
    static uint32_t vt = com::make_vtable("IDirect3DCubeTexture9", {RESOURCE_METHODS(GetTypeCube), BASETEX_METHODS,
        {"GetLevelDesc", Cube_GetLevelDesc}, {"GetCubeMapSurface", Cube_GetCubeMapSurface},
        {"LockRect", Cube_LockRect}, {"UnlockRect", Cube_UnlockRect}, {"AddDirtyRect", Cube_AddDirtyRect}});
    return vt;
}
uint32_t vt_volume() {
    static uint32_t vt = com::make_vtable("IDirect3DVolumeTexture9", {RESOURCE_METHODS(GetTypeVolumeTexture),
        BASETEX_METHODS, {"GetLevelDesc", Vol_GetLevelDesc}, {"GetVolumeLevel", Vol_GetVolumeLevel},
        {"LockBox", Vol_LockBox}, {"UnlockBox", Vol_UnlockBox}, {"AddDirtyBox", Vol_AddDirtyBox}});
    return vt;
}
uint32_t vt_vbuf() {
    static uint32_t vt = com::make_vtable("IDirect3DVertexBuffer9", {RESOURCE_METHODS(GetTypeVB),
        {"Lock", Buf_Lock}, {"Unlock", Buf_Unlock}, {"GetDesc", VB_GetDesc}});
    return vt;
}
uint32_t vt_ibuf() {
    static uint32_t vt = com::make_vtable("IDirect3DIndexBuffer9", {RESOURCE_METHODS(GetTypeIB),
        {"Lock", Buf_Lock}, {"Unlock", Buf_Unlock}, {"GetDesc", IB_GetDesc}});
    return vt;
}
uint32_t vt_decl() {
    static uint32_t vt = com::make_vtable("IDirect3DVertexDeclaration9", {{"QueryInterface", QueryInterface},
        {"AddRef", AddRef}, {"Release", Release}, {"GetDevice", GetDevice}, {"GetDeclaration", Decl_GetDeclaration}});
    return vt;
}
uint32_t vt_vshader() {
    static uint32_t vt = com::make_vtable("IDirect3DVertexShader9", {{"QueryInterface", QueryInterface},
        {"AddRef", AddRef}, {"Release", Release}, {"GetDevice", GetDevice}, {"GetFunction", Shader_GetFunction}});
    return vt;
}
uint32_t vt_pshader() {
    static uint32_t vt = com::make_vtable("IDirect3DPixelShader9", {{"QueryInterface", QueryInterface},
        {"AddRef", AddRef}, {"Release", Release}, {"GetDevice", GetDevice}, {"GetFunction", Shader_GetFunction}});
    return vt;
}
uint32_t vt_query() {
    static uint32_t vt = com::make_vtable("IDirect3DQuery9", {{"QueryInterface", QueryInterface},
        {"AddRef", AddRef}, {"Release", Release}, {"GetDevice", GetDevice}, {"GetType", Query_GetType},
        {"GetDataSize", Query_GetDataSize}, {"Issue", Query_Issue}, {"GetData", Query_GetData}});
    return vt;
}
uint32_t vt_stateblock() {
    static uint32_t vt = com::make_vtable("IDirect3DStateBlock9", {{"QueryInterface", QueryInterface},
        {"AddRef", AddRef}, {"Release", Release}, {"GetDevice", GetDevice}, {"Capture", SB_Capture},
        {"Apply", SB_Apply}});
    return vt;
}

// Exposed to device.mm
Texture* create_texture_obj(Device* d, Kind kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                            uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t* hr) {
    Texture* t = create_texture(d, kind, w, h, depth, levels, usage, fmt, pool, hr);
    if (t) {
        uint32_t vt = kind == Kind::CubeTexture ? vt_cube() : kind == Kind::VolumeTexture ? vt_volume() : vt_texture();
        guest_new(t, vt);
    }
    return t;
}

}  // namespace d3d
