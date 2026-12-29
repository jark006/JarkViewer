#include "ImageAdjust.h"

#include "jarkUtils.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace jark {

cv::Mat toBgrImage(const cv::Mat& image) {
    if (image.empty() || image.channels() < 1 || image.channels() > 4)
        return {};

    // 先归一化至 CV_8U，避免非 8 位图像（如 CV_16U/CV_32F）按 uchar 错读像素缓冲。
    const int channels = image.channels();
    const int u8Type = CV_MAKETYPE(CV_8U, channels);
    cv::Mat u8;
    switch (image.depth()) {
    case CV_8U:
        u8 = image;
        break;
    case CV_16U:
        image.convertTo(u8, u8Type, 255.0 / 65535.0);
        break;
    case CV_8S:
        image.convertTo(u8, u8Type, 1.0, 128.0);
        break;
    case CV_16S:
        image.convertTo(u8, u8Type, 255.0 / 65535.0, 128.0);
        break;
    default: {
        cv::Mat f32;
        image.convertTo(f32, CV_MAKETYPE(CV_32F, channels));
        float minVal = (std::numeric_limits<float>::infinity)();
        float maxVal = -(std::numeric_limits<float>::infinity)();
        const int rowElems = f32.cols * channels;
        for (int y = 0; y < f32.rows; ++y) {
            float* row = f32.ptr<float>(y);
            for (int i = 0; i < rowElems; ++i) {
                if (!std::isfinite(row[i])) {
                    row[i] = 0.0f;
                }
                else {
                    if (row[i] < minVal) minVal = row[i];
                    if (row[i] > maxVal) maxVal = row[i];
                }
            }
        }
        if (!std::isfinite(minVal) || !std::isfinite(maxVal)) {
            u8 = cv::Mat::zeros(image.size(), u8Type);
        }
        else if (minVal >= 0.0f && maxVal <= 1.0f) {
            f32.convertTo(u8, u8Type, 255.0);
        }
        else if (maxVal == minVal) {
            f32.convertTo(u8, u8Type, 0.0, 127.5);
        }
        else {
            const double span = static_cast<double>(maxVal) - static_cast<double>(minVal);
            f32.convertTo(u8, u8Type, 255.0 / span, -static_cast<double>(minVal) * 255.0 / span);
        }
        break;
    }
    }

    switch (channels) {
    case 1: {
        cv::Mat bgr;
        cv::cvtColor(u8, bgr, cv::COLOR_GRAY2BGR);
        return bgr;
    }
    case 2: {
        // 灰度 + Alpha：按白底做 source-over 合成
        cv::Mat bgr(u8.rows, u8.cols, CV_8UC3);
        for (int y = 0; y < u8.rows; ++y) {
            const auto* source = u8.ptr<uchar>(y);
            auto* target = bgr.ptr<uchar>(y);
            for (int x = 0; x < u8.cols; ++x) {
                const int gray = source[x * 2];
                const int alpha = source[x * 2 + 1];
                const auto blended = static_cast<uchar>((gray * alpha + 255 * (255 - alpha) + 127) / 255);
                target[x * 3] = blended;
                target[x * 3 + 1] = blended;
                target[x * 3 + 2] = blended;
            }
        }
        return bgr;
    }
    case 3:
        return u8.data == image.data ? u8.clone() : u8;
    case 4: {
        // Alpha 与白底混合（打印/转换场景下纸张是白的）
        cv::Mat bgr(u8.rows, u8.cols, CV_8UC3);
        for (int y = 0; y < u8.rows; ++y) {
            const auto* source = u8.ptr<uchar>(y);
            auto* target = bgr.ptr<uchar>(y);
            for (int x = 0; x < u8.cols; ++x) {
                const int alpha = source[x * 4 + 3];
                const int invAlpha = 255 - alpha;
                for (int c = 0; c < 3; ++c)
                    target[x * 3 + c] = static_cast<uchar>((source[x * 4 + c] * alpha + 255 * invAlpha + 127) / 255);
            }
        }
        return bgr;
    }
    default:
        return {};
    }
}

void adjustBrightnessContrast(cv::Mat& src, int brightnessInt, int contrastInt) {
    if (src.empty() || src.type() != CV_8UC3)
        return;

    // 取值不能极端
    brightnessInt = std::clamp(brightnessInt, 1, 199);
    contrastInt = std::clamp(contrastInt, 0, 200);

    // brightness: 0 ~ 200 映射到 0 ~ 2.0；contrast 同理
    double brightness = brightnessInt / 100.0;
    double contrast = contrastInt / 100.0;

    brightness = std::pow(2.0 - brightness, 3.0); // 增大亮度比例
    contrast = std::pow(contrast, 3.0);           // 增大对比度比例

    cv::Mat lut(1, 256, CV_8UC1);
    for (int value = 0; value < 256; ++value) {
        const double adjusted = std::clamp((value - 128.0) * contrast + 128.0, 0.0, 255.0);
        lut.at<uchar>(value) = cv::saturate_cast<uchar>(std::pow(adjusted / 255.0, brightness) * 255.0);
    }
    cv::LUT(src, lut, src);
}

cv::Mat balancedImageBrightness(const cv::Mat& inputImage) {
    if (inputImage.type() != CV_8UC3) {
        JARK_LOG("balancedImageBrightness 只接受 BGR/CV_8UC3 图像");
        return {};
    }

    int kernelSize = (std::max)(inputImage.cols, inputImage.rows) / 20;
    if (kernelSize < 3)
        kernelSize = 3;
    kernelSize |= 1; // 核大小必须为奇数

    cv::Mat gray;
    cv::cvtColor(inputImage, gray, cv::COLOR_BGR2GRAY);

    // 大核模糊估计背景，再相减以均衡亮度
    cv::Mat background;
    // 只在缩小图上估计低频光照，避免扫描件在全幅上运行数百像素的大核。
    const int factor = std::clamp(kernelSize / 31, 1, 8);
    if (factor == 1) {
        cv::GaussianBlur(gray, background, cv::Size(kernelSize, kernelSize), 0);
    }
    else {
        cv::Mat reduced, blurred;
        cv::resize(gray, reduced, { (std::max)(1, gray.cols / factor), (std::max)(1, gray.rows / factor) }, 0, 0, cv::INTER_AREA);
        const int reducedKernel = (std::max)(3, kernelSize / factor) | 1;
        cv::GaussianBlur(reduced, blurred, cv::Size(reducedKernel, reducedKernel), 0);
        cv::resize(blurred, background, gray.size(), 0, 0, cv::INTER_LINEAR);
    }

    cv::Mat corrected;
    cv::addWeighted(gray, 1.0, background, -1.0, 128, corrected);
    cv::normalize(corrected, corrected, 0, 255, cv::NORM_MINMAX);
    corrected.convertTo(corrected, CV_8U);
    cv::cvtColor(corrected, corrected, cv::COLOR_GRAY2BGR);
    return corrected;
}

void floydSteinbergDithering(cv::Mat& image) {
    if (image.empty() || image.type() != CV_8UC3)
        return;

    cv::cvtColor(image, image, cv::COLOR_BGR2GRAY);

    const int height = image.rows;
    const int width = image.cols;

    for (int y = 0; y < height; ++y) {
        auto* row = image.ptr<uchar>(y);
        auto* nextRow = (y + 1 < height) ? image.ptr<uchar>(y + 1) : nullptr;

        for (int x = 0; x < width; ++x) {
            const uchar oldValue = row[x];
            const uchar newValue = oldValue < 128 ? 0 : 255;
            row[x] = newValue;

            const int error = oldValue - newValue;

            if (x + 1 < width)
                row[x + 1] = cv::saturate_cast<uchar>(row[x + 1] + error * 7 / 16);

            if (nextRow) {
                if (x > 0)
                    nextRow[x - 1] = cv::saturate_cast<uchar>(nextRow[x - 1] + error * 3 / 16);
                nextRow[x] = cv::saturate_cast<uchar>(nextRow[x] + error * 5 / 16);
                if (x + 1 < width)
                    nextRow[x + 1] = cv::saturate_cast<uchar>(nextRow[x + 1] + error * 1 / 16);
            }
        }
    }

    cv::cvtColor(image, image, cv::COLOR_GRAY2BGR);
}

void applyImageAdjustments(cv::Mat& image, int brightness, int contrast, uint32_t colorMode, bool invertColors) {
    if (image.empty())
        return;
    if (image.type() != CV_8UC3) {
        image = toBgrImage(image);
        if (image.empty())
            return;
    }

    switch (static_cast<ColorMode>(colorMode)) {
    case ColorMode::Gray:
    case ColorMode::Dither: {
        cv::Mat gray;
        cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
        cv::cvtColor(gray, image, cv::COLOR_GRAY2BGR);
    } break;
    case ColorMode::Document:
        if (auto balanced = balancedImageBrightness(image); !balanced.empty())
            image = std::move(balanced);
        break;
    default:
        break;
    }

    adjustBrightnessContrast(image, brightness, contrast);

    if (static_cast<ColorMode>(colorMode) == ColorMode::Dither)
        floydSteinbergDithering(image);

    if (invertColors)
        cv::bitwise_not(image, image);
}

} // namespace jark
