#pragma once

#include <opencv2/imgcodecs.hpp>
#include <cstdint>
#include <memory>

namespace jark {

enum class DecodePurpose { Viewer, Thumbnail };

// 解码预算覆盖在途像素和必要副本；缓存预算只负责发布后的常驻资产。
// 同线程嵌套 loader/myLoader 共用一个预留，外层析构后才允许下一个重任务进入。
class ImageDecodeScope {
public:
    explicit ImageDecodeScope(DecodePurpose purpose = DecodePurpose::Viewer);
    ~ImageDecodeScope();
    ImageDecodeScope(const ImageDecodeScope&) = delete;
    ImageDecodeScope& operator=(const ImageDecodeScope&) = delete;

    static uint64_t defaultBudgetBytes() noexcept;
    static uint64_t currentByteLimit() noexcept;
    static bool reserve(uint64_t decodedBytes);
    static bool check(uint64_t width, uint64_t height, uint64_t bytesPerPixel);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace jark
