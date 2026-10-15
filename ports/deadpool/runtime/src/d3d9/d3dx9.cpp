// d3dx9_43!D3DXCompileShader: there is no HLSL compiler here. The game compiles exactly two
// shaders at run time -- the Bink SDK's YUV->RGB(A) pixel shaders -- so we recognise those and
// return equivalent hand-assembled ps_2_0 bytecode.
#include <string.h>

#include <string>
#include <vector>

#include "../com.h"
#include "../hle.h"

namespace {

// ps_2_0
//   dcl t0.xy ; dcl_2d s0..s2 (s3)
//   texld r0, t0, s0 ; texld r1, t0, s1 ; texld r2, t0, s2 (; texld r5, t0, s3)
//   mov r3.x, r0.x ; mov r3.y, r1.x ; mov r3.z, r2.x ; mov r3.w, c3.x
//   dp4 r4.x, c0, r3 ; dp4 r4.y, c1, r3 ; dp4 r4.z, c2, r3
//   mov r4.w, c3.w   |   mul r4.w, r5.x, c3.w
//   mov oC0, r4
std::vector<uint32_t> bink_shader(bool alpha) {
    std::vector<uint32_t> t = {0xFFFF0200, 0x0200001F, 0x80000000, 0xB0030000};
    int samplers = alpha ? 4 : 3;
    for (int i = 0; i < samplers; i++) {
        t.insert(t.end(), {0x0200001F, 0x90000000, 0xA00F0800u + (uint32_t)i});
    }
    const uint32_t texregs[4] = {0, 1, 2, 5};
    for (int i = 0; i < samplers; i++) {
        t.insert(t.end(), {0x03000042, 0x800F0000u + texregs[i], 0xB0E40000, 0xA0E40800u + (uint32_t)i});
    }
    t.insert(t.end(), {0x02000001, 0x80010003, 0x80000000});  // mov r3.x, r0.x
    t.insert(t.end(), {0x02000001, 0x80020003, 0x80000001});  // mov r3.y, r1.x
    t.insert(t.end(), {0x02000001, 0x80040003, 0x80000002});  // mov r3.z, r2.x
    t.insert(t.end(), {0x02000001, 0x80080003, 0xA0000003});  // mov r3.w, c3.x
    t.insert(t.end(), {0x03000009, 0x80010004, 0xA0E40000, 0x80E40003});  // dp4 r4.x, c0, r3
    t.insert(t.end(), {0x03000009, 0x80020004, 0xA0E40001, 0x80E40003});  // dp4 r4.y, c1, r3
    t.insert(t.end(), {0x03000009, 0x80040004, 0xA0E40002, 0x80E40003});  // dp4 r4.z, c2, r3
    if (alpha) t.insert(t.end(), {0x03000005, 0x80080004, 0x80000005, 0xA0FF0003});  // mul r4.w, r5.x, c3.w
    else t.insert(t.end(), {0x02000001, 0x80080004, 0xA0FF0003});                      // mov r4.w, c3.w
    t.insert(t.end(), {0x02000001, 0x800F0800, 0x80E40004});  // mov oC0, r4
    t.push_back(0x0000FFFF);
    return t;
}

struct Blob {
    uint32_t data = 0, size = 0;
};
com::Registry<Blob> g_blobs;

void Buf_QueryInterface(Ctx* c) {
    G32(ARG(2)) = ARG(0);
    g_blobs.add_ref(ARG(0));
    RET_STD(3, 0);
}
void Buf_AddRef(Ctx* c) { RET_STD(1, g_blobs.add_ref(ARG(0))); }
void Buf_Release(Ctx* c) {
    Blob* b = g_blobs.get(ARG(0));
    uint32_t data = b ? b->data : 0;
    uint32_t n = g_blobs.release(ARG(0));
    if (n == 0 && data) mem::gfree(data);
    RET_STD(1, n);
}
void Buf_GetBufferPointer(Ctx* c) {
    Blob* b = g_blobs.get(ARG(0));
    RET_STD(1, b ? b->data : 0);
}
void Buf_GetBufferSize(Ctx* c) {
    Blob* b = g_blobs.get(ARG(0));
    RET_STD(1, b ? b->size : 0);
}

uint32_t make_blob(const void* data, uint32_t size) {
    static uint32_t vt = com::make_vtable("ID3DXBuffer", {{"QueryInterface", Buf_QueryInterface},
        {"AddRef", Buf_AddRef}, {"Release", Buf_Release}, {"GetBufferPointer", Buf_GetBufferPointer},
        {"GetBufferSize", Buf_GetBufferSize}});
    auto* b = new Blob();
    b->size = size;
    b->data = mem::galloc(size);
    memcpy(g_mem + b->data, data, size);
    return g_blobs.create(vt, b);
}

}  // namespace

HLE(d3dx9_43, D3DXCompileShader) {
    // (pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable)
    std::string src((const char*)g_mem + ARG(0), ARG(1));
    if (ARG(8)) G32(ARG(8)) = 0;
    if (ARG(9)) G32(ARG(9)) = 0;
    bool bink = src.find("tor") != std::string::npos && src.find("tob") != std::string::npos &&
                src.find("consts") != std::string::npos;
    if (bink && ARG(7)) {
        bool alpha = src.find("tex3") != std::string::npos;
        auto code = bink_shader(alpha);
        G32(ARG(7)) = make_blob(code.data(), (uint32_t)code.size() * 4);
        RET_STD(10, 0);
    }
    LOG("D3DXCompileShader(%s, %s): unknown shader source (%u bytes) - no HLSL compiler available",
        GSTR(ARG(4)).c_str(), GSTR(ARG(5)).c_str(), ARG(1));
    if (ARG(7)) G32(ARG(7)) = 0;
    RET_STD(10, 0x80004005u);
}
