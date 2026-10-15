// D3DFORMAT <-> Metal pixel formats.
#pragma once

#import <Metal/Metal.h>
#include <stdint.h>

namespace d3d {

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) | ((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
}

enum : uint32_t {
    FMT_UNKNOWN = 0, FMT_R8G8B8 = 20, FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24,
    FMT_A1R5G5B5 = 25, FMT_A4R4G4B4 = 26, FMT_A8 = 28, FMT_A2B10G10R10 = 31, FMT_A8B8G8R8 = 32, FMT_X8B8G8R8 = 33,
    FMT_G16R16 = 34, FMT_A2R10G10B10 = 35, FMT_A16B16G16R16 = 36, FMT_L8 = 50, FMT_A8L8 = 51, FMT_V8U8 = 60,
    FMT_Q8W8V8U8 = 63, FMT_D16_LOCKABLE = 70, FMT_D32 = 71, FMT_D24S8 = 75, FMT_D24X8 = 77, FMT_D16 = 80,
    FMT_D32F_LOCKABLE = 82, FMT_D24FS8 = 83, FMT_L16 = 81, FMT_INDEX16 = 101, FMT_INDEX32 = 102,
    FMT_Q16W16V16U16 = 110, FMT_R16F = 111, FMT_G16R16F = 112, FMT_A16B16G16R16F = 113, FMT_R32F = 114,
    FMT_G32R32F = 115, FMT_A32B32G32R32F = 116,
    FMT_DXT1 = fourcc('D', 'X', 'T', '1'), FMT_DXT2 = fourcc('D', 'X', 'T', '2'), FMT_DXT3 = fourcc('D', 'X', 'T', '3'),
    FMT_DXT4 = fourcc('D', 'X', 'T', '4'), FMT_DXT5 = fourcc('D', 'X', 'T', '5'), FMT_ATI1 = fourcc('A', 'T', 'I', '1'),
    FMT_ATI2 = fourcc('A', 'T', 'I', '2'), FMT_INTZ = fourcc('I', 'N', 'T', 'Z'), FMT_NULL = fourcc('N', 'U', 'L', 'L'),
    FMT_DF24 = fourcc('D', 'F', '2', '4'), FMT_DF16 = fourcc('D', 'F', '1', '6'), FMT_RAWZ = fourcc('R', 'A', 'W', 'Z'),
};

enum class Conv : uint8_t { None, RGB24_to_BGRA8, A1R5G5B5_to_RGBA8, X1R5G5B5_to_RGBA8, A4R4G4B4_to_RGBA8 };

struct FormatInfo {
    MTLPixelFormat mtl = MTLPixelFormatInvalid;
    uint8_t block = 1;        // block width/height in pixels (4 for BC)
    uint8_t bytes = 4;        // bytes per pixel, or per block for compressed formats
    bool depth = false, stencil = false;
    bool srgb_capable = false;
    MTLTextureSwizzleChannels swizzle = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                         MTLTextureSwizzleAlpha};
    bool swizzled = false;
    Conv conv = Conv::None;   // CPU conversion on upload (guest layout != Metal layout)
    uint8_t guest_bytes = 0;  // bytes per pixel in guest memory when converted
};

const FormatInfo* format_info(uint32_t fmt);  // nullptr if unsupported
MTLPixelFormat srgb_variant(MTLPixelFormat f);
uint32_t pitch_for(uint32_t fmt, uint32_t width);       // guest row pitch (rows of blocks for BC)
uint32_t rows_for(uint32_t fmt, uint32_t height);       // number of pitch-rows
uint32_t level_size(uint32_t fmt, uint32_t w, uint32_t h);
const char* format_name(uint32_t fmt);

}  // namespace d3d
