// 测试专用桥接器：编译到 TEMP，检查完整动画各帧的直通 alpha 像素。
// 产品 DLL 只输出首帧缩略图，不能代替后续关联 cel / 调色板 / tilemap 的验证。
#include "AdditionalImageFormats.h"
#include <algorithm>

extern "C" __declspec(dllexport) int decode_frame(const uint8_t* data, size_t size, size_t frame,
    uint8_t* pixels, size_t capacity, uint32_t* width, uint32_t* height, int* duration) noexcept {
    try {
        jark::formats::Animation result;
        if (jark::formats::sniff({ data, size }) == jark::formats::Kind::Aseprite) {
            if (!jark::formats::decodeAseprite({ data, size }, result)) return 0;
        }
        else {
            jark::formats::Bitmap image;
            if (!jark::formats::decodeXcf({ data, size }, image)) return 0;
            result.frames.push_back(std::move(image)); result.durations.push_back(0);
        }
        if (frame >= result.frames.size()) return 0;
        const auto& image = result.frames[frame];
        if (image.bgra.size() > capacity) return 0;
        *width = image.width; *height = image.height; *duration = result.durations[frame];
        std::copy(image.bgra.begin(), image.bgra.end(), pixels);
        return int(result.frames.size());
    }
    catch (...) { return 0; }
}

extern "C" __declspec(dllexport) int render_metafile(const uint8_t* data, size_t size, uint32_t width,
    uint32_t height, double left, double top, double regionWidth, double regionHeight, int rotation,
    uint8_t* pixels, size_t capacity) noexcept {
    try {
        jark::formats::Bitmap image;
        jark::formats::MetafileRegion region{ left, top, regionWidth, regionHeight, rotation };
        if (!jark::formats::renderMetafileRegion({ data, size }, image, width, height, region) || image.bgra.size() > capacity) return 0;
        std::copy(image.bgra.begin(), image.bgra.end(), pixels); return 1;
    }
    catch (...) { return 0; }
}
