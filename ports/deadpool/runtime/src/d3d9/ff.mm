// Fixed-function emulation: Metal shaders generated from the FVF code (vertex side) and the
// texture stage states (pixel side). Used when no vertex and/or pixel shader is bound, e.g. by
// the Bink movie player and some UI paths.
#include "ff.h"

#include <sstream>

#include "../log.h"
#include "sm3_msl.h"

namespace d3d {
namespace {

constexpr uint32_t FVF_XYZ = 0x002, FVF_XYZRHW = 0x004, FVF_POSMASK = 0x400E, FVF_NORMAL = 0x010,
                   FVF_PSIZE = 0x020, FVF_DIFFUSE = 0x040, FVF_SPECULAR = 0x080;

uint32_t tex_count(uint32_t fvf) { return (fvf >> 8) & 0xF; }
uint32_t tex_dims(uint32_t fvf, uint32_t i) {
    switch ((fvf >> (16 + 2 * i)) & 3) {
        case 1: return 3;
        case 2: return 4;
        case 3: return 1;
        default: return 2;
    }
}

const char* kFloatN[5] = {"", "float", "float2", "float3", "float4"};

}  // namespace

FvfLayout fvf_layout(uint32_t fvf) {
    FvfLayout l;
    uint32_t off = 0;
    uint32_t pos = fvf & FVF_POSMASK;
    l.rhw = pos == FVF_XYZRHW;
    l.pos_offset = 0;
    l.pos_comps = l.rhw ? 4 : 3;
    off = l.rhw ? 16 : 12;
    if (pos >= 0x6 && pos <= 0xE && !l.rhw) off += 4 * ((pos - 4) / 2);  // XYZB1..5 blend weights
    if (fvf & FVF_NORMAL) {
        l.normal = (int)off;
        off += 12;
    }
    if (fvf & FVF_PSIZE) off += 4;
    if (fvf & FVF_DIFFUSE) {
        l.diffuse = (int)off;
        off += 4;
    }
    if (fvf & FVF_SPECULAR) {
        l.specular = (int)off;
        off += 4;
    }
    for (uint32_t i = 0; i < tex_count(fvf) && i < 8; i++) {
        l.tex[i] = (int)off;
        l.tex_dims[i] = tex_dims(fvf, i);
        off += 4 * l.tex_dims[i];
    }
    l.stride = off;
    return l;
}

// D3DDECLUSAGE: POSITION 0, NORMAL 3, TEXCOORD 5, POSITIONT 9, COLOR 10.
// D3DDECLTYPE FLOAT1..4 = 0..3, D3DCOLOR = 4.
uint32_t decl_fvf(const std::vector<VertexElement>& elems) {
    uint32_t fvf = 0, ntex = 0;
    for (auto& e : elems) {
        if (e.stream != 0) return 0;
        switch (e.usage) {
            case 0: if (e.usage_index == 0) fvf |= FVF_XYZ; break;
            case 9: fvf |= FVF_XYZRHW; break;
            case 3: if (e.usage_index == 0) fvf |= FVF_NORMAL; break;
            case 10:
                if (e.usage_index == 0) fvf |= FVF_DIFFUSE;
                else if (e.usage_index == 1) fvf |= FVF_SPECULAR;
                break;
            case 5: {
                if (e.usage_index >= 8 || e.type > 3) return 0;
                static const uint32_t size_bits[4] = {3, 0, 1, 2};  // FLOAT1..4 -> D3DFVF_TEXCOORDSIZEn
                fvf |= size_bits[e.type] << (16 + 2 * e.usage_index);
                ntex = std::max(ntex, (uint32_t)e.usage_index + 1);
                break;
            }
            default: break;  // blend weights, psize, tangents...: ignored by our FF pipeline
        }
    }
    if ((fvf & (FVF_XYZ | FVF_XYZRHW)) == (FVF_XYZ | FVF_XYZRHW)) fvf &= ~FVF_XYZ;
    if (!(fvf & (FVF_XYZ | FVF_XYZRHW))) return 0;
    return fvf | (ntex << 8);
}

void ff_vertex_descriptor(MTLVertexDescriptor* vd, uint32_t fvf, uint32_t stride) {
    FvfLayout l = fvf_layout(fvf);
    vd.attributes[0].format = l.rhw ? MTLVertexFormatFloat4 : MTLVertexFormatFloat3;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    if (l.normal >= 0) {
        vd.attributes[1].format = MTLVertexFormatFloat3;
        vd.attributes[1].offset = (NSUInteger)l.normal;
        vd.attributes[1].bufferIndex = 0;
    }
    if (l.diffuse >= 0) {
        vd.attributes[2].format = MTLVertexFormatUChar4Normalized_BGRA;
        vd.attributes[2].offset = (NSUInteger)l.diffuse;
        vd.attributes[2].bufferIndex = 0;
    }
    if (l.specular >= 0) {
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized_BGRA;
        vd.attributes[3].offset = (NSUInteger)l.specular;
        vd.attributes[3].bufferIndex = 0;
    }
    static const MTLVertexFormat f[5] = {MTLVertexFormatInvalid, MTLVertexFormatFloat, MTLVertexFormatFloat2,
                                         MTLVertexFormatFloat3, MTLVertexFormatFloat4};
    for (int i = 0; i < 8; i++) {
        if (l.tex[i] < 0) continue;
        vd.attributes[4 + i].format = f[l.tex_dims[i]];
        vd.attributes[4 + i].offset = (NSUInteger)l.tex[i];
        vd.attributes[4 + i].bufferIndex = 0;
    }
    vd.layouts[0].stride = stride ? stride : l.stride;
}

std::string ff_vertex_msl(uint32_t fvf) {
    FvfLayout l = fvf_layout(fvf);
    std::ostringstream o;
    o << "#include <metal_stdlib>\nusing namespace metal;\n";
    o << "struct FF { float4x4 wvp; float4 vp; float4 pixel_offset; };\n";
    o << "struct VIn {\n  " << (l.rhw ? "float4" : "float3") << " pos [[attribute(0)]];\n";
    if (l.normal >= 0) o << "  float3 normal [[attribute(1)]];\n";
    if (l.diffuse >= 0) o << "  float4 diffuse [[attribute(2)]];\n";
    if (l.specular >= 0) o << "  float4 specular [[attribute(3)]];\n";
    for (int i = 0; i < 8; i++)
        if (l.tex[i] >= 0) o << "  " << kFloatN[l.tex_dims[i]] << " t" << i << " [[attribute(" << 4 + i << ")]];\n";
    o << "};\nstruct VOut {\n  float4 pos [[position]];\n  float4 COLOR0 [[user(COLOR0)]];\n  float4 COLOR1 [[user(COLOR1)]];\n";
    for (int i = 0; i < 8; i++) o << "  float4 TEXCOORD" << i << " [[user(TEXCOORD" << i << ")]];\n";
    o << "};\nvertex VOut vs_main(VIn v [[stage_in]], constant FF& K [[buffer(16)]]) {\n  VOut o;\n";
    if (l.rhw) {
        // Pretransformed screen-space vertices; D3D9 pixel centres are at integer coordinates.
        o << "  float w = v.pos.w != 0.0 ? 1.0 / v.pos.w : 1.0;\n";
        o << "  float x = (v.pos.x + 0.5) * K.vp.x - 1.0, y = 1.0 - (v.pos.y + 0.5) * K.vp.y;\n";
        o << "  o.pos = float4(x * w, y * w, v.pos.z * w, w);\n";
    } else {
        o << "  o.pos = K.wvp * float4(v.pos, 1.0);\n  o.pos.xy += K.pixel_offset.xy * o.pos.w;\n";
    }
    o << "  o.COLOR0 = " << (l.diffuse >= 0 ? "v.diffuse" : "float4(1.0)") << ";\n";
    o << "  o.COLOR1 = " << (l.specular >= 0 ? "v.specular" : "float4(0.0)") << ";\n";
    for (int i = 0; i < 8; i++) {
        if (l.tex[i] < 0) {
            o << "  o.TEXCOORD" << i << " = float4(0.0, 0.0, 0.0, 1.0);\n";
            continue;
        }
        switch (l.tex_dims[i]) {
            case 1: o << "  o.TEXCOORD" << i << " = float4(v.t" << i << ", 0.0, 0.0, 1.0);\n"; break;
            case 2: o << "  o.TEXCOORD" << i << " = float4(v.t" << i << ", 0.0, 1.0);\n"; break;
            case 3: o << "  o.TEXCOORD" << i << " = float4(v.t" << i << ", 1.0);\n"; break;
            default: o << "  o.TEXCOORD" << i << " = v.t" << i << ";\n"; break;
        }
    }
    o << "  return o;\n}\n";
    return o.str();
}

std::vector<uint16_t> ff_vertex_outputs() {
    std::vector<uint16_t> out = {(uint16_t)((sm3::COLOR << 8) | 0), (uint16_t)((sm3::COLOR << 8) | 1)};
    for (int i = 0; i < 8; i++) out.push_back((uint16_t)((sm3::TEXCOORD << 8) | i));
    return out;
}

namespace {

std::string arg_expr(uint32_t a, int stage) {
    std::string base;
    switch (a & 0xF) {
        case 0: base = "diffuse"; break;
        case 1: base = "cur"; break;
        case 2: base = "tx" + std::to_string(stage); break;
        case 3: base = "K.tfactor"; break;
        case 4: base = "specular"; break;
        case 5: base = "temp"; break;
        default: base = "float4(1.0)"; break;
    }
    if (a & 0x20) base = "float4((" + base + ").w)";   // ALPHAREPLICATE
    if (a & 0x10) base = "(1.0 - " + base + ")";       // COMPLEMENT
    return base;
}

std::string op_expr(uint32_t op, const std::string& a1, const std::string& a2, int stage) {
    std::string tx = "tx" + std::to_string(stage);
    switch (op) {
        case 2: return a1;
        case 3: return a2;
        case 4: return a1 + " * " + a2;
        case 5: return "2.0 * " + a1 + " * " + a2;
        case 6: return "4.0 * " + a1 + " * " + a2;
        case 7: return a1 + " + " + a2;
        case 8: return a1 + " + " + a2 + " - 0.5";
        case 9: return "2.0 * (" + a1 + " + " + a2 + " - 0.5)";
        case 10: return a1 + " - " + a2;
        case 11: return a1 + " + " + a2 + " * (1.0 - " + a1 + ")";
        case 12: return "mix(" + a2 + ", " + a1 + ", diffuse.w)";
        case 13: return "mix(" + a2 + ", " + a1 + ", " + tx + ".w)";
        case 14: return "mix(" + a2 + ", " + a1 + ", K.tfactor.w)";
        case 16: return "mix(" + a2 + ", " + a1 + ", cur.w)";
        case 24: return "float4(saturate(4.0 * dot((" + a1 + ").xyz - 0.5, (" + a2 + ").xyz - 0.5)))";
        default: return a1 + " * " + a2;
    }
}

}  // namespace

std::string ff_pixel_key(const State& s, uint32_t textures_bound) {
    std::string k;
    for (int i = 0; i < 8; i++) {
        uint32_t cop = s.tss[i][1];
        if (cop == 1 || cop == 0) break;  // DISABLE ends the cascade
        k += std::to_string(cop) + "," + std::to_string(s.tss[i][2]) + "," + std::to_string(s.tss[i][3]) + "," +
             std::to_string(s.tss[i][4]) + "," + std::to_string(s.tss[i][5]) + "," + std::to_string(s.tss[i][6]) +
             "," + std::to_string(s.tss[i][11] & 7) + "," + std::to_string((textures_bound >> i) & 1) + ";";
    }
    k += "a" + std::to_string(s.rs[15] ? s.rs[25] : 8);
    return k;
}

std::string ff_pixel_msl(const State& s, uint32_t textures_bound) {
    std::ostringstream o;
    o << "#include <metal_stdlib>\nusing namespace metal;\n";
    o << "struct FFP { float4 tfactor; float4 alpha_ref; };\n";
    o << "struct PIn {\n  float4 pos [[position]];\n  float4 COLOR0 [[user(COLOR0)]];\n  float4 COLOR1 [[user(COLOR1)]];\n";
    for (int i = 0; i < 8; i++) o << "  float4 TEXCOORD" << i << " [[user(TEXCOORD" << i << ")]];\n";
    o << "};\n";
    int nstages = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t cop = s.tss[i][1];
        if (cop == 1 || cop == 0) break;
        nstages++;
    }
    o << "fragment float4 ps_main(PIn in [[stage_in]], constant FFP& K [[buffer(0)]]";
    for (int i = 0; i < nstages; i++)
        o << ", texture2d<float> tex" << i << " [[texture(" << i << ")]], sampler smp" << i << " [[sampler(" << i << ")]]";
    o << ") {\n  float4 diffuse = in.COLOR0, specular = in.COLOR1, cur = in.COLOR0, temp = float4(0.0);\n";
    o << "  float4 TC[8] = {in.TEXCOORD0, in.TEXCOORD1, in.TEXCOORD2, in.TEXCOORD3, in.TEXCOORD4, in.TEXCOORD5, "
         "in.TEXCOORD6, in.TEXCOORD7};\n";
    for (int i = 0; i < nstages; i++) {
        const uint32_t* t = s.tss[i];
        if ((textures_bound >> i) & 1)
            o << "  float4 tx" << i << " = tex" << i << ".sample(smp" << i << ", TC[" << (t[11] & 7) << "].xy);\n";
        else
            o << "  float4 tx" << i << " = float4(1.0);\n";
        std::string c = op_expr(t[1], arg_expr(t[2], i), arg_expr(t[3], i), i);
        uint32_t aop = t[4] == 1 || t[4] == 0 ? 3 : t[4];  // alpha DISABLE: pass current alpha through
        std::string a = op_expr(aop, arg_expr(t[5], i), aop == 3 && (t[4] == 1 || t[4] == 0) ? "cur" : arg_expr(t[6], i), i);
        o << "  { float4 c = " << c << "; float4 a = " << a << "; cur = float4(c.xyz, a.w); }\n";
    }
    uint32_t af = s.rs[15] ? s.rs[25] : 8;
    static const char* ops[] = {"false", "false", "<", "==", "<=", ">", "!=", ">="};
    if (af == 1) o << "  discard_fragment();\n";
    else if (af < 8) o << "  if (!(cur.w " << ops[af] << " K.alpha_ref.x)) discard_fragment();\n";
    o << "  return cur;\n}\n";
    return o.str();
}

std::vector<uint16_t> ff_pixel_inputs() { return ff_vertex_outputs(); }

}  // namespace d3d
