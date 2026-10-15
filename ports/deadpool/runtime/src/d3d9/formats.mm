#include "formats.h"

#include <stdio.h>

#include <unordered_map>

namespace d3d {
namespace {

constexpr MTLTextureSwizzleChannels kRRR1 = {MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                             MTLTextureSwizzleOne};
constexpr MTLTextureSwizzleChannels kRRRG = {MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                             MTLTextureSwizzleGreen};
constexpr MTLTextureSwizzleChannels kRGB1 = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                             MTLTextureSwizzleOne};

std::unordered_map<uint32_t, FormatInfo> build() {
    std::unordered_map<uint32_t, FormatInfo> m;
    auto add = [&](uint32_t f, MTLPixelFormat p, uint8_t bytes) -> FormatInfo& {
        FormatInfo& i = m[f];
        i.mtl = p;
        i.bytes = bytes;
        return i;
    };
    add(FMT_A8R8G8B8, MTLPixelFormatBGRA8Unorm, 4).srgb_capable = true;
    {
        auto& i = add(FMT_X8R8G8B8, MTLPixelFormatBGRA8Unorm, 4);
        i.srgb_capable = true;
        i.swizzle = kRGB1;
        i.swizzled = true;
    }
    add(FMT_A8B8G8R8, MTLPixelFormatRGBA8Unorm, 4).srgb_capable = true;
    {
        auto& i = add(FMT_X8B8G8R8, MTLPixelFormatRGBA8Unorm, 4);
        i.swizzle = kRGB1;
        i.swizzled = true;
    }
    add(FMT_R5G6B5, MTLPixelFormatB5G6R5Unorm, 2);
    {
        auto& i = add(FMT_R8G8B8, MTLPixelFormatBGRA8Unorm, 4);
        i.conv = Conv::RGB24_to_BGRA8;
        i.guest_bytes = 3;
    }
    {
        auto& i = add(FMT_A1R5G5B5, MTLPixelFormatRGBA8Unorm, 4);
        i.conv = Conv::A1R5G5B5_to_RGBA8;
        i.guest_bytes = 2;
    }
    {
        auto& i = add(FMT_X1R5G5B5, MTLPixelFormatRGBA8Unorm, 4);
        i.conv = Conv::X1R5G5B5_to_RGBA8;
        i.guest_bytes = 2;
    }
    {
        auto& i = add(FMT_A4R4G4B4, MTLPixelFormatRGBA8Unorm, 4);
        i.conv = Conv::A4R4G4B4_to_RGBA8;
        i.guest_bytes = 2;
    }
    add(FMT_A8, MTLPixelFormatA8Unorm, 1);
    {
        auto& i = add(FMT_L8, MTLPixelFormatR8Unorm, 1);
        i.swizzle = kRRR1;
        i.swizzled = true;
    }
    {
        auto& i = add(FMT_A8L8, MTLPixelFormatRG8Unorm, 2);
        i.swizzle = kRRRG;
        i.swizzled = true;
    }
    {
        auto& i = add(FMT_L16, MTLPixelFormatR16Unorm, 2);
        i.swizzle = kRRR1;
        i.swizzled = true;
    }
    add(FMT_V8U8, MTLPixelFormatRG8Snorm, 2);
    add(FMT_Q8W8V8U8, MTLPixelFormatRGBA8Snorm, 4);
    add(FMT_G16R16, MTLPixelFormatRG16Unorm, 4);
    add(FMT_A16B16G16R16, MTLPixelFormatRGBA16Unorm, 8);
    add(FMT_Q16W16V16U16, MTLPixelFormatRGBA16Snorm, 8);
    add(FMT_A2R10G10B10, MTLPixelFormatBGR10A2Unorm, 4);
    add(FMT_A2B10G10R10, MTLPixelFormatRGB10A2Unorm, 4);
    add(FMT_R16F, MTLPixelFormatR16Float, 2);
    add(FMT_G16R16F, MTLPixelFormatRG16Float, 4);
    add(FMT_A16B16G16R16F, MTLPixelFormatRGBA16Float, 8);
    add(FMT_R32F, MTLPixelFormatR32Float, 4);
    add(FMT_G32R32F, MTLPixelFormatRG32Float, 8);
    add(FMT_A32B32G32R32F, MTLPixelFormatRGBA32Float, 16);
    auto bc = [&](uint32_t f, MTLPixelFormat p, uint8_t bytes) {
        auto& i = add(f, p, bytes);
        i.block = 4;
        i.srgb_capable = true;
    };
    bc(FMT_DXT1, MTLPixelFormatBC1_RGBA, 8);
    bc(FMT_DXT2, MTLPixelFormatBC2_RGBA, 16);
    bc(FMT_DXT3, MTLPixelFormatBC2_RGBA, 16);
    bc(FMT_DXT4, MTLPixelFormatBC3_RGBA, 16);
    bc(FMT_DXT5, MTLPixelFormatBC3_RGBA, 16);
    bc(FMT_ATI1, MTLPixelFormatBC4_RUnorm, 8);
    bc(FMT_ATI2, MTLPixelFormatBC5_RGUnorm, 16);
    m[FMT_ATI1].srgb_capable = m[FMT_ATI2].srgb_capable = false;
    auto depth = [&](uint32_t f, MTLPixelFormat p, uint8_t bytes, bool stencil) {
        auto& i = add(f, p, bytes);
        i.depth = true;
        i.stencil = stencil;
    };
    depth(FMT_D16, MTLPixelFormatDepth16Unorm, 2, false);
    depth(FMT_D16_LOCKABLE, MTLPixelFormatDepth16Unorm, 2, false);
    depth(FMT_D24S8, MTLPixelFormatDepth32Float_Stencil8, 4, true);
    depth(FMT_D24X8, MTLPixelFormatDepth32Float_Stencil8, 4, true);
    depth(FMT_D24FS8, MTLPixelFormatDepth32Float_Stencil8, 4, true);
    depth(FMT_D32, MTLPixelFormatDepth32Float, 4, false);
    depth(FMT_D32F_LOCKABLE, MTLPixelFormatDepth32Float, 4, false);
    depth(FMT_INTZ, MTLPixelFormatDepth32Float_Stencil8, 4, true);
    // NULL render target: depth-only rendering; we never create a colour texture for it.
    add(FMT_NULL, MTLPixelFormatInvalid, 0);
    return m;
}

}  // namespace

const FormatInfo* format_info(uint32_t fmt) {
    static const std::unordered_map<uint32_t, FormatInfo> table = build();
    auto it = table.find(fmt);
    return it == table.end() ? nullptr : &it->second;
}

MTLPixelFormat srgb_variant(MTLPixelFormat f) {
    switch (f) {
        case MTLPixelFormatBGRA8Unorm: return MTLPixelFormatBGRA8Unorm_sRGB;
        case MTLPixelFormatRGBA8Unorm: return MTLPixelFormatRGBA8Unorm_sRGB;
        case MTLPixelFormatBC1_RGBA: return MTLPixelFormatBC1_RGBA_sRGB;
        case MTLPixelFormatBC2_RGBA: return MTLPixelFormatBC2_RGBA_sRGB;
        case MTLPixelFormatBC3_RGBA: return MTLPixelFormatBC3_RGBA_sRGB;
        default: return f;
    }
}

uint32_t pitch_for(uint32_t fmt, uint32_t w) {
    const FormatInfo* i = format_info(fmt);
    if (!i) return w * 4;
    if (i->block > 1) return ((w + 3) / 4) * i->bytes;
    return w * (i->guest_bytes ? i->guest_bytes : i->bytes);
}

uint32_t rows_for(uint32_t fmt, uint32_t h) {
    const FormatInfo* i = format_info(fmt);
    if (i && i->block > 1) return (h + 3) / 4;
    return h;
}

uint32_t level_size(uint32_t fmt, uint32_t w, uint32_t h) { return pitch_for(fmt, w) * rows_for(fmt, h); }

const char* format_name(uint32_t fmt) {
    static char buf[16];
    if (fmt > 0xFFFF) {
        snprintf(buf, sizeof buf, "%c%c%c%c", fmt & 0xFF, (fmt >> 8) & 0xFF, (fmt >> 16) & 0xFF, fmt >> 24);
    } else {
        snprintf(buf, sizeof buf, "%u", fmt);
    }
    return buf;
}

}  // namespace d3d
