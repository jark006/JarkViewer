#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace jark::formats::detail {

struct InvalidImage : std::runtime_error {
    InvalidImage() : std::runtime_error("Invalid or unsupported image data") {}
};

inline void require(bool ok) { if (!ok) throw InvalidImage(); }

struct Reader {
    std::span<const uint8_t> data;
    size_t pos = 0;
    bool big = false;
    Reader(std::span<const uint8_t> bytes, bool be = false) : data(bytes), big(be) {}
    size_t remaining() const { return data.size() - pos; }
    void seek(uint64_t p) { require(p <= data.size()); pos = size_t(p); }
    std::span<const uint8_t> take(size_t n) {
        require(n <= remaining()); auto result = data.subspan(pos, n); pos += n; return result;
    }
    void skip(size_t n) { take(n); }
    uint8_t u8() { return take(1)[0]; }
    uint16_t u16() { auto p = take(2); return big ? uint16_t(p[0] << 8 | p[1]) : uint16_t(p[0] | p[1] << 8); }
    uint32_t u32() { uint32_t a = u16(), b = u16(); return big ? (a << 16 | b) : (a | b << 16); }
    uint64_t u64() { uint64_t a = u32(), b = u32(); return big ? (a << 32 | b) : (a | b << 32); }
    int16_t i16() { return std::bit_cast<int16_t>(u16()); }
    int32_t i32() { return std::bit_cast<int32_t>(u32()); }
    float f32() { return std::bit_cast<float>(u32()); }
};

inline bool begins(std::span<const uint8_t> data, std::span<const uint8_t> magic) {
    return data.size() >= magic.size() && std::memcmp(data.data(), magic.data(), magic.size()) == 0;
}

inline size_t pixelBytes(uint32_t width, uint32_t height, size_t channels = 4) {
    require(width && height && width <= 65536 && height <= 65536 && channels &&
        uint64_t(width) * height <= (256ull << 20) / channels);
    return size_t(width) * height * channels;
}

// 精确要求解压输出的尺寸和输入的结束位置，不能把截断数据或尾随垃圾当作像素。
bool inflateExact(std::span<const uint8_t> data, std::span<uint8_t> out, int windowBits = 15,
    bool allowFollowingData = false);

}
