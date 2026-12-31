#include "ImageResampler.h"

#include "PackedImage.h"
#include "jarkUtils.h"

#include <algorithm>
#include <cmath>

namespace jark {
namespace {

    cv::Mat premultiplyForSampling(const cv::Mat& image) {
        if (image.type() != CV_8UC4)
            return image;
        bool hasAlpha = false;
        for (int y = 0; y < image.rows && !hasAlpha; ++y) {
            const auto* pixels = image.ptr<cv::Vec4b>(y);
            for (int x = 0; x < image.cols; ++x)
                if (pixels[x][3] != 255) { hasAlpha = true; break; }
        }
        if (!hasAlpha)
            return image;
        // 只转换实际裁剪块，避免巨幅透明图放大时复制全图；浮点保留低 alpha 的颜色精度。
        cv::Mat premultiplied;
        image.convertTo(premultiplied, CV_32FC4);
        for (int y = 0; y < premultiplied.rows; ++y) {
            auto* pixels = premultiplied.ptr<cv::Vec4f>(y);
            for (int x = 0; x < premultiplied.cols; ++x)
                for (int channel = 0; channel < 3; ++channel)
                    pixels[x][channel] *= pixels[x][3] / 255.0f;
        }
        return premultiplied;
    }

    void restoreStraightAlpha(cv::Mat& image) {
        if (image.type() != CV_32FC4)
            return;
        for (int y = 0; y < image.rows; ++y) {
            auto* pixels = image.ptr<cv::Vec4f>(y);
            for (int x = 0; x < image.cols; ++x) {
                const float alpha = std::clamp(pixels[x][3], 0.0f, 255.0f);
                for (int channel = 0; channel < 3; ++channel)
                    pixels[x][channel] = alpha > 0.0f ? std::clamp(pixels[x][channel], 0.0f, alpha) * 255.0f / alpha : 0.0f;
                pixels[x][3] = alpha;
            }
        }
        image.convertTo(image, CV_8UC4);
    }

    // 名义空间（旋转后）的归一化点上取源位图坐标：与 CanvasRenderer 的采样约定一致
    // （rot 1 = 逆时针 90°，2 = 180°，3 = 顺时针 90°）
    struct PointMapper {
        int rotation = 0;
        double srcCols = 0.0;
        double srcRows = 0.0;

        cv::Point2d operator()(double nx, double ny) const {
            double ux = nx, uy = ny;
            switch (rotation & 3) {
            case 1: ux = 1.0 - ny; uy = nx; break;
            case 2: ux = 1.0 - nx; uy = 1.0 - ny; break;
            case 3: ux = ny; uy = 1.0 - nx; break;
            default: break;
            }
            return { ux * srcCols, uy * srcRows };
        }
    };

    cv::Mat rotateToNominal(const cv::Mat& image, int rotation) {
        cv::Mat out;
        switch (rotation & 3) {
        case 1: cv::rotate(image, out, cv::ROTATE_90_COUNTERCLOCKWISE); break;
        case 2: cv::rotate(image, out, cv::ROTATE_180); break;
        case 3: cv::rotate(image, out, cv::ROTATE_90_CLOCKWISE); break;
        default: out = image; break;
        }
        return out;
    }

} // namespace

bool shouldResample(const ViewState& view) {
    if (view.zoom <= 0 || view.zoomBase <= 0 || view.imageWidth <= 0 || view.imageHeight <= 0)
        return false;
    return view.zoom != view.zoomBase; // 1:1 时最近邻采到的就是原像素，没有重采样的余地
}

cv::Mat resizeStraightAlphaArea(const cv::Mat& source, cv::Size size) {
    if (source.empty() || source.type() != CV_8UC4 || size.empty() ||
        size.width > source.cols || size.height > source.rows)
        return {};
    if (size == source.size())
        return source;
    bool hasAlpha = false;
    for (int y = 0; y < source.rows && !hasAlpha; ++y) {
        const auto* row = source.ptr<cv::Vec4b>(y);
        for (int x = 0; x < source.cols; ++x)
            if (row[x][3] != 255) { hasAlpha = true; break; }
    }
    cv::Mat output(size, CV_8UC4);
    if (!hasAlpha) {
        // 没有透明度时直接使用 OpenCV 的向量化 AREA，避免为不透明 PNG 重复加权。
        cv::resize(source, output, size, 0, 0, cv::INTER_AREA);
        return output;
    }
    // 以目标像素为单位累加，既不复制裁剪块，也不建立整图 CV_32FC4。
    // 整数坐标表示面积权重；奇数尺寸和跨块边缘共用同一坐标系，不产生接缝。
    const double area = static_cast<double>(source.cols) * source.rows;
    cv::parallel_for_(cv::Range(0, size.height), [&](const cv::Range& rows) {
        for (int y = rows.start; y < rows.end; ++y) {
            auto* destination = output.ptr<cv::Vec4b>(y);
            const int64_t top = static_cast<int64_t>(y) * source.rows;
            const int64_t bottom = top + source.rows;
            const int firstY = static_cast<int>(top / size.height);
            const int lastY = static_cast<int>((bottom - 1) / size.height);
            for (int x = 0; x < size.width; ++x) {
                const int64_t left = static_cast<int64_t>(x) * source.cols;
                const int64_t right = left + source.cols;
                const int firstX = static_cast<int>(left / size.width);
                const int lastX = static_cast<int>((right - 1) / size.width);
                cv::Vec4d sum{};
                for (int sy = firstY; sy <= lastY; ++sy) {
                    const auto* pixels = source.ptr<cv::Vec4b>(sy);
                    const int64_t weightY = (std::min)(bottom, static_cast<int64_t>(sy + 1) * size.height) -
                        (std::max)(top, static_cast<int64_t>(sy) * size.height);
                    for (int sx = firstX; sx <= lastX; ++sx) {
                        const int64_t weightX = (std::min)(right, static_cast<int64_t>(sx + 1) * size.width) -
                            (std::max)(left, static_cast<int64_t>(sx) * size.width);
                        const double alphaWeight = static_cast<double>(weightX) * weightY * pixels[sx][3];
                        sum[3] += alphaWeight;
                        for (int channel = 0; channel < 3; ++channel)
                            sum[channel] += pixels[sx][channel] * alphaWeight;
                    }
                }
                for (int channel = 0; channel < 3; ++channel)
                    destination[x][channel] = sum[3] > 0.0 ? cv::saturate_cast<uint8_t>(sum[channel] / sum[3]) : 0;
                destination[x][3] = cv::saturate_cast<uint8_t>(sum[3] / area);
            }
        }
    });
    return output;
}

std::vector<cv::Mat> buildDisplayPyramid(const cv::Mat& source, int maxEdge) {
    std::vector<cv::Mat> pyramid;
    // 浮点 HDR 的 alpha 已预乘，可以直接按面积平均采样。
    const int type = source.type();
    if (source.empty() || (type != CV_8UC1 && type != CV_8UC3 && type != CV_8UC4 && type != CV_32FC3 && type != CV_32FC4) ||
        (source.cols <= maxEdge && source.rows <= maxEdge))
        return pyramid;
    try {
        cv::Mat current = source;
        while ((std::max)(current.cols, current.rows) > 1024) {
            cv::Mat level;
            const cv::Size size((current.cols + 3) / 4, (current.rows + 3) / 4);
            if (type == CV_8UC4)
                level = resizeStraightAlphaArea(current, size);
            else
                cv::resize(current, level, size, 0.0, 0.0, cv::INTER_AREA);
            pyramid.push_back(level);
            current = std::move(level);
        }
    }
    catch (const cv::Exception& error) {
        // 显示优化失败不能把已成功解码的原图变成失败占位；已有层级仍可使用。
        JARK_LOG("巨幅显示层级生成失败：{}", error.what());
    }
    catch (const std::bad_alloc&) {
        JARK_LOG("巨幅显示层级内存不足，保留原图兼容路径");
    }
    return pyramid;
}

const cv::Mat& selectDisplaySource(const cv::Mat& source, const std::vector<cv::Mat>& pyramid,
    double scale) {
    const cv::Mat* level = selectDisplayLevel(source.size(), pyramid, scale);
    return source.empty() || !level ? source : *level;
}

const cv::Mat* selectDisplayLevel(cv::Size sourceSize, const std::vector<cv::Mat>& pyramid,
    double scale) {
    if (sourceSize.empty() || scale <= 0.0 || scale >= 1.0)
        return nullptr;
    const cv::Mat* selected = nullptr;
    for (const auto& level : pyramid) {
        if (level.empty())
            continue;
        // 使用实际尺寸比，奇数尺寸/超长薄图的最后几行也不能在选层时过早丢失细节。
        const double density = (std::max)(static_cast<double>(sourceSize.width) / level.cols,
            static_cast<double>(sourceSize.height) / level.rows) * scale;
        if (density > 1.0)
            break;
        selected = &level;
    }
    return selected;
}

template<typename ReadRegion>
static ResampledView resampleRegion(cv::Size sourceSize, const ReadRegion& readRegion,
    const ViewState& view, cv::Size canvasSize, double margin) {
    ResampledView result;
    if (sourceSize.empty() || canvasSize.empty())
        return result;
    if (!shouldResample(view))
        return result;

    const CanvasGeometry geometry = imageGeometry(view, canvasSize, sourceSize);
    if (geometry.scale <= 0.0 || geometry.nominalSize.empty())
        return result;

    const double scale = geometry.scale; // 画布像素 / 名义像素
    const int nominalW = geometry.nominalSize.width;  // 旋转后的名义尺寸
    const int nominalH = geometry.nominalSize.height;

    const double visibleW = geometry.visible.width * nominalW;
    const double visibleH = geometry.visible.height * nominalH;
    if (visibleW < 1.0 || visibleH < 1.0)
        return result;

    // 可视区域外加一圈余量，视图只挪一点时不用重算
    double regionX = geometry.visible.x * nominalW - visibleW * margin;
    double regionY = geometry.visible.y * nominalH - visibleH * margin;
    double regionW = visibleW * (1.0 + 2.0 * margin);
    double regionH = visibleH * (1.0 + 2.0 * margin);
    if (regionX < 0.0) { regionW += regionX; regionX = 0.0; }
    if (regionY < 0.0) { regionH += regionY; regionY = 0.0; }
    regionW = (std::min)(regionW, nominalW - regionX);
    regionH = (std::min)(regionH, nominalH - regionY);
    if (regionW < 1.0 || regionH < 1.0)
        return result;

    // 块的原点用 int64_t 取整并回填成归一化区域，防止超大图高倍率缩放时 32 位 int 溢出为负。
    constexpr double kMaxBlockCoord = 4.0e15;
    const double scaledX = regionX * scale;
    const double scaledY = regionY * scale;
    const double scaledRight = (regionX + regionW) * scale;
    const double scaledBottom = (regionY + regionH) * scale;
    if (!std::isfinite(scaledX) || !std::isfinite(scaledY) ||
        !std::isfinite(scaledRight) || !std::isfinite(scaledBottom) ||
        scaledX < -kMaxBlockCoord || scaledRight > kMaxBlockCoord ||
        scaledY < -kMaxBlockCoord || scaledBottom > kMaxBlockCoord)
        return result;

    const int64_t blockX = static_cast<int64_t>(std::llround(scaledX));
    const int64_t blockY = static_cast<int64_t>(std::llround(scaledY));
    const int64_t blockW64 = static_cast<int64_t>(std::llround(scaledRight)) - blockX;
    const int64_t blockH64 = static_cast<int64_t>(std::llround(scaledBottom)) - blockY;
    if (blockW64 < 1 || blockH64 < 1 || blockW64 > 32767 || blockH64 > 32767)
        return result;
    const int blockW = static_cast<int>(blockW64);
    const int blockH = static_cast<int>(blockH64);

    const int srcCols = sourceSize.width;
    const int srcRows = sourceSize.height;
    const int rotation = view.rotation & 3;
    const PointMapper toSource{ rotation, static_cast<double>(srcCols), static_cast<double>(srcRows) };
    const double invScale = 1.0 / scale;

    cv::Mat block;
    try {
        if (scale >= 1.0) {
            // 放大：仿射采样，每个输出像素精确映射回源（不累积缩放误差），插值用 Lanczos4
            const double ex = blockX * invScale / nominalW; // 块原点在名义空间里的归一化坐标
            const double ey = blockY * invScale / nominalH;
            const double dx = invScale / nominalW;
            const double dy = invScale / nominalH;

            const cv::Point2d origin = toSource(ex, ey);
            const cv::Point2d stepX = toSource(ex + dx, ey);
            const cv::Point2d stepY = toSource(ex, ey + dy);

            // warpAffine 对非最近邻插值内部走 cv::remap，而 remap 断言 src/dst 都
            // < SHRT_MAX(32767)：**整幅**位图直接喂进去，宽或高超过 32767 的图（长卷轴、
            // 大扫描件）就会抛 cv::Exception（界面线程没人接 → 进程直接退出，表现为
            // "放大到 100% 以上时闪退"，因为只有放大才走这条仿射分支）。
            // 所以先裁出这次真正要用的源区再仿射：放大的每个输出像素只覆盖不到一个源像素，
            // 包围盒≈画布大小，既避开断言又省掉对整幅的边界换算。
            const cv::Point2d corners[4] = {
                origin,
                toSource(ex + dx * blockW, ey),
                toSource(ex, ey + dy * blockH),
                toSource(ex + dx * blockW, ey + dy * blockH),
            };
            double left = corners[0].x, right = corners[0].x;
            double top = corners[0].y, bottom = corners[0].y;
            for (const auto& corner : corners) {
                left = (std::min)(left, corner.x);
                right = (std::max)(right, corner.x);
                top = (std::min)(top, corner.y);
                bottom = (std::max)(bottom, corner.y);
            }

            // 多留几像素：Lanczos4 的邻域有 4 个源像素宽，贴着裁剪边采样时用 BORDER_REPLICATE
            // 会拿错边（裁剪边落在图内部时，本来该读到的是真实邻居）
            constexpr int PAD = 8;
            const int cropX = static_cast<int>(std::clamp(std::floor(left) - PAD, 0.0, static_cast<double>(srcCols - 1)));
            const int cropY = static_cast<int>(std::clamp(std::floor(top) - PAD, 0.0, static_cast<double>(srcRows - 1)));
            const int cropRight = static_cast<int>(std::clamp(std::ceil(right) + PAD + 1.0, static_cast<double>(cropX + 1), static_cast<double>(srcCols)));
            const int cropBottom = static_cast<int>(std::clamp(std::ceil(bottom) + PAD + 1.0, static_cast<double>(cropY + 1), static_cast<double>(srcRows)));
            const cv::Mat crop = premultiplyForSampling(readRegion(cv::Rect(cropX, cropY, cropRight - cropX, cropBottom - cropY)));
            if (crop.empty())
                return result;

            // 不用 cv::Mat_ 的逗号初始化：Mat/Mat_ 从 MatCommaInitializer_ 构造已被标记弃用（C4996），
            // Matx 一样能直接喂给 warpAffine（_InputArray 有 Matx 重载）。
            // 矩阵是"画布像素 → 源像素"的，源换成裁剪后的一块，平移量跟着减掉裁剪原点
            const cv::Matx23d matrix(
                stepX.x - origin.x, stepY.x - origin.x, origin.x - cropX,
                stepX.y - origin.y, stepY.y - origin.y, origin.y - cropY);
            cv::warpAffine(crop, block, matrix, cv::Size(blockW, blockH),
                cv::INTER_LANCZOS4 | cv::WARP_INVERSE_MAP, cv::BORDER_REPLICATE);
        }
        else {
            // 缩小：warpAffine 不支持 INTER_AREA，改为裁出源里对应的矩形再做面积平均
            // （裁切按外包围盒取整，最多多带一个源像素，缩小后不足一个目标像素）
            const cv::Point2d corners[4] = {
                toSource(regionX / nominalW, regionY / nominalH),
                toSource((regionX + regionW) / nominalW, regionY / nominalH),
                toSource(regionX / nominalW, (regionY + regionH) / nominalH),
                toSource((regionX + regionW) / nominalW, (regionY + regionH) / nominalH),
            };

            double left = corners[0].x, right = corners[0].x;
            double top = corners[0].y, bottom = corners[0].y;
            for (const auto& corner : corners) {
                left = (std::min)(left, corner.x);
                right = (std::max)(right, corner.x);
                top = (std::min)(top, corner.y);
                bottom = (std::max)(bottom, corner.y);
            }

            const int cropX = static_cast<int>(std::clamp(std::floor(left), 0.0, static_cast<double>(srcCols - 1)));
            const int cropY = static_cast<int>(std::clamp(std::floor(top), 0.0, static_cast<double>(srcRows - 1)));
            const int cropRight = static_cast<int>(std::clamp(std::ceil(right), static_cast<double>(cropX + 1), static_cast<double>(srcCols)));
            const int cropBottom = static_cast<int>(std::clamp(std::ceil(bottom), static_cast<double>(cropY + 1), static_cast<double>(srcRows)));
            const cv::Mat crop = readRegion(cv::Rect(cropX, cropY, cropRight - cropX, cropBottom - cropY));
            if (crop.empty())
                return result;

            // 旋转会交换宽高，先缩到"旋转前"的目标尺寸再转
            const bool swapAxes = (rotation == 1 || rotation == 3);
            const cv::Size scaledSize = swapAxes ? cv::Size(blockH, blockW) : cv::Size(blockW, blockH);
            cv::Mat scaled;
            if (crop.type() == CV_8UC4)
                scaled = resizeStraightAlphaArea(crop, scaledSize);
            else
                cv::resize(crop, scaled, scaledSize, 0.0, 0.0, cv::INTER_AREA);
            block = rotateToNominal(scaled, rotation);
            if (block.empty() || block.cols != blockW || block.rows != blockH)
                return result;
        }
    }
    catch (const cv::Exception& e) {
        // OpenCV 的内部尺寸/类型限制不该终止界面线程，由调用方选择兼容路径。
        JARK_LOG("重采样失败，退回逐帧采样：{}", e.what());
        return result;
    }
    catch (const std::bad_alloc&) {
        JARK_LOG("可视区重采样内存不足");
        return result;
    }

    if (block.empty() || block.cols != blockW || block.rows != blockH)
        return result;

    restoreStraightAlpha(block);
    result.image = std::move(block);
    result.left = static_cast<double>(blockX) / (nominalW * scale);
    result.top = static_cast<double>(blockY) / (nominalH * scale);
    result.width = static_cast<double>(result.image.cols) / (nominalW * scale);
    result.height = static_cast<double>(result.image.rows) / (nominalH * scale);
    result.valid = true;
    return result;
}

ResampledView resampleVisibleRegion(const cv::Mat& source, const ViewState& view,
    cv::Size canvasSize, double margin) {
    if (source.empty() || source.depth() != CV_8U)
        return {};
    return resampleRegion(source.size(), [&](const cv::Rect& region) { return source(region); },
        view, canvasSize, margin);
}

ResampledView resampleVisibleRegion(const PackedImage& source, const ViewState& view,
    cv::Size canvasSize, double margin) {
    return resampleRegion(source.size(), [&](const cv::Rect& region) { return source.decodeRegion(region); },
        view, canvasSize, margin);
}

} // namespace jark
