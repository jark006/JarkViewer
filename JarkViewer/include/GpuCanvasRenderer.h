#pragma once

#include "CanvasRenderer.h"

#include <d3d11.h>
#include <memory>

namespace jark {

struct GpuVideoFrame;
struct HdrImageData;

struct HdrDisplayParams {
    bool outputScRgb = false;
    float headroom = 1.0f;
    float sdrWhiteScale = 1.0f;
};

// 源像素常驻 GPU；视图变化只更新常量，不重新生成或上传窗口尺寸的 CPU 画布。
class GpuCanvasRenderer {
public:
    GpuCanvasRenderer();
    ~GpuCanvasRenderer();
    GpuCanvasRenderer(const GpuCanvasRenderer&) = delete;
    GpuCanvasRenderer& operator=(const GpuCanvasRenderer&) = delete;

    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void setHdrDisplay(const HdrDisplayParams& params);
    bool setImage(const cv::Mat& source, const ViewState& view, uint64_t sourceToken);
    bool setHdrImage(const HdrImageData& hdr, const cv::Mat& source, const ViewState& view, uint64_t sourceToken);
    bool setVideoFrame(const GpuVideoFrame& frame, const ViewState& view);
    bool draw(ID3D11RenderTargetView* target, cv::Size canvasSize);
    bool drawViewport(ID3D11RenderTargetView* target, cv::Size viewportSize, cv::Point viewportOrigin);
    bool compositeSdrOverlay(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* overlay,
        cv::Size canvasSize, float sdrWhiteScale);
    bool hasImage() const;
    bool changed() const;
    bool beginTransition(cv::Size canvasSize, int direction, bool vertical);
    bool beginRotation(cv::Size canvasSize, int direction);
    bool transitioning() const;
    void cancelTransition();
    void clear();

private:
    bool drawImage(ID3D11RenderTargetView* target, cv::Size canvasSize, cv::Point viewportOrigin = {});
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace jark
