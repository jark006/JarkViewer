#include "AdditionalImageFormats.h"
#include "ImageBinaryReader.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <zlib.h>
#include <lcms2.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>

#pragma comment(lib, "gdi32.lib")

namespace jark::formats {
using namespace detail;

bool normalizeGrayProfiles(std::span<Bitmap> bitmaps) {
    if (bitmaps.empty()) return true;
    const auto profile = bitmaps.front().iccProfile;
    for (const auto& bitmap : bitmaps) if (bitmap.iccProfile != profile) return false;
    if (profile.empty()) return true;
    if (profile.size() > UINT_MAX) return false;
    cmsHPROFILE source = cmsOpenProfileFromMem(profile.data(), unsigned(profile.size()));
    if (!source) { for (auto& bitmap : bitmaps) bitmap.iccProfile.clear(); return true; }
    struct CloseProfile { cmsHPROFILE p; ~CloseProfile() { if (p) cmsCloseProfile(p); } } sourceGuard{ source };
    if (cmsGetColorSpace(source) != cmsSigGrayData) return true;
    cmsHPROFILE srgb = cmsCreate_sRGBProfile(); if (!srgb) return false;
    CloseProfile srgbGuard{ srgb };
    cmsHTRANSFORM transform = cmsCreateTransform(source, TYPE_GRAYA_8, srgb, TYPE_BGRA_8, INTENT_PERCEPTUAL, cmsFLAGS_COPY_ALPHA);
    if (!transform) return false;
    struct CloseTransform { cmsHTRANSFORM t; ~CloseTransform() { cmsDeleteTransform(t); } } transformGuard{ transform };
    cmsUInt32Number profileSize = 0;
    if (!cmsSaveProfileToMem(srgb, nullptr, &profileSize)) return false;
    std::vector<uint8_t> targetProfile(profileSize);
    if (!cmsSaveProfileToMem(srgb, targetProfile.data(), &profileSize)) return false;
    std::array<uint8_t, 8192> gray{};
    for (auto& bitmap : bitmaps) {
        const uint64_t count = uint64_t(bitmap.width) * bitmap.height;
        if (!count || count > UINT_MAX || count > bitmap.bgra.size() / 4) return false;
        for (size_t start = 0; start < count; start += gray.size() / 2) {
            const size_t length = (std::min)(size_t(count) - start, gray.size() / 2);
            for (size_t i = 0; i < length; ++i) {
                const auto* pixel = bitmap.bgra.data() + (start + i) * 4;
                if (pixel[0] != pixel[1] || pixel[0] != pixel[2]) return false;
                gray[i * 2] = pixel[0]; gray[i * 2 + 1] = pixel[3];
            }
            cmsDoTransform(transform, gray.data(), bitmap.bgra.data() + start * 4, unsigned(length));
        }
        bitmap.iccProfile = targetProfile;
    }
    return true;
}

bool normalizeGrayProfile(Bitmap& bitmap) {
    return normalizeGrayProfiles({ &bitmap, 1 });
}

namespace detail {
bool inflateExact(std::span<const uint8_t> data, std::span<uint8_t> out, int windowBits, bool allowFollowingData) {
    if (data.size() > UINT_MAX || out.size() > UINT_MAX || out.empty()) return false;
    z_stream stream{};
    stream.next_in = const_cast<Bytef*>(data.data()); stream.avail_in = unsigned(data.size());
    stream.next_out = out.data(); stream.avail_out = unsigned(out.size());
    if (inflateInit2(&stream, windowBits) != Z_OK) return false;
    int status = inflate(&stream, Z_FINISH);
    bool ok = status == Z_STREAM_END && stream.total_out == out.size() &&
        (allowFollowingData || stream.avail_in == 0);
    inflateEnd(&stream);
    return ok;
}
}

namespace {
bool magic(std::span<const uint8_t> data, std::string_view value) {
    return begins(data, { reinterpret_cast<const uint8_t*>(value.data()), value.size() });
}

struct ZipEntry {
    std::string name;
    uint16_t method = 0, flags = 0;
    uint32_t crc = 0;
    uint64_t compressed = 0, size = 0, offset = 0;
};

// 仅解析中央目录；支持 ZIP64，所有偏移都先验证。无需解出图层，也不会写临时文件。
std::vector<ZipEntry> zipEntries(std::span<const uint8_t> data) {
    require(data.size() >= 22);
    size_t end = data.size() - 22;
    size_t lower = data.size() > 65557 ? data.size() - 65557 : 0;
    for (;;) {
        Reader r(data.subspan(end));
        if (r.u32() == 0x06054b50 && data.size() - end >= 22) {
            r.skip(16); if (r.u16() == data.size() - end - 22) break;
        }
        require(end > lower); --end;
    }
    Reader tail(data); tail.seek(end + 4);
    require(tail.u16() == 0 && tail.u16() == 0);
    uint64_t diskCount = tail.u16(), count = tail.u16();
    uint64_t size = tail.u32(), offset = tail.u32();
    require(count == diskCount);
    if (count == 65535 || size == UINT32_MAX || offset == UINT32_MAX) {
        require(end >= 20); tail.seek(end - 20);
        require(tail.u32() == 0x07064b50 && tail.u32() == 0);
        uint64_t record = tail.u64(); require(tail.u32() == 1);
        tail.seek(record); require(tail.u32() == 0x06064b50 && tail.u64() >= 44);
        tail.skip(4); require(tail.u32() == 0 && tail.u32() == 0);
        diskCount = tail.u64(); count = tail.u64(); size = tail.u64(); offset = tail.u64();
        require(count == diskCount);
    }
    require(count <= 100000 && size <= (64u << 20) && offset <= end && size <= end - offset);
    Reader directory(data.subspan(size_t(offset), size_t(size)));
    std::vector<ZipEntry> entries;
    for (uint64_t i = 0; i < count; ++i) {
        require(directory.u32() == 0x02014b50); directory.skip(4);
        ZipEntry e; e.flags = directory.u16(); e.method = directory.u16(); directory.skip(4);
        e.crc = directory.u32(); e.compressed = directory.u32(); e.size = directory.u32();
        size_t nameSize = directory.u16(), extraSize = directory.u16(), commentSize = directory.u16();
        require(directory.u16() == 0); directory.skip(6); e.offset = directory.u32();
        auto name = directory.take(nameSize); e.name.assign(reinterpret_cast<const char*>(name.data()), name.size());
        Reader extra(directory.take(extraSize)); directory.skip(commentSize);
        while (extra.remaining()) {
            uint16_t tag = extra.u16(); Reader field(extra.take(extra.u16()));
            if (tag == 1) {
                if (e.size == UINT32_MAX) e.size = field.u64();
                if (e.compressed == UINT32_MAX) e.compressed = field.u64();
                if (e.offset == UINT32_MAX) e.offset = field.u64();
            }
        }
        require(e.offset < offset && e.compressed <= data.size());
        entries.push_back(std::move(e));
    }
    require(directory.remaining() == 0);
    return entries;
}

std::vector<uint8_t> zipRead(std::span<const uint8_t> data, const ZipEntry& e, size_t limit, bool verifyCrc = true) {
    require(!(e.flags & 1) && e.size && e.size <= limit && (e.method == 0 || e.method == 8));
    Reader local(data); local.seek(e.offset);
    require(local.u32() == 0x04034b50); local.skip(2);
    require(local.u16() == e.flags && local.u16() == e.method); local.skip(16);
    size_t nameSize = local.u16(), extraSize = local.u16();
    auto name = local.take(nameSize);
    require(name.size() == e.name.size() && std::memcmp(name.data(), e.name.data(), name.size()) == 0);
    local.skip(extraSize);
    auto bytes = local.take(size_t(e.compressed));
    std::vector<uint8_t> result;
    if (e.method == 0) {
        // 先校验存储长度再分配，防止 100 字节恶意文件因虚报 e.size 触发 256 MiB 分配尖峰。
        require(bytes.size() == e.size);
        result.assign(bytes.begin(), bytes.end());
    }
    else {
        require(bytes.size() <= UINT_MAX && e.size <= UINT_MAX);
        z_stream stream{};
        stream.next_in = const_cast<Bytef*>(bytes.data());
        stream.avail_in = unsigned(bytes.size());
        require(inflateInit2(&stream, -15) == Z_OK);
        struct EndInflate { z_stream* s; ~EndInflate() { inflateEnd(s); } } endInflate{ &stream };
        std::array<uint8_t, 65536> chunk{};
        int status = Z_OK;
        while (status == Z_OK) {
            stream.next_out = chunk.data();
            stream.avail_out = unsigned(chunk.size());
            status = inflate(&stream, Z_NO_FLUSH);
            require(status == Z_OK || status == Z_STREAM_END);
            const size_t produced = chunk.size() - stream.avail_out;
            require(produced <= size_t(e.size) - result.size());
            result.insert(result.end(), chunk.begin(), chunk.begin() + produced);
        }
        require(status == Z_STREAM_END && stream.avail_in == 0 && result.size() == size_t(e.size));
    }
    if (verifyCrc) require(crc32(0, result.data(), unsigned(result.size())) == e.crc);
    return result;
}

const ZipEntry* uniqueEntry(const std::vector<ZipEntry>& entries, std::string_view name) {
    const ZipEntry* found = nullptr;
    for (const auto& e : entries) if (e.name == name) { require(!found); found = &e; }
    return found;
}

bool paintZip(std::span<const uint8_t> data, const std::vector<ZipEntry>& entries, bool verifyCrc = true) {
    auto entry = uniqueEntry(entries, "mimetype"); if (!entry) return false;
    auto mime = zipRead(data, *entry, 1024, verifyCrc);
    std::string_view value(reinterpret_cast<const char*>(mime.data()), mime.size());
    return value == "application/x-krita" || value == "image/openraster";
}
}

Kind sniff(std::span<const uint8_t> data) noexcept {
    try {
        if (data.size() >= 3 && data[0] == 0x1f && data[1] == 0x8b && data[2] == 8) return Kind::Gzip;
        if (magic(data, "gimp xcf ")) return Kind::Xcf;
        if (data.size() >= 128 && data[4] == 0xe0 && data[5] == 0xa5) {
            Reader header(data); header.skip(6);
            uint16_t frames = header.u16(), w = header.u16(), h = header.u16(), depth = header.u16();
            if (frames && w && h && (depth == 8 || depth == 16 || depth == 32)) return Kind::Aseprite;
        }
        constexpr std::array<uint8_t, 12> ktx{ 0xab, 'K', 'T', 'X', ' ', '1', '1', 0xbb, 13, 10, 26, 10 };
        if (begins(data, ktx)) return Kind::Ktx;
        if (magic(data, std::string_view("VTF\0", 4))) return Kind::Vtf;
        if (data.size() >= 44 && data[0] == 1 && data[1] == 0 && data[2] == 0 && data[3] == 0 &&
            magic(data.subspan(40), " EMF")) return Kind::Metafile;
        if (data.size() >= 18 && (magic(data, std::string_view("\xd7\xcd\xc6\x9a", 4)) ||
            ((data[0] == 1 || data[0] == 2) && data[1] == 0 && data[2] == 9 && data[3] == 0))) return Kind::Metafile;
        // 嗅探只识别类型，解码再强制校验 CRC。否则坏 MIME 会落回 LIVP 并误取图层 JPEG。
        if (magic(data, std::string_view("PK\3\4", 4))) {
            // KRA/ORA 的首个 stored mimetype 条目无需扫描完整中央目录。
            Reader local(data); local.skip(6);
            const auto flags = local.u16(), method = local.u16(); local.skip(8);
            const auto compressed = local.u32(), size = local.u32();
            const auto nameSize = local.u16(), extraSize = local.u16();
            const auto name = local.take(nameSize); local.skip(extraSize);
            if (!(flags & 9) && method == 0 && size == compressed && size <= 1024 &&
                std::string_view(reinterpret_cast<const char*>(name.data()), name.size()) == "mimetype") {
                const auto bytes = local.take(size);
                const std::string_view mime(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                if (mime == "application/x-krita" || mime == "image/openraster") return Kind::PaintZip;
            }
            if (paintZip(data, zipEntries(data), false)) return Kind::PaintZip;
        }
    }
    catch (...) {} // 嗅探失败不分配像素；损坏包仍交给调用方的失败处理。
    return Kind::None;
}

bool inflateGzip(std::span<const uint8_t> data, std::vector<uint8_t>& out) {
    out.clear();
    if (data.empty() || data.size() > UINT_MAX) return false;
    constexpr size_t kMaxGzipBytes = 64u << 20;
    z_stream stream{}; stream.next_in = const_cast<Bytef*>(data.data()); stream.avail_in = unsigned(data.size());
    if (inflateInit2(&stream, 31) != Z_OK) return false;
    struct EndInflate { z_stream* stream; ~EndInflate() { inflateEnd(stream); } } endInflate{ &stream };
    std::array<uint8_t, 65536> chunk;
    int status = Z_OK;
    while (status == Z_OK) {
        stream.next_out = chunk.data(); stream.avail_out = unsigned(chunk.size());
        status = inflate(&stream, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END) {
            out.clear();
            return false;
        }
        const size_t produced = chunk.size() - stream.avail_out;
        if (produced > kMaxGzipBytes - out.size()) {
            out.clear();
            return false;
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + produced);
    }
    bool ok = status == Z_STREAM_END && stream.avail_in == 0 && !out.empty();
    if (!ok) out.clear(); return ok;
}

bool extractPaintComposite(std::span<const uint8_t> data, std::vector<uint8_t>& out) {
    out.clear();
    try {
        auto entries = zipEntries(data); require(paintZip(data, entries));
        auto merged = uniqueEntry(entries, "mergedimage.png"); require(merged);
        out = zipRead(data, *merged, 256u << 20); return true;
    }
    catch (const InvalidImage&) { out.clear(); return false; }
    catch (const std::bad_alloc&) { out.clear(); return false; }
}

static bool renderMetafileImpl(std::span<const uint8_t> data, Bitmap& out, uint32_t maxEdge,
    uint32_t targetWidth = 0, uint32_t targetHeight = 0, const MetafileRegion* region = nullptr) {
    out = {};
    try {
        if (data.size() > (64u << 20) || sniff(data) != Kind::Metafile) return false;
        HENHMETAFILE metafile = nullptr;
        if (data.size() >= 44 && magic(data.subspan(40), " EMF")) {
            Reader records(data); size_t count = 0; uint32_t last = 0;
            while (records.remaining()) {
                uint32_t type = records.u32(), size = records.u32();
                if (size < 8 || size % 4 || ++count > 1000000) return false;
                auto payload = records.take(size - 8); last = type;
                // 纯 GDI 播放不理解 EMF+ 记录；不能把合法的 EMF+ 文件静默画成空白。
                if (type == 70 && payload.size() >= 8 && magic(payload.subspan(4), "EMF+")) return false;
            }
            Reader header(data); header.seek(48);
            if (header.u32() != data.size() || header.u32() != count || last != 14) return false;
            metafile = SetEnhMetaFileBits(unsigned(data.size()), data.data());
        }
        else {
            METAFILEPICT picture{ MM_ANISOTROPIC, 25400, 25400, nullptr };
            if (magic(data, std::string_view("\xd7\xcd\xc6\x9a", 4))) {
                if (data.size() < 40) return false;
                Reader checksum(data); uint16_t sum = 0; for (int i = 0; i < 10; ++i) sum ^= checksum.u16();
                if (sum != checksum.u16()) return false;
                Reader header(data); header.skip(6);
                int left = header.i16(), top = header.i16(), right = header.i16(), bottom = header.i16();
                uint16_t units = header.u16();
                if (!units || right <= left || bottom <= top) return false;
                picture.xExt = MulDiv(right - left, 2540, units); picture.yExt = MulDiv(bottom - top, 2540, units);
                data = data.subspan(22);
            }
            Reader records(data);
            uint16_t type = records.u16();
            if ((type != 1 && type != 2) || records.u16() != 9) return false;
            uint16_t version = records.u16(); if (version != 0x100 && version != 0x300) return false;
            if (uint64_t(records.u32()) * 2 != data.size()) return false;
            records.skip(8); uint16_t last = 1; size_t count = 0;
            while (records.remaining()) {
                uint32_t size = records.u32(); last = records.u16();
                if (size < 3 || ++count > 1000000) return false;
                records.skip((size_t(size) - 3) * 2);
                if (last == 0 && records.remaining()) return false;
            }
            if (last != 0) return false;
            metafile = SetWinMetaFileBits(unsigned(data.size()), data.data(), nullptr, &picture);
        }
        if (!metafile) return false;
        struct ReleaseMetafile { HENHMETAFILE handle; ~ReleaseMetafile() { DeleteEnhMetaFile(handle); } } release{ metafile };
        ENHMETAHEADER header{};
        if (!GetEnhMetaFileHeader(metafile, sizeof(header), &header)) return false;
        double width = double(header.rclFrame.right) - header.rclFrame.left;
        double height = double(header.rclFrame.bottom) - header.rclFrame.top;
        if (width > 0 && height > 0) { width *= 96.0 / 2540; height *= 96.0 / 2540; }
        else { width = double(header.rclBounds.right) - header.rclBounds.left + 1; height = double(header.rclBounds.bottom) - header.rclBounds.top + 1; }
        if (width <= 0 || height <= 0 || width > 1e7 || height > 1e7) return false;
        uint32_t intrinsicWidth = std::max(1u, uint32_t(std::llround(width))), intrinsicHeight = std::max(1u, uint32_t(std::llround(height)));
        width = intrinsicWidth; height = intrinsicHeight;
        double scale = std::min(1.0, double(std::clamp(maxEdge, 1u, 16384u)) / std::max(width, height));
        uint32_t w = std::max(1u, uint32_t(std::ceil(width * scale))), h = std::max(1u, uint32_t(std::ceil(height * scale)));
        if (region) { w = targetWidth; h = targetHeight; }
        pixelBytes(w, h);
        BITMAPINFO info{}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth = int(w);
        info.bmiHeader.biHeight = -int(h); info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32;
        HDC dc = CreateCompatibleDC(nullptr); if (!dc) return false;
        struct ReleaseDib {
            HDC dc; HBITMAP bitmap = nullptr; HGDIOBJ old = nullptr;
            ~ReleaseDib() { if (old) SelectObject(dc, old); if (bitmap) DeleteObject(bitmap); DeleteDC(dc); }
        } releaseDib{ dc };
        void* bits = nullptr; HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap || !bits) {
            if (bitmap) DeleteObject(bitmap);
            return false;
        }
        releaseDib.bitmap = bitmap;
        HGDIOBJ old = SelectObject(dc, bitmap);
        if (!old || old == HGDI_ERROR) return false;
        releaseDib.old = old;
        std::memset(bits, 255, size_t(w) * h * 4);
        RECT bounds{ 0, 0, int(w), int(h) };
        if (region) {
            if (!std::isfinite(region->left) || !std::isfinite(region->top) || !std::isfinite(region->width) ||
                !std::isfinite(region->height) || region->width < 1 || region->height < 1) return false;
            double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
            switch (region->rotation & 3) {
            case 1: a = 0; b = -1; c = 1; d = 0; f = width; break;
            case 2: a = -1; d = -1; e = width; f = height; break;
            case 3: a = 0; b = 1; c = -1; d = 0; e = height; break;
            default: break;
            }
            double sx = w / region->width, sy = h / region->height;
            XFORM transform{ float(sx * a), float(sy * b), float(sx * c), float(sy * d), float(sx * (e - region->left)), float(sy * (f - region->top)) };
            if (!SetGraphicsMode(dc, GM_ADVANCED) || !SetWorldTransform(dc, &transform)) return false;
            bounds = { 0, 0, int(intrinsicWidth), int(intrinsicHeight) };
            if (IntersectClipRect(dc, 0, 0, int(intrinsicWidth), int(intrinsicHeight)) == ERROR) return false;
        }
        bool ok = PlayEnhMetaFile(dc, metafile, &bounds) != FALSE;
        if (ok) {
            out.width = w; out.height = h;
            out.intrinsicWidth = intrinsicWidth; out.intrinsicHeight = intrinsicHeight;
            auto pixels = static_cast<uint8_t*>(bits); out.bgra.assign(pixels, pixels + size_t(w) * h * 4);
            for (size_t i = 3; i < out.bgra.size(); i += 4) out.bgra[i] = 255; // GDI 绘图不维护 alpha。
        }
        return ok;
    }
    catch (const InvalidImage&) {
        out = {};
        return false;
    }
    catch (const std::bad_alloc&) {
        out = {};
        return false;
    }
}

bool decodeMetafile(std::span<const uint8_t> data, Bitmap& out, uint32_t maxEdge) {
    return renderMetafileImpl(data, out, maxEdge);
}
bool renderMetafileRegion(std::span<const uint8_t> data, Bitmap& out, uint32_t width, uint32_t height, const MetafileRegion& region) {
    return renderMetafileImpl(data, out, 4096, width, height, &region);
}

}
