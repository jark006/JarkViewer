#include "../include/FormatSniffer.h"
#include "AdditionalImageFormats.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>

namespace jark {
namespace {

bool asciiEquals(std::span<const uint8_t> data, size_t offset, std::string_view text) noexcept {
    if (data.size() < offset + text.size())
        return false;
    return std::memcmp(data.data() + offset, text.data(), text.size()) == 0;
}

bool startsWith(std::span<const uint8_t> data, std::string_view magic) noexcept {
    return asciiEquals(data, 0, magic);
}

bool startsWithBytes(std::span<const uint8_t> data, std::initializer_list<uint8_t> magic) noexcept {
    if (data.size() < magic.size())
        return false;
    return std::equal(magic.begin(), magic.end(), data.begin());
}

uint32_t readBe32(std::span<const uint8_t> data, size_t offset) noexcept {
    if (data.size() < offset + 4)
        return 0;
    return (static_cast<uint32_t>(data[offset]) << 24) |
        (static_cast<uint32_t>(data[offset + 1]) << 16) |
        (static_cast<uint32_t>(data[offset + 2]) << 8) |
        static_cast<uint32_t>(data[offset + 3]);
}

bool isAsciiWhitespace(uint8_t value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\v' || value == '\f';
}

// ISO BMFF（ftyp 盒子）：mp4/avif/heif/jxl/jp2 共用外壳，靠 brand 区分。
// 从文件头按盒边界前进（覆盖偏移 0 的 ftyp 及 jP / JXL 12 字节签名盒后的 ftyp），
// 跳过 minor_version 并把品牌扫描长度钳制在 512 字节内，防止超大 boxSize 引发 CPU DoS 与文本误判。
bool bmffHasBrand(std::span<const uint8_t> data, std::initializer_list<std::string_view> brands) noexcept {
    constexpr size_t scanLimit = 96;
    constexpr size_t maxBrandScan = 512;
    size_t boxOffset = 0;

    for (int boxIndex = 0; boxIndex < 8 && boxOffset + 8 <= data.size() && boxOffset < scanLimit; ++boxIndex) {
        uint64_t boxSize = readBe32(data, boxOffset);
        size_t headerLen = 8;
        if (boxSize == 1) {
            if (boxOffset + 16 > data.size())
                break;
            boxSize = (static_cast<uint64_t>(readBe32(data, boxOffset + 8)) << 32) |
                static_cast<uint64_t>(readBe32(data, boxOffset + 12));
            headerLen = 16;
        }
        else if (boxSize == 0) {
            boxSize = data.size() - boxOffset;
        }

        if (boxSize < headerLen || boxSize > data.size() - boxOffset)
            break;

        if (asciiEquals(data, boxOffset + 4, "ftyp")) {
            if (boxSize < headerLen + 8)
                return false;
            const size_t clampedSize = static_cast<size_t>(std::min<uint64_t>(boxSize, maxBrandScan));
            const size_t brandEnd = boxOffset + clampedSize;
            const size_t majorOffset = boxOffset + headerLen;
            const size_t minorOffset = majorOffset + 4;
            for (size_t brandOffset = majorOffset; brandOffset + 4 <= brandEnd; brandOffset += 4) {
                if (brandOffset == minorOffset)
                    continue; // 跳过 4 字节 minor_version 数值，不将其当作 4CC 品牌
                for (const auto& brand : brands) {
                    if (asciiEquals(data, brandOffset, brand))
                        return true;
                }
            }
            return false;
        }

        if (boxSize >= scanLimit - boxOffset)
            break;
        boxOffset += static_cast<size_t>(boxSize);
    }

    return false;
}

// PNG 规范要求首个数据块必须是长度为 13 的 IHDR
bool hasReasonablePngHeader(std::span<const uint8_t> data) noexcept {
    if (data.size() < 24)
        return false;
    return readBe32(data, 8) == 13 && asciiEquals(data, 12, "IHDR");
}

// SVG 是文本格式：跳过空白与 BOM 后查找根元素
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

// PCX 只有 1 字节厂商标识，需要校验后续字段避免误判
bool looksLikePcx(std::span<const uint8_t> data) noexcept {
    if (data.size() < 128 || data[0] != 0x0A)
        return false;

    const uint8_t version = data[1];
    const uint8_t encoding = data[2];
    const uint8_t bitsPerPixel = data[3];
    const uint8_t planes = data[65];
    const uint16_t xMin = static_cast<uint16_t>(data[4] | (data[5] << 8));
    const uint16_t yMin = static_cast<uint16_t>(data[6] | (data[7] << 8));
    const uint16_t bytesPerLine = static_cast<uint16_t>(data[66] | (data[67] << 8));
    const uint16_t xMax = static_cast<uint16_t>(data[8] | (data[9] << 8));
    const uint16_t yMax = static_cast<uint16_t>(data[10] | (data[11] << 8));

    const bool versionOk = version == 0 || version == 2 || version == 3 || version == 4 || version == 5;
    const bool bppOk = bitsPerPixel == 1 || bitsPerPixel == 2 || bitsPerPixel == 4 || bitsPerPixel == 8;
    const bool planesOk = planes >= 1 && planes <= 4;

    return versionOk && encoding <= 1 && bppOk && planesOk && xMax >= xMin && yMax >= yMin && bytesPerLine > 0;
}

// TGA 2.0 尾部签名；TGA 1.0 无签名，只能靠扩展名
bool looksLikeTga(std::span<const uint8_t> data) noexcept {
    constexpr size_t footerSize = 26;
    if (data.size() < footerSize)
        return false;

    const size_t footer = data.size() - 18;
    return asciiEquals(data, footer, "TRUEVISION-XFILE");
}

// MPEG-TS：包长 188 字节，同步字节 0x47
bool looksLikeMpegTs(std::span<const uint8_t> data) noexcept {
    if (data.size() < 189 * 3)
        return false;

    return data[0] == 0x47 && data[188] == 0x47 && data[376] == 0x47;
}

} // namespace

FileFormat sniffFileFormat(std::span<const uint8_t> data) noexcept {
    switch (formats::sniff(data)) {
    case formats::Kind::Gzip: return FileFormat::Gzip;
    case formats::Kind::PaintZip: return FileFormat::PaintZip;
    case formats::Kind::Xcf: return FileFormat::Xcf;
    case formats::Kind::Aseprite: return FileFormat::Aseprite;
    case formats::Kind::Ktx: return FileFormat::Ktx;
    case formats::Kind::Vtf: return FileFormat::Vtf;
    case formats::Kind::Metafile: return FileFormat::Metafile;
    default: break;
    }
    if (data.size() < 8)
        return FileFormat::Unknown;

    // —— 常见位图 ——
    if (startsWithBytes(data, { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' }))
        return hasReasonablePngHeader(data) ? FileFormat::Png : FileFormat::Unknown;

    if (startsWith(data, "GIF87a") || startsWith(data, "GIF89a"))
        return FileFormat::Gif;

    if (startsWithBytes(data, { 0xFF, 0xD8, 0xFF }))
        return FileFormat::Jpeg;

    if (startsWith(data, "BM"))
        return FileFormat::Bmp;

    if (startsWith(data, "RIFF")) {
        if (asciiEquals(data, 8, "WEBP"))
            return FileFormat::WebP;
        if (asciiEquals(data, 8, "AVI "))
            return FileFormat::Video;
        if (asciiEquals(data, 8, "WAVE"))
            return FileFormat::Audio;
        if (asciiEquals(data, 8, "ACON"))
            return FileFormat::Ani;
        return FileFormat::Unknown; // 其余非图像 RIFF
    }

    if (startsWithBytes(data, { 0x00, 0x00, 0x01, 0x00 }))
        return FileFormat::Ico;

    if (startsWithBytes(data, { 0x00, 0x00, 0x02, 0x00 }))
        return FileFormat::Cur;
    if (startsWith(data, "icns"))
        return FileFormat::Icns;

    // —— zip 容器（iOS 实况照片）——
    if (startsWithBytes(data, { 'P', 'K', 0x03, 0x04 }) ||
        startsWithBytes(data, { 'P', 'K', 0x05, 0x06 }) ||
        startsWithBytes(data, { 'P', 'K', 0x07, 0x08 }))
        return FileFormat::Livp;

    // —— JPEG XL：裸码流或 BMFF 容器 ——
    if (startsWithBytes(data, { 0xFF, 0x0A }) || bmffHasBrand(data, { "jxl " }))
        return FileFormat::Jxl;

    // —— ISO BMFF 家族 ——
    if (bmffHasBrand(data, { "avif", "avis" }))
        return FileFormat::Avif;

    if (bmffHasBrand(data, { "heic", "heix", "hevc", "hevx", "heim", "heis",
                             "hevm", "hevs", "heif", "mif1", "msf1" }))
        return FileFormat::Heif;

    if (bmffHasBrand(data, { "jp2 ", "jpx ", "jpm " }) ||
        startsWithBytes(data, { 0x00, 0x00, 0x00, 0x0C, 'j', 'P', ' ', ' ' }))
        return FileFormat::Jp2;

    if (bmffHasBrand(data, { "isom", "iso2", "iso4", "iso5", "iso6", "mp41", "mp42", "mp71",
                             "avc1", "dash", "qt  ", "M4V ", "M4A ", "mmp4", "f4v ",
                             "3gp4", "3gp5", "3gp6", "3g2a", "3g2b", "3g2c" }) ||
        bmffHasBrand(data, { "3gp", "3g2" }))
        return FileFormat::Video;

    // —— 需要专门解码器的格式 ——
    if (startsWith(data, "8BPS"))
        return FileFormat::Psd;

    if (startsWith(data, "DDS "))
        return FileFormat::Dds;

    if (startsWith(data, "qoif"))
        return FileFormat::Qoi;

    if (startsWith(data, "BLP1") || startsWith(data, "BLP2"))
        return FileFormat::Blp;

    if ((startsWith(data, "PF") || startsWith(data, "Pf")) &&
        (data[2] == '\n' || (data[2] == '\r' && data[3] == '\n')))
        return FileFormat::Pfm;

    if (startsWithBytes(data, { 0x76, 0x2F, 0x31, 0x01 }))
        return FileFormat::Exr;

    // —— TIFF 家族（含绝大多数相机 RAW，最终由扩展名区分）——
    if (startsWithBytes(data, { 'I', 'I', 0x2A, 0x00 }) || startsWithBytes(data, { 'M', 'M', 0x00, 0x2A }) ||
        startsWithBytes(data, { 'I', 'I', 0x2B, 0x00 }) || startsWithBytes(data, { 'M', 'M', 0x00, 0x2B }))
        return FileFormat::Tiff;

    if (startsWithBytes(data, { 0x49, 0x49, 0xBC, 0x01 }))
        return FileFormat::Jxr;

    if (startsWith(data, "#?RADIANCE") || startsWith(data, "#?RGBE") || startsWith(data, "#?RGB"))
        return FileFormat::Hdr;

    if (startsWithBytes(data, { 'P', '1' }) || startsWithBytes(data, { 'P', '2' }) ||
        startsWithBytes(data, { 'P', '3' }) || startsWithBytes(data, { 'P', '4' }) ||
        startsWithBytes(data, { 'P', '5' }) || startsWithBytes(data, { 'P', '6' })) {
        const uint8_t next = data[2];
        if (isAsciiWhitespace(next) || next == '#')
            return FileFormat::Pnm;
        return FileFormat::Unknown;
    }

    if (startsWithBytes(data, { 0x53, 0x80, 0xF6, 0x34 }))
        return FileFormat::Pic;

    if (startsWithBytes(data, { 0x59, 0xA6, 0x6A, 0x95 }))
        return FileFormat::Ras;

    if (looksLikeSvg(data))
        return FileFormat::Svg;

    if (looksLikePcx(data))
        return FileFormat::Pcx;

    // —— 视频容器 ——
    if (startsWithBytes(data, { 0x1A, 0x45, 0xDF, 0xA3 })) // Matroska / WebM
        return FileFormat::Video;

    if (startsWithBytes(data, { 0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11 })) // ASF / WMV
        return FileFormat::Video;

    if (startsWithBytes(data, { 'F', 'L', 'V', 0x01 })) // FLV
        return FileFormat::Video;

    if (startsWithBytes(data, { 0x00, 0x00, 0x01, 0xBA }) ||  // MPEG-PS / VOB
        startsWithBytes(data, { 0x00, 0x00, 0x01, 0xB3 }))    // MPEG-VS
        return FileFormat::Video;

    if (startsWithBytes(data, { 0x06, 0x0E, 0x2B, 0x34, 0x02, 0x05, 0x01, 0x01, 0x0D, 0x01, 0x02 })) // MXF
        return FileFormat::Video;

    if (startsWith(data, ".RMF")) // RealMedia
        return FileFormat::Video;

    if (looksLikeMpegTs(data))
        return FileFormat::Video;

    // —— 纯音频容器 / 裸码流 ——
    // 只认无歧义的文件头。像 mp4/mkv/ogg 这种"容器里可能有视频也可能没有"的，一律仍按
    // 容器判（Video），"有没有视频轨"由播放器实际探测——这里判成 Audio 会把纯音频的
    // mp4 从视频路由里踢出去，反而与扩展名判定打架。
    if (startsWith(data, "ID3") ||   // MP3（带 ID3v2 标签）
        startsWith(data, "fLaC") ||  // FLAC
        startsWith(data, "OggS") ||  // Ogg（Vorbis / Opus / FLAC-in-Ogg）
        startsWith(data, "MAC "))    // Monkey's Audio
        return FileFormat::Audio;

    if (startsWith(data, "FORM") &&  // AIFF / AIFF-C（FORM 单独出现不足以判定）
        (asciiEquals(data, 8, "AIFF") || asciiEquals(data, 8, "AIFC")))
        return FileFormat::Audio;

    if (startsWith(data, "wvpk") ||  // WavPack
        startsWith(data, "TTA1") ||  // TTA
        startsWith(data, "DSD ") ||  // DSD（DSF）
        startsWith(data, "#!AMR"))   // AMR
        return FileFormat::Audio;

    if (looksLikeTga(data))
        return FileFormat::Tga;

    return FileFormat::Unknown;
}

FileFormat fileFormatFromExtension(std::wstring_view ext) noexcept {
    struct ExtEntry {
        std::wstring_view ext;
        FileFormat format;
    };

    // 仅列出扩展名与格式不完全同名（或需要分支）的项，其余由下面的通用规则覆盖
    static constexpr ExtEntry table[] = {
        { L"svgz", FileFormat::Gzip },
        { L"emz", FileFormat::Gzip },
        { L"wmz", FileFormat::Gzip },
        { L"kra", FileFormat::PaintZip },
        { L"ora", FileFormat::PaintZip },
        { L"xcf", FileFormat::Xcf },
        { L"aseprite", FileFormat::Aseprite },
        { L"ase", FileFormat::Aseprite },
        { L"ktx", FileFormat::Ktx },
        { L"vtf", FileFormat::Vtf },
        { L"wmf", FileFormat::Metafile },
        { L"emf", FileFormat::Metafile },
        { L"wdp", FileFormat::Jxr },
        { L"hdp", FileFormat::Jxr },
        { L"hif", FileFormat::Heif },
        { L"apng", FileFormat::Png },
        { L"jfif", FileFormat::Jpeg },
        { L"jpe", FileFormat::Jpeg },
        { L"dib", FileFormat::Bmp },
        { L"icon", FileFormat::Ico },
        { L"tif", FileFormat::Tiff },
        { L"nefx", FileFormat::Tiff }, // 高分辨率 NEFX 样本为 TIFF 容器，保持原图尺寸与方向路径。
        { L"avifs", FileFormat::Avif },
        { L"psdt", FileFormat::Psd },
        { L"psb", FileFormat::Psd },
        { L"pbm", FileFormat::Pnm },
        { L"pgm", FileFormat::Pnm },
        { L"ppm", FileFormat::Pnm },
        { L"pxm", FileFormat::Pnm },
        { L"pnm", FileFormat::Pnm },
        { L"ras", FileFormat::Ras },
        { L"sr", FileFormat::Ras },
        { L"jpeg", FileFormat::Jpeg },
        { L"tiff", FileFormat::Tiff },
        { L"psd", FileFormat::Psd },
        { L"qoi", FileFormat::Qoi },
        { L"svg", FileFormat::Svg },
        { L"dds", FileFormat::Dds },
        { L"blp", FileFormat::Blp },
        { L"pcx", FileFormat::Pcx },
        { L"pfm", FileFormat::Pfm },
        { L"exr", FileFormat::Exr },
        { L"jp2", FileFormat::Jp2 },
        { L"jxr", FileFormat::Jxr },
        { L"hdr", FileFormat::Hdr },
        { L"pic", FileFormat::Pic },
        { L"tga", FileFormat::Tga },
        { L"jxl", FileFormat::Jxl },
        { L"avif", FileFormat::Avif },
        { L"heic", FileFormat::Heif },
        { L"heif", FileFormat::Heif },
        { L"wp2", FileFormat::Wp2 },
        { L"livp", FileFormat::Livp },
        { L"lep", FileFormat::Lep },
        { L"bmp", FileFormat::Bmp },
        { L"png", FileFormat::Png },
        { L"gif", FileFormat::Gif },
        { L"jpg", FileFormat::Jpeg },
        { L"ico", FileFormat::Ico },
        { L"cur", FileFormat::Cur },
        { L"ani", FileFormat::Ani },
        { L"icns", FileFormat::Icns },
        { L"webp", FileFormat::WebP },
        { L"webm", FileFormat::Video },
        { L"mp4", FileFormat::Video },
        { L"mov", FileFormat::Video },
        { L"mkv", FileFormat::Video },
        { L"avi", FileFormat::Video },
        { L"wmv", FileFormat::Video },
        { L"flv", FileFormat::Video },
        { L"m4v", FileFormat::Video },
        { L"3gp", FileFormat::Video },
        { L"mts", FileFormat::Video },
        { L"m2ts", FileFormat::Video },
        { L"vob", FileFormat::Video },
        { L"evo", FileFormat::Video },
        { L"ts", FileFormat::Video },
        { L"mxf", FileFormat::Video },
        // 纯音频：常见的 + 无损常用的（中英两份 README 的「音频」/「Audio」一行都必须与它
        // 一致，tools/check_source_invariants.ps1 的 6b/6c 项盯着这件事）。容器型（mp4/mkv/ogg）
        // 里只有音频的也在其中：开进播放器后没有视频轨，按音频播。
        { L"aac", FileFormat::Audio },
        { L"ac3", FileFormat::Audio },
        { L"aif", FileFormat::Audio },
        { L"aiff", FileFormat::Audio },
        { L"amr", FileFormat::Audio },
        { L"ape", FileFormat::Audio },
        { L"au", FileFormat::Audio },
        { L"caf", FileFormat::Audio },
        { L"dsf", FileFormat::Audio },
        { L"dts", FileFormat::Audio },
        { L"flac", FileFormat::Audio },
        { L"m4a", FileFormat::Audio },
        { L"m4b", FileFormat::Audio },
        { L"mka", FileFormat::Audio },
        { L"mp2", FileFormat::Audio },
        { L"mp3", FileFormat::Audio },
        { L"mpc", FileFormat::Audio },
        { L"oga", FileFormat::Audio },
        { L"ogg", FileFormat::Audio },
        { L"opus", FileFormat::Audio },
        { L"tak", FileFormat::Audio },
        { L"tta", FileFormat::Audio },
        { L"w64", FileFormat::Audio },
        { L"wav", FileFormat::Audio },
        { L"wma", FileFormat::Audio },
        { L"wv", FileFormat::Audio },
    };

    for (const auto& entry : table) {
        if (entry.ext == ext)
            return entry.format;
    }

    return FileFormat::Unknown;
}

namespace {

// 路径 → 扩展名 → 格式（只看文件名里的点：目录名带点不能当成扩展名）
FileFormat fileFormatByPathExtension(const std::wstring& path) noexcept {
    const auto slash = path.find_last_of(L"\\/");
    const auto dot = path.rfind(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash) || dot + 1 >= path.size())
        return FileFormat::Unknown;

    std::wstring ext = path.substr(dot + 1);
    for (auto& c : ext)
        c = static_cast<wchar_t>(std::towlower(c));

    return fileFormatFromExtension(ext);
}

} // namespace

bool isVideoFile(const std::wstring& path) noexcept {
    return fileFormatByPathExtension(path) == FileFormat::Video;
}

bool isAudioFile(const std::wstring& path) noexcept {
    return fileFormatByPathExtension(path) == FileFormat::Audio;
}

bool isPlayerFile(const std::wstring& path) noexcept {
    const FileFormat format = fileFormatByPathExtension(path);
    return format == FileFormat::Video || format == FileFormat::Audio;
}

bool isExtensionAuthoritative(FileFormat format) noexcept {
    switch (format) {
    case FileFormat::Raw:   // TIFF 魔数但需要 LibRaw 而非 libtiff
    case FileFormat::Video: // 容器魔法不足以确定解码方式
    case FileFormat::Livp:  // zip 容器，需按 livp 结构解析
    case FileFormat::Lep:   // 无文件头特征
    case FileFormat::Wp2:   // 实验格式，统一按扩展名处理
    case FileFormat::Tga:   // TGA 1.0 无签名
        return true;
    default:
        return false;
    }
}

std::string_view fileFormatName(FileFormat format) noexcept {
    switch (format) {
    case FileFormat::Unknown: return "Unknown";
    case FileFormat::Png:     return "PNG";
    case FileFormat::Gif:     return "GIF";
    case FileFormat::Jpeg:    return "JPEG";
    case FileFormat::WebP:    return "WebP";
    case FileFormat::Bmp:     return "BMP";
    case FileFormat::Cur: return "CUR";
    case FileFormat::Ani: return "ANI";
    case FileFormat::Icns: return "ICNS";
    case FileFormat::Ico:     return "ICO";
    case FileFormat::Tiff:    return "TIFF";
    case FileFormat::Jxl:     return "JXL";
    case FileFormat::Avif:    return "AVIF";
    case FileFormat::Heif:    return "HEIF";
    case FileFormat::Wp2:     return "WebP2";
    case FileFormat::Psd:     return "PSD";
    case FileFormat::Svg:     return "SVG";
    case FileFormat::Gzip: return "Gzip";
    case FileFormat::PaintZip: return "Krita/OpenRaster";
    case FileFormat::Xcf: return "XCF";
    case FileFormat::Aseprite: return "Aseprite";
    case FileFormat::Ktx: return "KTX";
    case FileFormat::Vtf: return "VTF";
    case FileFormat::Metafile: return "WMF/EMF";
    case FileFormat::Dds:     return "DDS";
    case FileFormat::Qoi:     return "QOI";
    case FileFormat::Blp:     return "BLP";
    case FileFormat::Pcx:     return "PCX";
    case FileFormat::Pfm:     return "PFM";
    case FileFormat::Exr:     return "EXR";
    case FileFormat::Jp2:     return "JP2";
    case FileFormat::Jxr:     return "JXR";
    case FileFormat::Hdr:     return "HDR";
    case FileFormat::Pic:     return "PIC";
    case FileFormat::Pnm:     return "PNM";
    case FileFormat::Ras:     return "RAS";
    case FileFormat::Tga:     return "TGA";
    case FileFormat::Livp:    return "LIVP";
    case FileFormat::Video:   return "Video";
    case FileFormat::Audio:   return "Audio";
    case FileFormat::Lep:     return "LEP";
    case FileFormat::Raw:     return "RAW";
    default:                  return "Unknown";
    }
}

} // namespace jark
