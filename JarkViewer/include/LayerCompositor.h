#pragma once

#include "AdditionalImageFormats.h"
#include "ImageBinaryReader.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace jark::formats::detail {

// Aseprite 的公开 blend-mode 编号；XCF 在解码器中显式映射，不能把未知效果当 Normal。
enum class Blend { Normal, Multiply, Screen, Overlay, Darken, Lighten, Dodge, Burn,
    HardLight, SoftLight, Difference, Exclusion, Hue, Saturation, Color, Luminosity,
    Addition, Subtract, Divide, GrainExtract, GrainMerge, LinearBurn, HsvHue, HsvSaturation, HsvValue,
    HslColor, LegacySoftLight };

inline double clampUnit(double x) noexcept { return std::isfinite(x) ? std::clamp(x, 0.0, 1.0) : 0.0; }
inline double transferLookup(double x, bool inverse) {
    static const auto tables = [] {
        std::array<std::array<double, 4097>, 2> values{};
        for (size_t i = 0; i <= 4096; ++i) {
            const double v = i / 4096.0;
            values[0][i] = v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4);
            values[1][i] = v <= .0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - .055;
        }
        return values;
    }();
    const double position = clampUnit(x) * 4096;
    const size_t index = (std::min)(size_t(position), size_t(4095));
    const auto& values = tables[inverse ? 1 : 0];
    return std::lerp(values[index], values[index + 1], position - index);
}
inline double linear(double x) { return transferLookup(x, false); }
inline double nonlinear(double x) { return transferLookup(x, true); }
inline uint8_t byte(double x) { return uint8_t(std::lround(clampUnit(x) * 255)); }

using Color = std::array<double, 3>;
struct ToneTransfer {
    void* context;
    double (*decode)(void*, int, double);
    double (*encode)(void*, int, double);
};
inline double decodeTone(const ToneTransfer* tone, int channel, double value) { return clampUnit(tone ? tone->decode(tone->context, channel, value) : linear(value)); }
inline double encodeTone(const ToneTransfer* tone, int channel, double value) { return clampUnit(tone ? tone->encode(tone->context, channel, value) : nonlinear(value)); }
inline double luminance(const Color& c) { return .3 * c[0] + .59 * c[1] + .11 * c[2]; }
inline double saturation(const Color& c) { return *std::max_element(c.begin(), c.end()) - *std::min_element(c.begin(), c.end()); }
inline Color setLum(Color c, double value) {
    value = clampUnit(value);
    double delta = value - luminance(c); for (auto& v : c) v += delta;
    double low = *std::min_element(c.begin(), c.end()), high = *std::max_element(c.begin(), c.end());
    if (low < 0 && value > low) for (auto& v : c) v = value + (v - value) * value / (value - low);
    if (high > 1 && high > value) for (auto& v : c) v = value + (v - value) * (1 - value) / (high - value);
    for (auto& v : c) v = clampUnit(v);
    return c;
}
inline Color setSat(Color c, double value) {
    std::array<size_t, 3> order{ 0, 1, 2 };
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return c[a] < c[b]; });
    double lo = c[order[0]], hi = c[order[2]];
    c[order[1]] = hi > lo ? (c[order[1]] - lo) * value / (hi - lo) : 0;
    c[order[2]] = hi > lo ? value : 0; c[order[0]] = 0; return c;
}
inline Color rgbToHsv(Color c) {
    double lo = *std::min_element(c.begin(), c.end()), hi = *std::max_element(c.begin(), c.end()), delta = hi - lo;
    double hue = 0;
    if (delta) {
        if (hi == c[0]) hue = (c[1] - c[2]) / delta;
        else if (hi == c[1]) hue = 2 + (c[2] - c[0]) / delta;
        else hue = 4 + (c[0] - c[1]) / delta;
        hue /= 6; if (hue < 0) hue += 1;
    }
    return { hue, hi ? delta / hi : 0, hi };
}
inline Color hsvToRgb(Color c) {
    double hue = std::isfinite(c[0]) ? c[0] - std::floor(c[0]) : 0.0;
    double sat = clampUnit(c[1]);
    double val = clampUnit(c[2]);
    double h = hue * 6.0;
    int sector = static_cast<int>(std::floor(h));
    if (sector < 0 || sector >= 6) sector = 0;
    double f = h - std::floor(h), p = val * (1 - sat);
    double q = val * (1 - sat * f), t = val * (1 - sat * (1 - f));
    switch (sector) {
    case 0: return { val, t, p }; case 1: return { q, val, p }; case 2: return { p, val, t };
    case 3: return { p, q, val }; case 4: return { t, p, val }; default: return { val, p, q };
    }
}

inline Color blend(Color b, Color s, Blend mode) {
    if (mode == Blend::HslColor) {
        double lo = *std::min_element(s.begin(), s.end()), hi = *std::max_element(s.begin(), s.end());
        double sourceLight = (lo + hi) / 2;
        double sat = hi == lo ? 0 : (hi - lo) / (sourceLight <= .5 ? hi + lo : 2 - hi - lo);
        double light = (*std::min_element(b.begin(), b.end()) + *std::max_element(b.begin(), b.end())) / 2;
        double hue = rgbToHsv(s)[0], chroma = (1 - std::abs(2 * light - 1)) * sat;
        auto rgb = hsvToRgb({ hue, 1, chroma }); for (auto& value : rgb) value += light - chroma / 2;
        return rgb;
    }
    if (mode == Blend::Hue) return setLum(setSat(s, saturation(b)), luminance(b));
    if (mode == Blend::Saturation) return setLum(setSat(b, saturation(s)), luminance(b));
    if (mode == Blend::Color) return setLum(s, luminance(b));
    if (mode == Blend::Luminosity) return setLum(b, luminance(s));
    if (mode == Blend::HsvHue || mode == Blend::HsvSaturation || mode == Blend::HsvValue) {
        auto bh = rgbToHsv(b), sh = rgbToHsv(s);
        if (mode == Blend::HsvHue && sh[1]) bh[0] = sh[0];
        if (mode == Blend::HsvSaturation) bh[1] = sh[1];
        if (mode == Blend::HsvValue) bh[2] = sh[2];
        return hsvToRgb(bh);
    }
    Color result{};
    for (int i = 0; i < 3; ++i) {
        double x = b[i], y = s[i], value = y;
        switch (mode) {
        case Blend::Normal: break;
        case Blend::Multiply: value = x * y; break;
        case Blend::Screen: value = x + y - x * y; break;
        case Blend::Overlay: value = x <= .5 ? 2 * x * y : 1 - 2 * (1 - x) * (1 - y); break;
        case Blend::Darken: value = std::min(x, y); break;
        case Blend::Lighten: value = std::max(x, y); break;
        case Blend::Dodge: value = x == 0 ? 0 : y == 1 ? 1 : x / (1 - y); break;
        case Blend::Burn: value = x == 1 ? 1 : y == 0 ? 0 : 1 - (1 - x) / y; break;
        case Blend::HardLight: value = y <= .5 ? 2 * x * y : 1 - 2 * (1 - x) * (1 - y); break;
        case Blend::SoftLight: value = y <= .5 ? x - (1 - 2 * y) * x * (1 - x) :
            x + (2 * y - 1) * ((x <= .25 ? ((16 * x - 12) * x + 4) * x : std::sqrt((std::max)(0.0, x))) - x); break;
        case Blend::Difference: value = std::abs(x - y); break;
        case Blend::Exclusion: value = x + y - 2 * x * y; break;
        case Blend::Addition: value = x + y; break;
        case Blend::Subtract: value = x - y; break;
        case Blend::Divide: value = y == 0 ? 1 : x / y; break;
        case Blend::GrainExtract: value = x - y + .5; break;
        case Blend::GrainMerge: value = x + y - .5; break;
        case Blend::LinearBurn: value = x + y - 1; break;
        case Blend::LegacySoftLight: value = (1 - y) * x * x + y * (1 - (1 - x) * (1 - x)); break;
        default: throw InvalidImage();
        }
        result[i] = std::clamp(value, 0.0, 1.0);
    }
    return result;
}

inline void compositePixel(uint8_t* dst, const uint8_t* src, double opacity, Blend mode,
    bool linearBlend = false, bool linearComposite = false, int compositeMode = 1, const ToneTransfer* tone = nullptr) {
    if (mode == Blend::Normal && opacity == 1.0 && !linearBlend && !linearComposite && compositeMode == 1) {
        const uint32_t sa = src[3], da = dst[3], inverse = 255 - sa;
        const uint32_t alpha = sa * 255 + da * inverse;
        if (!sa) return;
        for (int channel = 0; channel < 3; ++channel)
            dst[channel] = static_cast<uint8_t>((src[channel] * sa * 255 + dst[channel] * da * inverse + alpha / 2) / alpha);
        dst[3] = static_cast<uint8_t>((alpha + 127) / 255);
        return;
    }
    double sa = src[3] / 255.0 * opacity, da = dst[3] / 255.0;
    if (!sa && (compositeMode == 1 || compositeMode == 2)) return;
    Color s{ src[2] / 255.0, src[1] / 255.0, src[0] / 255.0 }, d{ dst[2] / 255.0, dst[1] / 255.0, dst[0] / 255.0 };
    Color sb = s, db = d;
    if (linearBlend) for (int i = 0; i < 3; ++i) { sb[i] = decodeTone(tone, i, s[i]); db[i] = decodeTone(tone, i, d[i]); }
    auto b = blend(db, sb, mode);
    if (linearBlend != linearComposite) for (int i = 0; i < 3; ++i) b[i] = linearComposite ? decodeTone(tone, i, b[i]) : encodeTone(tone, i, b[i]);
    if (linearComposite) {
        if (linearBlend) { s = sb; d = db; }
        else for (int i = 0; i < 3; ++i) { s[i] = decodeTone(tone, i, s[i]); d[i] = decodeTone(tone, i, d[i]); }
    }
    double alpha = compositeMode == 2 ? da : compositeMode == 3 ? sa : compositeMode == 4 ? da * sa : sa + da - sa * da;
    for (int i = 0; i < 3; ++i) {
        double value = 0;
        if (alpha > 0) {
            if (compositeMode == 2) value = d[i] * (1 - sa) + b[i] * sa;
            else if (compositeMode == 3) value = s[i] * (1 - da) + b[i] * da;
            else if (compositeMode == 4) value = b[i];
            else value = (d[i] * da * (1 - sa) + s[i] * sa * (1 - da) + b[i] * sa * da) / alpha;
        }
        dst[2 - i] = byte(linearComposite ? encodeTone(tone, i, value) : value);
    }
    dst[3] = byte(alpha);
}

inline Bitmap canvas(uint32_t w, uint32_t h) { return { w, h, std::vector<uint8_t>(pixelBytes(w, h)), {} }; }

inline void composite(Bitmap& dst, const Bitmap& src, int32_t left, int32_t top, double opacity, Blend mode,
    bool linearBlend = false, bool linearComposite = false, int compositeMode = 1, const ToneTransfer* tone = nullptr) {
    int64_t x0 = std::max<int64_t>(0, left), y0 = std::max<int64_t>(0, top);
    int64_t x1 = std::min<int64_t>(dst.width, int64_t(left) + src.width), y1 = std::min<int64_t>(dst.height, int64_t(top) + src.height);
    if (compositeMode == 3 || compositeMode == 4) {
        // Clip-to-layer / intersection 的源覆盖范围外也应透明，不能保留旧画布。
        for (uint32_t y = 0; y < dst.height; ++y) for (uint32_t x = 0; x < dst.width; ++x)
            if (x < x0 || x >= x1 || y < y0 || y >= y1)
                std::fill_n(dst.bgra.data() + (size_t(y) * dst.width + x) * 4, 4, uint8_t(0));
    }
    for (int64_t y = y0; y < y1; ++y) for (int64_t x = x0; x < x1; ++x)
        compositePixel(dst.bgra.data() + (size_t(y) * dst.width + size_t(x)) * 4,
            src.bgra.data() + (size_t(y - top) * src.width + size_t(x - left)) * 4,
            opacity, mode, linearBlend, linearComposite, compositeMode, tone);
}
}
