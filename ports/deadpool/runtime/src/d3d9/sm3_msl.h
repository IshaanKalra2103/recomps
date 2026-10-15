// Direct3D 9 shader bytecode (vs/ps 2.0-3.0) -> Metal Shading Language.
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace sm3 {

enum Usage : uint8_t {
    POSITION = 0, BLENDWEIGHT = 1, BLENDINDICES = 2, NORMAL = 3, PSIZE = 4, TEXCOORD = 5, TANGENT = 6,
    BINORMAL = 7, TESSFACTOR = 8, POSITIONT = 9, COLOR = 10, FOG = 11, DEPTH = 12, SAMPLE = 13
};

struct IoReg {
    uint8_t usage, index, reg;  // semantic + register number (v# for VS inputs, o#/v# otherwise)
    uint8_t mask;               // components written/read
};

enum class TexType : uint8_t { Tex2D, Cube, Volume };

struct ShaderInfo {
    bool pixel = false;
    int major = 0, minor = 0;
    std::vector<IoReg> inputs;   // VS: vertex attributes; PS: interpolated inputs
    std::vector<IoReg> outputs;  // VS outputs (PS outputs are oC#/oDepth)
    uint32_t samplers_used = 0;  // bitmask
    TexType sampler_type[16] = {};
    uint32_t color_outputs = 0;  // PS: bitmask of oC#
    bool writes_depth = false;
    bool uses_vpos = false, uses_vface = false;
    int max_const = -1;          // highest float constant referenced (-1: none)
    bool relative_consts = false;
    std::string error;
};

// Options that change generated code (part of the pipeline cache key).
struct Variant {
    uint8_t alpha_func = 8;  // D3DCMP_ALWAYS = no alpha test
    uint16_t srgb_write = 0;
    uint16_t shadow_samplers = 0;  // depth textures sampled with hardware compare (D24/D16)
    uint16_t depth_samplers = 0;   // depth textures sampled for raw depth (INTZ)
    // VS: semantics (usage << 8 | index) the PS reads that this VS does not write (output 0).
    std::vector<uint16_t> extra_vs_outputs;
};

bool parse(const uint32_t* code, size_t max_words, ShaderInfo* info, size_t* words_out);

// Generate MSL. Function names are "vs_main"/"ps_main". The VS output / PS input structs use
// [[user(...)]] names derived from semantics so any VS links with any PS.
std::string to_msl(const uint32_t* code, size_t words, const ShaderInfo& info, const Variant& v);

std::string semantic_name(uint8_t usage, uint8_t index);

}  // namespace sm3
