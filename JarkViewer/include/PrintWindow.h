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
    void open(const cv::Mat& image, int rotation) {
        cv::Mat rotated;
        switch (rotation) {
        case 1: cv::rotate(image, rotated, cv::ROTATE_90_COUNTERCLOCKWISE); break;
        case 2: cv::rotate(image, rotated, cv::ROTATE_180); break;
        case 3: cv::rotate(image, rotated, cv::ROTATE_90_CLOCKWISE); break;
        default: rotated = image; break;
        }

        // 必须深拷贝（toBgrImage 内部 clone）：下面的调整都是就地做的，
        // 浅拷贝会把主窗口正在显示的图一起改掉
        sourceImage_ = jark::toBgrImage(rotated);
        if (sourceImage_.empty())
            return;

        if (!jarkUtils::limitSizeTo16K(sourceImage_)) {
            jark::ui::DialogService::instance().notice(UIStringWideId::ResizeImageFailed, jark::ui::DialogSeverity::Error, UIStringWideId::Error);
            return;
        }

        colorMode_ = static_cast<uint32_t>(jark::ColorMode::Color);
        setModeDefaults();
        invert_ = false;

        brightnessWheelRemainder_ = contrastWheelRemainder_ = 0.0f;
        previewDirty_ = true;
        visible_ = true;
        focusRequested_ = true;
        jark::ui::UiHost::instance().requestUiFrames();
    }

    void close() {
        visible_ = false;
        // 关闭时立即释放原图/预览位图与槽 1 纹理，避免 16K 图关闭后继续占用数百 MB 内存与显存。
        sourceImage_.release();
        previewImage_.release();
        previewTexture_ = 0;
        previewDirty_ = true;
        jark::ui::UiHost::instance().releaseTexture(1);
        jark::ui::UiHost::instance().requestUiFrames();
    }

    bool visible() const { return visible_; }

    // 经实际 GDI 绘制后读回像素，覆盖上下方向、24bpp 行对齐与非连续源图。
    static std::string runBitmapTests() {
        std::string report;
        int passed = 0, failed = 0;
        HDC screenDc = GetDC(nullptr);
        for (int width = 1; width <= 8; ++width) {
            for (bool useRoi : { false, true }) {
                cv::Mat backing(7, useRoi ? width + 3 : width, CV_8UC3);
                cv::Mat image = useRoi ? backing(cv::Rect(1, 1, width, 5)) : backing;
                for (int y = 0; y < image.rows; ++y) {
                    for (int x = 0; x < image.cols; ++x)
                        image.at<cv::Vec3b>(y, x) = cv::Vec3b(20 + x * 20, 30 + y * 20, 200 - y * 20);
                }

                HBITMAP source = toBitmap(image);
                HDC sourceDc = CreateCompatibleDC(screenDc);
                HDC targetDc = CreateCompatibleDC(screenDc);
                HBITMAP target = CreateCompatibleBitmap(screenDc, width * 2, image.rows * 2);
                HGDIOBJ oldSource = source && sourceDc ? SelectObject(sourceDc, source) : nullptr;
                HGDIOBJ oldTarget = target && targetDc ? SelectObject(targetDc, target) : nullptr;
                bool ok = screenDc && oldSource && oldSource != HGDI_ERROR &&
                    oldTarget && oldTarget != HGDI_ERROR;
                if (ok) {
                    SetStretchBltMode(targetDc, COLORONCOLOR);
                    ok = StretchBlt(targetDc, 0, 0, width * 2, image.rows * 2,
                        sourceDc, 0, 0, width, image.rows, SRCCOPY) != FALSE;
                    for (int y = 0; y < image.rows && ok; ++y) {
                        for (int x = 0; x < image.cols && ok; ++x) {
                            const auto pixel = image.at<cv::Vec3b>(y, x);
                            ok = GetPixel(targetDc, x * 2, y * 2) == RGB(pixel[2], pixel[1], pixel[0]);
                        }
                    }
                }
                if (oldSource && oldSource != HGDI_ERROR)
                    SelectObject(sourceDc, oldSource);
                if (oldTarget && oldTarget != HGDI_ERROR)
                    SelectObject(targetDc, oldTarget);
                if (targetDc) DeleteDC(targetDc);
                if (sourceDc) DeleteDC(sourceDc);
                if (target) DeleteObject(target);
                if (source) DeleteObject(source);
                ok ? ++passed : ++failed;
                report += std::format("[{}] GDI 打印位图方向/颜色/行距：宽 {}，{}\n",
                    ok ? "ok" : "FAIL", width, useRoi ? "非连续 ROI" : "连续图像");
            }
        }
        if (screenDc) ReleaseDC(nullptr, screenDc);

        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };
        for (const auto source : { cv::Size(4000, 3000), cv::Size(3000, 4000),
            cv::Size(10000, 1), cv::Size(1, 10000) }) {
            for (float scale : { 1.0f, 1.25f, 1.5f, 2.0f }) {
                const ImVec2 origin{ 13.25f, 47.5f }, available{ 731.5f, 487.25f };
                const auto layout = ditherPreviewLayout(source, origin, available, { scale, scale });
                const bool aligned = std::abs(layout.position.x * scale - std::round(layout.position.x * scale)) < 0.001f &&
                    std::abs(layout.position.y * scale - std::round(layout.position.y * scale)) < 0.001f;
                const bool fits = layout.position.x >= origin.x && layout.position.y >= origin.y &&
                    layout.position.x + layout.size.x <= origin.x + available.x + 0.001f &&
                    layout.position.y + layout.size.y <= origin.y + available.y + 0.001f;
                check(!layout.pixels.empty() && aligned && fits &&
                    std::abs(layout.size.x * scale - layout.pixels.width) < 0.001f &&
                    std::abs(layout.size.y * scale - layout.pixels.height) < 0.001f,
                    std::format("抖动预览按物理像素对齐且不越界：{}x{}，缩放 {}", source.width, source.height, scale));
            }
        }
        check(ditherPreviewLayout({ 4000, 3000 }, {}, { 800, 600 }, { 1, 1 }).pixels == cv::Size(800, 600) &&
            ditherPreviewLayout({ 4000, 3000 }, {}, { 1000, 750 }, { 1, 1 }).pixels == cv::Size(1000, 750),
            "窗口尺寸变化后使用新的预览像素尺寸");
        check(ditherPreviewLayout({ 3000, 4000 }, {}, { 800, 600 }, { 1, 1 }).pixels == cv::Size(450, 600),
            "竖图预览保持宽高比");
        check(ditherPreviewLayout({ 10000, 1 }, {}, { 800, 600 }, { 1, 1 }).pixels == cv::Size(800, 1) &&
            ditherPreviewLayout({ 1, 10000 }, {}, { 800, 600 }, { 1, 1 }).pixels == cv::Size(1, 600),
            "极端长宽比预览短边至少为 1 像素");
        check(ditherPreviewLayout({ 100, 100 }, {}, { 0, 600 }, { 1, 1 }).pixels.empty(),
            "空预览区域不创建位图");

        PrintWindow defaultWindow;
        cv::Mat colorSample(32, 48, CV_8UC3, cv::Scalar(20, 120, 230));
        defaultWindow.open(colorSample, 0);
        const auto defaultPreview = defaultWindow.makePreviewImage(colorSample.size());
        check(defaultWindow.colorMode_ == static_cast<uint32_t>(jark::ColorMode::Color) &&
            defaultWindow.brightness_ == 100 && defaultWindow.contrast_ == 100 && !defaultWindow.invert_ &&
            defaultPreview.size() == colorSample.size() &&
            defaultPreview.at<cv::Vec3b>(16, 24) == cv::Vec3b(20, 120, 230),
            "打开打印窗口默认进入彩色模式并保持彩色预览");

        PrintWindow preview;
        cv::Mat backing(67, 103, CV_8UC3);
        cv::randu(backing, 40, 220);
        preview.sourceImage_ = backing(cv::Rect(1, 1, 97, 61));
        const auto original = preview.sourceImage_.clone();
        preview.colorMode_ = static_cast<uint32_t>(jark::ColorMode::Dither);
        preview.brightness_ = 80;
        preview.contrast_ = 100;
        for (const auto size : { cv::Size(43, 27), cv::Size(97, 61), cv::Size(149, 94) }) {
            const auto image = preview.makePreviewImage(size);
            cv::Mat gray;
            cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
            check(image.size() == size && cv::countNonZero((gray != 0) & (gray != 255)) == 0,
                std::format("先缩放再抖动，预览只含黑白像素：{}x{}", size.width, size.height));
            preview.invert_ = true;
            const auto inverted = preview.makePreviewImage(size);
            cv::Mat restored;
            cv::bitwise_not(inverted, restored);
            check(cv::norm(image, restored, cv::NORM_INF) == 0, "预览反相逐像素互补");
            preview.invert_ = false;
        }
        check(cv::norm(preview.sourceImage_, original, cv::NORM_INF) == 0, "预览不修改非连续源图像素");
        return std::format("---- 打印自检：{} 通过, {} 失败 ----\n{}", passed, failed, report);
    }

    void draw() {
        if (!visible_)
            return;

        const float scale = jark::ui::UiHost::instance().scale();
        ImGui::SetNextWindowSize(
            jark::ui::fitWindowSizeToMonitorWorkArea({ 760.0f * scale, 620.0f * scale }), ImGuiCond_FirstUseEver);
        if (focusRequested_) {
            ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, { 0.5f, 0.5f });
            ImGui::SetNextWindowFocus();
            focusRequested_ = false;
        }

        bool open = true;
        auto& host = jark::ui::UiHost::instance();
        if (!host.beginModalWindow(title().c_str(), &open, { minWidth_, 360.0f * scale })) {
            if (!open)
                close();
            host.endModalWindow(visible_);
            return;
        }

        drawControls(scale);
        ImGui::Separator();
        drawPreview();

        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::IsKeyPressed(ImGuiKey_Escape))
            close();

        if (!open)
            close();
        host.endModalWindow(visible_);
    }

private:
    PrintWindow() = default;

    static std::string title() {
        return jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Print2).c_str()) + "###print";
    }

    void drawAdjustmentSlider(const char* id, int& value, float& wheelRemainder) {
        if (ImGui::SliderInt(id, &value, 0, 200, "%d")) {
            previewDirty_ = true;
            wheelRemainder = 0.0f;
        }
        if (!ImGui::IsItemHovered() || ImGui::IsItemActive() ||
            !ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY)) {
            wheelRemainder = 0.0f;
            return;
        }

        // 每个滚轮刻度只调 1；高精度滚轮的小数在当前滑块内累积，移开后清掉。
        wheelRemainder += ImGui::GetIO().MouseWheel;
        const int steps = static_cast<int>(wheelRemainder);
        wheelRemainder -= steps;
        const int nextValue = std::clamp(value + steps, 0, 200);
        if (nextValue != value) {
            value = nextValue;
            previewDirty_ = true;
        }
        // 到达边界后丢弃向外的小数余量，反向滚动应立即响应。
        if ((value == 0 && wheelRemainder < 0) || (value == 200 && wheelRemainder > 0))
            wheelRemainder = 0.0f;
    }

    void drawControls(float scale) {
        const char* colorModes[] = { getUIString(kStrColor), getUIString(kStrGray), getUIString(kStrDocument), getUIString(kStrDither) };

        // 记录两行控件各自的右边界，下一帧作为原生窗口的最小客户区宽度。
        float rowWidth = 0.0f;
        auto noteRowWidth = [&] {
            rowWidth = (std::max)(rowWidth, ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x);
        };

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(getUIString(kStrColorMode));
        ImGui::SameLine();

        for (int index = 0; index < 4; ++index) {
            if (index > 0)
                ImGui::SameLine();
            const std::string id = std::string(colorModes[index]) + "##colorMode";
            if (ImGui::RadioButton(id.c_str(), colorMode_ == static_cast<uint32_t>(index))) {
                colorMode_ = static_cast<uint32_t>(index);
                setModeDefaults();
                previewDirty_ = true;
            }
        }

        ImGui::SameLine();
        if (ImGui::Checkbox(getUIString(kStrInvert), &invert_))
            previewDirty_ = true;

        // 另存为/打印紧跟在“反相”右边（宽度取原来的一半，至少放得下文字）
        const float halfButton = 70.0f * scale;
        auto buttonWidth = [](const char* label, float minWidth) {
            return (std::max)(ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f, minWidth);
        };

        ImGui::SameLine();
        if (ImGui::Button(getUIString(kStrSaveAs), { buttonWidth(getUIString(kStrSaveAs), halfButton), 0 })) {
            saveToFile();
        }
        ImGui::SameLine();
        if (ImGui::Button(getUIString(kStrPrint), { buttonWidth(getUIString(kStrPrint), halfButton), 0 })) {
            print();
        }
        noteRowWidth();

        // 标签放在控件左边
        const char* wheelHint = getUIString(kStrWheelFineTune);
        // 给右侧提示留空间；长语言文案缩短滑块，避免提示被窗口边缘裁切。
        const float labelsWidth = ImGui::CalcTextSize(getUIString(kStrBrightness)).x +
            ImGui::CalcTextSize(getUIString(kStrContrast)).x + ImGui::CalcTextSize(wheelHint).x;
        const float availableWidth = ImGui::GetContentRegionAvail().x;
        const float sliderWidth = (std::min)(260.0f * scale, (std::max)(80.0f * scale,
            (availableWidth - labelsWidth - ImGui::GetStyle().ItemSpacing.x * 4.0f - 4.0f * scale) * 0.5f));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(getUIString(kStrBrightness));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(sliderWidth);
        drawAdjustmentSlider("##brightness", brightness_, brightnessWheelRemainder_);

        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(getUIString(kStrContrast));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(sliderWidth);
        drawAdjustmentSlider("##contrast", contrast_, contrastWheelRemainder_);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", wheelHint);
        noteRowWidth();

        minWidth_ = rowWidth + ImGui::GetStyle().WindowPadding.x + 4.0f * scale;
    }

    void drawPreview() {
        const ImVec2 available = ImGui::GetContentRegionAvail();
        if (sourceImage_.empty() || available.x <= 1.0f || available.y <= 1.0f)
            return;

        if (static_cast<jark::ColorMode>(colorMode_) == jark::ColorMode::Dither) {
            const auto layout = ditherPreviewLayout(sourceImage_.size(), ImGui::GetCursorScreenPos(),
                available, ImGui::GetIO().DisplayFramebufferScale);
            if (layout.pixels.empty())
                return;
            refreshPreviewIfNeeded(layout.pixels);
            if (!previewTexture_)
                return;

            // 点阵已按实际显示尺寸生成，不能再经过非整数缩放或线性过滤。
            ImGui::SetCursorScreenPos(layout.position);
            auto* drawList = ImGui::GetWindowDrawList();
            auto& platform = ImGui::GetPlatformIO();
            drawList->AddCallback(platform.DrawCallback_SetSamplerNearest, nullptr);
            ImGui::Image(previewTexture_, layout.size);
            drawList->AddCallback(platform.DrawCallback_SetSamplerLinear, nullptr);
            return;
        }

        refreshPreviewIfNeeded();
        if (!previewTexture_)
            return;

        // 等比缩放显示
        const float imageAspect = static_cast<float>(previewWidth_) / static_cast<float>(previewHeight_);
        float width = available.x;
        float height = width / imageAspect;
        if (height > available.y) {
            height = available.y;
            width = height * imageAspect;
        }

        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available.x - width) * 0.5f);
        ImGui::Image(previewTexture_, { width, height });
    }

    struct DitherPreviewLayout {
        ImVec2 position{};
        ImVec2 size{};
        cv::Size pixels;
    };

    static DitherPreviewLayout ditherPreviewLayout(cv::Size source, ImVec2 origin,
        ImVec2 available, ImVec2 framebufferScale) {
        if (source.empty() || framebufferScale.x <= 0 || framebufferScale.y <= 0)
            return {};
        // 内缩到完整物理像素，包含居中偏移；高 DPI 或半像素起点不能让点阵落在像素缝上。
        const int left = static_cast<int>(std::ceil(origin.x * framebufferScale.x));
        const int top = static_cast<int>(std::ceil(origin.y * framebufferScale.y));
        const int width = static_cast<int>(std::floor((origin.x + available.x) * framebufferScale.x)) - left;
        const int height = static_cast<int>(std::floor((origin.y + available.y) * framebufferScale.y)) - top;
        if (width <= 0 || height <= 0)
            return {};
        const double factor = (std::min)(static_cast<double>(width) / source.width,
            static_cast<double>(height) / source.height);
        const cv::Size pixels(std::clamp(static_cast<int>(std::round(source.width * factor)), 1, width),
            std::clamp(static_cast<int>(std::round(source.height * factor)), 1, height));
        return { { (left + (width - pixels.width) / 2) / framebufferScale.x, top / framebufferScale.y },
            { pixels.width / framebufferScale.x, pixels.height / framebufferScale.y }, pixels };
    }

    cv::Mat makePreviewImage(cv::Size size) const {
        cv::Mat resized;
        if (size == sourceImage_.size()) {
            // 调整会就地修改，小图也必须复制，不能让预览效果叠加到原图。
            resized = sourceImage_.clone();
        }
        else {
            cv::resize(sourceImage_, resized, size, 0, 0,
                size.area() < sourceImage_.size().area() ? cv::INTER_AREA : cv::INTER_LINEAR);
        }
        jark::applyImageAdjustments(resized, brightness_, contrast_, colorMode_, invert_);
        return resized;
    }

    void refreshPreviewIfNeeded(cv::Size size = {}) {
        if (sourceImage_.empty())
            return;

        if (size.empty()) {
            // 其它颜色模式保留固定上限，再由界面等比缩放显示。
            const int previewEdge = 1400;
            const int maxEdge = (std::max)(sourceImage_.cols, sourceImage_.rows);
            const double factor = (std::min)(1.0, static_cast<double>(previewEdge) / maxEdge);
            size = { (std::max)(1, static_cast<int>(std::round(sourceImage_.cols * factor))),
                (std::max)(1, static_cast<int>(std::round(sourceImage_.rows * factor))) };
        }
        if (!previewDirty_ && size == cv::Size(previewWidth_, previewHeight_))
            return;
        previewDirty_ = false;

        cv::Mat resized;
        try {
            resized = makePreviewImage(size);
        }
        catch (const cv::Exception& e) {
            JARK_LOG("print preview failed: {}", e.what());
            previewTexture_ = 0;
            return;
        }

        previewWidth_ = resized.cols;
        previewHeight_ = resized.rows;
        previewTexture_ = jark::ui::UiHost::instance().textureFromImage(resized, 1);
    }

    void saveToFile() {
        if (sourceImage_.empty())
            return;

        auto [filePath, isJpg] = jarkUtils::saveImageDialogW(getUIStringW(UIStringWideId::SaveToImageFile).c_str(), jark::ui::UiHost::instance().dialogOwner());
        if (filePath.empty())
            return;

        const std::wstring extLabel = isJpg ? L"jpg" : L"png";
        std::vector<uchar> buffer;
        try {
            cv::Mat output = sourceImage_.clone();
            jark::applyImageAdjustments(output, brightness_, contrast_, colorMode_, invert_);
            if (!cv::imencode(isJpg ? ".jpg" : ".png", output, buffer)) {
                jark::ui::DialogService::instance().error(
                    jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Error).str()),
                    jarkUtils::wstringToUtf8(formatUIStringW(UIStringWideId::BatchEncodingFailed, extLabel)));
                return;
            }
        }
        catch (const std::exception& e) {
            JARK_LOG("print save failed: {}", e.what());
            jark::ui::DialogService::instance().error(
                jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Error).str()),
                jarkUtils::wstringToUtf8(formatUIStringW(UIStringWideId::BatchEncodingException, jarkUtils::utf8ToWstring(e.what()))));
            return;
        }

        if (!jarkUtils::writeFileAtomically(filePath, buffer)) {
            const DWORD writeError = GetLastError();
            JARK_LOG("print save atomic write failed: err={}", writeError);
            jark::ui::DialogService::instance().error(
                jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Error).str()),
                jarkUtils::wstringToUtf8(formatUIStringW(UIStringWideId::BatchFileWriteFailed, writeError)));
        }
    }

    void print() {
        if (sourceImage_.empty())
            return;

        cv::Mat output = sourceImage_.clone();
        if (!jarkUtils::limitSizeTo16K(output) || output.empty()) {
            jark::ui::DialogService::instance().notice(UIStringWideId::ResizeImageFailed, jark::ui::DialogSeverity::Error, UIStringWideId::Error);
            return;
        }

        PRINTDLGW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = jark::ui::UiHost::instance().dialogOwner();
        dialog.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION;

        // PrintDlgW 分配的 hDevMode / hDevNames 与 hDC 由调用方负责释放；用 RAII 确保任一早退路径都不泄漏。
        struct PrintDialogGuard {
            PRINTDLGW& dlg;
            bool docStarted = false;
            bool pageStarted = false;
            ~PrintDialogGuard() {
                if (dlg.hDC) {
                    if (pageStarted)
                        EndPage(dlg.hDC);
                    if (docStarted)
                        EndDoc(dlg.hDC);
                    DeleteDC(dlg.hDC);
                    dlg.hDC = nullptr;
                }
                if (dlg.hDevMode) {
                    GlobalFree(dlg.hDevMode);
                    dlg.hDevMode = nullptr;
                }
                if (dlg.hDevNames) {
                    GlobalFree(dlg.hDevNames);
                    dlg.hDevNames = nullptr;
                }
            }
        } dialogGuard{ dialog };

        if (!PrintDlgW(&dialog))
            return;
        if (!dialog.hDC) {
            jark::ui::DialogService::instance().notice(UIStringWideId::PrinterParametersUnavailable, jark::ui::DialogSeverity::Error, UIStringWideId::Error);
            return;
        }

        const int pageWidth = GetDeviceCaps(dialog.hDC, HORZRES);
        const int pageHeight = GetDeviceCaps(dialog.hDC, VERTRES);
        constexpr uint64_t kMaxPrintPagePixels = 512ULL * 1024ULL * 1024ULL;
        if (pageWidth <= 0 || pageHeight <= 0 ||
            static_cast<uint64_t>(pageWidth) * static_cast<uint64_t>(pageHeight) > kMaxPrintPagePixels) {
            jark::ui::DialogService::instance().notice(UIStringWideId::PrinterParametersUnavailable, jark::ui::DialogSeverity::Error, UIStringWideId::Error);
            return;
        }

        DOCINFOW document{};
        document.cbSize = sizeof(document);
        const std::wstring documentName = getUIStringW(UIStringWideId::PrintedImageDocument).str();
        document.lpszDocName = documentName.c_str();

        if (StartDocW(dialog.hDC, &document) <= 0)
            return;
        dialogGuard.docStarted = true;

        if (StartPage(dialog.hDC) <= 0)
            return;
        dialogGuard.pageStarted = true;

        try {
            // 留 5% 边距；短边夹到至少 1 像素（极端长宽比按比例算出 0 会让 resize 抛异常）
            const double factor = 0.9 * (std::min)(
                static_cast<double>(pageWidth) / output.cols,
                static_cast<double>(pageHeight) / output.rows);

            const int targetW = std::clamp(static_cast<int>(std::round(output.cols * factor)), 1, pageWidth);
            const int targetH = std::clamp(static_cast<int>(std::round(output.rows * factor)), 1, pageHeight);

            cv::Mat resized;
            cv::resize(output, resized, cv::Size(targetW, targetH), 0, 0);

            jark::applyImageAdjustments(resized, brightness_, contrast_, colorMode_, invert_);

            cv::Mat page(pageHeight, pageWidth, CV_8UC3, cv::Scalar(255, 255, 255));
            const int offsetX = (pageWidth - resized.cols + 1) / 2;
            const int offsetY = (pageHeight - resized.rows + 1) / 2;
            resized.copyTo(page(cv::Rect(offsetX, offsetY, resized.cols, resized.rows)));

            HBITMAP bitmap = toBitmap(page);
            if (bitmap) {
                HDC memoryDc = CreateCompatibleDC(dialog.hDC);
                if (memoryDc) {
                    HGDIOBJ oldBitmap = SelectObject(memoryDc, bitmap);
                    if (oldBitmap && oldBitmap != HGDI_ERROR) {
                        SetStretchBltMode(dialog.hDC, COLORONCOLOR);
                        SetBrushOrgEx(dialog.hDC, 0, 0, nullptr);
                        StretchBlt(dialog.hDC, 0, 0, pageWidth, pageHeight,
                            memoryDc, 0, 0, pageWidth, pageHeight, SRCCOPY);
                        // 必须先恢复旧位图再销毁 DC 与位图，避免 GDI 对象泄漏。
                        SelectObject(memoryDc, oldBitmap);
                    }
                    DeleteDC(memoryDc);
                }
                DeleteObject(bitmap);
            }
        }
        catch (const std::exception& e) {
            // 捕获包括 cv::Exception 与 std::bad_alloc 在内的全部异常，兜住后由 RAII 正常结束打印作业
            JARK_LOG("print failed: {}", e.what());
        }
    }

    static HBITMAP toBitmap(const cv::Mat& bgr) {
        if (bgr.empty() || bgr.type() != CV_8UC3)
            return nullptr;

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = bgr.cols;
        // 负高度是从上到下的 DIB，与 OpenCV 行序一致；复制时不能再倒序，否则打印会上下翻转。
        info.bmiHeader.biHeight = -bgr.rows;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 24;
        info.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap || !bits)
            return nullptr;

        const int rowBytes = bgr.cols * 3;
        // 24bpp DIB 的行距按 4 字节对齐，宽度不是 4 的倍数时不能按 cols*3 走行，否则逐行错位
        const int stride = (rowBytes + 3) & ~3;
        uint8_t* target = static_cast<uint8_t*>(bits);
        for (int y = 0; y < bgr.rows; ++y) {
            const uint8_t* source = bgr.ptr<uint8_t>(y);
            memcpy(target + static_cast<size_t>(y) * stride, source, rowBytes);
        }
        return bitmap;
    }

    void setModeDefaults() {
        switch (colorMode_) {
        case 0:
        case 1:
            brightness_ = 100;
            contrast_ = 100;
            break;
        case 2:
            brightness_ = 160;
            contrast_ = 180;
            break;
        case 3:
            brightness_ = 80;
            contrast_ = 100;
            break;
        }
    }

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
    cv::Mat previewImage_;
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
