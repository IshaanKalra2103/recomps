// Internal model of the Direct3D 9 implementation on Metal.
#pragma once

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdint.h>

#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../dispatch.h"
#include "../mem.h"
#include "formats.h"
#include "sm3_msl.h"

namespace d3d {

constexpr uint32_t D3D_OK = 0;
constexpr uint32_t D3DERR_INVALIDCALL = 0x8876086Cu;
constexpr uint32_t D3DERR_NOTAVAILABLE = 0x8876086Au;
constexpr uint32_t D3DERR_NOTFOUND = 0x88760866u;
constexpr uint32_t D3DERR_OUTOFVIDEOMEMORY = 0x8876017Cu;
constexpr uint32_t S_FALSE = 1;
constexpr uint32_t E_NOINTERFACE = 0x80004002u;

enum class Kind : uint8_t {
    Device, Surface, Texture, CubeTexture, VolumeTexture, VertexBuffer, IndexBuffer, VertexDecl, VertexShader,
    PixelShader, Query, StateBlock, SwapChain, Direct3D
};

// Every guest-visible object: guest memory holds [vtable][refcount][kind]; host state below.
struct Object {
    virtual ~Object() = default;
    uint32_t guest = 0;
    Kind kind;
    explicit Object(Kind k) : kind(k) {}
};

struct Texture;

struct Surface : Object {
    Surface() : Object(Kind::Surface) {}
    Texture* container = nullptr;  // null for standalone surfaces (RT/DS/offscreen)
    uint32_t level = 0, face = 0;
    id<MTLTexture> tex = nil;      // the Metal texture holding this surface (container's or own)
    uint32_t fmt = 0, w = 0, h = 0, usage = 0, pool = 0, msaa = 0;
    bool lockable = false;
    // Lock state
    uint32_t lock_mem = 0, lock_pitch = 0;
    int32_t lock_x = 0, lock_y = 0, lock_w = 0, lock_h = 0;
    bool locked = false, lock_readonly = false;
    uint32_t sysmem = 0;  // persistent guest copy for D3DPOOL_SYSTEMMEM surfaces
    bool is_backbuffer = false;
};

struct Texture : Object {
    explicit Texture(Kind k) : Object(k) {}
    id<MTLTexture> tex = nil;
    id<MTLTexture> srgb_view = nil;
    uint32_t fmt = 0, w = 0, h = 0, d = 1, levels = 1, usage = 0, pool = 0;
    std::vector<Surface*> surfaces;  // face-major: face * levels + level
    const FormatInfo* fi = nullptr;
    bool depth = false;
    uint32_t lod = 0;
};

struct Buffer : Object {
    explicit Buffer(Kind k) : Object(k) {}
    uint32_t size = 0, usage = 0, fmt = 0, pool = 0, fvf = 0;
    uint32_t mem = 0;        // current backing (guest memory, page aligned)
    uint32_t mem_size = 0;   // allocation size (multiple of host page size)
    id<MTLBuffer> mtl = nil; // no-copy view of `mem`
    uint64_t last_use = 0;   // frame number of the last draw that used this backing
    struct Backing {
        uint32_t mem, size;
        id<MTLBuffer> mtl;
        uint64_t last_use;
    };
    std::vector<Backing> spare;  // recycled DISCARD backings
    bool locked = false;
};

struct VertexElement {
    uint16_t stream, offset;
    uint8_t type, method, usage, usage_index;
};

struct VertexDecl : Object {
    VertexDecl() : Object(Kind::VertexDecl) {}
    std::vector<VertexElement> elems;
    uint32_t guest_copy = 0;
    uint64_t hash = 0;
    uint32_t ff_fvf = 0;  // FVF equivalent for fixed-function draws (0 = not usable)
};

struct Shader : Object {
    explicit Shader(Kind k) : Object(k) {}
    std::vector<uint32_t> code;
    sm3::ShaderInfo info;
    uint64_t hash = 0;
    uint32_t sid = 0;
    std::unordered_map<std::string, id<MTLFunction>> functions;  // variant key -> function
    std::unordered_map<std::string, std::string> pending_src;      // variants compiling in the background
    bool failed = false;
};

struct Query : Object {
    Query() : Object(Kind::Query) {}
    uint32_t type = 0;
    bool issued = false;
    uint64_t frame = 0;
    int32_t visibility_slot = -1;
};

struct Viewport {
    uint32_t x, y, w, h;
    float minz, maxz;
};

// All state that SetRenderState/SetSamplerState/... can change.
struct State {
    uint32_t rs[256];
    uint32_t ss[20][14];
    Texture* tex[20];
    struct Stream {
        Buffer* buf = nullptr;
        uint32_t offset = 0, stride = 0, freq = 1;
    } streams[16];
    Buffer* indices = nullptr;
    VertexDecl* decl = nullptr;
    Shader* vs = nullptr;
    Shader* ps = nullptr;
    float vsf[256][4];
    int32_t vsi[16][4];
    int32_t vsb[16];
    float psf[224][4];
    int32_t psi[16][4];
    int32_t psb[16];
    Viewport vp;
    int32_t scissor[4];
    Surface* rt[4] = {};
    Surface* ds = nullptr;
    uint32_t fvf = 0;
    uint32_t tss[8][33];      // texture stage states (fixed-function pixel pipeline)
    float world[16], view[16], proj[16];
};

uint32_t guest_new(Object* o, uint32_t vtable);
Object* host_of(uint32_t guest);
template <typename T>
T* as(uint32_t guest) {
    return static_cast<T*>(host_of(guest));
}
uint32_t add_ref(uint32_t guest);
uint32_t release(uint32_t guest);

}  // namespace d3d
