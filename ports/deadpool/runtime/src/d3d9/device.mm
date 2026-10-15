// IDirect3D9 + IDirect3DDevice9 on Metal.
#include "device.h"

#import <ImageIO/ImageIO.h>
#include <SDL3/SDL.h>
#include <sys/stat.h>
#include <string.h>

#include <chrono>

#include <algorithm>
#include <cmath>

#include "../com.h"
#include "../dispatch.h"
#include "../hitch_profiler.h"
#include "../hle.h"
#include "../window.h"
#include "ff.h"
#include "shader_cache.h"

extern bool g_headless;
extern int g_capture_every;
void trace_frame_tick(uint64_t frame);
extern int g_dump_frame;
extern bool g_async_shaders;  // compile off the render thread, skipping draws until ready
extern int g_upscale_mode;   // 0 = bilinear, 1 = MetalFX spatial
extern int g_present_scale;  // headless upscaler test

namespace d3d {

Texture* create_texture_obj(Device* d, Kind kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                            uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t* hr);
Buffer* create_buffer(Device* d, Kind kind, uint32_t length, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool,
                      uint32_t* hr);
uint32_t new_state_block();

namespace {

Device* g_device = nullptr;
uint32_t g_d3d9_guest = 0;
uint32_t g_swapchain = 0;

inline float F(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// ---- adapter / caps ------------------------------------------------------------------------
struct Mode {
    uint32_t w, h;
};
// Display modes offered to the game. The desktop mode (what the game picks by default) is the
// screen size in points; on Retina screens the list goes up to the panel's real pixel size, so the
// game's video settings can render natively. Anything smaller is upscaled with MetalFX.
std::vector<Mode> modes() {
    int dw, dh;
    win::desktop_size(&dw, &dh);
    float density = win::display_density();
    int pw = (int)std::lround(dw * density), ph = (int)std::lround(dh * density);
    std::vector<Mode> m = {{800, 600},   {1024, 768},  {1280, 720},  {1280, 800}, {1366, 768},
                           {1600, 900},  {1920, 1080}, {2560, 1440}, {3840, 2160}};
    for (float f : {1.0f, 1.25f, 1.5f, 1.75f, density})  // the screen's own shape at several scales
        if (f <= density) m.push_back({(uint32_t)std::lround(dw * f) & ~1u, (uint32_t)std::lround(dh * f) & ~1u});
    m.push_back({(uint32_t)pw, (uint32_t)ph});
    std::vector<Mode> out;
    for (auto& x : m) {
        if ((int)x.w > pw || (int)x.h > ph) continue;
        bool dup = false;
        for (auto& y : out) dup |= y.w == x.w && y.h == x.h;
        if (!dup) out.push_back(x);
    }
    std::sort(out.begin(), out.end(), [](const Mode& a, const Mode& b) { return a.w != b.w ? a.w < b.w : a.h < b.h; });
    return out;
}

void fill_caps(uint32_t o) {
    memset(g_mem + o, 0, 304);
    auto P = [&](uint32_t off, uint32_t v) { G32(o + off) = v; };
    auto PF = [&](uint32_t off, float v) { memcpy(g_mem + o + off, &v, 4); };
    P(0, 1);              // D3DDEVTYPE_HAL
    P(8, 0x20000);        // Caps: READ_SCANLINE
    P(12, 0xE0020000);    // Caps2: FULLSCREENGAMMA | CANAUTOGENMIPMAP | DYNAMICTEXTURES
    P(16, 0x3A0);         // Caps3: ALPHAFULLSCREENFLIPORDISCARD | COPYTOVIDMEM | COPYTOSYSTEMMEM | LINEAR_TO_SRGB
    P(20, 0x8000000F);    // PresentationIntervals
    P(28, 0x001BBEF0);    // DevCaps: HW T&L, pure device, etc.
    P(32, 0x002FCEF2);    // PrimitiveMiscCaps (incl. SEPARATEALPHABLEND, MRTINDEPENDENTBITDEPTHS, BLENDOP)
    P(36, 0x0F736191);    // RasterCaps (incl. SCISSORTEST, DEPTHBIAS, SLOPESCALEDEPTHBIAS, ANISOTROPY, MIPMAPLODBIAS)
    P(40, 0xFF);          // ZCmpCaps
    P(44, 0x3FFF);        // SrcBlendCaps
    P(48, 0x3FFF);
    P(52, 0xFF);          // AlphaCmpCaps
    P(56, 0x00084208);    // ShadeCaps
    P(60, 0x0001EC45);    // TextureCaps: ALPHA, CUBEMAP, MIPMAP, MIPCUBEMAP, PROJECTED, VOLUMEMAP...
    P(64, 0x03030700);    // TextureFilterCaps
    P(68, 0x03030700);
    P(72, 0x03030700);
    P(76, 0x3F);          // TextureAddressCaps
    P(80, 0x3F);
    P(84, 0x1F);          // LineCaps
    P(88, 8192);          // MaxTextureWidth
    P(92, 8192);
    P(96, 2048);          // MaxVolumeExtent
    P(100, 8192);
    P(104, 8192);
    P(108, 16);           // MaxAnisotropy
    PF(112, 1e10f);       // MaxVertexW
    PF(116, -1e8f);
    PF(120, -1e8f);
    PF(124, 1e8f);
    PF(128, 1e8f);
    PF(132, 0.0f);
    P(136, 0x1FF);        // StencilCaps incl TWOSIDED
    P(140, 0x00180008);   // FVFCaps
    P(144, 0x03FEFFFF);   // TextureOpCaps
    P(148, 8);
    P(152, 8);
    P(156, 0x17B);        // VertexProcessingCaps
    P(160, 8);
    P(164, 8);            // MaxUserClipPlanes
    P(168, 4);
    P(172, 0);
    PF(176, 8192.0f);     // MaxPointSize
    P(180, 0x00FFFFFF);
    P(184, 0x00FFFFFF);
    P(188, 16);           // MaxStreams
    P(192, 508);          // MaxStreamStride
    P(196, 0xFFFE0300);   // VertexShaderVersion 3.0
    P(200, 256);          // MaxVertexShaderConst
    P(204, 0xFFFF0300);   // PixelShaderVersion 3.0
    PF(208, 3.4e38f);     // PixelShader1xMaxValue
    P(212, 0x51);         // DevCaps2: STREAMOFFSET | VERTEXELEMENTSCANSHARESTREAMOFFSET | CAN_STRETCHRECT_FROM_TEXTURES
    PF(216, 0.0f);
    P(232, 1);            // NumberOfAdaptersInGroup
    P(236, 0x30F);        // DeclTypes: UBYTE4, UBYTE4N, SHORT2N, SHORT4N, USHORT2N, USHORT4N, FLOAT16_2/4
    P(240, 4);            // NumSimultaneousRTs
    P(244, 0x03000300);   // StretchRectFilterCaps
    P(248, 1);            // VS20Caps.Caps (PREDICATION)
    P(252, 24);
    P(256, 32);
    P(260, 4);
    P(264, 0x1F);         // PS20Caps
    P(268, 24);
    P(272, 32);
    P(276, 4);
    P(280, 512);
    P(284, 0x03000300);   // VertexTextureFilterCaps
    P(288, 65535);
    P(292, 65535);
    P(296, 32768);
    P(300, 32768);
}

bool format_supported(uint32_t usage, uint32_t rtype, uint32_t fmt) {
    const FormatInfo* fi = format_info(fmt);
    if (!fi) return false;
    if (fmt == FMT_NULL) return (usage & 1) != 0;  // NULL render target
    if (usage & 2) return fi->depth;               // DEPTHSTENCIL
    if (usage & 1) {                               // RENDERTARGET
        if (fi->depth || fi->block > 1 || fi->conv != Conv::None) return false;
        if (fmt == FMT_L8 || fmt == FMT_A8L8 || fmt == FMT_L16 || fmt == FMT_V8U8) return false;
        return true;
    }
    if (rtype == 5 && fi->depth) return false;  // no depth cube maps
    if (fi->depth) return fmt != FMT_D16_LOCKABLE && fmt != FMT_D32F_LOCKABLE;  // depth textures (shadow maps / INTZ)
    if (usage & 0x00100000) return fi->mtl != MTLPixelFormatRGBA32Float || true;  // QUERY_VERTEXTEXTURE
    return true;
}

// ---- IDirect3D9 ------------------------------------------------------------------------------
void D3D_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    RET_STD(3, D3D_OK);
}
void D3D_AddRef(Ctx* c) { RET_STD(1, 2); }
void D3D_Release(Ctx* c) { RET_STD(1, 1); }
void D3D_RegisterSoftwareDevice(Ctx* c) { RET_STD(2, D3DERR_INVALIDCALL); }
void D3D_GetAdapterCount(Ctx* c) { RET_STD(1, 1); }
void D3D_GetAdapterIdentifier(Ctx* c) {
    uint32_t o = ARG(3);
    memset(g_mem + o, 0, 1100);
    vfs::write_str(o, 512, "nvd3dum.dll");
    vfs::write_str(o + 512, 512, "NVIDIA GeForce GTX 680 (Metal on Apple Silicon)");
    vfs::write_str(o + 1024, 32, "\\\\.\\DISPLAY1");
    G32(o + 1056) = 0x00010014;  // driver version low  (9.18.13.xxxx)
    G32(o + 1060) = 0x0009000C;
    G32(o + 1064) = 0x10DE;      // NVIDIA
    G32(o + 1068) = 0x1180;      // GTX 680
    G32(o + 1072) = 0;
    G32(o + 1076) = 0xA1;
    for (int i = 0; i < 16; i++) g_mem[o + 1080 + i] = (uint8_t)(0x40 + i);
    G32(o + 1096) = 1;
    RET_STD(4, D3D_OK);
}
void D3D_GetAdapterModeCount(Ctx* c) {
    uint32_t fmt = ARG(2);
    RET_STD(3, (fmt == FMT_X8R8G8B8 || fmt == FMT_A8R8G8B8) ? (uint32_t)modes().size() : 0);
}
void D3D_EnumAdapterModes(Ctx* c) {
    auto m = modes();
    uint32_t i = ARG(3), o = ARG(4);
    if (i >= m.size()) RET_STD(5, D3DERR_INVALIDCALL);
    G32(o) = m[i].w;
    G32(o + 4) = m[i].h;
    G32(o + 8) = 60;
    G32(o + 12) = FMT_X8R8G8B8;
    RET_STD(5, D3D_OK);
}
void D3D_GetAdapterDisplayMode(Ctx* c) {
    int dw, dh;
    win::desktop_size(&dw, &dh);
    uint32_t o = ARG(2);
    G32(o) = (uint32_t)dw;
    G32(o + 4) = (uint32_t)dh;
    G32(o + 8) = 60;
    G32(o + 12) = FMT_X8R8G8B8;
    RET_STD(3, D3D_OK);
}
void D3D_CheckDeviceType(Ctx* c) { RET_STD(6, D3D_OK); }
void D3D_CheckDeviceFormat(Ctx* c) {
    // (this, Adapter, DeviceType, AdapterFormat, Usage, RType, CheckFormat)
    bool ok = format_supported(ARG(4), ARG(5), ARG(6));
    TRACE("CheckDeviceFormat(usage %x, rtype %u, %s) -> %d", ARG(4), ARG(5), format_name(ARG(6)), ok);
    RET_STD(7, ok ? D3D_OK : D3DERR_NOTAVAILABLE);
}
void D3D_CheckDeviceMultiSampleType(Ctx* c) {
    // (this, Adapter, DeviceType, SurfaceFormat, Windowed, MultiSampleType, pQualityLevels)
    if (ARG(6)) G32(ARG(6)) = 1;
    RET_STD(7, ARG(5) <= 1 ? D3D_OK : D3DERR_NOTAVAILABLE);
}
void D3D_CheckDepthStencilMatch(Ctx* c) { RET_STD(6, D3D_OK); }
void D3D_CheckDeviceFormatConversion(Ctx* c) { RET_STD(5, D3D_OK); }
void D3D_GetDeviceCaps(Ctx* c) {
    fill_caps(ARG(3));
    RET_STD(4, D3D_OK);
}
void D3D_GetAdapterMonitor(Ctx* c) { RET_STD(2, 0x10001); }
void D3D_CreateDevice(Ctx* c);

uint32_t vt_d3d9() {
    static uint32_t vt = com::make_vtable("IDirect3D9", {
        {"QueryInterface", D3D_QueryInterface}, {"AddRef", D3D_AddRef}, {"Release", D3D_Release},
        {"RegisterSoftwareDevice", D3D_RegisterSoftwareDevice}, {"GetAdapterCount", D3D_GetAdapterCount},
        {"GetAdapterIdentifier", D3D_GetAdapterIdentifier}, {"GetAdapterModeCount", D3D_GetAdapterModeCount},
        {"EnumAdapterModes", D3D_EnumAdapterModes}, {"GetAdapterDisplayMode", D3D_GetAdapterDisplayMode},
        {"CheckDeviceType", D3D_CheckDeviceType}, {"CheckDeviceFormat", D3D_CheckDeviceFormat},
        {"CheckDeviceMultiSampleType", D3D_CheckDeviceMultiSampleType},
        {"CheckDepthStencilMatch", D3D_CheckDepthStencilMatch},
        {"CheckDeviceFormatConversion", D3D_CheckDeviceFormatConversion}, {"GetDeviceCaps", D3D_GetDeviceCaps},
        {"GetAdapterMonitor", D3D_GetAdapterMonitor}, {"CreateDevice", D3D_CreateDevice}});
    return vt;
}

// ---- frame / encoder management ----------------------------------------------------------------
void ring_reset(Device* d) {
    UploadRing& r = d->ring;
    uint64_t done = d->completed.load();
    for (auto it = r.retired.begin(); it != r.retired.end();) {
        if (it->first <= done) {
            r.buffers.push_back(it->second);
            it = r.retired.erase(it);
        } else {
            ++it;
        }
    }
}

void retire_ring(Device* d) {
    if (d->ring.cur) d->ring.retired.push_back({d->frame, d->ring.cur});
    d->ring.cur = nil;
}

void set_default_state(Device* d) {
    State& s = d->st;
    memset(s.rs, 0, sizeof s.rs);
    s.rs[7] = 1;      // ZENABLE
    s.rs[8] = 3;      // FILLMODE solid
    s.rs[14] = 1;     // ZWRITEENABLE
    s.rs[19] = 2;     // SRCBLEND one
    s.rs[20] = 1;     // DESTBLEND zero
    s.rs[22] = 3;     // CULLMODE ccw
    s.rs[23] = 4;     // ZFUNC lessequal
    s.rs[25] = 8;     // ALPHAFUNC always
    s.rs[53] = s.rs[54] = s.rs[55] = 1;  // stencil ops keep
    s.rs[56] = 8;     // STENCILFUNC always
    s.rs[58] = s.rs[59] = 0xFFFFFFFF;
    s.rs[168] = s.rs[190] = s.rs[191] = s.rs[192] = 0xF;  // COLORWRITEENABLE
    s.rs[171] = 1;    // BLENDOP add
    s.rs[186] = s.rs[187] = s.rs[188] = 1;
    s.rs[189] = 8;
    s.rs[193] = 0xFFFFFFFF;  // BLENDFACTOR
    s.rs[207] = 2;
    s.rs[208] = 1;
    s.rs[209] = 1;
    memset(s.tss, 0, sizeof s.tss);
    for (int i = 0; i < 8; i++) {
        s.tss[i][1] = i == 0 ? 4 : 1;  // COLOROP: MODULATE / DISABLE
        s.tss[i][2] = 2;               // COLORARG1 TEXTURE
        s.tss[i][3] = 1;               // COLORARG2 CURRENT
        s.tss[i][4] = i == 0 ? 2 : 1;  // ALPHAOP: SELECTARG1 / DISABLE
        s.tss[i][5] = 2;
        s.tss[i][6] = 1;
        s.tss[i][11] = (uint32_t)i;    // TEXCOORDINDEX
    }
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    memcpy(s.world, ident, 64);
    memcpy(s.view, ident, 64);
    memcpy(s.proj, ident, 64);
    s.rs[60] = 0xFFFFFFFF;  // TEXTUREFACTOR
    for (int i = 0; i < 20; i++) {
        s.ss[i][1] = s.ss[i][2] = s.ss[i][3] = 1;  // wrap
        s.ss[i][5] = s.ss[i][6] = 1;               // point
        s.ss[i][7] = 0;                            // mip none
        s.ss[i][10] = 1;
    }
    for (auto& t : s.tex) t = nullptr;
    for (auto& st : s.streams) st = State::Stream{};
    s.indices = nullptr;
    s.decl = nullptr;
    s.vs = s.ps = nullptr;
    memset(s.vsf, 0, sizeof s.vsf);
    memset(s.psf, 0, sizeof s.psf);
    memset(s.vsi, 0, sizeof s.vsi);
    memset(s.psi, 0, sizeof s.psi);
    memset(s.vsb, 0, sizeof s.vsb);
    memset(s.psb, 0, sizeof s.psb);
}

uint32_t rt_width(Device* d) {
    if (d->st.rt[0]) return d->st.rt[0]->w;
    if (d->st.ds) return d->st.ds->w;
    return d->backbuffer->w;
}
uint32_t rt_height(Device* d) {
    if (d->st.rt[0]) return d->st.rt[0]->h;
    if (d->st.ds) return d->st.ds->h;
    return d->backbuffer->h;
}

id<MTLTexture> rt_texture(Device* d, Surface* s) {
    if (!s || !s->tex) return nil;
    bool srgb = d->st.rs[194] != 0;  // SRGBWRITEENABLE
    if (srgb && s->container) return sampling_view(s->container, true);
    if (srgb) {
        MTLPixelFormat f = srgb_variant(s->tex.pixelFormat);
        if (f != s->tex.pixelFormat) {
            static std::unordered_map<void*, id<MTLTexture>> views;
            auto it = views.find((__bridge void*)s->tex);
            if (it != views.end()) return it->second;
            id<MTLTexture> v = [s->tex newTextureViewWithPixelFormat:f];
            views[(__bridge void*)s->tex] = v;
            return v;
        }
    }
    return s->tex;
}

void begin_pass(Device* d) {
    if (d->enc && !d->rt_dirty) return;
    end_encoder(d);
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    bool any = false;
    for (int i = 0; i < 4; i++) {
        Surface* s = d->st.rt[i];
        id<MTLTexture> t = rt_texture(d, s);
        if (!t) continue;
        rp.colorAttachments[i].texture = t;
        rp.colorAttachments[i].level = s->container ? s->level : 0;
        rp.colorAttachments[i].slice = s->container && s->container->kind == Kind::CubeTexture ? s->face : 0;
        rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        if (d->clear_color && i == 0) {
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(d->clear_rgba[0], d->clear_rgba[1], d->clear_rgba[2],
                                                                  d->clear_rgba[3]);
        } else {
            rp.colorAttachments[i].loadAction = MTLLoadActionLoad;
        }
        any = true;
    }
    if (Surface* ds = d->st.ds) {
        if (ds->tex) {
            const FormatInfo* fi = format_info(ds->fmt);
            rp.depthAttachment.texture = ds->tex;
            rp.depthAttachment.level = ds->container ? ds->level : 0;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.loadAction = d->clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.depthAttachment.clearDepth = d->clear_z;
            if (fi && fi->stencil) {
                rp.stencilAttachment.texture = ds->tex;
                rp.stencilAttachment.level = rp.depthAttachment.level;
                rp.stencilAttachment.storeAction = MTLStoreActionStore;
                rp.stencilAttachment.loadAction = d->clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
                rp.stencilAttachment.clearStencil = d->clear_s;
            }
            any = true;
        }
    }
    if (!any) {
        // NULL render target and no depth: give Metal something to render into.
        rp.renderTargetWidth = rt_width(d);
        rp.renderTargetHeight = rt_height(d);
        rp.defaultRasterSampleCount = 1;
    }
    d->clear_color = d->clear_depth = d->clear_stencil = false;
    d->pass_rt = rp.colorAttachments[0].texture;
    d->pass_draws = 0;
    d->enc = [command_buffer(d) renderCommandEncoderWithDescriptor:rp];
    d->rt_dirty = false;
    d->bound_pipe = nil;
    d->bound_dss = nil;
}

bool pending_clear(Device* d) { return d->clear_color || d->clear_depth || d->clear_stencil; }

void flush_clears(Device* d) {
    if (pending_clear(d)) {
        d->rt_dirty = true;
        begin_pass(d);
        end_encoder(d);
    }
}

void mark_rt_dirty(Device* d) {
    flush_clears(d);
    d->rt_dirty = true;
}

}  // namespace

Device* device() { return g_device; }

id<MTLCommandBuffer> command_buffer(Device* d) {
    if (!d->cmd) d->cmd = [d->queue commandBuffer];
    return d->cmd;
}

void dump_pass(Device* d);

void end_encoder(Device* d) {
    if (d->enc) {
        [d->enc endEncoding];
        d->enc = nil;
        d->rt_dirty = true;
        if (g_dump_frame && d->frame == (uint64_t)g_dump_frame) dump_pass(d);
    }
}

// Convert the pass's colour target to BGRA8 with a quad (handles float/sRGB formats alike).
void dump_pass(Device* d) {
    id<MTLTexture> src = d->pass_rt;
    d->pass_index++;
    if (!src) {
        d->dumped.push_back({nil, "pass " + std::to_string(d->pass_index) + ": depth-only, " +
                                      std::to_string(d->pass_draws) + " draws"});
        return;
    }
    static id<MTLRenderPipelineState> pipe = nil;
    static id<MTLSamplerState> smp = nil;
    if (!pipe) {
        NSString* src2 = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 pos [[position]]; float2 uv; };\n"
            "vertex V dvs(uint vid [[vertex_id]]) { float2 p = float2((vid << 1) & 2, vid & 2); V o;\n"
            "  o.pos = float4(p * 2.0 - 1.0, 0, 1); o.pos.y = -o.pos.y; o.uv = p; return o; }\n"
            "fragment float4 dfs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
            "  return float4(t.sample(s, in.uv).rgb, 1.0); }\n";
        id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src2 options:nil error:nil];
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"dvs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"dfs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pipe = [d->mtl newRenderPipelineStateWithDescriptor:pd error:nil];
        smp = [d->mtl newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    }
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:src.width height:src.height
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> dst = [d->mtl newTextureWithDescriptor:td];
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [command_buffer(d) renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:pipe];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentSamplerState:smp atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    char desc[160];
    snprintf(desc, sizeof desc, "pass %u: rt %lux%lu fmt %lu, %u draws", d->pass_index, (unsigned long)src.width,
             (unsigned long)src.height, (unsigned long)src.pixelFormat, d->pass_draws);
    d->dumped.push_back({dst, desc});
}

void save_dumps(Device* d) {
    std::string dir = std::string(getenv("HOME")) + "/Library/Application Support/DeadpoolRecomp/framedump";
    mkdir(dir.c_str(), 0755);
    int i = 0;
    for (auto& p : d->dumped) {
        i++;
        LOG("framedump %03d %s", i, p.desc.c_str());
        if (!p.copy) continue;
        uint32_t w = (uint32_t)p.copy.width, h = (uint32_t)p.copy.height;
        std::vector<uint8_t> px((size_t)w * h * 4);
        [p.copy getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
        char path[600];
        snprintf(path, sizeof path, "%s/pass_%03d.png", dir.c_str(), i);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                                 kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
        CGImageRef img = CGBitmapContextCreateImage(ctx);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)path, (CFIndex)strlen(path), false);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, nullptr);
        CGImageDestinationAddImage(dst, img, nullptr);
        CGImageDestinationFinalize(dst);
        CFRelease(dst);
        CFRelease(url);
        CGImageRelease(img);
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
    }
    d->dumped.clear();
}

void flush(Device* d, bool wait) {
    end_encoder(d);
    if (d->cmd) {
        id<MTLCommandBuffer> cb = d->cmd;
        d->cmd = nil;
        [cb commit];
        if (wait) [cb waitUntilCompleted];
    }
}

id<MTLBuffer> upload(Device* d, const void* data, uint32_t size, uint32_t* off, uint32_t align) {
    UploadRing& r = d->ring;
    uint32_t aligned = (r.offset + align - 1) & ~(align - 1);
    if (!r.cur || aligned + size > r.size) {
        retire_ring(d);
        ring_reset(d);
        uint32_t want = std::max<uint32_t>(8u << 20, size + align);
        id<MTLBuffer> b = nil;
        for (size_t i = 0; i < r.buffers.size(); i++) {
            if (r.buffers[i].length >= want) {
                b = r.buffers[i];
                r.buffers.erase(r.buffers.begin() + (long)i);
                break;
            }
        }
        if (!b) b = [d->mtl newBufferWithLength:want options:MTLResourceStorageModeShared];
        r.cur = b;
        r.size = (uint32_t)b.length;
        aligned = 0;
    }
    memcpy((uint8_t*)r.cur.contents + aligned, data, size);
    *off = aligned;
    r.offset = aligned + size;
    return r.cur;
}

size_t PipelineKeyHash::operator()(const PipelineKey& k) const { return (size_t)fnv(&k, sizeof k); }

// Compile-time accounting for the periodic frame log (render thread only).
struct CompileStats {
    uint32_t libs = 0, pipes = 0, skipped = 0;
    double lib_ms = 0, pipe_ms = 0, worst_frame_ms = 0;
} g_cstats;
double now_ms_d() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

namespace {

// ---- shaders ------------------------------------------------------------------------------
// The function for this shader variant. With async shaders, a variant still compiling yields nil
// and *pending = true (the caller skips the draw); a failed compile yields nil, *pending = false.
id<MTLFunction> shader_function(Device* d, Shader* s, const sm3::Variant& v, const std::string& key, bool* pending) {
    auto it = s->functions.find(key);
    if (it != s->functions.end()) return it->second;
    auto ps = s->pending_src.find(key);
    if (ps == s->pending_src.end()) {
        std::string src = sm3::to_msl(s->code.data(), s->code.size(), s->info, v);
        if (const char* dump = getenv("DPR_DUMP_SHADER")) {  // comma-separated shader ids
            std::string list = std::string(",") + dump + ",";
            if (list.find("," + std::to_string(s->sid) + ",") != std::string::npos)
                LOG("---- shader %u MSL (%s) ----\n%s", s->sid, key.c_str(), ps->second.c_str());
        }
        ps = s->pending_src.emplace(key, std::move(src)).first;
    }
    std::string err;
    id<MTLLibrary> lib;
    double t0 = now_ms_d();
    if (g_async_shaders) {
        bool ready = false;
        lib = shader_cache::library_async(ps->second, true, &ready, &err);
        if (!ready) {
            *pending = true;
            return nil;
        }
    } else {
        lib = shader_cache::library(ps->second, true, &err);
        g_cstats.libs++;
        g_cstats.lib_ms += now_ms_d() - t0;
    }
    id<MTLFunction> fn = nil;
    if (!lib) {
        LOG("d3d9: shader %u (%s) failed to compile: %s", s->sid, s->info.pixel ? "ps" : "vs", err.c_str());
        static int dumped = 0;
        if (dumped++ < 5) LOG("---- MSL ----\n%s", ps->second.c_str());
    } else {
        fn = [lib newFunctionWithName:s->info.pixel ? @"ps_main" : @"vs_main"];
    }
    s->pending_src.erase(ps);
    s->functions[key] = fn;
    return fn;
}

MTLVertexFormat vertex_format(uint8_t t) {
    switch (t) {
        case 0: return MTLVertexFormatFloat;
        case 1: return MTLVertexFormatFloat2;
        case 2: return MTLVertexFormatFloat3;
        case 3: return MTLVertexFormatFloat4;
        case 4: return MTLVertexFormatUChar4Normalized_BGRA;
        case 5: return MTLVertexFormatUChar4;
        case 6: return MTLVertexFormatShort2;
        case 7: return MTLVertexFormatShort4;
        case 8: return MTLVertexFormatUChar4Normalized;
        case 9: return MTLVertexFormatShort2Normalized;
        case 10: return MTLVertexFormatShort4Normalized;
        case 11: return MTLVertexFormatUShort2Normalized;
        case 12: return MTLVertexFormatUShort4Normalized;
        case 13: return MTLVertexFormatUInt1010102Normalized;
        case 14: return MTLVertexFormatInt1010102Normalized;
        case 15: return MTLVertexFormatHalf2;
        case 16: return MTLVertexFormatHalf4;
        default: return MTLVertexFormatInvalid;
    }
}

// Point the FVF-derived attributes at the declaration's actual offsets and formats.
void ff_apply_decl(MTLVertexDescriptor* vd, const std::vector<VertexElement>& elems) {
    for (auto& e : elems) {
        int a = -1;
        if (e.usage == 0 || e.usage == 9) a = e.usage_index == 0 ? 0 : -1;
        else if (e.usage == 3 && e.usage_index == 0) a = 1;
        else if (e.usage == 10 && e.usage_index < 2) a = 2 + e.usage_index;
        else if (e.usage == 5 && e.usage_index < 8) a = 4 + e.usage_index;
        if (a < 0 || vd.attributes[a].format == MTLVertexFormatInvalid) continue;
        MTLVertexFormat f = vertex_format(e.type);
        if (f == MTLVertexFormatInvalid) continue;
        vd.attributes[a].format = f;
        vd.attributes[a].offset = e.offset;
    }
}

MTLBlendFactor blend_factor(uint32_t b, bool alpha) {
    switch (b) {
        case 1: return MTLBlendFactorZero;
        case 2: return MTLBlendFactorOne;
        case 3: return alpha ? MTLBlendFactorSourceAlpha : MTLBlendFactorSourceColor;
        case 4: return alpha ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorOneMinusSourceColor;
        case 5: return MTLBlendFactorSourceAlpha;
        case 6: return MTLBlendFactorOneMinusSourceAlpha;
        case 7: return MTLBlendFactorDestinationAlpha;
        case 8: return MTLBlendFactorOneMinusDestinationAlpha;
        case 9: return alpha ? MTLBlendFactorDestinationAlpha : MTLBlendFactorDestinationColor;
        case 10: return alpha ? MTLBlendFactorOneMinusDestinationAlpha : MTLBlendFactorOneMinusDestinationColor;
        case 11: return MTLBlendFactorSourceAlphaSaturated;
        case 12: return MTLBlendFactorSourceAlpha;
        case 13: return MTLBlendFactorOneMinusSourceAlpha;
        case 14: return alpha ? MTLBlendFactorBlendAlpha : MTLBlendFactorBlendColor;
        case 15: return alpha ? MTLBlendFactorOneMinusBlendAlpha : MTLBlendFactorOneMinusBlendColor;
        default: return MTLBlendFactorOne;
    }
}

MTLBlendOperation blend_op(uint32_t o) {
    switch (o) {
        case 2: return MTLBlendOperationSubtract;
        case 3: return MTLBlendOperationReverseSubtract;
        case 4: return MTLBlendOperationMin;
        case 5: return MTLBlendOperationMax;
        default: return MTLBlendOperationAdd;
    }
}

MTLColorWriteMask write_mask(uint32_t m) {
    MTLColorWriteMask r = MTLColorWriteMaskNone;
    if (m & 1) r |= MTLColorWriteMaskRed;
    if (m & 2) r |= MTLColorWriteMaskGreen;
    if (m & 4) r |= MTLColorWriteMaskBlue;
    if (m & 8) r |= MTLColorWriteMaskAlpha;
    return r;
}

struct DrawSetup {
    sm3::Variant vsv, psv;
    std::string vs_key, ps_key;
};

// Find which D3D sampling mode each bound texture needs (hardware shadow compare vs raw depth).
void sampler_modes(Device* d, Shader* sh, int base, uint32_t* shadow, uint32_t* depthraw) {
    *shadow = *depthraw = 0;
    if (!sh) return;
    for (int i = 0; i < 16; i++) {
        if (!(sh->info.samplers_used & (1u << i))) continue;
        Texture* t = d->st.tex[base + i];
        if (!t || !t->depth) continue;
        if (t->fmt == FMT_INTZ) *depthraw |= 1u << i;
        else *shadow |= 1u << i;
    }
}

uint32_t ff_textures_bound(Device* d) {
    uint32_t m = 0;
    for (int i = 0; i < 8; i++)
        if (d->st.tex[i] && d->st.tex[i]->tex) m |= 1u << i;
    return m;
}

// Fixed-function shaders: like shader_function (nil + *pending while compiling in the background).
id<MTLFunction> compile_msl(Device* d, const std::string& src, NSString* name, bool* pending) {
    std::string err;
    id<MTLLibrary> lib;
    if (g_async_shaders) {
        bool ready = false;
        lib = shader_cache::library_async(src, false, &ready, &err);
        if (!ready) {
            *pending = true;
            return nil;
        }
    } else {
        double t0 = now_ms_d();
        lib = shader_cache::library(src, false, &err);
        g_cstats.libs++;
        g_cstats.lib_ms += now_ms_d() - t0;
    }
    if (!lib) {
        LOG("d3d9: fixed-function shader failed: %s\n%s", err.c_str(), src.c_str());
        return nil;
    }
    return [lib newFunctionWithName:name];
}

// The FVF driving fixed-function vertex processing: SetFVF's, else the declaration's equivalent.
uint32_t ff_fvf(const State& s) { return s.fvf ? s.fvf : s.decl ? s.decl->ff_fvf : 0; }

id<MTLRenderPipelineState> get_pipeline(Device* d, MTLPrimitiveTopologyClass topo) {
    State& s = d->st;
    PipelineKey k;
    memset(&k, 0, sizeof k);
    std::string ffkey;
    uint32_t ffbound = 0;
    if (!s.ps) {
        ffbound = ff_textures_bound(d);
        ffkey = ff_pixel_key(s, ffbound);
    }
    k.vs = s.vs ? s.vs->sid : 0x80000000u;
    k.ps = s.ps ? s.ps->sid : (0x40000000u | (uint32_t)(fnv(ffkey.data(), ffkey.size()) & 0x3FFFFFFF));
    uint32_t fvf = s.vs ? 0 : ff_fvf(s);
    k.decl = s.vs ? (s.decl ? s.decl->hash : 0)
                  : s.fvf ? (0xFF00000000000000ull | s.fvf) : (0xFE00000000000000ull ^ (s.decl->hash >> 8));
    for (int i = 0; i < 16; i++) {
        k.strides[i] = s.streams[i].buf ? s.streams[i].stride : 0;
        if ((s.streams[i].freq >> 30) == 2) k.instanced |= 1u << i;
    }
    for (int i = 0; i < 4; i++) {
        id<MTLTexture> t = rt_texture(d, s.rt[i]);
        k.rt_fmt[i] = t ? (uint32_t)t.pixelFormat : 0;
    }
    k.ds_fmt = s.ds && s.ds->tex ? (uint32_t)s.ds->tex.pixelFormat : 0;
    bool blend = s.rs[27] != 0;
    uint32_t sep = s.rs[206];
    uint32_t b = blend ? (1u | (s.rs[19] << 1) | (s.rs[20] << 5) | (s.rs[171] << 9) |
                          (sep ? (1u << 12) | (s.rs[207] << 13) | (s.rs[208] << 17) | (s.rs[209] << 21) : 0))
                       : 0;
    for (int i = 0; i < 4; i++) k.blend[i] = b;
    k.write_mask = (s.rs[168] & 0xF) | ((s.rs[190] & 0xF) << 4) | ((s.rs[191] & 0xF) << 8) | ((s.rs[192] & 0xF) << 12);
    k.alpha_func = s.rs[15] ? s.rs[25] : 8;
    sampler_modes(d, s.ps, 0, &k.shadow, &k.depthraw);
    uint32_t vd;
    sampler_modes(d, s.vs, 16, &k.vshadow, &vd);
    k.vshadow |= vd << 16;
    k.write_mask |= (uint32_t)topo << 24;
    if (d->have_ready.load(std::memory_order_acquire)) {  // pipelines finished in the background
        std::lock_guard<std::mutex> l(d->ready_lock);
        for (auto& [rk, rp] : d->pipelines_ready) {
            d->pipelines[rk] = rp;
            d->pipelines_pending.erase(rk);
        }
        d->pipelines_ready.clear();
        d->have_ready = false;
    }
    auto it = d->pipelines.find(k);
    if (it != d->pipelines.end()) return it->second;
    if (d->pipelines_pending.count(k)) {
        g_cstats.skipped++;
        return nil;
    }
    bool pending = false;

    // ---- vertex function
    id<MTLFunction> vf;
    if (s.vs) {
        sm3::Variant vsv;
        std::vector<sm3::IoReg> ps_inputs;
        if (s.ps) {
            for (auto& in : s.ps->info.inputs) {
                if (in.usage == sm3::POSITION && s.ps->info.major >= 3) continue;
                bool have = false;
                for (auto& out : s.vs->info.outputs) have |= out.usage == in.usage && out.index == in.index;
                if (!have) vsv.extra_vs_outputs.push_back((uint16_t)((in.usage << 8) | in.index));
            }
        } else {
            for (uint16_t sem : ff_pixel_inputs()) {
                bool have = false;
                for (auto& out : s.vs->info.outputs) have |= out.usage == (sem >> 8) && out.index == (sem & 0xFF);
                if (!have) vsv.extra_vs_outputs.push_back(sem);
            }
        }
        vsv.shadow_samplers = (uint16_t)(k.vshadow & 0xFFFF);
        vsv.depth_samplers = (uint16_t)(k.vshadow >> 16);
        std::string vkey = "e";
        for (auto e : vsv.extra_vs_outputs) vkey += std::to_string(e) + ",";
        vkey += "s" + std::to_string(k.vshadow);
        vf = shader_function(d, s.vs, vsv, vkey, &pending);
    } else {
        static std::unordered_map<uint32_t, id<MTLFunction>> ffv;
        auto f = ffv.find(fvf);
        if (f != ffv.end()) vf = f->second;
        else {
            bool p2 = false;
            vf = compile_msl(d, ff_vertex_msl(fvf), @"vs_main", &p2);
            if (p2) pending = true;
            else ffv.emplace(fvf, vf);
        }
    }
    // ---- fragment function
    id<MTLFunction> pf;
    if (s.ps) {
        sm3::Variant psv;
        psv.alpha_func = (uint8_t)k.alpha_func;
        psv.shadow_samplers = (uint16_t)k.shadow;
        psv.depth_samplers = (uint16_t)k.depthraw;
        std::string pkey = "a" + std::to_string(psv.alpha_func) + "s" + std::to_string(k.shadow) + "d" +
                           std::to_string(k.depthraw);
        pf = shader_function(d, s.ps, psv, pkey, &pending);
    } else {
        static std::unordered_map<std::string, id<MTLFunction>> ffp;
        auto f = ffp.find(ffkey);
        if (f != ffp.end()) pf = f->second;
        else {
            bool p2 = false;
            pf = compile_msl(d, ff_pixel_msl(s, ffbound), @"ps_main", &p2);
            if (p2) pending = true;
            else ffp.emplace(ffkey, pf);
        }
    }
    if (pending) {  // a shader is still compiling in the background: skip this draw for now
        g_cstats.skipped++;
        return nil;
    }
    if (!vf || !pf) {
        d->pipelines[k] = nil;
        return nil;
    }

    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vf;
    pd.fragmentFunction = pf;
    pd.inputPrimitiveTopology = topo;
    MTLVertexDescriptor* vd2 = [MTLVertexDescriptor vertexDescriptor];
    if (!s.vs) {
        ff_vertex_descriptor(vd2, fvf, k.strides[0]);
        if (!s.fvf) ff_apply_decl(vd2, s.decl->elems);
    } else {
        bool need_default = false;
        for (auto& in : s.vs->info.inputs) {
            const VertexElement* el = nullptr;
            if (s.decl)
                for (auto& e : s.decl->elems)
                    if (e.usage == in.usage && e.usage_index == in.index) {
                        el = &e;
                        break;
                    }
            MTLVertexAttributeDescriptor* a = vd2.attributes[in.reg];
            if (el && vertex_format(el->type) != MTLVertexFormatInvalid && s.streams[el->stream].buf) {
                a.format = vertex_format(el->type);
                a.offset = el->offset;
                a.bufferIndex = el->stream;
            } else {
                a.format = MTLVertexFormatFloat4;
                a.offset = in.usage == sm3::COLOR ? 16 : 0;
                a.bufferIndex = 18;
                need_default = true;
            }
        }
        for (int i = 0; i < 16; i++) {
            if (!k.strides[i]) continue;
            bool used = false;
            for (uint32_t a = 0; a < 31; a++)
                used |= vd2.attributes[a].format != MTLVertexFormatInvalid && vd2.attributes[a].bufferIndex == (NSUInteger)i;
            if (!used) continue;
            MTLVertexBufferLayoutDescriptor* l = vd2.layouts[i];
            l.stride = k.strides[i];
            if (k.instanced & (1u << i)) {
                l.stepFunction = MTLVertexStepFunctionPerInstance;
                l.stepRate = std::max(1u, s.streams[i].freq & 0x3FFFFFFF);
            }
        }
        for (uint32_t a = 0; a < 31; a++) {
            if (vd2.attributes[a].format == MTLVertexFormatInvalid) continue;
            NSUInteger bi = vd2.attributes[a].bufferIndex;
            if (bi < 16 && !k.strides[bi]) {
                vd2.layouts[bi].stride = 64;
                vd2.layouts[bi].stepFunction = MTLVertexStepFunctionConstant;
                vd2.layouts[bi].stepRate = 0;
            }
        }
        if (need_default) {
            vd2.layouts[18].stride = 32;
            vd2.layouts[18].stepFunction = MTLVertexStepFunctionConstant;
            vd2.layouts[18].stepRate = 0;
        }
    }
    pd.vertexDescriptor = vd2;
    for (int i = 0; i < 4; i++) {
        if (!k.rt_fmt[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
        ca.pixelFormat = (MTLPixelFormat)k.rt_fmt[i];
        ca.writeMask = write_mask((k.write_mask >> (4 * i)) & 0xF);
        if (blend) {
            ca.blendingEnabled = YES;
            ca.sourceRGBBlendFactor = blend_factor(s.rs[19], false);
            ca.destinationRGBBlendFactor = blend_factor(s.rs[20], false);
            ca.rgbBlendOperation = blend_op(s.rs[171]);
            if (sep) {
                ca.sourceAlphaBlendFactor = blend_factor(s.rs[207], true);
                ca.destinationAlphaBlendFactor = blend_factor(s.rs[208], true);
                ca.alphaBlendOperation = blend_op(s.rs[209]);
            } else {
                ca.sourceAlphaBlendFactor = blend_factor(s.rs[19], true);
                ca.destinationAlphaBlendFactor = blend_factor(s.rs[20], true);
                ca.alphaBlendOperation = blend_op(s.rs[171]);
            }
        }
    }
    if (k.ds_fmt) {
        pd.depthAttachmentPixelFormat = (MTLPixelFormat)k.ds_fmt;
        if (k.ds_fmt == MTLPixelFormatDepth32Float_Stencil8) pd.stencilAttachmentPixelFormat = (MTLPixelFormat)k.ds_fmt;
    }
    if (!k.rt_fmt[0] && !k.rt_fmt[1] && !k.ds_fmt) pd.rasterSampleCount = 1;
    NSError* err = nil;
    double t0 = now_ms_d();
    // Try the pipeline archive from earlier runs first; only a miss pays for a GPU compile (and
    // gets added to the archive).
    id<MTLRenderPipelineState> p = nil;
    NSArray<id<MTLBinaryArchive>>* archives = shader_cache::archives();
    if (archives.count) {
        pd.binaryArchives = archives;
        p = [d->mtl newRenderPipelineStateWithDescriptor:pd options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                              reflection:nil error:nil];
    }
    uint32_t enabled = 0;  // attachments the fragment stage can write
    for (int i = 0; i < 4; i++)
        if (k.rt_fmt[i] && ((k.write_mask >> (4 * i)) & 0xF)) enabled |= 1u << i;
    bool live = s.ps ? ((s.ps->info.color_outputs & enabled) != 0 || s.ps->info.writes_depth) : (enabled & 1) != 0;
    if (!p && g_async_shaders) {  // build it in the background; draws using it are skipped meanwhile
        pd.binaryArchives = nil;
        d->pipelines_pending.insert(k);
        PipelineKey key = k;
        uint32_t vs_id = k.vs, ps_id = k.ps;
        [d->mtl newRenderPipelineStateWithDescriptor:pd
                                   completionHandler:^(id<MTLRenderPipelineState> np, NSError* e) {
                                       if (!np)
                                           LOG("d3d9: pipeline creation failed (vs %08x ps %08x): %s", vs_id, ps_id,
                                               e ? e.localizedDescription.UTF8String : "?");
                                       else
                                           shader_cache::pipeline_created(pd, live);
                                       std::lock_guard<std::mutex> l(d->ready_lock);
                                       d->pipelines_ready.push_back({key, np});
                                       d->have_ready.store(true, std::memory_order_release);
                                   }];
        g_cstats.pipes++;
        g_cstats.pipe_ms += now_ms_d() - t0;
        g_cstats.skipped++;
        return nil;
    }
    if (!p) {
        p = [d->mtl newRenderPipelineStateWithDescriptor:pd error:&err];
        if (p) {
            static int archived = 0;
            if (live && getenv("DPR_ARCHIVE_DEBUG"))
                LOG("pipeline-create #%d: vs %u (%s) ps %u (%s) outs %x depthw %d enabled %x rt %u/%u ds %u mask %x "
                    "alpha %u topo %u vsamplers %x psamplers %x",
                    archived, s.vs ? s.vs->sid : 0, s.vs ? "sm" : "ff", s.ps ? s.ps->sid : 0, s.ps ? "sm" : "ff",
                    s.ps ? s.ps->info.color_outputs : 1, s.ps ? (int)s.ps->info.writes_depth : 0, enabled, k.rt_fmt[0],
                    k.rt_fmt[1], k.ds_fmt, k.write_mask & 0xFFFF, k.alpha_func, (k.write_mask >> 24) & 0xFF,
                    s.vs ? s.vs->info.samplers_used : 0, s.ps ? s.ps->info.samplers_used : 0);
            if (live) archived++;
            shader_cache::pipeline_created(pd, live);
        }
    }
    g_cstats.pipes++;
    g_cstats.pipe_ms += now_ms_d() - t0;
    if (!p) LOG("d3d9: pipeline creation failed (vs %08x ps %08x): %s", k.vs, k.ps,
                err ? err.localizedDescription.UTF8String : "?");
    d->pipelines[k] = p;
    return p;
}

id<MTLDepthStencilState> get_dss(Device* d) {
    State& s = d->st;
    uint32_t ds_fmt = s.ds && s.ds->tex ? 1 : 0;
    uint64_t key = 0;
    if (ds_fmt) {
        uint32_t zen = s.rs[7] ? 1 : 0;
        key = zen | ((uint64_t)(s.rs[14] ? 1 : 0) << 1) | ((uint64_t)(s.rs[23] & 0xF) << 2);
        if (s.rs[52]) {
            key |= 1ull << 6;
            key |= (uint64_t)(s.rs[53] & 0xF) << 7 | (uint64_t)(s.rs[54] & 0xF) << 11 | (uint64_t)(s.rs[55] & 0xF) << 15 |
                   (uint64_t)(s.rs[56] & 0xF) << 19;
            key |= (uint64_t)(s.rs[58] & 0xFF) << 23 | (uint64_t)(s.rs[59] & 0xFF) << 31;
            if (s.rs[185]) {
                key |= 1ull << 39;
                key |= (uint64_t)(s.rs[186] & 0xF) << 40 | (uint64_t)(s.rs[187] & 0xF) << 44 |
                       (uint64_t)(s.rs[188] & 0xF) << 48 | (uint64_t)(s.rs[189] & 0xF) << 52;
            }
        }
    }
    auto it = d->dss_cache.find(key);
    if (it != d->dss_cache.end()) return it->second;
    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    if (ds_fmt && s.rs[7]) {
        dd.depthCompareFunction = (MTLCompareFunction)std::clamp<int>((int)s.rs[23] - 1, 0, 7);
        dd.depthWriteEnabled = s.rs[14] != 0;
    } else {
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = NO;
    }
    if (ds_fmt && s.rs[52]) {
        auto make = [&](uint32_t fail, uint32_t zfail, uint32_t pass, uint32_t func) {
            MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
            sd.stencilFailureOperation = (MTLStencilOperation)std::clamp<int>((int)fail - 1, 0, 7);
            sd.depthFailureOperation = (MTLStencilOperation)std::clamp<int>((int)zfail - 1, 0, 7);
            sd.depthStencilPassOperation = (MTLStencilOperation)std::clamp<int>((int)pass - 1, 0, 7);
            sd.stencilCompareFunction = (MTLCompareFunction)std::clamp<int>((int)func - 1, 0, 7);
            sd.readMask = s.rs[58] & 0xFF;
            sd.writeMask = s.rs[59] & 0xFF;
            return sd;
        };
        dd.frontFaceStencil = make(s.rs[53], s.rs[54], s.rs[55], s.rs[56]);
        dd.backFaceStencil = s.rs[185] ? make(s.rs[186], s.rs[187], s.rs[188], s.rs[189])
                                       : make(s.rs[53], s.rs[54], s.rs[55], s.rs[56]);
    }
    id<MTLDepthStencilState> st = [d->mtl newDepthStencilStateWithDescriptor:dd];
    d->dss_cache[key] = st;
    return st;
}

id<MTLSamplerState> get_sampler(Device* d, int slot, bool compare) {
    const uint32_t* ss = d->st.ss[slot];
    uint64_t key = (uint64_t)(ss[1] & 7) | ((uint64_t)(ss[2] & 7) << 3) | ((uint64_t)(ss[3] & 7) << 6) |
                   ((uint64_t)(ss[5] & 3) << 9) | ((uint64_t)(ss[6] & 3) << 11) | ((uint64_t)(ss[7] & 3) << 13) |
                   ((uint64_t)std::min<uint32_t>(ss[10], 16) << 15) | ((uint64_t)(ss[9] & 0xF) << 20) |
                   ((uint64_t)(compare ? 1 : 0) << 24) | ((uint64_t)(ss[4] == 0xFFFFFFFF ? 1 : ss[4] == 0xFF000000 ? 2 : 0) << 25);
    auto it = d->sampler_cache.find(key);
    if (it != d->sampler_cache.end()) return it->second;
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    auto addr = [](uint32_t a) {
        switch (a) {
            case 2: return MTLSamplerAddressModeMirrorRepeat;
            case 3: return MTLSamplerAddressModeClampToEdge;
            case 4: return MTLSamplerAddressModeClampToBorderColor;
            case 5: return MTLSamplerAddressModeMirrorClampToEdge;
            default: return MTLSamplerAddressModeRepeat;
        }
    };
    sd.sAddressMode = addr(ss[1]);
    sd.tAddressMode = addr(ss[2]);
    sd.rAddressMode = addr(ss[3]);
    sd.borderColor = ss[4] == 0xFFFFFFFF ? MTLSamplerBorderColorOpaqueWhite
                   : ss[4] == 0xFF000000 ? MTLSamplerBorderColorOpaqueBlack : MTLSamplerBorderColorTransparentBlack;
    sd.magFilter = ss[5] >= 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.minFilter = ss[6] >= 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = ss[7] == 0 ? MTLSamplerMipFilterNotMipmapped
                 : ss[7] == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    if (ss[6] == 3 || ss[5] == 3) sd.maxAnisotropy = std::clamp<uint32_t>(ss[10], 1, 16);
    sd.lodMinClamp = (float)ss[9];
    if (compare) sd.compareFunction = MTLCompareFunctionLessEqual;
    id<MTLSamplerState> st = [d->mtl newSamplerStateWithDescriptor:sd];
    d->sampler_cache[key] = st;
    return st;
}

id<MTLTexture> dummy_for(Device* d, sm3::TexType t, bool depth) {
    if (depth) return d->dummy_depth;
    return t == sm3::TexType::Cube ? d->dummy_cube : t == sm3::TexType::Volume ? d->dummy_3d : d->dummy_tex2d;
}

void bind_textures(Device* d, Shader* sh, bool vertex, uint32_t shadow, uint32_t depthraw) {
    if (!sh) return;
    int base = vertex ? 16 : 0;
    for (int i = 0; i < 16; i++) {
        if (!(sh->info.samplers_used & (1u << i))) continue;
        int slot = base + i;
        if (slot >= 20) continue;
        Texture* t = d->st.tex[slot];
        bool want_depth = ((shadow | depthraw) >> i) & 1;
        id<MTLTexture> tex;
        if (t && t->tex) tex = sampling_view(t, d->st.ss[slot][11] != 0);
        else tex = dummy_for(d, sh->info.sampler_type[i], want_depth);
        if (want_depth && t && !t->depth) tex = d->dummy_depth;
        if (!want_depth && t && t->depth) tex = dummy_for(d, sh->info.sampler_type[i], false);
        id<MTLSamplerState> smp = get_sampler(d, slot, (shadow >> i) & 1);
        if (vertex) {
            [d->enc setVertexTexture:tex atIndex:i];
            [d->enc setVertexSamplerState:smp atIndex:i];
        } else {
            [d->enc setFragmentTexture:tex atIndex:i];
            [d->enc setFragmentSamplerState:smp atIndex:i];
        }
    }
}

struct alignas(16) ConstBlock {
    float c[256][4];
    int32_t i[16][4];
    int32_t b[16];
};

MTLPrimitiveType prim_type(uint32_t t, MTLPrimitiveTopologyClass* topo) {
    switch (t) {
        case 1: *topo = MTLPrimitiveTopologyClassPoint; return MTLPrimitiveTypePoint;
        case 2: *topo = MTLPrimitiveTopologyClassLine; return MTLPrimitiveTypeLine;
        case 3: *topo = MTLPrimitiveTopologyClassLine; return MTLPrimitiveTypeLineStrip;
        case 5: *topo = MTLPrimitiveTopologyClassTriangle; return MTLPrimitiveTypeTriangleStrip;
        default: *topo = MTLPrimitiveTopologyClassTriangle; return MTLPrimitiveTypeTriangle;
    }
}

uint32_t vertex_count(uint32_t t, uint32_t prims) {
    switch (t) {
        case 1: return prims;
        case 2: return prims * 2;
        case 3: return prims + 1;
        case 4: return prims * 3;
        case 5: case 6: return prims + 2;
        default: return 0;
    }
}

// Common state setup for every draw. Returns false if the draw must be skipped.
bool setup_draw(Device* d, uint32_t d3d_prim) {
    State& s = d->st;
    if (!s.vs && !ff_fvf(s)) {
        static int warned = 0;
        if (warned++ < 5) LOG("d3d9: fixed-function draw without a usable FVF/declaration skipped");
        return false;
    }
    if ((s.vs && s.vs->failed) || (s.ps && s.ps->failed)) return false;
    begin_pass(d);
    MTLPrimitiveTopologyClass topo;
    prim_type(d3d_prim, &topo);
    id<MTLRenderPipelineState> p = get_pipeline(d, topo);
    if (!p) return false;
    if (p != d->bound_pipe) {
        [d->enc setRenderPipelineState:p];
        d->bound_pipe = p;
    }
    id<MTLDepthStencilState> dss = get_dss(d);
    if (dss != d->bound_dss) {
        [d->enc setDepthStencilState:dss];
        d->bound_dss = dss;
    }
    [d->enc setStencilReferenceValue:s.rs[57] & 0xFF];
    uint32_t bf = s.rs[193];
    [d->enc setBlendColorRed:((bf >> 16) & 0xFF) / 255.0f green:((bf >> 8) & 0xFF) / 255.0f
                        blue:(bf & 0xFF) / 255.0f alpha:(bf >> 24) / 255.0f];
    // Rasterizer
    switch (s.rs[22]) {
        case 1: [d->enc setCullMode:MTLCullModeNone]; break;
        case 2: [d->enc setFrontFacingWinding:MTLWindingCounterClockwise]; [d->enc setCullMode:MTLCullModeBack]; break;
        default: [d->enc setFrontFacingWinding:MTLWindingClockwise]; [d->enc setCullMode:MTLCullModeBack]; break;
    }
    [d->enc setTriangleFillMode:s.rs[8] == 2 ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
    float bias = F(s.rs[195]), slope = F(s.rs[175]);
    [d->enc setDepthBias:bias * 8388608.0f slopeScale:slope clamp:0.0f];
    uint32_t tw = rt_width(d), th = rt_height(d);
    Viewport vp = s.vp;
    if (vp.w == 0 || vp.h == 0) vp = {0, 0, tw, th, 0.0f, 1.0f};
    [d->enc setViewport:(MTLViewport){(double)vp.x, (double)vp.y, (double)vp.w, (double)vp.h, (double)vp.minz,
                                      (double)vp.maxz}];
    MTLScissorRect sc = {0, 0, tw, th};
    if (s.rs[174]) {
        int32_t x0 = std::clamp<int32_t>(s.scissor[0], 0, (int32_t)tw), y0 = std::clamp<int32_t>(s.scissor[1], 0, (int32_t)th);
        int32_t x1 = std::clamp<int32_t>(s.scissor[2], x0, (int32_t)tw), y1 = std::clamp<int32_t>(s.scissor[3], y0, (int32_t)th);
        sc = {(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)};
        if (sc.width == 0 || sc.height == 0) return false;
    }
    [d->enc setScissorRect:sc];
    // Constants
    {
        ConstBlock cb;
        uint32_t off;
        id<MTLBuffer> b;
        if (s.vs) {
            int nv = std::min(256, s.vs->info.max_const + 1);
            if (s.vs->info.relative_consts) nv = 256;
            memcpy(cb.c, s.vsf, sizeof(float) * 4 * (size_t)nv);
            memcpy(cb.i, s.vsi, sizeof cb.i);
            memcpy(cb.b, s.vsb, sizeof cb.b);
            b = upload(d, &cb, sizeof cb, &off);
        } else {
            // Fixed function: world*view*projection (row-vector convention) + viewport scale.
            struct {
                float wvp[16];
                float vp[4];
                float px[4];
            } ff;
            float wv[16];
            auto mul = [](const float* a, const float* bm, float* o) {
                for (int r = 0; r < 4; r++)
                    for (int cc = 0; cc < 4; cc++) {
                        float acc = 0;
                        for (int k2 = 0; k2 < 4; k2++) acc += a[r * 4 + k2] * bm[k2 * 4 + cc];
                        o[r * 4 + cc] = acc;
                    }
            };
            mul(s.world, s.view, wv);
            mul(wv, s.proj, ff.wvp);
            ff.vp[0] = 2.0f / (float)vp.w;
            ff.vp[1] = 2.0f / (float)vp.h;
            ff.vp[2] = (float)vp.w;
            ff.vp[3] = (float)vp.h;
            ff.px[0] = -1.0f / (float)vp.w;
            ff.px[1] = 1.0f / (float)vp.h;
            ff.px[2] = ff.px[3] = 0;
            b = upload(d, &ff, sizeof ff, &off);
        }
        [d->enc setVertexBuffer:b offset:off atIndex:16];
        if (s.ps) {
            int np = std::min(224, s.ps->info.max_const + 1);
            if (s.ps->info.relative_consts) np = 224;
            memcpy(cb.c, s.psf, sizeof(float) * 4 * (size_t)np);
            memcpy(cb.i, s.psi, sizeof cb.i);
            memcpy(cb.b, s.psb, sizeof cb.b);
            b = upload(d, &cb, sizeof cb, &off);
        } else {
            uint32_t tf = s.rs[60];
            float ffp[8] = {((tf >> 16) & 0xFF) / 255.0f, ((tf >> 8) & 0xFF) / 255.0f, (tf & 0xFF) / 255.0f,
                            (tf >> 24) / 255.0f, (s.rs[24] & 0xFF) / 255.0f, 0, 0, 0};
            b = upload(d, ffp, sizeof ffp, &off);
        }
        [d->enc setFragmentBuffer:b offset:off atIndex:0];
        struct {
            float px[4];
            float aref[4];
        } aux = {{-1.0f / (float)vp.w, 1.0f / (float)vp.h, 0, 0}, {(s.rs[24] & 0xFF) / 255.0f, 0, 0, 0}};
        [d->enc setVertexBytes:&aux length:sizeof aux atIndex:17];
        [d->enc setFragmentBytes:&aux length:sizeof aux atIndex:1];
    }
    // Textures
    uint32_t sh, dr;
    if (s.ps) {
        sampler_modes(d, s.ps, 0, &sh, &dr);
        bind_textures(d, s.ps, false, sh, dr);
    } else {
        for (int i = 0; i < 8; i++) {
            if (s.tss[i][1] == 1 || s.tss[i][1] == 0) break;
            Texture* t = s.tex[i];
            [d->enc setFragmentTexture:(t && t->tex) ? sampling_view(t, s.ss[i][11] != 0) : d->dummy_tex2d atIndex:i];
            [d->enc setFragmentSamplerState:get_sampler(d, i, false) atIndex:i];
        }
    }
    sampler_modes(d, s.vs, 16, &sh, &dr);
    bind_textures(d, s.vs, true, sh, dr);
    // Vertex streams
    for (int i = 0; i < 16; i++) {
        Buffer* b = s.streams[i].buf;
        if (!b) continue;
        b->last_use = d->frame;
        [d->enc setVertexBuffer:b->mtl offset:s.streams[i].offset atIndex:i];
    }
    [d->enc setVertexBuffer:d->default_attribs offset:0 atIndex:18];
    d->draws_this_frame++;
    d->pass_draws++;
    return true;
}

uint32_t instance_count(Device* d) {
    uint32_t f = d->st.streams[0].freq;
    if ((f >> 30) == 1) return std::max(1u, f & 0x3FFFFFFF);
    return 1;
}

// Expand a triangle fan into a list (vertex indices relative to the first vertex).
std::vector<uint32_t> fan_indices(uint32_t prims) {
    std::vector<uint32_t> idx;
    idx.reserve(prims * 3);
    for (uint32_t i = 0; i < prims; i++) {
        idx.push_back(0);
        idx.push_back(i + 1);
        idx.push_back(i + 2);
    }
    return idx;
}

// ---- device methods -----------------------------------------------------------------------
#define DEV Device* d = g_device; std::lock_guard<std::recursive_mutex> _lk(d->lock)

void Dev_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    RET_STD(3, D3D_OK);
}
void Dev_AddRef(Ctx* c) { RET_STD(1, add_ref(ARG(0))); }
void Dev_Release(Ctx* c) { RET_STD(1, release(ARG(0))); }
void Dev_TestCooperativeLevel(Ctx* c) { RET_STD(1, D3D_OK); }
void Dev_GetAvailableTextureMem(Ctx* c) { RET_STD(1, 0x7FF00000u); }
void Dev_EvictManagedResources(Ctx* c) { RET_STD(1, D3D_OK); }
void Dev_GetDirect3D(Ctx* c) {
    G32(ARG(1)) = g_d3d9_guest;
    RET_STD(2, D3D_OK);
}
void Dev_GetDeviceCaps(Ctx* c) {
    fill_caps(ARG(1));
    RET_STD(2, D3D_OK);
}
void Dev_GetDisplayMode(Ctx* c) {
    DEV;
    uint32_t o = ARG(2);
    int dw, dh;
    win::desktop_size(&dw, &dh);
    bool windowed = d->pp[8] != 0;
    G32(o) = windowed ? (uint32_t)dw : d->pp[0];
    G32(o + 4) = windowed ? (uint32_t)dh : d->pp[1];
    G32(o + 8) = 60;
    G32(o + 12) = FMT_X8R8G8B8;
    RET_STD(3, D3D_OK);
}
void Dev_GetCreationParameters(Ctx* c) {
    DEV;
    uint32_t o = ARG(1);
    G32(o) = 0;
    G32(o + 4) = 1;
    G32(o + 8) = d->hwnd;
    G32(o + 12) = 0x40;
    RET_STD(2, D3D_OK);
}
void Dev_SetCursorProperties(Ctx* c) { RET_STD(4, D3D_OK); }
void Dev_SetCursorPosition(Ctx* c) { RET_STD(4, 0); }
void Dev_ShowCursor(Ctx* c) { RET_STD(2, 0); }
void Dev_CreateAdditionalSwapChain(Ctx* c) { RET_STD(3, D3DERR_INVALIDCALL); }
void Dev_GetSwapChain(Ctx* c) {
    G32(ARG(2)) = g_swapchain;
    RET_STD(3, ARG(1) == 0 ? D3D_OK : D3DERR_INVALIDCALL);
}
void Dev_GetNumberOfSwapChains(Ctx* c) { RET_STD(1, 1); }

void create_backbuffer(Device* d) {
    uint32_t w = d->pp[0], h = d->pp[1];
    if (!d->backbuffer) {
        d->backbuffer = make_surface(d, w, h, FMT_A8R8G8B8, 1, 0, true);
        d->backbuffer->is_backbuffer = true;
    } else {
        d->backbuffer->w = w;
        d->backbuffer->h = h;
        d->backbuffer->tex = nil;
        const FormatInfo* fi = format_info(FMT_A8R8G8B8);
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fi->mtl width:w height:h
                                                                                    mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        desc.storageMode = MTLStorageModePrivate;
        d->backbuffer->tex = [d->mtl newTextureWithDescriptor:desc];
    }
    if (d->pp[9]) {  // EnableAutoDepthStencil
        uint32_t fmt = d->pp[10] ? d->pp[10] : FMT_D24S8;
        d->auto_ds = make_surface(d, w, h, fmt, 2, 0, true);
    }
    d->st.rt[0] = d->backbuffer;
    for (int i = 1; i < 4; i++) d->st.rt[i] = nullptr;
    d->st.ds = d->auto_ds;
    d->st.vp = {0, 0, w, h, 0.0f, 1.0f};
    d->rt_dirty = true;
}

void apply_present_params(Device* d, uint32_t pp) {
    for (int i = 0; i < 14; i++) d->pp[i] = G32(pp + 4 * i);
    win::Window* w = win::window(d->pp[7] ? d->pp[7] : d->hwnd);
    if (!w) w = win::main_window();
    if (w) {
        if (!d->pp[0]) d->pp[0] = (uint32_t)w->client_w;
        if (!d->pp[1]) d->pp[1] = (uint32_t)w->client_h;
        w->client_w = (int32_t)d->pp[0];
        w->client_h = (int32_t)d->pp[1];
        win::set_fullscreen(w, d->pp[8] == 0);
        if (!d->pp[8]) {
            w->visible = true;
            win::show_native(w, true);
        }
        d->layer = (__bridge CAMetalLayer*)w->metal_layer;
    }
    if (!d->pp[2] || d->pp[2] == FMT_UNKNOWN) d->pp[2] = FMT_X8R8G8B8;
    LOG("d3d9: present params %ux%u fmt %u windowed %u autods %u (%s) interval %x", d->pp[0], d->pp[1], d->pp[2],
        d->pp[8], d->pp[9], format_name(d->pp[10]), d->pp[13]);
}

void Dev_Reset(Ctx* c) {
    DEV;
    flush(d, true);
    apply_present_params(d, ARG(1));
    create_backbuffer(d);
    set_default_state(d);
    d->st.rt[0] = d->backbuffer;
    d->st.ds = d->auto_ds;
    d->st.vp = {0, 0, d->pp[0], d->pp[1], 0.0f, 1.0f};
    RET_STD(2, D3D_OK);
}

// Debug aid: read the backbuffer back and write it as a PNG.
void capture_texture(Device* d, id<MTLTexture> t, const char* suffix) {
    uint32_t w = (uint32_t)t.width, h = (uint32_t)t.height;
    id<MTLBuffer> buf = [d->mtl newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
              toBuffer:buf destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    std::string dir = std::string(getenv("HOME")) + "/Library/Application Support/DeadpoolRecomp/captures";
    mkdir(dir.c_str(), 0755);
    char path[512];
    snprintf(path, sizeof path, "%s/frame_%06llu%s.png", dir.c_str(), (unsigned long long)d->frame, suffix);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(buf.contents, w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, nullptr);
    CGImageDestinationAddImage(dst, img, nullptr);
    CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CFRelease(url);
    CGImageRelease(img);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    LOG("d3d9: captured %s", path);
}

void capture_backbuffer(Device* d) { capture_texture(d, d->backbuffer->tex, ""); }

// ---- MetalFX upscaling --------------------------------------------------------------------------
// The game renders at its own resolution (by default the display size in points); on a Retina
// screen the drawable has 2x the pixels. MetalFX's spatial scaler does that enlargement with an
// edge-aware filter instead of plain bilinear. `--upscale linear` turns it off.
id<MTLTexture> upscale(Device* d, id<MTLCommandBuffer> cb, id<MTLTexture> src, uint32_t ow, uint32_t oh) {
    if (g_upscale_mode != 1 || ow <= src.width || oh <= src.height) return src;
    if (!d->fx_scaler || d->fx_in_w != src.width || d->fx_in_h != src.height || d->fx_out_w != ow ||
        d->fx_out_h != oh || d->fx_fmt != src.pixelFormat) {
        d->fx_scaler = nil;
        d->fx_out = nil;
        if (![MTLFXSpatialScalerDescriptor supportsDevice:d->mtl]) {
            static bool warned = false;
            if (!warned) LOG("d3d9: MetalFX spatial upscaling not supported on this GPU; using bilinear");
            warned = true;
            return src;
        }
        MTLFXSpatialScalerDescriptor* sd = [MTLFXSpatialScalerDescriptor new];
        sd.inputWidth = src.width;
        sd.inputHeight = src.height;
        sd.outputWidth = ow;
        sd.outputHeight = oh;
        sd.colorTextureFormat = src.pixelFormat;
        sd.outputTextureFormat = src.pixelFormat;
        sd.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;  // gamma-encoded LDR
        d->fx_scaler = [sd newSpatialScalerWithDevice:d->mtl];
        if (!d->fx_scaler) return src;
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:ow
                                                                                     height:oh mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = d->fx_scaler.outputTextureUsage | MTLTextureUsageShaderRead;
        d->fx_out = [d->mtl newTextureWithDescriptor:td];
        d->fx_in_w = (uint32_t)src.width;
        d->fx_in_h = (uint32_t)src.height;
        d->fx_out_w = ow;
        d->fx_out_h = oh;
        d->fx_fmt = src.pixelFormat;
        LOG("d3d9: MetalFX spatial upscaling %ux%u -> %ux%u", d->fx_in_w, d->fx_in_h, ow, oh);
    }
    d->fx_scaler.colorTexture = src;
    d->fx_scaler.outputTexture = d->fx_out;
    d->fx_scaler.inputContentWidth = src.width;
    d->fx_scaler.inputContentHeight = src.height;
    [d->fx_scaler encodeToCommandBuffer:cb];
    return d->fx_out;
}

void present(Device* d) {
    uint64_t present_t0 = hitch_now_ns();
    win::script_tick(d->frame);
    trace_frame_tick(d->frame + 1);
    flush_clears(d);
    end_encoder(d);
    if (g_capture_every > 0 && d->frame % (uint64_t)g_capture_every == 0) {
        flush(d, true);
        capture_backbuffer(d);
    }
    if (g_dump_frame && d->frame == (uint64_t)g_dump_frame) {
        flush(d, true);
        save_dumps(d);
        capture_backbuffer(d);
    }
    // Headless test of the upscaler: pretend the screen is N times the backbuffer.
    if (g_headless && g_present_scale > 1 && g_capture_every > 0 && d->frame % (uint64_t)g_capture_every == 0) {
        id<MTLCommandBuffer> ucb = [d->queue commandBuffer];
        id<MTLTexture> up = upscale(d, ucb, d->backbuffer->tex, (uint32_t)(d->backbuffer->w * g_present_scale),
                                    (uint32_t)(d->backbuffer->h * g_present_scale));
        [ucb commit];
        [ucb waitUntilCompleted];
        if (up != d->backbuffer->tex) capture_texture(d, up, "_up");
    }
    win::Window* w = win::main_window();
    id<CAMetalDrawable> drawable = nil;
    if (d->layer && w && w->sdl && !g_headless) {
        int pw, ph;
        SDL_GetWindowSizeInPixels(w->sdl, &pw, &ph);
        if (pw > 0 && ph > 0 && ((int)d->layer.drawableSize.width != pw || (int)d->layer.drawableSize.height != ph))
            d->layer.drawableSize = CGSizeMake(pw, ph);
        drawable = [d->layer nextDrawable];
    }
    id<MTLCommandBuffer> cb = command_buffer(d);
    id<MTLTexture> shown = d->backbuffer->tex;
    if (drawable) {  // the scaler encodes its own passes, so it runs before the present pass
        double scale = std::min((double)drawable.texture.width / d->backbuffer->w,
                                (double)drawable.texture.height / d->backbuffer->h);
        shown = upscale(d, cb, shown, (uint32_t)std::round(d->backbuffer->w * scale),
                        (uint32_t)std::round(d->backbuffer->h * scale));
    }
    if (drawable) {
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = drawable.texture;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        double dw = drawable.texture.width, dh = drawable.texture.height;
        double sw = d->backbuffer->w, sh = d->backbuffer->h;
        double scale = std::min(dw / sw, dh / sh);
        double vw = std::round(sw * scale), vh = std::round(sh * scale);
        [e setViewport:(MTLViewport){std::floor((dw - vw) / 2), std::floor((dh - vh) / 2), vw, vh, 0, 1}];
        [e setRenderPipelineState:d->present_pipe];
        [e setFragmentTexture:shown atIndex:0];
        [e setFragmentSamplerState:d->present_sampler atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb presentDrawable:drawable];
    }
    uint64_t frame = d->frame;
    Device* dev = d;
    dispatch_semaphore_t sem = d->inflight;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        dev->completed.store(frame);
        dispatch_semaphore_signal(sem);
        if (g_hitch_ms) {
            double gpu_ms = (done.GPUEndTime - done.GPUStartTime) * 1000.0;
            if (gpu_ms >= 30) LOG("hitch: GPU took %.0f ms for the last command buffer of frame %llu", gpu_ms,
                                  (unsigned long long)frame);
        }
    }];
    d->cmd = nil;
    [cb commit];
    retire_ring(d);
    d->frame++;
    static uint64_t last_log = 0;
    static auto last_time = std::chrono::steady_clock::now();
    static double last_present = now_ms_d();
    double tnow = now_ms_d();
    g_cstats.worst_frame_ms = std::max(g_cstats.worst_frame_ms, tnow - last_present);
    last_present = tnow;
    if (d->frame % 3600 == 0) shader_cache::flush(false);  // persist newly compiled pipelines (~1 min)
    if (d->frame - last_log >= 300) {
        auto now = std::chrono::steady_clock::now();
        double secs = std::chrono::duration<double>(now - last_time).count();
        LOG("d3d9: frame %llu, %u draws, %zu pipelines, %.0f fps, worst frame %.0f ms; compiled %u libs %.0f ms, "
            "%u pipelines %.0f ms; %u draws skipped while compiling",
            (unsigned long long)d->frame, d->draws_this_frame, d->pipelines.size(),
            secs > 0 ? (double)(d->frame - last_log) / secs : 0.0, g_cstats.worst_frame_ms, g_cstats.libs,
            g_cstats.lib_ms, g_cstats.pipes, g_cstats.pipe_ms, g_cstats.skipped);
        g_cstats = CompileStats();
        last_log = d->frame;
        last_time = now;
    }
    d->last_frame_draws = d->draws_this_frame;
    d->draws_this_frame = 0;
    uint64_t wait_t0 = hitch_now_ns();
    dispatch_semaphore_wait(d->inflight, DISPATCH_TIME_FOREVER);
    if (g_hitch_ms) {
        // Where did this frame's time go (render thread)?
        static uint64_t last_end = 0;
        uint64_t end = hitch_now_ns();
        double frame_ms = last_end ? (double)(end - last_end) / 1e6 : 0;
        double com[HITCH_COM_CATEGORIES];
        hitch_take_com(com);  // D3D calls since the last present (this Present is still running)
        double wait_ms = (double)(end - wait_t0) / 1e6, present_ms = (double)(end - present_t0) / 1e6;
        double in_d3d = com[0] + com[1] + com[2] + com[3] + com[5];
        static bool registered = false;
        if (!registered) {
            hitchprof::register_thread(1);
            registered = true;
        }
        static double sum[8];
        static int nsum = 0;
        sum[0] += frame_ms; sum[1] += com[0]; sum[2] += com[2]; sum[3] += com[1] + com[3] + com[5];
        sum[4] += present_ms; sum[5] += frame_ms - in_d3d - present_ms; sum[6] += d->last_frame_draws;
        if (++nsum == 300) {
            LOG("hitch: avg frame %.1f ms: draws %.1f ms (%.0f draws, %.1f us each), lock/upload %.1f, other d3d %.1f, "
                "present %.1f, outside d3d %.1f",
                sum[0] / nsum, sum[1] / nsum, sum[6] / nsum, sum[6] > 0 ? sum[1] * 1000 / sum[6] : 0.0, sum[2] / nsum,
                sum[3] / nsum, sum[4] / nsum, sum[5] / nsum);
            memset(sum, 0, sizeof sum);
            nsum = 0;
        }
        if (frame_ms >= g_hitch_ms) {
            LOG("hitch: frame %llu took %.0f ms: draws %.0f, create %.0f, lock/upload %.0f, queries %.0f, other d3d %.0f, "
                "present %.0f (gpu wait %.0f), outside d3d %.0f",
                (unsigned long long)d->frame, frame_ms, com[0], com[1], com[2], com[3], com[5], present_ms, wait_ms,
                frame_ms - in_d3d - present_ms);
            if (d->frame > 600) hitchprof::report(last_end, end);  // skip boot
        }
        last_end = end;
    }
}

void Dev_Present(Ctx* c) {
    DEV;
    present(d);
    RET_STD(5, D3D_OK);
}
void Dev_GetBackBuffer(Ctx* c) {
    // (this, iSwapChain, iBackBuffer, Type, ppBackBuffer)
    DEV;
    G32(ARG(4)) = d->backbuffer->guest;
    add_ref(d->backbuffer->guest);
    RET_STD(5, D3D_OK);
}
void Dev_GetRasterStatus(Ctx* c) {
    memset(g_mem + ARG(2), 0, 8);
    RET_STD(3, D3D_OK);
}
void Dev_SetDialogBoxMode(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_SetGammaRamp(Ctx* c) { RET_STD(4, 0); }
void Dev_GetGammaRamp(Ctx* c) {
    uint32_t o = ARG(2);
    for (int ch = 0; ch < 3; ch++)
        for (int i = 0; i < 256; i++) G16(o + 2 * (ch * 256 + i)) = (uint16_t)(i * 257);
    RET_STD(3, 0);
}
void Dev_CreateTexture(Ctx* c) {
    // (this, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle)
    DEV;
    uint32_t hr;
    Texture* t = create_texture_obj(d, Kind::Texture, ARG(1), ARG(2), 1, ARG(3), ARG(4), ARG(5), ARG(6), &hr);
    G32(ARG(7)) = t ? t->guest : 0;
    TRACE("CreateTexture(%ux%u, %u levels, usage %x, %s, pool %u) -> %08x", ARG(1), ARG(2), ARG(3), ARG(4),
          format_name(ARG(5)), ARG(6), t ? t->guest : 0);
    RET_STD(9, hr);
}
void Dev_CreateVolumeTexture(Ctx* c) {
    // (this, W, H, Depth, Levels, Usage, Format, Pool, pp, shared)
    DEV;
    uint32_t hr;
    Texture* t = create_texture_obj(d, Kind::VolumeTexture, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), &hr);
    G32(ARG(8)) = t ? t->guest : 0;
    RET_STD(10, hr);
}
void Dev_CreateCubeTexture(Ctx* c) {
    // (this, EdgeLength, Levels, Usage, Format, Pool, pp, shared)
    DEV;
    uint32_t hr;
    Texture* t = create_texture_obj(d, Kind::CubeTexture, ARG(1), ARG(1), 1, ARG(2), ARG(3), ARG(4), ARG(5), &hr);
    G32(ARG(6)) = t ? t->guest : 0;
    RET_STD(8, hr);
}
void Dev_CreateVertexBuffer(Ctx* c) {
    // (this, Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle)
    DEV;
    uint32_t hr;
    Buffer* b = create_buffer(d, Kind::VertexBuffer, ARG(1), ARG(2), ARG(3), ARG(4), &hr);
    G32(ARG(5)) = b ? guest_new(b, vt_vbuf()) : 0;
    RET_STD(7, hr);
}
void Dev_CreateIndexBuffer(Ctx* c) {
    DEV;
    uint32_t hr;
    Buffer* b = create_buffer(d, Kind::IndexBuffer, ARG(1), ARG(2), ARG(3), ARG(4), &hr);
    G32(ARG(5)) = b ? guest_new(b, vt_ibuf()) : 0;
    RET_STD(7, hr);
}
void Dev_CreateRenderTarget(Ctx* c) {
    // (this, Width, Height, Format, MultiSample, MultisampleQuality, Lockable, ppSurface, pSharedHandle)
    DEV;
    Surface* s = make_surface(d, ARG(1), ARG(2), ARG(3), 1, 0, true);
    s->lockable = ARG(6) != 0;
    G32(ARG(7)) = s->guest;
    RET_STD(9, D3D_OK);
}
void Dev_CreateDepthStencilSurface(Ctx* c) {
    DEV;
    Surface* s = make_surface(d, ARG(1), ARG(2), ARG(3), 2, 0, true);
    G32(ARG(7)) = s->guest;
    RET_STD(9, D3D_OK);
}
void copy_surface(Device* d, Surface* src, const int32_t* sr, Surface* dst, const int32_t* dr, bool linear) {
    if (!src->tex || !dst->tex) return;
    int32_t s[4] = {0, 0, (int32_t)src->w, (int32_t)src->h}, t[4] = {0, 0, (int32_t)dst->w, (int32_t)dst->h};
    if (sr) memcpy(s, sr, 16);
    if (dr) memcpy(t, dr, 16);
    flush_clears(d);
    end_encoder(d);
    int32_t sw = s[2] - s[0], shh = s[3] - s[1], tw = t[2] - t[0], th = t[3] - t[1];
    if (sw == tw && shh == th && src->tex.pixelFormat == dst->tex.pixelFormat) {
        id<MTLBlitCommandEncoder> b = [command_buffer(d) blitCommandEncoder];
        [b copyFromTexture:src->tex sourceSlice:src->face sourceLevel:src->container ? src->level : 0
              sourceOrigin:MTLOriginMake(s[0], s[1], 0) sourceSize:MTLSizeMake(sw, shh, 1) toTexture:dst->tex
          destinationSlice:dst->face destinationLevel:dst->container ? dst->level : 0
         destinationOrigin:MTLOriginMake(t[0], t[1], 0)];
        [b endEncoding];
        return;
    }
    // Scaled or format-converting copy: draw a quad.
    if (format_info(dst->fmt) && format_info(dst->fmt)->depth) return;  // depth resolves: skip
    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst->tex;
    rp.colorAttachments[0].level = dst->container ? dst->level : 0;
    rp.colorAttachments[0].slice = dst->face;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [command_buffer(d) renderCommandEncoderWithDescriptor:rp];
    static std::unordered_map<uint32_t, id<MTLRenderPipelineState>> pipes;
    uint32_t pf = (uint32_t)dst->tex.pixelFormat;
    id<MTLRenderPipelineState> p = pipes[pf];
    if (!p) {
        static id<MTLLibrary> lib = nil;
        if (!lib) {
            NSString* src2 = @"#include <metal_stdlib>\nusing namespace metal;\n"
                "struct V { float4 pos [[position]]; float2 uv; };\n"
                "vertex V blit_vs(uint vid [[vertex_id]], constant float4& r [[buffer(0)]]) {\n"
                "  float2 p = float2((vid << 1) & 2, vid & 2); V o; o.pos = float4(p * 2.0 - 1.0, 0, 1);\n"
                "  o.pos.y = -o.pos.y; o.uv = r.xy + p * r.zw; return o; }\n"
                "fragment float4 blit_fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
                "  return t.sample(s, in.uv); }\n";
            lib = [d->mtl newLibraryWithSource:src2 options:nil error:nil];
        }
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"blit_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"blit_fs"];
        pd.colorAttachments[0].pixelFormat = dst->tex.pixelFormat;
        p = [d->mtl newRenderPipelineStateWithDescriptor:pd error:nil];
        pipes[pf] = p;
    }
    [e setRenderPipelineState:p];
    [e setViewport:(MTLViewport){(double)t[0], (double)t[1], (double)tw, (double)th, 0, 1}];
    float r[4] = {(float)s[0] / src->w, (float)s[1] / src->h, (float)sw / src->w, (float)shh / src->h};
    [e setVertexBytes:r length:16 atIndex:0];
    [e setFragmentTexture:src->tex atIndex:0];
    [e setFragmentSamplerState:linear ? d->present_sampler : get_sampler(d, 19, false) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}
void update_surface(Device* d, Surface* s, Surface* t, const int32_t* src_rect) {
    uint32_t pitch;
    uint32_t mem = surface_cpu_storage(s, &pitch);
    if (mem) {
        flush_clears(d);
        end_encoder(d);
        upload_from(d, t, mem, pitch);  // SYSTEMMEM source: upload its CPU data
    } else {
        copy_surface(d, s, src_rect, t, nullptr, false);
    }
}
void Dev_UpdateSurface(Ctx* c) {
    // (this, pSourceSurface, pSourceRect, pDestinationSurface, pDestPoint)
    DEV;
    Surface* s = as<Surface>(ARG(1));
    Surface* t = as<Surface>(ARG(3));
    if (s && t) update_surface(d, s, t, ARG(2) ? (const int32_t*)(g_mem + ARG(2)) : nullptr);
    RET_STD(5, D3D_OK);
}
void Dev_UpdateTexture(Ctx* c) {
    DEV;
    Texture* s = as<Texture>(ARG(1));
    Texture* t = as<Texture>(ARG(2));
    if (s && t) {
        size_t n = std::min(s->surfaces.size(), t->surfaces.size());
        for (size_t i = 0; i < n; i++) update_surface(d, s->surfaces[i], t->surfaces[i], nullptr);
    }
    RET_STD(3, D3D_OK);
}
void Dev_GetRenderTargetData(Ctx* c) {
    // (this, pRenderTarget, pDestSurface): copy GPU -> CPU-visible surface, synchronously.
    DEV;
    Surface* s = as<Surface>(ARG(1));
    Surface* t = as<Surface>(ARG(2));
    if (s && t && s->tex) {
        flush_clears(d);
        end_encoder(d);
        ensure_cpu_storage(t);
        uint32_t pitch = t->lock_pitch, rows = rows_for(t->fmt, t->h);
        id<MTLBuffer> buf = [d->mtl newBufferWithLength:(NSUInteger)pitch * rows options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> b = [command_buffer(d) blitCommandEncoder];
        [b copyFromTexture:s->tex sourceSlice:s->face sourceLevel:s->container ? s->level : 0
              sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(std::min(s->w, t->w), std::min(s->h, t->h), 1)
                  toBuffer:buf destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * rows];
        [b endEncoding];
        flush(d, true);
        memcpy(g_mem + t->lock_mem, buf.contents, (size_t)pitch * rows);
    }
    RET_STD(3, D3D_OK);
}
void Dev_GetFrontBufferData(Ctx* c) { RET_STD(3, D3DERR_INVALIDCALL); }
void Dev_StretchRect(Ctx* c) {
    // (this, pSourceSurface, pSourceRect, pDestSurface, pDestRect, Filter)
    DEV;
    Surface* s = as<Surface>(ARG(1));
    Surface* t = as<Surface>(ARG(3));
    if (s && t)
        copy_surface(d, s, ARG(2) ? (const int32_t*)(g_mem + ARG(2)) : nullptr, t,
                     ARG(4) ? (const int32_t*)(g_mem + ARG(4)) : nullptr, ARG(5) >= 2);
    RET_STD(6, D3D_OK);
}
void Dev_ColorFill(Ctx* c) {
    // (this, pSurface, pRect, color)
    DEV;
    Surface* s = as<Surface>(ARG(1));
    if (s && s->tex && !(format_info(s->fmt) && format_info(s->fmt)->depth)) {
        flush_clears(d);
        end_encoder(d);
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = s->tex;
        rp.colorAttachments[0].level = s->container ? s->level : 0;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        uint32_t col = ARG(3);
        rp.colorAttachments[0].clearColor = MTLClearColorMake(((col >> 16) & 0xFF) / 255.0, ((col >> 8) & 0xFF) / 255.0,
                                                              (col & 0xFF) / 255.0, (col >> 24) / 255.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[command_buffer(d) renderCommandEncoderWithDescriptor:rp] endEncoding];
    }
    RET_STD(4, D3D_OK);
}
void Dev_CreateOffscreenPlainSurface(Ctx* c) {
    // (this, Width, Height, Format, Pool, ppSurface, pSharedHandle)
    DEV;
    Surface* s = make_surface(d, ARG(1), ARG(2), ARG(3), 0, ARG(4), true);
    s->lockable = true;
    G32(ARG(5)) = s->guest;
    RET_STD(7, D3D_OK);
}
void Dev_SetRenderTarget(Ctx* c) {
    DEV;
    uint32_t idx = ARG(1);
    if (idx >= 4) RET_STD(3, D3DERR_INVALIDCALL);
    Surface* s = as<Surface>(ARG(2));
    if (d->st.rt[idx] != s) {
        mark_rt_dirty(d);
        d->st.rt[idx] = s;
    }
    if (idx == 0 && s) {
        d->st.vp = {0, 0, s->w, s->h, 0.0f, 1.0f};  // D3D9 resets the viewport on SetRenderTarget(0)
        d->st.scissor[0] = d->st.scissor[1] = 0;
        d->st.scissor[2] = (int32_t)s->w;
        d->st.scissor[3] = (int32_t)s->h;
    }
    RET_STD(3, D3D_OK);
}
void Dev_GetRenderTarget(Ctx* c) {
    DEV;
    Surface* s = ARG(1) < 4 ? d->st.rt[ARG(1)] : nullptr;
    G32(ARG(2)) = s ? s->guest : 0;
    if (s) add_ref(s->container ? s->container->guest : s->guest);
    RET_STD(3, s ? D3D_OK : D3DERR_NOTFOUND);
}
void Dev_SetDepthStencilSurface(Ctx* c) {
    DEV;
    Surface* s = as<Surface>(ARG(1));
    if (d->st.ds != s) {
        mark_rt_dirty(d);
        d->st.ds = s;
    }
    RET_STD(2, D3D_OK);
}
void Dev_GetDepthStencilSurface(Ctx* c) {
    DEV;
    Surface* s = d->st.ds;
    G32(ARG(1)) = s ? s->guest : 0;
    if (s) add_ref(s->container ? s->container->guest : s->guest);
    RET_STD(2, s ? D3D_OK : D3DERR_NOTFOUND);
}
void Dev_BeginScene(Ctx* c) { RET_STD(1, D3D_OK); }
void Dev_EndScene(Ctx* c) { RET_STD(1, D3D_OK); }
void Dev_Clear(Ctx* c) {
    // (this, Count, pRects, Flags, Color, Z, Stencil)
    DEV;
    uint32_t flags = ARG(3), col = ARG(4);
    // Ending the current pass lets the next one start with clear load actions.
    end_encoder(d);
    if (flags & 1) {
        d->clear_color = true;
        d->clear_rgba[0] = ((col >> 16) & 0xFF) / 255.0f;
        d->clear_rgba[1] = ((col >> 8) & 0xFF) / 255.0f;
        d->clear_rgba[2] = (col & 0xFF) / 255.0f;
        d->clear_rgba[3] = (col >> 24) / 255.0f;
    }
    if (flags & 2) {
        d->clear_depth = true;
        d->clear_z = F(ARG(5));
    }
    if (flags & 4) {
        d->clear_stencil = true;
        d->clear_s = ARG(6) & 0xFF;
    }
    d->rt_dirty = true;
    RET_STD(7, D3D_OK);
}
float* transform_slot(State& s, uint32_t which) {
    switch (which) {
        case 2: return s.view;
        case 3: return s.proj;
        case 256: return s.world;
        default: return nullptr;
    }
}
void Dev_SetTransform(Ctx* c) {
    DEV;
    if (float* m = transform_slot(d->st, ARG(1))) memcpy(m, g_mem + ARG(2), 64);
    RET_STD(3, D3D_OK);
}
void Dev_GetTransform(Ctx* c) {
    DEV;
    static const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float* m = transform_slot(d->st, ARG(1));
    memcpy(g_mem + ARG(2), m ? m : id, 64);
    RET_STD(3, D3D_OK);
}
void Dev_MultiplyTransform(Ctx* c) { RET_STD(3, D3D_OK); }
void Dev_SetViewport(Ctx* c) {
    DEV;
    uint32_t v = ARG(1);
    d->st.vp = {G32(v), G32(v + 4), G32(v + 8), G32(v + 12), F(G32(v + 16)), F(G32(v + 20))};
    RET_STD(2, D3D_OK);
}
void Dev_GetViewport(Ctx* c) {
    DEV;
    uint32_t v = ARG(1);
    G32(v) = d->st.vp.x;
    G32(v + 4) = d->st.vp.y;
    G32(v + 8) = d->st.vp.w;
    G32(v + 12) = d->st.vp.h;
    memcpy(g_mem + v + 16, &d->st.vp.minz, 4);
    memcpy(g_mem + v + 20, &d->st.vp.maxz, 4);
    RET_STD(2, D3D_OK);
}
void Dev_SetMaterial(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_GetMaterial(Ctx* c) {
    memset(g_mem + ARG(1), 0, 68);
    RET_STD(2, D3D_OK);
}
void Dev_SetLight(Ctx* c) { RET_STD(3, D3D_OK); }
void Dev_GetLight(Ctx* c) { RET_STD(3, D3DERR_INVALIDCALL); }
void Dev_LightEnable(Ctx* c) { RET_STD(3, D3D_OK); }
void Dev_GetLightEnable(Ctx* c) {
    G32(ARG(2)) = 0;
    RET_STD(3, D3D_OK);
}
void Dev_SetClipPlane(Ctx* c) { RET_STD(3, D3D_OK); }
void Dev_GetClipPlane(Ctx* c) {
    memset(g_mem + ARG(2), 0, 16);
    RET_STD(3, D3D_OK);
}
void Dev_SetRenderState(Ctx* c) {
    DEV;
    uint32_t s = ARG(1), v = ARG(2);
    if (s < 256) {
        if (s == 194 && d->st.rs[194] != v) mark_rt_dirty(d);  // sRGB write changes attachment views
        d->st.rs[s] = v;
    }
    RET_STD(3, D3D_OK);
}
void Dev_GetRenderState(Ctx* c) {
    DEV;
    G32(ARG(2)) = ARG(1) < 256 ? d->st.rs[ARG(1)] : 0;
    RET_STD(3, D3D_OK);
}
void Dev_CreateStateBlock(Ctx* c) {
    G32(ARG(2)) = new_state_block();
    RET_STD(3, D3D_OK);
}
void Dev_BeginStateBlock(Ctx* c) { RET_STD(1, D3D_OK); }
void Dev_EndStateBlock(Ctx* c) {
    G32(ARG(1)) = new_state_block();
    RET_STD(2, D3D_OK);
}
void Dev_SetClipStatus(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_GetClipStatus(Ctx* c) {
    memset(g_mem + ARG(1), 0, 8);
    RET_STD(2, D3D_OK);
}
uint32_t sampler_slot(uint32_t s) { return s >= 257 ? 16 + (s - 257) : s; }
void Dev_GetTexture(Ctx* c) {
    DEV;
    uint32_t i = sampler_slot(ARG(1));
    Texture* t = i < 20 ? d->st.tex[i] : nullptr;
    G32(ARG(2)) = t ? t->guest : 0;
    if (t) add_ref(t->guest);
    RET_STD(3, D3D_OK);
}
void Dev_SetTexture(Ctx* c) {
    DEV;
    uint32_t i = sampler_slot(ARG(1));
    if (i < 20) d->st.tex[i] = as<Texture>(ARG(2));
    RET_STD(3, D3D_OK);
}
void Dev_GetTextureStageState(Ctx* c) {
    DEV;
    G32(ARG(3)) = (ARG(1) < 8 && ARG(2) < 33) ? d->st.tss[ARG(1)][ARG(2)] : 0;
    RET_STD(4, D3D_OK);
}
void Dev_SetTextureStageState(Ctx* c) {
    DEV;
    if (ARG(1) < 8 && ARG(2) < 33) d->st.tss[ARG(1)][ARG(2)] = ARG(3);
    RET_STD(4, D3D_OK);
}
void Dev_GetSamplerState(Ctx* c) {
    DEV;
    uint32_t i = sampler_slot(ARG(1));
    G32(ARG(3)) = (i < 20 && ARG(2) < 14) ? d->st.ss[i][ARG(2)] : 0;
    RET_STD(4, D3D_OK);
}
void Dev_SetSamplerState(Ctx* c) {
    DEV;
    uint32_t i = sampler_slot(ARG(1));
    if (i < 20 && ARG(2) < 14) d->st.ss[i][ARG(2)] = ARG(3);
    RET_STD(4, D3D_OK);
}
void Dev_ValidateDevice(Ctx* c) {
    if (ARG(1)) G32(ARG(1)) = 1;
    RET_STD(2, D3D_OK);
}
void Dev_SetPaletteEntries(Ctx* c) { RET_STD(3, D3D_OK); }
void Dev_GetPaletteEntries(Ctx* c) { RET_STD(3, D3DERR_INVALIDCALL); }
void Dev_SetCurrentTexturePalette(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_GetCurrentTexturePalette(Ctx* c) {
    G32(ARG(1)) = 0;
    RET_STD(2, D3D_OK);
}
void Dev_SetScissorRect(Ctx* c) {
    DEV;
    memcpy(d->st.scissor, g_mem + ARG(1), 16);
    RET_STD(2, D3D_OK);
}
void Dev_GetScissorRect(Ctx* c) {
    DEV;
    memcpy(g_mem + ARG(1), d->st.scissor, 16);
    RET_STD(2, D3D_OK);
}
void Dev_SetSoftwareVertexProcessing(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_GetSoftwareVertexProcessing(Ctx* c) { RET_STD(1, 0); }
void Dev_SetNPatchMode(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_GetNPatchMode(Ctx* c) {
    fpush(c, 0.0);
    RET_STD(1, 0);
}

void draw_fan(Device* d, uint32_t prims, uint32_t start_vertex) {
    auto idx = fan_indices(prims);
    uint32_t off;
    id<MTLBuffer> ib = upload(d, idx.data(), (uint32_t)(idx.size() * 4), &off, 4);
    [d->enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:idx.size() indexType:MTLIndexTypeUInt32
                      indexBuffer:ib indexBufferOffset:off instanceCount:instance_count(d) baseVertex:start_vertex
                     baseInstance:0];
}

void Dev_DrawPrimitive(Ctx* c) {
    // (this, PrimitiveType, StartVertex, PrimitiveCount)
    DEV;
    uint32_t t = ARG(1), start = ARG(2), prims = ARG(3);
    if (prims && setup_draw(d, t)) {
        if (t == 6) {
            draw_fan(d, prims, start);
        } else {
            MTLPrimitiveTopologyClass topo;
            [d->enc drawPrimitives:prim_type(t, &topo) vertexStart:start vertexCount:vertex_count(t, prims)
                     instanceCount:instance_count(d)];
        }
    }
    RET_STD(4, D3D_OK);
}
void Dev_DrawIndexedPrimitive(Ctx* c) {
    // (this, Type, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount)
    DEV;
    uint32_t t = ARG(1), prims = ARG(6), start = ARG(5);
    int32_t base = (int32_t)ARG(2);
    Buffer* ib = d->st.indices;
    if (prims && ib && setup_draw(d, t)) {
        bool i32 = ib->fmt == FMT_INDEX32;
        uint32_t isz = i32 ? 4 : 2;
        uint32_t count = vertex_count(t, prims);
        ib->last_use = d->frame;
        id<MTLBuffer> buf = ib->mtl;
        uint32_t off = start * isz;
        if (t == 6) {
            // Indexed fan -> list
            std::vector<uint32_t> idx;
            const uint8_t* src = g_mem + ib->mem + off;
            auto get = [&](uint32_t k) { return i32 ? ((const uint32_t*)src)[k] : ((const uint16_t*)src)[k]; };
            for (uint32_t i = 0; i < prims; i++) {
                idx.push_back(get(0));
                idx.push_back(get(i + 1));
                idx.push_back(get(i + 2));
            }
            buf = upload(d, idx.data(), (uint32_t)idx.size() * 4, &off, 4);
            [d->enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:idx.size() indexType:MTLIndexTypeUInt32
                              indexBuffer:buf indexBufferOffset:off instanceCount:instance_count(d) baseVertex:base
                             baseInstance:0];
        } else {
            if (off & 3) buf = upload(d, g_mem + ib->mem + off, count * isz, &off, 4);
            MTLPrimitiveTopologyClass topo;
            [d->enc drawIndexedPrimitives:prim_type(t, &topo) indexCount:count
                                indexType:i32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:buf
                        indexBufferOffset:off instanceCount:instance_count(d) baseVertex:base baseInstance:0];
        }
    }
    RET_STD(7, D3D_OK);
}
void Dev_DrawPrimitiveUP(Ctx* c) {
    // (this, PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride)
    DEV;
    uint32_t t = ARG(1), prims = ARG(2), data = ARG(3), stride = ARG(4);
    uint32_t n = vertex_count(t, prims);
    State::Stream saved = d->st.streams[0];
    // Temporarily bind the uploaded data as stream 0 (D3D9 leaves stream 0 unset afterwards).
    static Buffer up(Kind::VertexBuffer);
    uint32_t off;
    id<MTLBuffer> buf = upload(d, g_mem + data, n * stride, &off, 4);
    up.mtl = buf;
    up.mem = 0;
    d->st.streams[0] = {&up, off, stride, 1};
    if (prims && setup_draw(d, t)) {
        if (t == 6) draw_fan(d, prims, 0);
        else {
            MTLPrimitiveTopologyClass topo;
            [d->enc drawPrimitives:prim_type(t, &topo) vertexStart:0 vertexCount:n];
        }
    }
    d->st.streams[0] = {nullptr, 0, 0, saved.freq};
    RET_STD(5, D3D_OK);
}
void Dev_DrawIndexedPrimitiveUP(Ctx* c) {
    // (this, Type, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData, IndexDataFormat, pVertexData, Stride)
    DEV;
    uint32_t t = ARG(1), minv = ARG(2), nv = ARG(3), prims = ARG(4), idata = ARG(5), ifmt = ARG(6), vdata = ARG(7),
             stride = ARG(8);
    static Buffer up(Kind::VertexBuffer);
    uint32_t voff;
    id<MTLBuffer> vbuf = upload(d, g_mem + vdata, (minv + nv) * stride, &voff, 4);
    up.mtl = vbuf;
    State::Stream saved = d->st.streams[0];
    d->st.streams[0] = {&up, voff, stride, 1};
    uint32_t count = vertex_count(t, prims);
    bool i32 = ifmt == FMT_INDEX32;
    if (prims && setup_draw(d, t)) {
        std::vector<uint32_t> idx(count);
        for (uint32_t i = 0; i < count; i++) idx[i] = i32 ? G32(idata + 4 * i) : G16(idata + 2 * i);
        if (t == 6) {
            std::vector<uint32_t> list;
            for (uint32_t i = 0; i < prims; i++) {
                list.push_back(idx[0]);
                list.push_back(idx[i + 1]);
                list.push_back(idx[i + 2]);
            }
            idx.swap(list);
        }
        uint32_t ioff;
        id<MTLBuffer> ib = upload(d, idx.data(), (uint32_t)idx.size() * 4, &ioff, 4);
        MTLPrimitiveTopologyClass topo;
        MTLPrimitiveType pt = t == 6 ? MTLPrimitiveTypeTriangle : prim_type(t, &topo);
        [d->enc drawIndexedPrimitives:pt indexCount:idx.size() indexType:MTLIndexTypeUInt32 indexBuffer:ib
                    indexBufferOffset:ioff];
    }
    d->st.streams[0] = {nullptr, 0, 0, saved.freq};
    d->st.indices = nullptr;
    RET_STD(9, D3D_OK);
}
void Dev_ProcessVertices(Ctx* c) { RET_STD(7, D3DERR_INVALIDCALL); }
void Dev_CreateVertexDeclaration(Ctx* c) {
    DEV;
    uint32_t p = ARG(1);
    auto* v = new VertexDecl();
    uint32_t n = 0;
    while (G16(p + 8 * n) != 0xFF && n < 64) {
        VertexElement e;
        e.stream = G16(p + 8 * n);
        e.offset = G16(p + 8 * n + 2);
        e.type = g_mem[p + 8 * n + 4];
        e.method = g_mem[p + 8 * n + 5];
        e.usage = g_mem[p + 8 * n + 6];
        e.usage_index = g_mem[p + 8 * n + 7];
        if (e.type != 17) v->elems.push_back(e);
        n++;
    }
    v->guest_copy = mem::galloc(8 * (n + 1));
    memcpy(g_mem + v->guest_copy, g_mem + p, 8 * (n + 1));
    v->hash = fnv(v->elems.data(), v->elems.size() * sizeof(VertexElement));
    v->ff_fvf = decl_fvf(v->elems);
    G32(ARG(2)) = guest_new(v, vt_decl());
    RET_STD(3, D3D_OK);
}
void Dev_SetVertexDeclaration(Ctx* c) {
    DEV;
    d->st.decl = as<VertexDecl>(ARG(1));
    d->st.fvf = 0;  // a declaration replaces the FVF (GetFVF then returns 0)
    RET_STD(2, D3D_OK);
}
void Dev_GetVertexDeclaration(Ctx* c) {
    DEV;
    G32(ARG(1)) = d->st.decl ? d->st.decl->guest : 0;
    if (d->st.decl) add_ref(d->st.decl->guest);
    RET_STD(2, D3D_OK);
}
void Dev_SetFVF(Ctx* c) {
    DEV;
    d->st.fvf = ARG(1);
    RET_STD(2, D3D_OK);
}
void Dev_GetFVF(Ctx* c) {
    DEV;
    G32(ARG(1)) = d->st.fvf;
    RET_STD(2, D3D_OK);
}
Shader* create_shader(Device* d, uint32_t code, bool pixel) {
    auto* s = new Shader(pixel ? Kind::PixelShader : Kind::VertexShader);
    uint32_t n = 0;
    // Find the END token (skipping comment blocks, whose payload may contain 0xFFFF).
    for (uint32_t i = 1; i < 1 << 20;) {
        uint32_t tok = G32(code + 4 * i);
        if ((tok & 0xFFFF) == 0xFFFE) {
            i += 1 + ((tok >> 16) & 0x7FFF);
            continue;
        }
        if (tok == 0x0000FFFF) {
            n = i + 1;
            break;
        }
        i++;
    }
    s->code.resize(n);
    memcpy(s->code.data(), g_mem + code, n * 4);
    s->hash = fnv(s->code.data(), n * 4);
    s->sid = d->next_shader_id++;
    if (!sm3::parse(s->code.data(), n, &s->info, nullptr)) {
        LOG("d3d9: shader parse failed: %s", s->info.error.c_str());
        s->failed = true;
    }
    // Not compiled here: UE3 creates its whole shader cache (~5000 shaders) while loading but
    // draws a few hundred, so compiling eagerly would flood the compiler. The persistent cache
    // prewarms the ones that are actually used.
    return s;
}
void Dev_CreateVertexShader(Ctx* c) {
    DEV;
    Shader* s = create_shader(d, ARG(1), false);
    G32(ARG(2)) = guest_new(s, vt_vshader());
    RET_STD(3, D3D_OK);
}
void Dev_SetVertexShader(Ctx* c) {
    DEV;
    d->st.vs = as<Shader>(ARG(1));
    RET_STD(2, D3D_OK);
}
void Dev_GetVertexShader(Ctx* c) {
    DEV;
    G32(ARG(1)) = d->st.vs ? d->st.vs->guest : 0;
    if (d->st.vs) add_ref(d->st.vs->guest);
    RET_STD(2, D3D_OK);
}
template <typename T, size_t N>
void set_consts(T (&arr)[N][4], uint32_t start, uint32_t src, uint32_t count) {
    if (start >= N) return;
    count = std::min<uint32_t>(count, (uint32_t)N - start);
    memcpy(&arr[start][0], g_mem + src, (size_t)count * 16);
}
template <typename T, size_t N>
void get_consts(T (&arr)[N][4], uint32_t start, uint32_t dst, uint32_t count) {
    if (start >= N) return;
    count = std::min<uint32_t>(count, (uint32_t)N - start);
    memcpy(g_mem + dst, &arr[start][0], (size_t)count * 16);
}
void set_bools(int32_t* arr, uint32_t start, uint32_t src, uint32_t count) {
    for (uint32_t i = 0; i < count && start + i < 16; i++) arr[start + i] = (int32_t)G32(src + 4 * i);
}
void get_bools(int32_t* arr, uint32_t start, uint32_t dst, uint32_t count) {
    for (uint32_t i = 0; i < count && start + i < 16; i++) G32(dst + 4 * i) = (uint32_t)arr[start + i];
}
void Dev_SetVertexShaderConstantF(Ctx* c) { DEV; set_consts(d->st.vsf, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_GetVertexShaderConstantF(Ctx* c) { DEV; get_consts(d->st.vsf, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_SetVertexShaderConstantI(Ctx* c) { DEV; set_consts(d->st.vsi, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_GetVertexShaderConstantI(Ctx* c) { DEV; get_consts(d->st.vsi, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_SetVertexShaderConstantB(Ctx* c) { DEV; set_bools(d->st.vsb, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_GetVertexShaderConstantB(Ctx* c) { DEV; get_bools(d->st.vsb, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_SetPixelShaderConstantF(Ctx* c) { DEV; set_consts(d->st.psf, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_GetPixelShaderConstantF(Ctx* c) { DEV; get_consts(d->st.psf, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_SetPixelShaderConstantI(Ctx* c) { DEV; set_consts(d->st.psi, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_GetPixelShaderConstantI(Ctx* c) { DEV; get_consts(d->st.psi, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_SetPixelShaderConstantB(Ctx* c) { DEV; set_bools(d->st.psb, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_GetPixelShaderConstantB(Ctx* c) { DEV; get_bools(d->st.psb, ARG(1), ARG(2), ARG(3)); RET_STD(4, D3D_OK); }
void Dev_SetStreamSource(Ctx* c) {
    // (this, StreamNumber, pStreamData, OffsetInBytes, Stride)
    DEV;
    uint32_t i = ARG(1);
    if (i < 16) {
        d->st.streams[i].buf = as<Buffer>(ARG(2));
        d->st.streams[i].offset = ARG(3);
        d->st.streams[i].stride = ARG(4);
    }
    RET_STD(5, D3D_OK);
}
void Dev_GetStreamSource(Ctx* c) {
    DEV;
    uint32_t i = ARG(1);
    Buffer* b = i < 16 ? d->st.streams[i].buf : nullptr;
    G32(ARG(2)) = b ? b->guest : 0;
    if (b) add_ref(b->guest);
    if (ARG(3)) G32(ARG(3)) = i < 16 ? d->st.streams[i].offset : 0;
    if (ARG(4)) G32(ARG(4)) = i < 16 ? d->st.streams[i].stride : 0;
    RET_STD(5, D3D_OK);
}
void Dev_SetStreamSourceFreq(Ctx* c) {
    DEV;
    if (ARG(1) < 16) d->st.streams[ARG(1)].freq = ARG(2);
    RET_STD(3, D3D_OK);
}
void Dev_GetStreamSourceFreq(Ctx* c) {
    DEV;
    G32(ARG(2)) = ARG(1) < 16 ? d->st.streams[ARG(1)].freq : 1;
    RET_STD(3, D3D_OK);
}
void Dev_SetIndices(Ctx* c) {
    DEV;
    d->st.indices = as<Buffer>(ARG(1));
    RET_STD(2, D3D_OK);
}
void Dev_GetIndices(Ctx* c) {
    DEV;
    G32(ARG(1)) = d->st.indices ? d->st.indices->guest : 0;
    if (d->st.indices) add_ref(d->st.indices->guest);
    RET_STD(2, D3D_OK);
}
void Dev_CreatePixelShader(Ctx* c) {
    DEV;
    Shader* s = create_shader(d, ARG(1), true);
    G32(ARG(2)) = guest_new(s, vt_pshader());
    RET_STD(3, D3D_OK);
}
void Dev_SetPixelShader(Ctx* c) {
    DEV;
    d->st.ps = as<Shader>(ARG(1));
    RET_STD(2, D3D_OK);
}
void Dev_GetPixelShader(Ctx* c) {
    DEV;
    G32(ARG(1)) = d->st.ps ? d->st.ps->guest : 0;
    if (d->st.ps) add_ref(d->st.ps->guest);
    RET_STD(2, D3D_OK);
}
void Dev_DrawRectPatch(Ctx* c) { RET_STD(4, D3DERR_INVALIDCALL); }
void Dev_DrawTriPatch(Ctx* c) { RET_STD(4, D3DERR_INVALIDCALL); }
void Dev_DeletePatch(Ctx* c) { RET_STD(2, D3D_OK); }
void Dev_CreateQuery(Ctx* c) {
    uint32_t type = ARG(1);
    bool ok = type == 8 || type == 9 || type == 10 || type == 11 || type == 12;
    if (!ARG(2)) RET_STD(3, ok ? D3D_OK : D3DERR_NOTAVAILABLE);
    if (!ok) {
        G32(ARG(2)) = 0;
        RET_STD(3, D3DERR_NOTAVAILABLE);
    }
    auto* q = new Query();
    q->type = type;
    G32(ARG(2)) = guest_new(q, vt_query());
    RET_STD(3, D3D_OK);
}

uint32_t vt_device() {
    static uint32_t vt = com::make_vtable("IDirect3DDevice9", {
#define M(n) {#n, Dev_##n}
        M(QueryInterface), M(AddRef), M(Release), M(TestCooperativeLevel), M(GetAvailableTextureMem),
        M(EvictManagedResources), M(GetDirect3D), M(GetDeviceCaps), M(GetDisplayMode), M(GetCreationParameters),
        M(SetCursorProperties), M(SetCursorPosition), M(ShowCursor), M(CreateAdditionalSwapChain), M(GetSwapChain),
        M(GetNumberOfSwapChains), M(Reset), M(Present), M(GetBackBuffer), M(GetRasterStatus), M(SetDialogBoxMode),
        M(SetGammaRamp), M(GetGammaRamp), M(CreateTexture), M(CreateVolumeTexture), M(CreateCubeTexture),
        M(CreateVertexBuffer), M(CreateIndexBuffer), M(CreateRenderTarget), M(CreateDepthStencilSurface),
        M(UpdateSurface), M(UpdateTexture), M(GetRenderTargetData), M(GetFrontBufferData), M(StretchRect),
        M(ColorFill), M(CreateOffscreenPlainSurface), M(SetRenderTarget), M(GetRenderTarget),
        M(SetDepthStencilSurface), M(GetDepthStencilSurface), M(BeginScene), M(EndScene), M(Clear), M(SetTransform),
        M(GetTransform), M(MultiplyTransform), M(SetViewport), M(GetViewport), M(SetMaterial), M(GetMaterial),
        M(SetLight), M(GetLight), M(LightEnable), M(GetLightEnable), M(SetClipPlane), M(GetClipPlane),
        M(SetRenderState), M(GetRenderState), M(CreateStateBlock), M(BeginStateBlock), M(EndStateBlock),
        M(SetClipStatus), M(GetClipStatus), M(GetTexture), M(SetTexture), M(GetTextureStageState),
        M(SetTextureStageState), M(GetSamplerState), M(SetSamplerState), M(ValidateDevice), M(SetPaletteEntries),
        M(GetPaletteEntries), M(SetCurrentTexturePalette), M(GetCurrentTexturePalette), M(SetScissorRect),
        M(GetScissorRect), M(SetSoftwareVertexProcessing), M(GetSoftwareVertexProcessing), M(SetNPatchMode),
        M(GetNPatchMode), M(DrawPrimitive), M(DrawIndexedPrimitive), M(DrawPrimitiveUP), M(DrawIndexedPrimitiveUP),
        M(ProcessVertices), M(CreateVertexDeclaration), M(SetVertexDeclaration), M(GetVertexDeclaration), M(SetFVF),
        M(GetFVF), M(CreateVertexShader), M(SetVertexShader), M(GetVertexShader), M(SetVertexShaderConstantF),
        M(GetVertexShaderConstantF), M(SetVertexShaderConstantI), M(GetVertexShaderConstantI),
        M(SetVertexShaderConstantB), M(GetVertexShaderConstantB), M(SetStreamSource), M(GetStreamSource),
        M(SetStreamSourceFreq), M(GetStreamSourceFreq), M(SetIndices), M(GetIndices), M(CreatePixelShader),
        M(SetPixelShader), M(GetPixelShader), M(SetPixelShaderConstantF), M(GetPixelShaderConstantF),
        M(SetPixelShaderConstantI), M(GetPixelShaderConstantI), M(SetPixelShaderConstantB),
        M(GetPixelShaderConstantB), M(DrawRectPatch), M(DrawTriPatch), M(DeletePatch), M(CreateQuery),
#undef M
    });
    return vt;
}

// ---- swap chain ---------------------------------------------------------------------------
void SC_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    RET_STD(3, D3D_OK);
}
void SC_AddRef(Ctx* c) { RET_STD(1, 2); }
void SC_Release(Ctx* c) { RET_STD(1, 1); }
void SC_Present(Ctx* c) {
    DEV;
    present(d);
    RET_STD(6, D3D_OK);
}
void SC_GetFrontBufferData(Ctx* c) { RET_STD(2, D3DERR_INVALIDCALL); }
void SC_GetBackBuffer(Ctx* c) {
    // (this, iBackBuffer, Type, ppBackBuffer)
    DEV;
    G32(ARG(3)) = d->backbuffer->guest;
    RET_STD(4, D3D_OK);
}
void SC_GetRasterStatus(Ctx* c) {
    memset(g_mem + ARG(1), 0, 8);
    RET_STD(2, D3D_OK);
}
void SC_GetDisplayMode(Ctx* c) {
    int dw, dh;
    win::desktop_size(&dw, &dh);
    G32(ARG(1)) = (uint32_t)dw;
    G32(ARG(1) + 4) = (uint32_t)dh;
    G32(ARG(1) + 8) = 60;
    G32(ARG(1) + 12) = FMT_X8R8G8B8;
    RET_STD(2, D3D_OK);
}
void SC_GetDevice(Ctx* c) {
    G32(ARG(1)) = g_device->guest;
    RET_STD(2, D3D_OK);
}
void SC_GetPresentParameters(Ctx* c) {
    DEV;
    for (int i = 0; i < 14; i++) G32(ARG(1) + 4 * i) = d->pp[i];
    RET_STD(2, D3D_OK);
}

}  // namespace

uint32_t vt_swapchain() {
    static uint32_t vt = com::make_vtable("IDirect3DSwapChain9", {
        {"QueryInterface", SC_QueryInterface}, {"AddRef", SC_AddRef}, {"Release", SC_Release},
        {"Present", SC_Present}, {"GetFrontBufferData", SC_GetFrontBufferData}, {"GetBackBuffer", SC_GetBackBuffer},
        {"GetRasterStatus", SC_GetRasterStatus}, {"GetDisplayMode", SC_GetDisplayMode}, {"GetDevice", SC_GetDevice},
        {"GetPresentParameters", SC_GetPresentParameters}});
    return vt;
}

namespace {

void D3D_CreateDevice(Ctx* c) {
    // (this, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface)
    if (g_device) {
        LOG("d3d9: CreateDevice called again; returning the existing device");
        G32(ARG(6)) = g_device->guest;
        RET_STD(7, D3D_OK);
    }
    auto* d = new Device();
    d->mtl = MTLCreateSystemDefaultDevice();
    shader_cache::init(d->mtl);
    if (!d->mtl) {
        LOG("d3d9: no Metal device");
        RET_STD(7, D3DERR_NOTAVAILABLE);
    }
    d->queue = [d->mtl newCommandQueue];
    d->inflight = dispatch_semaphore_create(2);
    d->hwnd = ARG(3);
    d->d3d9 = ARG(0);
    g_device = d;
    apply_present_params(d, ARG(5));
    if (d->layer) {
        d->layer.device = d->mtl;
        d->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        d->layer.framebufferOnly = YES;
        d->layer.maximumDrawableCount = 3;
        d->layer.displaySyncEnabled = (d->pp[13] & 0x80000000u) ? NO : YES;
    } else {
        LOG("d3d9: no Metal layer for window %08x (rendering offscreen)", d->hwnd);
    }
    set_default_state(d);
    guest_new(d, vt_device());
    create_backbuffer(d);
    // Defaults for vertex inputs that the declaration doesn't provide.
    float defaults[8] = {0, 0, 0, 1, 1, 1, 1, 1};
    d->default_attribs = [d->mtl newBufferWithBytes:defaults length:sizeof defaults options:MTLResourceStorageModeShared];
    auto dummy = [&](MTLTextureType type, MTLPixelFormat fmt) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor new];
        td.textureType = type;
        td.pixelFormat = fmt;
        td.width = td.height = 1;
        td.depth = 1;
        td.storageMode = fmt == MTLPixelFormatDepth32Float ? MTLStorageModePrivate : MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [d->mtl newTextureWithDescriptor:td];
        if (fmt != MTLPixelFormatDepth32Float) {
            uint32_t black = 0;
            for (int s = 0; s < (type == MTLTextureTypeCube ? 6 : 1); s++)
                [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:s withBytes:&black bytesPerRow:4
                    bytesPerImage:4];
        }
        return t;
    };
    d->dummy_tex2d = dummy(MTLTextureType2D, MTLPixelFormatBGRA8Unorm);
    d->dummy_cube = dummy(MTLTextureTypeCube, MTLPixelFormatBGRA8Unorm);
    d->dummy_3d = dummy(MTLTextureType3D, MTLPixelFormatBGRA8Unorm);
    d->dummy_depth = dummy(MTLTextureType2D, MTLPixelFormatDepth32Float);
    // Present pipeline
    NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct V { float4 pos [[position]]; float2 uv; };\n"
        "vertex V present_vs(uint vid [[vertex_id]]) {\n"
        "  float2 p = float2((vid << 1) & 2, vid & 2); V o; o.pos = float4(p * 2.0 - 1.0, 0, 1);\n"
        "  o.pos.y = -o.pos.y; o.uv = p; return o; }\n"
        "fragment float4 present_fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  return float4(t.sample(s, in.uv).rgb, 1.0); }\n";
    NSError* err = nil;
    id<MTLLibrary> lib = [d->mtl newLibraryWithSource:src options:nil error:&err];
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"present_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"present_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d->present_pipe = [d->mtl newRenderPipelineStateWithDescriptor:pd error:&err];
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    d->present_sampler = [d->mtl newSamplerStateWithDescriptor:sd];
    g_swapchain = mem::galloc(16);
    G32(g_swapchain) = vt_swapchain();
    G32(g_swapchain + 4) = 1;
    G32(ARG(6)) = d->guest;
    LOG("d3d9: CreateDevice on %s -> %08x", d->mtl.name.UTF8String, d->guest);
    RET_STD(7, D3D_OK);
}

}  // namespace
}  // namespace d3d

HLE(d3d9, Direct3DCreate9) {
    using namespace d3d;
    if (!g_d3d9_guest) {
        g_d3d9_guest = mem::galloc(16);
        G32(g_d3d9_guest) = vt_d3d9();
        G32(g_d3d9_guest + 4) = 1;
    }
    LOG("Direct3DCreate9(%u) -> %08x", ARG(0), g_d3d9_guest);
    RET_STD(1, g_d3d9_guest);
}
