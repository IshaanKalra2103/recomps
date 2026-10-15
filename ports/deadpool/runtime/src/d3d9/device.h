// The Direct3D 9 device on Metal.
#pragma once

#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dispatch/dispatch.h>

#include <atomic>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <unordered_set>

#include "d3d9_internal.h"

namespace d3d {

// Per-frame upload ring for shader constants, UP vertex data and copied indices.
struct UploadRing {
    std::vector<id<MTLBuffer>> buffers;
    id<MTLBuffer> cur = nil;
    uint32_t offset = 0, size = 0;
    std::vector<std::pair<uint64_t, id<MTLBuffer>>> retired;  // (frame, buffer)
};

struct PipelineKey {
    uint32_t vs, ps;
    uint64_t decl;
    uint32_t strides[16];
    uint16_t instanced;         // bitmask of per-instance streams
    uint32_t rt_fmt[4];         // MTLPixelFormat per colour attachment
    uint32_t ds_fmt;
    uint32_t blend[4];          // packed blend state per RT
    uint32_t write_mask;        // 4 bits per RT
    uint32_t alpha_func;
    uint32_t shadow, depthraw;  // per-sampler depth sampling modes (PS)
    uint32_t vshadow;
    bool operator==(const PipelineKey& o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
struct PipelineKeyHash {
    size_t operator()(const PipelineKey& k) const;
};

struct Device : Object {
    Device() : Object(Kind::Device) {}
    id<MTLDevice> mtl = nil;
    id<MTLCommandQueue> queue = nil;
    CAMetalLayer* layer = nil;
    uint32_t hwnd = 0;
    uint32_t pp[14] = {};  // D3DPRESENT_PARAMETERS
    uint32_t d3d9 = 0;     // guest IDirect3D9

    std::recursive_mutex lock;
    State st;
    bool rt_dirty = true;  // render targets changed: need a new encoder

    // Frame/command state
    id<MTLCommandBuffer> cmd = nil;
    id<MTLRenderCommandEncoder> enc = nil;
    uint64_t frame = 1;
    std::atomic<uint64_t> completed{0};
    dispatch_semaphore_t inflight;

    // Pending clear for the next render pass.
    bool clear_color = false, clear_depth = false, clear_stencil = false;
    float clear_rgba[4] = {};
    float clear_z = 1.0f;
    uint32_t clear_s = 0;

    // Encoder state cache (what's bound in `enc`)
    id<MTLRenderPipelineState> bound_pipe = nil;
    id<MTLDepthStencilState> bound_dss = nil;

    Surface* backbuffer = nullptr;
    Surface* auto_ds = nullptr;

    std::unordered_map<PipelineKey, id<MTLRenderPipelineState>, PipelineKeyHash> pipelines;
    // Pipelines being built in the background (render thread), and finished ones waiting to be
    // picked up (filled by Metal's completion handlers).
    std::unordered_set<PipelineKey, PipelineKeyHash> pipelines_pending;
    std::mutex ready_lock;
    std::vector<std::pair<PipelineKey, id<MTLRenderPipelineState>>> pipelines_ready;
    std::atomic<bool> have_ready{false};
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> dss_cache;
    std::unordered_map<uint64_t, id<MTLSamplerState>> sampler_cache;
    UploadRing ring;
    id<MTLBuffer> default_attribs = nil;  // float4(0,0,0,1) / (1,1,1,1) for missing vertex inputs
    id<MTLTexture> dummy_tex2d = nil, dummy_cube = nil, dummy_3d = nil, dummy_depth = nil;
    id<MTLRenderPipelineState> present_pipe = nil;
    id<MTLSamplerState> present_sampler = nil;
    id<MTLFXSpatialScaler> fx_scaler = nil;  // MetalFX upscaler (rebuilt when sizes change)
    id<MTLTexture> fx_out = nil;
    uint32_t fx_in_w = 0, fx_in_h = 0, fx_out_w = 0, fx_out_h = 0;
    MTLPixelFormat fx_fmt = MTLPixelFormatInvalid;
    uint32_t next_shader_id = 1;

    // Statistics
    uint32_t draws_this_frame = 0, last_frame_draws = 0;


    // Frame debugging (--dump-frame N): every pass's colour target is saved as a PNG.
    struct DumpedPass {
        id<MTLTexture> copy;
        std::string desc;
    };
    std::vector<DumpedPass> dumped;
    uint32_t pass_draws = 0;
    id<MTLTexture> pass_rt = nil;
    uint32_t pass_index = 0;
};

Device* device();  // the (single) device

// Upload `size` bytes; returns the buffer and offset holding a copy.
id<MTLBuffer> upload(Device* d, const void* data, uint32_t size, uint32_t* offset_out, uint32_t align = 256);
void end_encoder(Device* d);
void flush(Device* d, bool wait);  // commit current command buffer (and optionally wait)
id<MTLCommandBuffer> command_buffer(Device* d);

// Object factories shared between files.
Surface* make_surface(Device* d, uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool, bool own_texture);
uint32_t vt_surface();
uint32_t vt_texture();
uint32_t vt_cube();
uint32_t vt_volume();
uint32_t vt_vbuf();
uint32_t vt_ibuf();
uint32_t vt_decl();
uint32_t vt_vshader();
uint32_t vt_pshader();
uint32_t vt_query();
uint32_t vt_stateblock();
uint32_t vt_swapchain();
void upload_surface(Device* d, Surface* s);  // copy a surface's lock buffer into its texture
id<MTLTexture> sampling_view(Texture* t, bool srgb);
void upload_from(Device* d, Surface* dst, uint32_t src_mem, uint32_t src_pitch);
uint32_t surface_cpu_storage(Surface* s, uint32_t* pitch);  // SYSTEMMEM storage or 0
void ensure_cpu_storage(Surface* s);

}  // namespace d3d
