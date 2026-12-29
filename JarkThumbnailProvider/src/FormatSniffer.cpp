#include "FormatSniffer.h"
#include "AdditionalImageFormats.h"
#include "IconContainers.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace JarkThumbnail {
namespace {
bool startsWith(std::span<const uint8_t> data, std::initializer_list<uint8_t> magic) noexcept {
    if (data.size() < magic.size()) {
        return false;
    }

    return std::equal(magic.begin(), magic.end(), data.begin());
}

bool isAsciiWhitespace(uint8_t value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

bool matchesFourCc(std::span<const uint8_t> data, size_t offset, std::array<char, 4> fourCc) noexcept {
    return data.size() >= offset + fourCc.size() &&
        std::memcmp(data.data() + offset, fourCc.data(), fourCc.size()) == 0;
}

uint32_t readBe32(std::span<const uint8_t> data, size_t offset) noexcept {
    if (data.size() < offset + 4) {
        return 0;
    }

    return (static_cast<uint32_t>(data[offset]) << 24) |
        (static_cast<uint32_t>(data[offset + 1]) << 16) |
        (static_cast<uint32_t>(data[offset + 2]) << 8) |
        static_cast<uint32_t>(data[offset + 3]);
}

bool brandMatches(std::span<const uint8_t> data, size_t offset, std::array<char, 4> brand) noexcept {
    return matchesFourCc(data, offset, brand);
}

bool bmffHasBrand(std::span<const uint8_t> data, std::initializer_list<std::array<char, 4>> brands) noexcept {
    constexpr size_t scanLimit = 96;
    constexpr size_t maxBrandScan = 512;
    size_t boxOffset = 0;

    for (int boxIndex = 0; boxIndex < 8 && boxOffset + 8 <= data.size() && boxOffset < scanLimit; ++boxIndex) {
        uint64_t boxSize = readBe32(data, boxOffset);
        size_t headerLen = 8;
        if (boxSize == 1) {
            if (boxOffset + 16 > data.size()) {
                break;
            }
            boxSize = (static_cast<uint64_t>(readBe32(data, boxOffset + 8)) << 32) |
                static_cast<uint64_t>(readBe32(data, boxOffset + 12));
            headerLen = 16;
        }
        else if (boxSize == 0) {
            boxSize = data.size() - boxOffset;
        }

        if (boxSize < headerLen || boxSize > data.size() - boxOffset) {
            break;
        }

        if (matchesFourCc(data, boxOffset + 4, { 'f', 't', 'y', 'p' })) {
            if (boxSize < headerLen + 8) {
                return false;
            }
            const size_t clampedSize = static_cast<size_t>(std::min<uint64_t>(boxSize, maxBrandScan));
            const size_t brandEnd = boxOffset + clampedSize;
            const size_t majorOffset = boxOffset + headerLen;
            const size_t minorOffset = majorOffset + 4;
            // major_brand 在 +headerLen，minor_version 在 +headerLen+4（跳过），compatible_brands 在 +headerLen+8 起。
            for (size_t brandOffset = majorOffset; brandOffset + 4 <= brandEnd; brandOffset += 4) {
                if (brandOffset == minorOffset) {
                    continue;
                }
                for (const auto& brand : brands) {
                    if (brandMatches(data, brandOffset, brand)) {
                        return true;
                    }
                }
            }
            return false;
        }

        if (boxSize >= scanLimit - boxOffset) {
            break;
        }
        boxOffset += static_cast<size_t>(boxSize);
    }

    return false;
}

bool looksLikeSvg(std::span<const uint8_t> data) noexcept {
    // 有界跳过 XML 声明、注释与 DOCTYPE；不匹配注释里的伪根元素。
    const size_t limit = std::min<size_t>(data.size(), 64u << 10);
    std::string_view text(reinterpret_cast<const char*>(data.data()), limit);
    size_t pos = text.starts_with("\xEF\xBB\xBF") ? 3 : 0;
    while (pos < limit) {
        while (pos < limit && isAsciiWhitespace(data[pos])) ++pos;
        const auto rest = text.substr(pos);
        if (rest.starts_with("<!--")) {
            const auto end = text.find("-->", pos + 4);
            if (end == std::string_view::npos) return false;
            pos = end + 3;
        }
        else if (rest.starts_with("<?xml")) {
            const auto end = text.find("?>", pos + 5);
            if (end == std::string_view::npos) return false;
            pos = end + 2;
        }
        else if (rest.starts_with("<!DOCTYPE svg")) {
            pos += 13;
            int brackets = 0;
            char quote = 0;
            for (; pos < limit; ++pos) {
                const char c = text[pos];
                if (quote) { if (c == quote) quote = 0; }
                else if (c == '\'' || c == '"') quote = c;
                else if (c == '[') ++brackets;
                else if (c == ']') { if (!brackets) return false; --brackets; }
                else if (c == '>' && !brackets) { ++pos; break; }
            }
        }
        else {
            return rest.size() > 4 && rest.starts_with("<svg") &&
                (isAsciiWhitespace(data[pos + 4]) || text[pos + 4] == '>' || text[pos + 4] == '/');
        }
    }
    return false;
}

// 与主查看器保持一致的 PCX 头部嗅探，避免任意以换行符 (0x0A) 开头的文件落入 PCX 解码器
bool looksLikePcx(std::span<const uint8_t> data) noexcept {
    if (data.size() < 128 || data[0] != 0x0A) {
        return false;
    }

    const uint8_t version = data[1];
    const uint8_t encoding = data[2];
    const uint8_t bitsPerPixel = data[3];
    const uint16_t xMin = static_cast<uint16_t>(data[4] | (static_cast<uint16_t>(data[5]) << 8));
    const uint16_t yMin = static_cast<uint16_t>(data[6] | (static_cast<uint16_t>(data[7]) << 8));
    const uint16_t xMax = static_cast<uint16_t>(data[8] | (static_cast<uint16_t>(data[9]) << 8));
    const uint16_t yMax = static_cast<uint16_t>(data[10] | (static_cast<uint16_t>(data[11]) << 8));
    const uint8_t planes = data[65];
    const uint16_t bytesPerLine = static_cast<uint16_t>(data[66] | (static_cast<uint16_t>(data[67]) << 8));

    const bool versionOk = version == 0 || version == 2 || version == 3 || version == 4 || version == 5;
    const bool bppOk = bitsPerPixel == 1 || bitsPerPixel == 2 || bitsPerPixel == 4 || bitsPerPixel == 8;
    const bool planesOk = planes >= 1 && planes <= 4;

    return versionOk && encoding <= 1 && bppOk && planesOk &&
        xMax >= xMin && yMax >= yMin && bytesPerLine > 0;
}
}

Format sniffFormat(std::span<const uint8_t> data) noexcept {
    if (matchesFourCc(data, 0, { 'R', 'I', 'F', 'F' }) && matchesFourCc(data, 8, { 'A', 'C', 'O', 'N' })) {
        return Format::WindowsIcon;
    }
    if (data.size() >= 22 && data[0] == 0 && data[1] == 0 && (data[2] == 1 || data[2] == 2) && data[3] == 0) {
        // 无调色板的 TGA 也可能以 00 00 02 00 开头，需同时匹配图标目录。
        const size_t count = data[4] | (size_t(data[5]) << 8);
        const size_t directoryEnd = 6 + count * 16;
        const size_t length = jark::icons::le32(data, 14);
        const size_t offset = jark::icons::le32(data, 18);
        if (count > 0 && offset >= directoryEnd && offset <= data.size() && length > 0 && length <= data.size() - offset)
            return Format::WindowsIcon;
    }
    switch (jark::formats::sniff(data)) {
    case jark::formats::Kind::Gzip: return Format::Gzip;
    case jark::formats::Kind::PaintZip: return Format::PaintZip;
    case jark::formats::Kind::Xcf: return Format::Xcf;
    case jark::formats::Kind::Aseprite: return Format::Aseprite;
    case jark::formats::Kind::Ktx: return Format::Ktx;
    case jark::formats::Kind::Vtf: return Format::Vtf;
    case jark::formats::Kind::Metafile: return Format::Metafile;
    default: break;
    }
    if (data.size() < 2) {
        return Format::Unknown;
    }

    if (matchesFourCc(data, 0, { 'i', 'c', 'n', 's' })) return Format::Icns;

    if (startsWith(data, { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' }) ||
        startsWith(data, { 'G', 'I', 'F', '8' }) ||
        startsWith(data, { 0xFF, 0xD8, 0xFF }) ||
        startsWith(data, { 'R', 'I', 'F', 'F' })) {
        return Format::Unknown;
    }

    if (startsWith(data, { 'P', 'K', 0x03, 0x04 }) ||
        startsWith(data, { 'P', 'K', 0x05, 0x06 }) ||
        startsWith(data, { 'P', 'K', 0x07, 0x08 })) {
        return Format::Livp;
    }

    if (startsWith(data, { 0xFF, 0x0A }) ||
        bmffHasBrand(data, { { 'j', 'x', 'l', ' ' } })) {
        return Format::Jxl;
    }

    if (bmffHasBrand(data, { { 'a', 'v', 'i', 'f' }, { 'a', 'v', 'i', 's' } })) {
        return Format::Avif;
    }

    if (bmffHasBrand(data, {
        { 'h', 'e', 'i', 'c' }, { 'h', 'e', 'i', 'f' }, { 'h', 'e', 'i', 'x' }, { 'h', 'e', 'v', 'c' },
        { 'h', 'e', 'v', 'x' }, { 'h', 'e', 'i', 'm' }, { 'h', 'e', 'i', 's' },
        { 'h', 'e', 'v', 'm' }, { 'h', 'e', 'v', 's' }, { 'm', 'i', 'f', '1' },
        { 'm', 's', 'f', '1' }
    })) {
        return Format::Heif;
    }

    if (startsWith(data, { '8', 'B', 'P', 'S' })) {
        return Format::Psd;
    }

    if (startsWith(data, { 'D', 'D', 'S', ' ' })) {
        return Format::Dds;
    }

    if (startsWith(data, { 'q', 'o', 'i', 'f' })) {
        return Format::Qoi;
    }

    if (startsWith(data, { 'B', 'L', 'P', '1' }) || startsWith(data, { 'B', 'L', 'P', '2' })) {
        return Format::Blp;
    }

    if (data.size() >= 3 && data[0] == 'P' && (data[1] == 'F' || data[1] == 'f') &&
        (data[2] == '\n' || (data[2] == '\r' && data.size() >= 4 && data[3] == '\n'))) {
        return Format::Pfm;
    }

    if (startsWith(data, { 0x59, 0xA6, 0x6A, 0x95 })) {
        return Format::Ras;
    }

    if (startsWith(data, { 0x76, 0x2F, 0x31, 0x01 })) {
        return Format::Exr;
    }

    if (bmffHasBrand(data, { { 'j', 'p', '2', ' ' }, { 'j', 'p', 'x', ' ' }, { 'j', 'p', 'm', ' ' } }) ||
        startsWith(data, { 0x00, 0x00, 0x00, 0x0C, 'j', 'P', ' ', ' ' })) {
        return Format::Jp2;
    }

    if ((startsWith(data, { 'I', 'I', 0x2A, 0x00 }) || startsWith(data, { 'M', 'M', 0x00, 0x2A }) ||
        startsWith(data, { 'I', 'I', 0x2B, 0x00 }) || startsWith(data, { 'M', 'M', 0x00, 0x2B }))) {
        return Format::RawTiff;
    }

    if (startsWith(data, { '#', '?', 'R', 'A', 'D', 'I', 'A', 'N', 'C', 'E' }) ||
        startsWith(data, { '#', '?', 'R', 'G', 'B', 'E' })) {
        return Format::Hdr;
    }

    if (startsWith(data, { 'P', '1' }) || startsWith(data, { 'P', '2' }) ||
        startsWith(data, { 'P', '3' }) || startsWith(data, { 'P', '4' }) ||
        startsWith(data, { 'P', '5' }) || startsWith(data, { 'P', '6' }) ||
        startsWith(data, { 'P', '7' })) {
        return Format::Pnm;
    }

    if (looksLikeSvg(data)) {
        return Format::Svg;
    }

    if (looksLikePcx(data)) {
        return Format::Pcx;
    }

    return Format::Unknown;
}
}
