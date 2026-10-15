// Fixed-function pipeline emulation (FVF vertex processing, texture stage states).
#pragma once

#import <Metal/Metal.h>

#include <string>
#include <vector>

#include "d3d9_internal.h"

namespace d3d {

struct FvfLayout {
    bool rhw = false;
    uint32_t pos_offset = 0, pos_comps = 3;
    int normal = -1, diffuse = -1, specular = -1;
    int tex[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    uint32_t tex_dims[8] = {};
    uint32_t stride = 0;
};

FvfLayout fvf_layout(uint32_t fvf);
// The FVF equivalent of a declaration used for fixed-function vertex processing (no vertex
// shader), or 0 if it has elements fixed function cannot consume. Offsets and formats still come
// from the declaration itself (ff_apply_decl in device.mm).
uint32_t decl_fvf(const std::vector<VertexElement>& elems);
void ff_vertex_descriptor(MTLVertexDescriptor* vd, uint32_t fvf, uint32_t stride);
std::string ff_vertex_msl(uint32_t fvf);
std::vector<uint16_t> ff_vertex_outputs();  // semantics written: COLOR0-1, TEXCOORD0-7

std::string ff_pixel_key(const State& s, uint32_t textures_bound);
std::string ff_pixel_msl(const State& s, uint32_t textures_bound);
std::vector<uint16_t> ff_pixel_inputs();

}  // namespace d3d
