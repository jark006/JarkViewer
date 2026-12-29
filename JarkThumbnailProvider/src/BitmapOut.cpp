#include <opencv2/imgproc.hpp>
#include "BitmapOut.h"

#include <algorithm>
#include <limits>
#include <vector>

namespace JarkThumbnail {
namespace {
bool checkedPixelBytes(uint32_t width, uint32_t height, size_t* bytes) noexcept {
    if (width == 0 || height == 0) {
        return false;
    }

    if (width > static_cast<uint32_t>((std::numeric_limits<LONG>::max)()) ||
        height > static_cast<uint32_t>((std::numeric_limits<LONG>::max)())) {
        return false;
    }

    constexpr size_t kMaxBytes = (std::numeric_limits<size_t>::max)();
    if (static_cast<size_t>(width) > kMaxBytes / 4u) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    if (static_cast<size_t>(height) > kMaxBytes / rowBytes) {
        return false;
    }

    *bytes = rowBytes * static_cast<size_t>(height);
    return true;
}

void calculateTargetSize(uint32_t width, uint32_t height, uint32_t maxEdge, uint32_t& targetWidth, uint32_t& targetHeight) noexcept {
    maxEdge = std::max<uint32_t>(1, maxEdge);
    const uint32_t longest = std::max(width, height);
    if (longest <= maxEdge) {
        targetWidth = width;
        targetHeight = height;
        return;
    }

    targetWidth = std::max<uint32_t>(1, static_cast<uint32_t>((static_cast<uint64_t>(width) * maxEdge) / longest));
    targetHeight = std::max<uint32_t>(1, static_cast<uint32_t>((static_cast<uint64_t>(height) * maxEdge) / longest));
}

void normalizeAlpha(std::vector<uint8_t>& bgra, bool hasAlpha) noexcept;

std::vector<uint8_t> resizeArea(const ThumbBitmap& source, uint32_t targetWidth, uint32_t targetHeight) {
    if (!source.hasAlpha && (source.width != targetWidth || source.height != targetHeight)) {
        std::vector<uint8_t> resized(static_cast<size_t>(targetWidth) * targetHeight * 4);
        const cv::Mat input(static_cast<int>(source.height), static_cast<int>(source.width), CV_8UC4,
            const_cast<uint8_t*>(source.bgra.data()));
        cv::Mat output(static_cast<int>(targetHeight), static_cast<int>(targetWidth), CV_8UC4, resized.data());
        cv::resize(input, output, output.size(), 0, 0, cv::INTER_AREA);
        normalizeAlpha(resized, false);
        return resized;
    }
    std::vector<uint8_t> pixels(source.bgra.begin(), source.bgra.begin() + static_cast<size_t>(source.width) * source.height * 4);
    // 在过滤前预乘，避免透明像素的隐藏 RGB 污染边缘；DIB 本身也要求预乘 alpha。
    normalizeAlpha(pixels, source.hasAlpha);
    if (source.width == targetWidth && source.height == targetHeight) return pixels;
    std::vector<uint8_t> resized(static_cast<size_t>(targetWidth) * targetHeight * 4);
    const cv::Mat input(static_cast<int>(source.height), static_cast<int>(source.width), CV_8UC4, pixels.data());
    cv::Mat output(static_cast<int>(targetHeight), static_cast<int>(targetWidth), CV_8UC4, resized.data());
    cv::resize(input, output, output.size(), 0, 0, cv::INTER_AREA);
    return resized;
}

void normalizeAlpha(std::vector<uint8_t>& bgra, bool hasAlpha) noexcept {
    for (size_t offset = 0; offset + 3 < bgra.size(); offset += 4) {
        if (!hasAlpha) {
            bgra[offset + 3] = 255;
            continue;
        }

        const uint32_t alpha = bgra[offset + 3];
        bgra[offset + 0] = static_cast<uint8_t>((static_cast<uint32_t>(bgra[offset + 0]) * alpha + 127) / 255);
        bgra[offset + 1] = static_cast<uint8_t>((static_cast<uint32_t>(bgra[offset + 1]) * alpha + 127) / 255);
        bgra[offset + 2] = static_cast<uint8_t>((static_cast<uint32_t>(bgra[offset + 2]) * alpha + 127) / 255);
    }
}
}

HRESULT createThumbnailBitmap(const ThumbBitmap& source, UINT maxEdge, HBITMAP* bitmap, WTS_ALPHATYPE* alphaType) noexcept {
    if (!bitmap || !alphaType) {
        return E_POINTER;
    }

    *bitmap = nullptr;
    *alphaType = WTSAT_UNKNOWN;

    size_t expectedBytes = 0;
    if (source.empty() || !checkedPixelBytes(source.width, source.height, &expectedBytes) ||
        source.bgra.size() < expectedBytes) {
        return E_INVALIDARG;
    }

    uint32_t targetWidth = 0;
    uint32_t targetHeight = 0;
    calculateTargetSize(source.width, source.height, maxEdge, targetWidth, targetHeight);

    size_t targetBytes = 0;
    if (!checkedPixelBytes(targetWidth, targetHeight, &targetBytes)) {
        return E_INVALIDARG;
    }

    std::vector<uint8_t> pixels;
    try {
        pixels = resizeArea(source, targetWidth, targetHeight);
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = static_cast<LONG>(targetWidth);
    bitmapInfo.bmiHeader.biHeight = -static_cast<LONG>(targetHeight);
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, &bitmapInfo, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!dib || !dibBits) {
        const DWORD lastError = GetLastError();
        if (dib) {
            DeleteObject(dib);
        }
        return lastError != 0 ? HRESULT_FROM_WIN32(lastError) : E_FAIL;
    }

    std::copy(pixels.begin(), pixels.end(), static_cast<uint8_t*>(dibBits));
    *bitmap = dib;
    *alphaType = source.hasAlpha ? WTSAT_ARGB : WTSAT_RGB;
    return S_OK;
}
}
