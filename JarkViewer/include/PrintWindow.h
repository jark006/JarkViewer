#pragma once

// 打印窗口（ImGui 版）：颜色模式/正反色/亮度对比度 + 实时预览，确认后走 Windows 打印对话框。
// 图像调整与批量共用 ImageAdjust（applyImageAdjustments）。

#include "ImageAdjust.h"
#include "Localization.h"
#include "UiHost.h"
#include "jarkUtils.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <vector>

#include <windows.h>

class PrintWindow {
public:
    static PrintWindow& instance() {
        static PrintWindow window;
        return window;
    }

    // 主窗口调用：image 为已按显示旋转处理过的图像
    void open(const cv::Mat& image, int rotation);

    void close();

    bool visible() const { return visible_; }

    // 经实际 GDI 绘制后读回像素，覆盖上下方向、24bpp 行对齐与非连续源图。
    static std::string runBitmapTests();

    void draw();

private:
    PrintWindow() = default;

    static std::string title() {
        return jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Print2).c_str()) + "###print";
    }

    void drawAdjustmentSlider(const char* id, int& value, float& wheelRemainder);

    void drawControls(float scale);

    void drawPreview();

    struct DitherPreviewLayout {
        ImVec2 position{};
        ImVec2 size{};
        cv::Size pixels;
    };

    static DitherPreviewLayout ditherPreviewLayout(cv::Size source, ImVec2 origin,
        ImVec2 available, ImVec2 framebufferScale);

    cv::Mat makePreviewImage(cv::Size size) const;

    void refreshPreviewIfNeeded(cv::Size size = {});

    void saveToFile();

    void print();

    static HBITMAP toBitmap(const cv::Mat& bgr);

    void setModeDefaults();

    // 字符串表 ID
    static constexpr UIStringId kStrColorMode = UIStringId::ColorMode;   // 颜色模式
    static constexpr UIStringId kStrColor = UIStringId::Color1;       // 彩色
    static constexpr UIStringId kStrGray = UIStringId::Grayscale;        // 黑白
    static constexpr UIStringId kStrDocument = UIStringId::BWDocument;    // 黑白文档
    static constexpr UIStringId kStrDither = UIStringId::BWDither;      // 黑白抖动
    static constexpr UIStringId kStrBrightness = UIStringId::Brightness;  // 亮度
    static constexpr UIStringId kStrContrast = UIStringId::Contrast;    // 对比度
    static constexpr UIStringId kStrInvert = UIStringId::Invert;     // 反相
    static constexpr UIStringId kStrSaveAs = UIStringId::SaveAs;     // 另存为
    static constexpr UIStringId kStrPrint = UIStringId::Print2;      // 打印
    static constexpr UIStringId kStrWheelFineTune = UIStringId::FineTuneWithWheel; // 滚轮可微调

    bool visible_ = false;
    bool focusRequested_ = false;
    float minWidth_ = 0.0f; // 控件行实际占用宽度，drawControls 每帧更新

    cv::Mat sourceImage_;   // BGR
    bool previewDirty_ = true;
    ImTextureID previewTexture_ = 0;
    int previewWidth_ = 1;
    int previewHeight_ = 1;

    int brightness_ = 100;
    int contrast_ = 100;
    float brightnessWheelRemainder_ = 0.0f;
    float contrastWheelRemainder_ = 0.0f;
    uint32_t colorMode_ = static_cast<uint32_t>(jark::ColorMode::Color);
    bool invert_ = false;
};
