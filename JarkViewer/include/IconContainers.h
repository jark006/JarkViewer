#pragma once

// 查看器与 Shell 缩略图共用容器边界检查；像素解码由各自的后端提供。
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace jark::icons {
using Bytes = std::span<const uint8_t>;
inline uint32_t le32(Bytes b, size_t p) {
    return uint32_t(b[p]) | uint32_t(b[p + 1]) << 8 | uint32_t(b[p + 2]) << 16 | uint32_t(b[p + 3]) << 24;
}
inline uint32_t be32(Bytes b, size_t p) {
    return uint32_t(b[p]) << 24 | uint32_t(b[p + 1]) << 16 | uint32_t(b[p + 2]) << 8 | uint32_t(b[p + 3]);
}
inline bool tag(Bytes b, size_t p, std::string_view s) {
    return p <= b.size() && s.size() <= b.size() - p && std::memcmp(b.data() + p, s.data(), s.size()) == 0;
}
struct Ani {
    std::vector<Bytes> icons;
    std::vector<uint32_t> sequence;
    std::vector<int> durations;
};
inline bool parseAni(Bytes b, Ani& out) {
    out = {};
    if (b.size() < 12 || !tag(b, 0, "RIFF") || !tag(b, 8, "ACON") || le32(b, 4) != b.size() - 8)
        return false;
    uint32_t frames = 0, steps = 0, rate = 0, flags = 0;
    bool header = false;
    std::vector<uint32_t> rates, sequence;
    auto chunks = [&](Bytes region, bool fram) {
        for (size_t p = 0; p < region.size();) {
            if (region.size() - p < 8) return false;
            size_t n = le32(region, p + 4);
            if (n > region.size() - p - 8) return false;
            Bytes value = region.subspan(p + 8, n);
            if (fram && tag(region, p, "icon")) {
                if (out.icons.size() >= 4096) return false;
                out.icons.push_back(value);
            }
            else if (!fram && tag(region, p, "anih")) {
                if (header || n != 36 || le32(value, 0) != 36) return false;
                header = true;
                frames = le32(value, 4); steps = le32(value, 8);
                rate = le32(value, 28); flags = le32(value, 32);
            }
            else if (!fram && (tag(region, p, "rate") || tag(region, p, "seq "))) {
                if (n % 4 || n / 4 > 4096) return false;
                auto& dst = tag(region, p, "rate") ? rates : sequence;
                if (!dst.empty()) return false;
                for (size_t i = 0; i < n; i += 4) dst.push_back(le32(value, i));
            }
            size_t padded = n + (n & 1);
            if (padded > region.size() - p - 8) return false;
            p += 8 + padded;
        }
        return true;
    };
    // LIST 只展开 fram 一层，拒绝递归嵌套，避免恶意文件耗尽栈。
    for (size_t p = 12; p < b.size();) {
        if (b.size() - p < 8) return false;
        size_t n = le32(b, p + 4), padded = n + (n & 1);
        if (padded > b.size() - p - 8) return false;
        if (tag(b, p, "LIST") && n >= 4 && tag(b, p + 8, "fram")) {
            if (!chunks(b.subspan(p + 12, n - 4), true)) return false;
        }
        else if (!chunks(b.subspan(p, 8 + padded), false)) return false;
        p += 8 + padded;
    }
    if (!header || !(flags & 1) || !frames || frames != out.icons.size() || !steps || steps > 4096 ||
        ((flags & 2) && sequence.size() != steps) || (!rates.empty() && rates.size() != steps)) return false;
    for (uint32_t i = 0; i < steps; ++i) {
        uint32_t index = flags & 2 ? sequence[i] : i % frames;
        if (index >= frames) return false;
        uint32_t ticks = rates.empty() ? rate : rates[i];
        if (!ticks || ticks > 3600 * 60) return false;
        out.sequence.push_back(index);
        out.durations.push_back(int((uint64_t(ticks) * 1000 + 30) / 60));
    }
    return true;
}
struct Bitmap {
    int width = 0, height = 0;
    std::vector<uint8_t> bgra;
};
inline std::vector<uint8_t> largestIcon(Bytes b) {
    if (b.size() < 6 || b[0] || b[1] || b[3] || (b[2] != 1 && b[2] != 2)) return {};
    size_t count = b[4] | size_t(b[5]) << 8;
    if (!count || count > (b.size() - 6) / 16) return {};
    size_t best = 0, area = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t p = 6 + i * 16, offset = le32(b, p + 12), length = le32(b, p + 8);
        if (offset > b.size() || length > b.size() - offset || !length) continue;
        size_t pixels = size_t(b[p] ? b[p] : 256) * (b[p + 1] ? b[p + 1] : 256);
        if (pixels > area) { best = p; area = pixels; }
    }
    if (!area) return {};
    std::vector<uint8_t> result(b.begin(), b.begin() + 6);
    result[4] = 1; result[5] = 0;
    result.insert(result.end(), b.begin() + best, b.begin() + best + 16);
    result[18] = 22; result[19] = result[20] = result[21] = 0;
    size_t offset = le32(b, best + 12), length = le32(b, best + 8);
    result.insert(result.end(), b.begin() + offset, b.begin() + offset + length);
    return result;
}
struct IcnsEntry { std::string_view type; Bytes data; };
inline bool parseIcns(Bytes b, std::vector<IcnsEntry>& entries) {
    entries.clear();
    if (b.size() < 8 || !tag(b, 0, "icns") || be32(b, 4) != b.size()) return false;
    for (size_t p = 8; p < b.size();) {
        if (b.size() - p < 8 || entries.size() >= 4096) return false;
        size_t n = be32(b, p + 4);
        if (n < 8 || n > b.size() - p) return false;
        entries.push_back({ std::string_view(reinterpret_cast<const char*>(b.data() + p), 4), b.subspan(p + 8, n - 8) });
        p += n;
    }
    return true;
}
template<class Decode>
std::vector<Bitmap> decodeIcns(Bytes b, Decode decode) {
    std::vector<IcnsEntry> entries;
    if (!parseIcns(b, entries)) return {};
    std::vector<Bitmap> result;
    size_t totalBytes = 0;
    for (const auto& e : entries) {
        Bitmap img;
        // 现代条目只接受已知图像类型，TOC/name/嵌套外观等元数据不能当像素。
        if (e.type == "icp4" || e.type == "icp5" || e.type == "icp6" || e.type == "ic07" ||
            e.type == "ic08" || e.type == "ic09" || e.type == "ic10" || e.type == "ic11" ||
            e.type == "ic12" || e.type == "ic13" || e.type == "ic14" || e.type == "icsb" || e.type == "icsB") {
            if (decode(e.data, img)) {
                totalBytes += img.bgra.size();
                if (totalBytes > (128ull << 20)) return {};
                result.push_back(std::move(img));
            }
            continue;
        }
        int monoSide = e.type == "ics#" ? 16 : e.type == "ICN#" ? 32 : e.type == "ich#" ? 48 : 0;
        if (monoSide) {
            size_t pixels = size_t(monoSide) * monoSide, plane = pixels / 8;
            if (e.data.size() != plane * 2) continue;
            img.width = img.height = monoSide;
            img.bgra.resize(pixels * 4);
            for (size_t i = 0; i < pixels; ++i) {
                uint8_t bit = uint8_t(128 >> (i % 8));
                img.bgra[i * 4] = img.bgra[i * 4 + 1] = img.bgra[i * 4 + 2] = e.data[i / 8] & bit ? 0 : 255;
                img.bgra[i * 4 + 3] = e.data[plane + i / 8] & bit ? 255 : 0;
            }
            totalBytes += img.bgra.size();
            if (totalBytes > (128ull << 20)) return {};
            result.push_back(std::move(img));
            continue;
        }
        int side = e.type == "is32" ? 16 : e.type == "il32" ? 32 : e.type == "ih32" ? 48 : e.type == "it32" ? 128 : 0;
        if (!side) continue;
        size_t count = size_t(side) * side;
        img.width = img.height = side;
        img.bgra.assign(count * 4, 255);
        Bytes data = e.data;
        if (side == 128) {
            if (data.size() < 4 || le32(data, 0) != 0) continue;
            data = data.subspan(4);
        }
        bool ok = true;
        if (data.size() == count * 3) {
            for (size_t i = 0; i < count; ++i)
                for (int c = 0; c < 3; ++c) img.bgra[i * 4 + 2 - c] = data[i * 3 + c];
        }
        else if (data.size() == count * 4) {
            for (size_t i = 0; i < count; ++i)
                for (int c = 0; c < 3; ++c) img.bgra[i * 4 + 2 - c] = data[i * 4 + 1 + c];
        }
        else {
            size_t p = 0;
            for (int c = 0; c < 3 && ok; ++c) {
                size_t i = 0;
                while (i < count) {
                    if (p >= data.size()) { ok = false; break; }
                    uint8_t control = data[p++];
                    size_t n = control < 128 ? control + 1 : control - 125;
                    if (n > count - i || (control >= 128 ? 1 : n) > data.size() - p) { ok = false; break; }
                    for (size_t j = 0; j < n; ++j) img.bgra[(i + j) * 4 + 2 - c] = data[p + (control < 128 ? j : 0)];
                    p += control < 128 ? n : 1;
                    i += n;
                }
            }
            ok = ok && p == data.size();
        }
        std::string_view mask = side == 16 ? "s8mk" : side == 32 ? "l8mk" : side == 48 ? "h8mk" : "t8mk";
        for (const auto& m : entries) if (m.type == mask) {
            if (m.data.size() != count) { ok = false; break; }
            for (size_t i = 0; i < count; ++i) img.bgra[i * 4 + 3] = m.data[i];
        }
        if (ok) {
            totalBytes += img.bgra.size();
            if (totalBytes > (128ull << 20)) return {};
            result.push_back(std::move(img));
        }
    }
    return result;
}
} // namespace jark::icons
