#include "AdditionalImageFormats.h"
#include "ImageBinaryReader.h"
#include "LayerCompositor.h"

#include <bit>
#include <map>
#include <string_view>
#include <set>
#include <lcms2.h>

namespace jark::formats {
using namespace detail;
namespace {

// 规格：GNOME/gimp devel-docs/xcf.txt、app/xcf/xcf-private.h 与 operations-enums.h。
// v4..6 和高位深 v7..11 来自不稳定开发版本，像素端序不确定，不能猜测。
struct Layer {
    uint32_t width = 0, height = 0, type = 0, mode = 0;
    int32_t x = 0, y = 0, compositeMode = 1, compositeSpace = 2, blendSpace = 2;
    double opacity = 1;
    bool visible = true, group = false, applyMask = true;
    uint64_t hierarchy = 0, mask = 0;
    std::vector<uint32_t> path;
    std::vector<size_t> children;
};

std::string_view string(Reader& r) {
    size_t size = r.u32(); if (!size) return {};
    auto bytes = r.take(size); require(bytes.back() == 0);
    return { reinterpret_cast<const char*>(bytes.data()), size - 1 };
}

Blend layerBlend(uint32_t mode) {
    switch (mode) {
    case 0: case 28: case 61: return Blend::Normal;
    case 3: case 30: return Blend::Multiply;
    case 4: case 31: return Blend::Screen;
    case 23: return Blend::Overlay;
    case 6: case 32: return Blend::Difference;
    case 7: case 33: return Blend::Addition;
    case 8: case 34: return Blend::Subtract;
    case 9: case 35: return Blend::Darken;
    case 10: case 36: return Blend::Lighten;
    case 11: case 37: return Blend::HsvHue;
    case 12: case 38: return Blend::HsvSaturation;
    case 13: case 39: return Blend::HslColor;
    case 14: case 40: return Blend::HsvValue;
    case 15: case 41: return Blend::Divide;
    case 16: case 42: return Blend::Dodge;
    case 17: case 43: return Blend::Burn;
    case 18: case 44: return Blend::HardLight;
    case 19: return Blend::LegacySoftLight;
    case 45: return Blend::SoftLight;
    case 20: case 46: return Blend::GrainExtract;
    case 21: case 47: return Blend::GrainMerge;
    case 52: return Blend::Exclusion;
    case 53: return Blend::LinearBurn;
    default: throw InvalidImage();
    }
}

struct Xcf {
    std::span<const uint8_t> data;
    uint32_t version = 0, width = 0, height = 0, base = 0, precision = 150, bytes = 1, compression = 1;
    size_t work = 0;
    size_t propertyCount = 0;
    bool isLinear = false;
    std::vector<uint8_t> palette, profile;
    std::vector<Layer> layers;
    std::vector<size_t> roots;
    cmsHPROFILE sourceProfile = nullptr;
    std::array<const cmsToneCurve*, 3> curves{};
    std::array<cmsToneCurve*, 3> inverseCurves{};
    ToneTransfer transfer{ this, toLinear, fromLinear };

    ~Xcf() { for (auto curve : inverseCurves) if (curve) cmsFreeToneCurve(curve); if (sourceProfile) cmsCloseProfile(sourceProfile); }
    static double sanitizeUnit(double v) noexcept {
        return std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 0.0;
    }
    static double toLinear(void* context, int channel, double value) {
        auto& self = *static_cast<Xcf*>(context);
        const double x = sanitizeUnit(value);
        return self.curves[channel] ? sanitizeUnit(cmsEvalToneCurveFloat(self.curves[channel], float(x))) : linear(x);
    }
    static double fromLinear(void* context, int channel, double value) {
        auto& self = *static_cast<Xcf*>(context);
        const double x = sanitizeUnit(value);
        return self.inverseCurves[channel] ? sanitizeUnit(cmsEvalToneCurveFloat(self.inverseCurves[channel], float(x))) : nonlinear(x);
    }
    void prepareColor() {
        if (profile.empty()) return;
        sourceProfile = cmsOpenProfileFromMem(profile.data(), unsigned(profile.size()));
        if (!sourceProfile) { profile.clear(); return; }
        auto space = cmsGetColorSpace(sourceProfile);
        require(space == cmsSigRgbData || (base == 1 && space == cmsSigGrayData));
        constexpr cmsTagSignature rgb[] = { cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag };
        bool needsCurves = isLinear;
        for (const auto& layer : layers) if (layer.visible && (layer.blendSpace == 1 || layer.blendSpace == -1 || layer.compositeSpace == 1 || layer.compositeSpace == -1)) needsCurves = true;
        for (int c = 0; c < 3; ++c) {
            curves[c] = static_cast<const cmsToneCurve*>(cmsReadTag(sourceProfile, space == cmsSigGrayData ? cmsSigGrayTRCTag : rgb[c]));
            if (!curves[c] && !needsCurves) continue;
            require(curves[c] && cmsIsToneCurveMonotonic(curves[c])); inverseCurves[c] = cmsReverseToneCurveEx(4096, curves[c]); require(inverseCurves[c]);
        }
    }
    void finishColor(Bitmap& out) {
        out.iccProfile = std::move(profile);
        require(normalizeGrayProfile(out));
    }

    uint64_t pointer(Reader& r) const { return version >= 11 ? r.u64() : r.u32(); }

    void properties(Reader& r, Layer* layer = nullptr) {
        for (size_t count = 0; ; ++count) {
            require(count < 65536 && ++propertyCount <= 1000000);
            uint32_t type = r.u32(), size = r.u32();
            if (type == 0) { require(size == 0); return; }
            Reader p(r.take(size), true);
            if (layer) {
                switch (type) {
                case 5: throw InvalidImage(); // 浮动选区依附目标影响合成，不能当普通图层。
                case 6: { auto opacity = p.u32(); require(opacity <= 255); layer->opacity = opacity / 255.0; break; }
                case 7: layer->mode = p.u32(); break;
                case 8: layer->visible = p.u32() != 0; break;
                case 11: layer->applyMask = p.u32() != 0; break;
                case 15: layer->x = p.i32(); layer->y = p.i32(); break;
                case 29: layer->group = true; break;
                case 30: require(size % 4 == 0 && size <= 256); layer->path.clear(); while (p.remaining()) layer->path.push_back(p.u32()); break;
                case 33: layer->opacity = p.f32(); require(std::isfinite(layer->opacity) && layer->opacity >= 0 && layer->opacity <= 1); break;
                case 35: layer->compositeMode = p.i32(); break;
                case 36: layer->compositeSpace = p.i32(); break;
                case 37: layer->blendSpace = p.i32(); break;
                default: break;
                }
            }
            else if (type == 1) {
                uint32_t colors = p.u32(); require(colors && colors <= 256);
                auto rgb = p.take(colors * 3); palette.assign(rgb.begin(), rgb.end());
            }
            else if (type == 17) { compression = p.u8(); require(compression <= 2); }
            else if (type == 21) {
                while (p.remaining()) {
                    auto name = string(p); p.skip(4); auto value = p.take(p.u32());
                    if (name == "icc-profile") { require(value.size() <= (4u << 20)); profile.assign(value.begin(), value.end()); }
                }
            }
        }
    }

    std::vector<uint8_t> tile(std::span<const uint8_t> source, size_t pixels, uint32_t bpp) {
        std::vector<uint8_t> result(pixels * bpp);
        if (compression == 0) { require(source.size() >= result.size()); std::copy_n(source.begin(), result.size(), result.begin()); }
        else if (compression == 2) require(inflateExact(source, result, 15, true));
        else {
            Reader r(source, true);
            for (uint32_t channel = 0; channel < bpp; ++channel) {
                size_t written = 0;
                while (written < pixels) {
                    uint8_t opcode = r.u8();
                    size_t count = opcode == 127 || opcode == 128 ? r.u16() : opcode < 127 ? opcode + 1 : 256 - opcode;
                    require(count && count <= pixels - written);
                    if (opcode <= 127) {
                        uint8_t value = r.u8();
                        for (size_t i = 0; i < count; ++i) result[(written + i) * bpp + channel] = value;
                    }
                    else {
                        auto values = r.take(count);
                        for (size_t i = 0; i < count; ++i) result[(written + i) * bpp + channel] = values[i];
                    }
                    written += count;
                }
            }
        }
        return result;
    }

    double sample(const uint8_t* value) const {
        Reader r({ value, bytes }, true);
        double result = 0;
        switch (precision / 100) {
        case 1: result = r.u8() / 255.0; break;
        case 2: result = r.u16() / 65535.0; break;
        case 3: result = r.u32() / 4294967295.0; break;
        case 5: {
            uint16_t bits = r.u16(); int exp = (bits >> 10) & 31; double mantissa = bits & 1023;
            require(exp != 31);
            result = std::ldexp(exp ? 1 + mantissa / 1024 : mantissa / 1024, exp ? exp - 15 : -14);
            if (bits & 0x8000) result = -result; break;
        }
        case 6: result = r.f32(); break;
        case 7: result = std::bit_cast<double>(r.u64()); break;
        default: throw InvalidImage();
        }
        require(std::isfinite(result)); return std::clamp(result, 0.0, 1.0);
    }

    void chargeWork(size_t cost) {
        require(cost <= (1ull << 30) && work <= (1ull << 30) - cost);
        work += cost;
    }

    size_t overlapWorkBytes(uint32_t targetW, uint32_t targetH, uint32_t srcW, uint32_t srcH, int32_t ox, int32_t oy) const {
        const int64_t left = (std::max<int64_t>)(0, ox);
        const int64_t top = (std::max<int64_t>)(0, oy);
        const int64_t right = (std::min<int64_t>)(targetW, int64_t(ox) + srcW);
        const int64_t bottom = (std::min<int64_t>)(targetH, int64_t(oy) + srcH);
        if (right <= left || bottom <= top) return 0;
        return static_cast<size_t>(right - left) * static_cast<size_t>(bottom - top) * 4u;
    }

    bool isEmptyTransparentHierarchy(uint64_t offset, uint32_t w, uint32_t h, uint32_t channels) const {
        if (channels != 2 && channels != 4) return false;
        Reader r(data, true); require(offset); r.seek(offset);
        require(r.u32() == w && r.u32() == h && r.u32() == channels * bytes);
        uint64_t level = pointer(r); require(level);
        for (size_t n = 0; pointer(r) != 0; ++n) require(n < 32);
        r.seek(level); require(r.u32() == w && r.u32() == h);
        return pointer(r) == 0;
    }

    Bitmap raster(uint64_t offset, uint32_t w, uint32_t h, uint32_t channels, bool mask = false) {
        Reader r(data, true); require(offset); r.seek(offset);
        require(r.u32() == w && r.u32() == h && r.u32() == channels * bytes);
        uint64_t level = pointer(r); require(level);
        for (size_t n = 0; pointer(r) != 0; ++n) require(n < 32);
        r.seek(level); require(r.u32() == w && r.u32() == h);
        size_t cols = (w + 63) / 64, rows = (h + 63) / 64, count = cols * rows;
        std::vector<uint64_t> offsets;
        uint64_t first = pointer(r);
        if (!first) {
            // GIMP 对全空图层只写一个空指针；空层与空蒙版同样必须计入工作预算，防止大量空层放大分配。
            chargeWork(pixelBytes(w, h, 4));
            auto empty = canvas(w, h);
            if (mask || channels == 1 || channels == 3) for (size_t i = 0; i < empty.bgra.size(); i += 4) {
                empty.bgra[i + 3] = 255;
                if (!mask && base == 2) { require(palette.size() >= 3); for (int c = 0; c < 3; ++c) empty.bgra[i + 2 - c] = palette[c]; }
            }
            return empty;
        }
        require(first < data.size()); offsets.push_back(first);
        for (size_t i = 1; i < count; ++i) { auto p = pointer(r); require(p && p < data.size()); offsets.push_back(p); }
        require(pointer(r) == 0);
        chargeWork(pixelBytes(w, h, channels * bytes));
        chargeWork(pixelBytes(w, h, 4));
        Bitmap result = canvas(w, h);
        for (size_t index = 0; index < count; ++index) {
            uint32_t left = uint32_t(index % cols) * 64, top = uint32_t(index / cols) * 64;
            uint32_t tw = std::min(64u, w - left), th = std::min(64u, h - top);
            uint64_t end = index + 1 < count ? offsets[index + 1] : data.size();
            require(end > offsets[index]);
            size_t size = size_t(std::min<uint64_t>(end - offsets[index], 1u << 20));
            auto decoded = tile(data.subspan(size_t(offsets[index]), size), size_t(tw) * th, channels * bytes);
            for (uint32_t y = 0; y < th; ++y) for (uint32_t x = 0; x < tw; ++x) {
                auto src = decoded.data() + (size_t(y) * tw + x) * channels * bytes;
                auto dst = result.bgra.data() + (size_t(y + top) * w + x + left) * 4;
                if (!mask && base == 2) {
                    size_t color = src[0]; require(color < palette.size() / 3 && bytes == 1);
                    for (int c = 0; c < 3; ++c) dst[2 - c] = palette[color * 3 + c];
                }
                else for (uint32_t c = 0; c < 3; ++c) {
                    double value = sample(src + (channels >= 3 && !mask ? c : 0) * bytes);
                    dst[2 - c] = byte(isLinear && !mask ? fromLinear(this, int(c), value) : value);
                }
                dst[3] = !mask && (channels == 2 || channels == 4) ? byte(sample(src + (channels - 1) * bytes)) : 255;
            }
        }
        return result;
    }

    void maskLayer(Bitmap& image, const Layer& layer, int32_t originX, int32_t originY) {
        if (!layer.mask || !layer.applyMask) return;
        Reader r(data, true); r.seek(layer.mask);
        uint32_t w = r.u32(), h = r.u32(); pixelBytes(w, h); string(r);
        Layer mask; properties(r, &mask); auto maskImage = raster(pointer(r), w, h, 1, true);
        for (uint32_t y = 0; y < image.height; ++y) for (uint32_t x = 0; x < image.width; ++x) {
            int64_t mx = int64_t(x) + originX - layer.x, my = int64_t(y) + originY - layer.y;
            uint8_t alpha = mx >= 0 && my >= 0 && mx < w && my < h ? maskImage.bgra[(size_t(my) * w + size_t(mx)) * 4] : 0;
            auto& a = image.bgra[(size_t(y) * image.width + x) * 4 + 3]; a = uint8_t((unsigned(a) * alpha + 127) / 255);
        }
    }

    void render(Bitmap& target, const std::vector<size_t>& list, size_t depth = 0) {
        require(depth <= 64 && uint64_t(target.bgra.size()) * (depth + 2) <= (512ull << 20));
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            const Layer& layer = layers[*it]; if (!layer.visible || layer.opacity == 0) continue;
            int mode = layer.compositeMode; require(mode != INT32_MIN); mode = std::abs(mode);
            int blendSpace = layer.blendSpace, compositeSpace = layer.compositeSpace;
            require(blendSpace != INT32_MIN && compositeSpace != INT32_MIN);
            blendSpace = std::abs(blendSpace); compositeSpace = std::abs(compositeSpace);
            require(mode >= 1 && mode <= 4 && (blendSpace == 1 || blendSpace == 2) && (compositeSpace == 1 || compositeSpace == 2));
            Blend blendMode = layerBlend(layer.mode);
            if (layer.group) {
                if (layer.mode == 61) {
                    require(layer.opacity == 1 && (!layer.mask || !layer.applyMask));
                    render(target, layer.children, depth + 1);
                }
                else {
                    if (layer.children.empty() && (mode == 1 || mode == 2))
                        continue; // 透明空组在 Union/Clip-to-backdrop 下不改变目标像素
                    const size_t groupBytes = pixelBytes(width, height, 4);
                    chargeWork(groupBytes);
                    Bitmap group = canvas(width, height); render(group, layer.children, depth + 1);
                    maskLayer(group, layer, 0, 0);
                    chargeWork(groupBytes);
                    composite(target, group, 0, 0, layer.opacity, blendMode, blendSpace == 1, compositeSpace == 1, mode, &transfer);
                }
            }
            else {
                require(layer.type <= 5 && layer.type / 2 == base);
                uint32_t channels = base == 0 ? 3 + (layer.type & 1) : 1 + (layer.type & 1);
                if ((mode == 1 || mode == 2) && isEmptyTransparentHierarchy(layer.hierarchy, layer.width, layer.height, channels))
                    continue; // 透明空层在模式 1/2 下不产生任何贡献，避免空画布分配与全图遍历
                auto image = raster(layer.hierarchy, layer.width, layer.height, channels);
                maskLayer(image, layer, layer.x, layer.y);
                const size_t compBytes = overlapWorkBytes(target.width, target.height, image.width, image.height, layer.x, layer.y);
                if (compBytes > 0 || mode == 3 || mode == 4) {
                    chargeWork(mode == 3 || mode == 4 ? pixelBytes(target.width, target.height, 4) : compBytes);
                    composite(target, image, layer.x, layer.y, layer.opacity, blendMode, blendSpace == 1, compositeSpace == 1, mode, &transfer);
                }
            }
        }
    }

    Bitmap decode() {
        Reader r(data, true); auto header = r.take(14); require(header[13] == 0);
        if (std::memcmp(header.data() + 9, "file", 4) != 0) {
            require(header[9] == 'v');
            for (int i = 10; i < 13; ++i) { require(header[i] >= '0' && header[i] <= '9'); version = version * 10 + header[i] - '0'; }
        }
        require(version <= 13 && !(version >= 4 && version <= 6));
        width = r.u32(); height = r.u32(); base = r.u32(); pixelBytes(width, height); require(base <= 2);
        if (version >= 4) precision = r.u32();
        isLinear = precision % 100 == 0;
        require(precision % 100 == 0 || precision % 100 == 50 || precision % 100 == 75);
        switch (precision / 100) { case 1: bytes = 1; break; case 2: case 5: bytes = 2; break; case 3: case 6: bytes = 4; break; case 7: bytes = 8; break; default: throw InvalidImage(); }
        require(bytes == 1 || version >= 12); if (base == 2) require(bytes == 1 && !isLinear);
        properties(r);
        std::vector<uint64_t> offsets; std::set<uint64_t> visited;
        for (;;) { auto p = pointer(r); if (!p) break; require(offsets.size() < 8192 && p < data.size() && visited.insert(p).second); offsets.push_back(p); }
        for (size_t n = 0; ; ++n) { auto p = pointer(r); if (!p) break; require(n < 8192 && p < data.size()); }
        require(!offsets.empty());
        std::map<std::vector<uint32_t>, size_t> paths;
        for (auto offset : offsets) {
            r.seek(offset); Layer layer;
            layer.width = r.u32(); layer.height = r.u32(); layer.type = r.u32(); string(r); properties(r, &layer);
            layer.hierarchy = pointer(r); layer.mask = pointer(r);
            require(layer.hierarchy < data.size() && layer.mask < data.size());
            if (!layer.group) pixelBytes(layer.width, layer.height);
            size_t index = layers.size();
            if (layer.path.empty()) { layer.path.push_back(uint32_t(roots.size())); roots.push_back(index); }
            else {
                require(layer.path.size() >= 2);
                auto parentPath = layer.path; parentPath.pop_back(); auto parent = paths.find(parentPath);
                require(parent != paths.end() && layers[parent->second].group);
                require(layer.path.back() == layers[parent->second].children.size()); layers[parent->second].children.push_back(index);
            }
            require(paths.emplace(layer.path, index).second); layers.push_back(std::move(layer));
        }
        prepareColor();
        Bitmap out = canvas(width, height); render(out, roots); finishColor(out); return out;
    }
};
}

bool decodeXcf(std::span<const uint8_t> data, Bitmap& out) {
    out = {};
    try { require(sniff(data) == Kind::Xcf); out = Xcf{ data }.decode(); return true; }
    catch (const InvalidImage&) { return false; }
}
}
