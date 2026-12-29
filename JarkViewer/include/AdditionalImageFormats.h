#pragma once

#include <cstdint>
#include <span>
#include <vector>

// 查看器与 Shell 缩略图共用；只解析内存，不解包到磁盘，也不读写设置。
namespace jark::formats {

enum class Kind { None, Gzip, PaintZip, Xcf, Aseprite, Ktx, Vtf, Metafile };

struct Bitmap {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra; // 直通 alpha，与 ImageAsset 的约定一致。
    std::vector<uint8_t> iccProfile;
    uint32_t intrinsicWidth = 0, intrinsicHeight = 0; // 仅矢量图有独立于光栅的名义尺寸。
};

struct Animation {
    std::vector<Bitmap> frames;
    std::vector<int> durations;
};

// 解码器输出 BGRA；灰度 ICC 先转换成 sRGB，并同步标签，避免交给 RGB CMS 时失效。
bool normalizeGrayProfile(Bitmap& bitmap);
// 同一动画的灰度 ICC 变换与目标标签只创建一次。
bool normalizeGrayProfiles(std::span<Bitmap> bitmaps);

Kind sniff(std::span<const uint8_t> data) noexcept;
bool inflateGzip(std::span<const uint8_t> data, std::vector<uint8_t>& out);
bool extractPaintComposite(std::span<const uint8_t> data, std::vector<uint8_t>& out);
bool textureToDds(std::span<const uint8_t> data, std::vector<uint8_t>& out);
bool decodeMetafile(std::span<const uint8_t> data, Bitmap& out, uint32_t maxEdge = 4096);
struct MetafileRegion { double left, top, width, height; int rotation = 0; };
bool renderMetafileRegion(std::span<const uint8_t> data, Bitmap& out, uint32_t width, uint32_t height,
    const MetafileRegion& region);
bool decodeXcf(std::span<const uint8_t> data, Bitmap& out);
// firstFrameOnly 只省略后续帧的像素合成，仍验证整个容器，不接受损坏的尾帧。
bool decodeAseprite(std::span<const uint8_t> data, Animation& out, bool firstFrameOnly = false);

}
