#pragma once

#include <d3d11.h>
#include <memory>
#include <opencv2/core.hpp>

namespace jark {

// owner 持有 AVFrame 引用，包含帧池、纹理与设备的寿命。仅 AddRef 纹理不足以
// 阻止解码器重用同一个 array slice；排队和暂停期间必须保留整帧引用。
struct GpuVideoFrame {
    std::shared_ptr<void> owner;
    ID3D11Texture2D* texture = nullptr;
    UINT arraySlice = 0;
    int width = 0;
    int height = 0;
    int rotationDegrees = 0;
    bool fullRange = false;
    int colorSpace = 0; // AVColorSpace 数值；与 FFmpeg 头文件解耦

    explicit operator bool() const noexcept {
        return owner && texture && width > 0 && height > 0;
    }
    cv::Size displaySize() const noexcept {
        return rotationDegrees % 180 != 0 ? cv::Size(height, width) : cv::Size(width, height);
    }
};

struct VideoFrame {
    cv::Mat image;
    GpuVideoFrame gpu;

    bool empty() const noexcept { return image.empty() && !gpu; }
    cv::Size size() const noexcept { return gpu ? gpu.displaySize() : image.size(); }
};

} // namespace jark
