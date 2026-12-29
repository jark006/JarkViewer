#include "AdditionalImageFormats.h"
#include "ImageBinaryReader.h"

#include "DirectXTex.h"
#include <algorithm>
#include <array>

namespace jark::formats {
using namespace detail;
namespace {

struct Pixels {
    uint32_t dxgi = 0;
    uint32_t bytes = 0;
    uint32_t block = 0;
    // 非零时把源字节转换为 RGBA8；索引 0..3 是原通道，4=0，5=255。
    std::array<uint8_t, 4> rgba{};
    bool repack = false;
    uint32_t special = 0;
    DirectX::TEX_ALPHA_MODE alphaMode = DirectX::TEX_ALPHA_MODE_UNKNOWN;
    size_t size(uint32_t w, uint32_t h) const {
        return block ? size_t((w + 3) / 4) * ((h + 3) / 4) * block : size_t(w) * h * bytes;
    }
};

Pixels packed(uint32_t bytes, std::array<uint8_t, 4> rgba, bool srgb = false) {
    return { uint32_t(srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM), bytes, 0, rgba, true };
}
Pixels direct(DXGI_FORMAT format, uint32_t bytes) { return { uint32_t(format), bytes }; }
Pixels block(DXGI_FORMAT format, uint32_t bytes,
    DirectX::TEX_ALPHA_MODE alphaMode = DirectX::TEX_ALPHA_MODE_UNKNOWN) {
    Pixels pixels{ uint32_t(format) };
    pixels.block = bytes;
    pixels.alphaMode = alphaMode;
    return pixels;
}
Pixels special(uint32_t format, uint32_t bytes, std::array<uint8_t, 4> rgba = {}) {
    auto p = packed(bytes, rgba); p.special = format; return p;
}

Pixels ktxPixels(uint32_t type, uint32_t typeSize, uint32_t format, uint32_t internal) {
    if (!type && !format) {
        require(typeSize == 1);
        switch (internal) {
        // KTX 的 RGB BC1 三色块把索引 3 解为不透明黑，DDS 需显式标记不透明。
        case 0x83f0: return block(DXGI_FORMAT_BC1_UNORM, 8, DirectX::TEX_ALPHA_MODE_OPAQUE);
        case 0x83f1: return block(DXGI_FORMAT_BC1_UNORM, 8);
        case 0x83f2: return block(DXGI_FORMAT_BC2_UNORM, 16);
        case 0x83f3: return block(DXGI_FORMAT_BC3_UNORM, 16);
        case 0x8c4c: return block(DXGI_FORMAT_BC1_UNORM_SRGB, 8, DirectX::TEX_ALPHA_MODE_OPAQUE);
        case 0x8c4d: return block(DXGI_FORMAT_BC1_UNORM_SRGB, 8);
        case 0x8c4e: return block(DXGI_FORMAT_BC2_UNORM_SRGB, 16);
        case 0x8c4f: return block(DXGI_FORMAT_BC3_UNORM_SRGB, 16);
        case 0x8dbb: return block(DXGI_FORMAT_BC4_UNORM, 8);
        case 0x8dbc: return block(DXGI_FORMAT_BC4_SNORM, 8);
        case 0x8dbd: return block(DXGI_FORMAT_BC5_UNORM, 16);
        case 0x8dbe: return block(DXGI_FORMAT_BC5_SNORM, 16);
        case 0x8e8c: return block(DXGI_FORMAT_BC7_UNORM, 16);
        case 0x8e8d: return block(DXGI_FORMAT_BC7_UNORM_SRGB, 16);
        case 0x8e8e: return block(DXGI_FORMAT_BC6H_SF16, 16);
        case 0x8e8f: return block(DXGI_FORMAT_BC6H_UF16, 16);
        default: throw InvalidImage(); // ETC/EAC/ASTC 不属于 DirectXTex 的 BC 解码链。
        }
    }
    bool srgb = internal == 0x8c40 || internal == 0x8c41 || internal == 0x8c42 || internal == 0x8c43;
    if (type == 0x1401 && typeSize == 1) { // GL_UNSIGNED_BYTE
        switch (format) {
        case 0x1908: return packed(4, { 0, 1, 2, 3 }, srgb);
        case 0x80e1: return packed(4, { 2, 1, 0, 3 }, srgb);
        case 0x1907: return packed(3, { 0, 1, 2, 5 }, srgb);
        case 0x80e0: return packed(3, { 2, 1, 0, 5 }, srgb);
        case 0x1909: return packed(1, { 0, 0, 0, 5 }); // luminance
        case 0x190a: return packed(2, { 0, 0, 0, 1 });
        case 0x1903: return packed(1, { 0, 4, 4, 5 }); // red
        case 0x8227: return packed(2, { 0, 1, 4, 5 });
        case 0x1906: return packed(1, { 5, 5, 5, 0 });
        }
    }
    if (format == 0x1908 && type == 0x140b && typeSize == 2) return direct(DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
    if (format == 0x1908 && type == 0x1403 && typeSize == 2) return direct(DXGI_FORMAT_R16G16B16A16_UNORM, 8);
    if (format == 0x1908 && type == 0x1406 && typeSize == 4) return direct(DXGI_FORMAT_R32G32B32A32_FLOAT, 16);
    if (format == 0x1903 && type == 0x1406 && typeSize == 4) return direct(DXGI_FORMAT_R32_FLOAT, 4);
    throw InvalidImage();
}

Pixels vtfPixels(uint32_t format) {
    switch (format) {
    case 0: return packed(4, { 0, 1, 2, 3 });
    case 1: return packed(4, { 3, 2, 1, 0 });
    case 2: return packed(3, { 0, 1, 2, 5 });
    case 3: return packed(3, { 2, 1, 0, 5 });
    case 4: return special(4, 2);
    case 5: return packed(1, { 0, 0, 0, 5 });
    case 6: return packed(2, { 0, 0, 0, 1 });
    case 8: return packed(1, { 4, 4, 4, 0 });
    case 9: return special(9, 3, { 0, 1, 2, 5 });
    case 10: return special(10, 3, { 2, 1, 0, 5 });
    case 11: return packed(4, { 3, 0, 1, 2 }); // VTF 的 ARGB8888 实际存储顺序为 G,B,A,R。
    case 12: return packed(4, { 2, 1, 0, 3 });
    case 13: case 20: return block(DXGI_FORMAT_BC1_UNORM, 8);
    case 14: return block(DXGI_FORMAT_BC2_UNORM, 16);
    case 15: return block(DXGI_FORMAT_BC3_UNORM, 16);
    case 16: return packed(4, { 2, 1, 0, 5 });
    case 17: return special(17, 2);
    case 18: return special(18, 2);
    case 19: return direct(DXGI_FORMAT_B4G4R4A4_UNORM, 2);
    case 21: return direct(DXGI_FORMAT_B5G5R5A1_UNORM, 2);
    case 22: return packed(2, { 0, 1, 4, 5 });
    case 23: case 26: return packed(4, { 0, 1, 2, 3 });
    case 24: return direct(DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
    case 25: return direct(DXGI_FORMAT_R16G16B16A16_UNORM, 8);
    case 27: return direct(DXGI_FORMAT_R32_FLOAT, 4);
    case 28: return direct(DXGI_FORMAT_R32G32B32_FLOAT, 12);
    case 29: return direct(DXGI_FORMAT_R32G32B32A32_FLOAT, 16);
    default: throw InvalidImage();
    }
}

void word(std::vector<uint8_t>& data, uint32_t value) {
    for (int i = 0; i < 4; ++i) data.push_back(uint8_t(value >> (i * 8)));
}

std::vector<uint8_t> ddsHeader(uint32_t width, uint32_t height, const Pixels& pixels, uint32_t arrays, bool cube) {
    std::vector<uint8_t> data;
    word(data, 0x20534444); word(data, 124); word(data, 0x1007);
    word(data, height); word(data, width); word(data, 0); word(data, 0); word(data, 1);
    for (int i = 0; i < 11; ++i) word(data, 0);
    word(data, 32); word(data, 4); word(data, 0x30315844); // DX10 pixel format
    for (int i = 0; i < 5; ++i) word(data, 0);
    word(data, cube || arrays > 1 ? 0x1008 : 0x1000); word(data, cube ? 0xfe00 : 0);
    word(data, 0); word(data, 0); word(data, 0);
    word(data, pixels.dxgi); word(data, 3); word(data, cube ? 4 : 0); word(data, arrays); word(data, pixels.alphaMode);
    return data;
}

void appendSurface(std::vector<uint8_t>& out, std::span<const uint8_t> source, const Pixels& pixels,
    uint32_t w, uint32_t h, size_t stride, bool flip = false) {
    size_t row = pixels.block ? size_t((w + 3) / 4) * pixels.block : size_t(w) * pixels.bytes;
    size_t rows = pixels.block ? (h + 3) / 4 : h;
    require(stride >= row && source.size() == stride * rows && !(flip && pixels.block));
    size_t outputRow = pixels.repack ? size_t(w) * 4 : row;
    require(outputRow * rows <= (256u << 20) && out.size() <= (256u << 20) - outputRow * rows);
    size_t start = out.size(); out.resize(start + outputRow * rows);
    for (size_t y = 0; y < rows; ++y) {
        auto src = source.data() + (flip ? rows - y - 1 : y) * stride;
        auto dst = out.data() + start + y * outputRow;
        if (!pixels.repack) std::copy_n(src, row, dst);
        else for (size_t x = 0; x < w; ++x) {
            auto in = src + x * pixels.bytes; auto pixel = dst + x * 4;
            if (pixels.special == 4 || pixels.special == 17 || pixels.special == 18) {
                uint16_t value = uint16_t(in[0] | in[1] << 8);
                unsigned red = value >> (pixels.special == 18 ? 10 : 11) & 31;
                unsigned green = value >> 5 & (pixels.special == 18 ? 31 : 63), blue = value & 31;
                auto expand5 = [](unsigned n) { return uint8_t(n << 3 | n >> 2); };
                pixel[0] = expand5(red); pixel[2] = expand5(blue);
                pixel[1] = pixels.special == 18 ? expand5(green) : uint8_t(green << 2 | green >> 4); pixel[3] = 255;
                if (pixels.special == 4) std::swap(pixel[0], pixel[2]);
            }
            else {
                for (size_t c = 0; c < 4; ++c) {
                    uint8_t channel = pixels.rgba[c]; pixel[c] = channel == 4 ? 0 : channel == 5 ? 255 : in[channel];
                }
                if ((pixels.special == 9 || pixels.special == 10) && pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 255)
                    std::fill_n(pixel, 4, uint8_t(0));
            }
        }
    }
}

std::vector<uint8_t> ktx(std::span<const uint8_t> data) {
    Reader r(data); r.skip(12); require(r.u32() == 0x04030201); // little-endian KTX 1
    uint32_t type = r.u32(), typeSize = r.u32(), format = r.u32(), internal = r.u32(); r.skip(4);
    uint32_t width = r.u32(), height = r.u32(), depth = r.u32(), arrays = r.u32(), faces = r.u32(), levels = r.u32();
    pixelBytes(width, height); require(!depth && !arrays && (faces == 1 || faces == 6) && levels <= 17);
    if (faces == 6) require(width == height);
    auto pixels = ktxPixels(type, typeSize, format, internal);
    Reader keys(r.take(r.u32())); bool flip = false;
    while (keys.remaining()) {
        size_t size = keys.u32(); auto pair = keys.take(size); keys.skip((4 - size % 4) % 4);
        std::string_view value(reinterpret_cast<const char*>(pair.data()), pair.size());
        if (value.starts_with(std::string_view("KTXorientation\0", 15))) {
            flip = value.find("T=u") != std::string_view::npos;
            require(value.find("S=l") == std::string_view::npos); // 横向镜像不静默忽略。
        }
    }
    auto out = ddsHeader(width, height, pixels, 1, faces == 6);
    for (uint32_t level = 0; level < (std::max)(1u, levels); ++level) {
        uint32_t w = (std::max)(1u, width >> level), h = (std::max)(1u, height >> level);
        size_t row = pixels.block ? size_t((w + 3) / 4) * pixels.block : size_t(w) * pixels.bytes;
        size_t stride = pixels.block ? row : (row + 3) & ~size_t(3);
        size_t bytes = stride * (pixels.block ? (h + 3) / 4 : h);
        require(r.u32() == bytes);
        for (uint32_t face = 0; face < faces; ++face) {
            auto surface = r.take(bytes); r.skip((4 - bytes % 4) % 4);
            if (level == 0) appendSurface(out, surface, pixels, w, h, stride, flip);
        }
    }
    require(!r.remaining()); return out;
}

std::vector<uint8_t> vtf(std::span<const uint8_t> data) {
    Reader r(data); r.skip(4); require(r.u32() == 7); uint32_t version = r.u32(); require(version <= 5);
    uint32_t headerSize = r.u32(); require(headerSize >= 64 && headerSize <= data.size());
    uint32_t width = r.u16(), height = r.u16(), flags = r.u32(), frames = r.u16(), firstFrame = r.u16();
    pixelBytes(width, height); require(frames && frames <= 4096);
    bool cube = (flags & 0x4000) != 0; uint32_t faces = cube ? ((version < 5 && firstFrame != 0xffff) ? 7 : 6) : 1;
    if (cube) require(width == height);
    r.seek(52); auto pixels = vtfPixels(r.u32()); uint32_t levels = r.u8(), lowFormat = r.u32();
    uint32_t lowWidth = r.u8(), lowHeight = r.u8(); require(levels && levels <= 17);
    if (version >= 2) { require(headerSize >= 80); require(r.u16() <= 1); } // 体纹理另行支持。
    uint64_t offset = headerSize;
    if (version >= 3) {
        r.seek(68); uint32_t resources = r.u32(); require(resources <= 32 && headerSize >= 80 + resources * 8);
        r.seek(80); bool found = false;
        for (uint32_t i = 0; i < resources; ++i) {
            auto tag = r.take(3); uint8_t resourceFlags = r.u8(); uint32_t value = r.u32();
            if (tag[0] == 0x30 && tag[1] == 0 && tag[2] == 0) { require(!found && !(resourceFlags & 2)); found = true; offset = value; }
        }
        require(found && offset >= headerSize);
    }
    else if (lowWidth && lowHeight) offset += vtfPixels(lowFormat).size(lowWidth, lowHeight);
    // VTF mip 从小到大存储，每级含所有帧/面；DDS 输出保留完整分辨率的帧和立方体面。
    for (uint32_t level = 1; level < levels; ++level)
        offset += uint64_t(pixels.size((std::max)(1u, width >> level), (std::max)(1u, height >> level))) * frames * faces;
    r.seek(offset);
    auto out = ddsHeader(width, height, pixels, frames, cube);
    size_t bytes = pixels.size(width, height), row = pixels.block ? size_t((width + 3) / 4) * pixels.block : size_t(width) * pixels.bytes;
    for (uint32_t frame = 0; frame < frames; ++frame) for (uint32_t face = 0; face < faces; ++face) {
        auto surface = r.take(bytes);
        if (!cube || face < 6) appendSurface(out, surface, pixels, width, height, row);
    }
    return out;
}
}

bool textureToDds(std::span<const uint8_t> data, std::vector<uint8_t>& out) {
    out.clear();
    try {
        Kind kind = sniff(data); require(kind == Kind::Ktx || kind == Kind::Vtf);
        out = kind == Kind::Ktx ? ktx(data) : vtf(data); return true;
    }
    catch (const InvalidImage&) { return false; }
}
}
