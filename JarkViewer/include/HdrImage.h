#pragma once

#include <opencv2/core.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jark {

enum class HdrKind {
    // 与 GPU 画布的 hdrMode 对应。
    None = 0,
    GainMap = 1,
    LinearFloat = 2,
    Pq = 3,
};

// Adobe HDR Gain Map 1.0 / ISO 21496-1 增益图元数据（log2 域）。
struct GainMapMetadata {
    std::array<float, 3> gainMapMin{ 0.0f, 0.0f, 0.0f };
    std::array<float, 3> gainMapMax{ 0.0f, 0.0f, 0.0f };
    std::array<float, 3> gamma{ 1.0f, 1.0f, 1.0f };
    std::array<float, 3> offsetSdr{ 1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f };
    std::array<float, 3> offsetHdr{ 1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f };
    float hdrCapacityMin = 0.0f;
    float hdrCapacityMax = 0.0f;
    bool baseRenditionIsHdr = false;
    bool useBaseColorSpace = true;

    // 按当前显示器的线性 HDR 裕量（maxLuminance / sdrWhiteLevel >= 1.0）计算增益权重 W。
    float computeWeight(float displayHeadroom) const noexcept;

    // 增益图最大线性亮度倍率（2^max(gainMapMax)）。
    float maxBoostLinear() const noexcept;
};

// 附着在 ImageAsset 上的 HDR 显示数据；SDR 路径、编辑、打印与批处理仍使用 primaryFrame。
struct HdrImageData {
    HdrKind kind = HdrKind::None;
    // GainMap：保留源色域（如 Display P3）的 8 位基础图（已应用 EXIF 方向，未经过显示器 ICC 裁切）。
    // LinearFloat / Pq：BGR(A) 线性浮点，带 alpha 时预乘。1.0 分别对应 SDR 白点或 80 nit。
    cv::Mat baseImage;
    std::vector<cv::Mat> displayPyramid;
    // GainMap：已应用 EXIF 方向的增益图（CV_8UC1 或 CV_8UC3 BGR）。
    cv::Mat gainMap;
    GainMapMetadata gainMapMetadata;
    // 行主序 3x3 线性原色转换矩阵：baseLinear RGB -> Rec.709 (scRGB) linear RGB。
    std::array<float, 9> baseToRec709{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    std::string description;

    bool isValid() const noexcept {
        if (kind == HdrKind::GainMap)
            return !baseImage.empty() && !gainMap.empty();
        if (kind == HdrKind::LinearFloat || kind == HdrKind::Pq)
            return !baseImage.empty() && baseImage.depth() == CV_32F;
        return false;
    }
};

// 解析 Adobe hdrgm XMP（支持属性形式与 <rdf:Seq><rdf:li> 三通道形式）。
bool parseAdobeGainMapXmp(std::string_view xmpXml, GainMapMetadata& out);

// 解析 ISO 21496-1 二进制 APP2 载荷（不含 "urn:iso:std:iso:ts:21496:-1\0" 头）。
bool parseIso21496GainMap(std::span<const uint8_t> payload, GainMapMetadata& out);

// 由内嵌 ICC 计算线性原色 -> Rec.709 (D65) 3x3 矩阵；缺省或非标准矩阵 ICC 返回单位阵。
std::array<float, 9> computeIccToRec709Matrix(std::span<const uint8_t> iccProfile);

// 从 JPEG 文件字节中提取 Ultra HDR 增益图（MPF / GContainer XMP）及元数据。
std::shared_ptr<HdrImageData> tryExtractJpegUltraHdr(
    std::span<const uint8_t> fileBuf,
    const cv::Mat& orientedBaseImage,
    int exifOrientation,
    std::span<const uint8_t> embeddedIcc);

// 若浮点图包含超过 SDR 白点（> 1.05）的有效高动态范围像素，则保留 LinearFloat HDR 源。
std::shared_ptr<HdrImageData> tryBuildLinearHdr(const cv::Mat& floatImg);

// NCLX、PNG cICP 和 ICC cICP 共用 H.273 原色与传递函数编号。
std::optional<std::array<float, 9>> pqColorMatrix(int primaries, int transfer,
    std::span<const uint8_t> icc = {});
std::shared_ptr<HdrImageData> tryBuildPqHdr(const cv::Mat& encoded,
    const std::array<float, 9>& toRec709, unsigned maxCode);
cv::Mat makeSdrImage(const HdrImageData& hdr);
cv::Mat encodeLinearSdr(const cv::Mat& linear, const std::array<float, 9>& toRec709);
const std::vector<uint8_t>& hdrFallbackSrgbProfile();

// FFmpeg 的静态 OpenEXR 解码器直接交付线性像素。
cv::Mat decodeOpenExr(std::span<const uint8_t> bytes, std::array<float, 9>& toRec709);

// 按标准 EXIF 方向（1~8）变换像素，供主解码与 Ultra HDR GainMap 共用。
void applyExifOrientation(int orientation, cv::Mat& img);

// CPU 参考求值：与 GPU 着色器使用同一公式，供 --probe --hdr-test 验证。
std::array<float, 3> evaluateGainMapScRgb(
    const std::array<float, 3>& baseSrgb,
    const std::array<float, 3>& gainSample,
    const GainMapMetadata& meta,
    const std::array<float, 9>& baseToRec709,
    float displayHeadroom,
    float sdrWhiteScale) noexcept;

} // namespace jark
