#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <limits>
#include <opencv2/core.hpp>

namespace jark {
// 查看器与 Shell 共用行跨度、调色板与 RLE 边界校验，预算由各调用方指定。
cv::Mat decodePcx(std::span<const uint8_t> data, size_t maxDecodedBytes = size_t(256) << 20,
    size_t maxPixels = (std::numeric_limits<size_t>::max)());
}
