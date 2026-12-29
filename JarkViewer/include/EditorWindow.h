#pragma once

// 图像编辑与标注窗口（ImGui 版）。
//
// 标注模型在 ImageAnnotator（纯逻辑，可用 --probe --annotate 验证），这里只做交互与显示：
//   - 画布：已提交的内容作为纹理贴出，正在拖动的图形用 ImDrawList 矢量绘制（拖动过程中零上传）；
//   - 工具：矩形/椭圆/箭头/直线/画笔/马赛克/文字/裁剪，颜色、线宽、字号、填充；
//   - 编辑：旋转、翻转、反相、裁剪（裁剪选区用框选 + 应用）；
//   - 输出：另存为、复制到剪贴板、覆盖原文件。

#include "ImageAnnotator.h"
#include "Localization.h"
#include "TextRenderer.h"
#include "UiHost.h"
#include "jarkUtils.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <commdlg.h>

class EditorWindow {
public:
    static EditorWindow& instance() {
        static EditorWindow window;
        return window;
    }

    void open(std::wstring path, const cv::Mat& image);

    void close();
    bool visible() const { return visible_; }

    bool pollAsyncChange();

    void draw();

private:
    EditorWindow() = default;

    static std::string title() {
        return std::string(getUIString(kStrTitle)) + "###editor";
    }

    // —— 画布 ——

    void drawCanvas(const ImVec2& canvasSize);

    ImVec2 toScreen(const cv::Point& point) const {
        return { imageRect_.x + point.x * viewScale_, imageRect_.y + point.y * viewScale_ };
    }

    cv::Point toImage(const ImVec2& screen) const;

    // 鼠标是否落在图像本身上（画布空白处不算）
    bool isOnImage(const ImVec2& screen) const {
        return screen.x >= imageRect_.x && screen.x < imageRect_.x + imageRect_.z &&
            screen.y >= imageRect_.y && screen.y < imageRect_.y + imageRect_.w;
    }

    void handleCanvasDrawing(const ImVec2& mouse);

    // 文字锚点光标：深浅双色细线，压在浅色/深色图上都看得见
    static void drawTextCaret(ImDrawList* drawList, const ImVec2& pos, float fontSize, int alpha) {
        const float top = pos.y - fontSize * 0.12f;
        const float bottom = pos.y + fontSize * 1.02f;
        drawList->AddLine({ pos.x, top }, { pos.x, bottom }, IM_COL32(0, 0, 0, alpha / 2), 3.0f);
        drawList->AddLine({ pos.x, top }, { pos.x, bottom }, IM_COL32(255, 255, 255, alpha), 1.5f);
    }

    float textPreviewFontSize() const {
        return (std::max)(8.0f, static_cast<float>(fontSize_) * viewScale_);
    }

    // 待放置的文字：点一下就在图像上定住位置，输入框里打字时实时预览。
    // 这条路径不受 drawingShape_ 约束（文字是"点一下"而不是拖动产生的），
    // 否则点了之后画面上什么反馈都没有。
    void drawPendingText(ImDrawList* drawList) {
        const ImVec2 anchor = toScreen(textAnchor_);
        const float fontSize = textPreviewFontSize();
        drawTextCaret(drawList, anchor, fontSize, 240);
        if (!textInput_.empty())
            drawList->AddText(ImGui::GetFont(), fontSize, anchor, imColor(currentStyle().color), textInput_.c_str());
    }

    // 正在拖动的图形：矢量预览（拖动期间不重新上传纹理）
    void drawActiveShape(ImDrawList* drawList);

    void drawSelectionOverlay(ImDrawList* drawList);

    // —— 工具栏 ——

    void drawToolbar(float scale);

    // 工具栏里的竖分隔线：ImGui 的 Separator() 只有横线，这里按当前按钮高度画一条并占位。
    // 用 TextDisabled 色（主题的 Separator 色太暗，分隔不明显）
    static void drawVerticalSeparator(float scale) {
        const float height = ImGui::GetFrameHeight();
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(pos, ImVec2(pos.x, pos.y + height),
            ImGui::GetColorU32(ImGuiCol_TextDisabled), 1.0f * scale);
        ImGui::Dummy(ImVec2(1.0f * scale, height));
    }

    // —— 侧栏 ——

    void drawSidebar(float scale);

    // 侧栏的「标签 + 滑块」：标签放左边、滑块占满剩余宽度。
    // 标签写在滑块后面会被挤出可视区（滑块是 SetNextItemWidth(-1) 占满整行），
    // 结果就是"必须横向滚动才看得到线宽/字号"。
    void drawSidebarSlider(UIStringId labelId, int* value, int minimum, int maximum, const char* format);

    void handleShortcuts();

    // —— 行为 ——

    jark::AnnoTool currentTool() const {
        const jark::AnnoTool tools[] = {
            jark::AnnoTool::Rect, jark::AnnoTool::Ellipse, jark::AnnoTool::Arrow, jark::AnnoTool::Line,
            jark::AnnoTool::Pen, jark::AnnoTool::Mosaic, jark::AnnoTool::Text, jark::AnnoTool::Crop,
        };
        return toolIndex_ < std::size(tools) ? tools[toolIndex_] : jark::AnnoTool::Rect;
    }

    jark::AnnoStyle currentStyle() const;

    void rebuildTexture();

    void undo() {
        document_.undo();
        textureDirty_ = true;
    }

    void redo() {
        document_.redo();
        textureDirty_ = true;
    }

    void resetView() {
        // 画布固定按适应窗口显示，没有视图状态需要重置（保留调用点以便以后加）
    }

    void clearSelection() {
        cropSelection_ = {};
        hasSelection_ = false;
        selecting_ = false;
    }

    void commitTextAt(const std::string& text, const cv::Point& anchor);

    // 1=逆时针 90  -1=顺时针 90  2=180  3=水平翻转  4=垂直翻转
    void applyTransform(int operation);

    void invertColors();

    void applyCrop();

    void saveAs() {
        auto [path, isJpg] = jarkUtils::saveImageDialogW(getUIStringW(UIStringWideId::SaveToImageFile).c_str(), jark::ui::UiHost::instance().dialogOwner());
        if (path.size() <= 2)
            return;

        saveTo(path, isJpg ? L"jpg" : L"png");
    }

    bool saveTo(const std::wstring& path, const std::wstring& extension);

    void overwriteSource();

    void copyToClipboard() {
        jarkUtils::copyImageToClipboard(document_.flatten());
        setStatus(kStrCopied);
    }

    void setStatus(UIStringId stringId) {
        setStatusText(ui(stringId));
        statusUntil_ = nowSeconds() + 3.0;
        statusToastActive_ = true;
        jark::ui::UiHost::instance().requestUiFrames();
    }

    void setStatusText(std::string text) {
        statusText_ = std::move(text);
    }

    static double nowSeconds() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    static const char* ui(UIStringId id) { return getUIString(id); }

    static ImU32 imColor(uint32_t argb) {
        return IM_COL32((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF, 255);
    }

    static ImVec4 toImVec4(uint32_t argb) {
        return { ((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f,
            (argb & 0xFF) / 255.0f, ((argb >> 24) & 0xFF) / 255.0f };
    }

    // 文案 ID（见 stringRes.cpp 图像编辑与标注段）
    static constexpr UIStringId kStrTitle = UIStringId::ImageEditor;
    static constexpr UIStringId kStrRect = UIStringId::Rectangle;
    static constexpr UIStringId kStrEllipse = UIStringId::Ellipse;
    static constexpr UIStringId kStrArrow = UIStringId::Arrow;
    static constexpr UIStringId kStrLine = UIStringId::Line;
    static constexpr UIStringId kStrPen = UIStringId::Pen;
    static constexpr UIStringId kStrMosaic = UIStringId::Mosaic;
    static constexpr UIStringId kStrText = UIStringId::Text;
    static constexpr UIStringId kStrCrop = UIStringId::Crop;
    static constexpr UIStringId kStrColor = UIStringId::Color2;
    static constexpr UIStringId kStrWidth = UIStringId::Width1;
    static constexpr UIStringId kStrFontSize = UIStringId::FontSize;
    static constexpr UIStringId kStrFilled = UIStringId::Filled;
    static constexpr UIStringId kStrUndo = UIStringId::Undo;
    static constexpr UIStringId kStrRedo = UIStringId::Redo;
    static constexpr UIStringId kStrEdit = UIStringId::Edit;
    static constexpr UIStringId kStrInvert = UIStringId::Invert;
    static constexpr UIStringId kStrSaveAs = UIStringId::SaveAs;
    static constexpr UIStringId kStrCopy = UIStringId::Copy;
    static constexpr UIStringId kStrOverwrite = UIStringId::Overwrite;
    static constexpr UIStringId kStrCopied = UIStringId::CopiedToClipboard;
    static constexpr UIStringId kStrSaved = UIStringId::Saved;
    static constexpr UIStringId kStrSaveFailed = UIStringId::SaveFailed;
    static constexpr UIStringId kStrTextPrompt = UIStringId::TextEnterToPlace;
    static constexpr UIStringId kStrDone = UIStringId::Done;
    static constexpr UIStringId kStrNeedSelection = UIStringId::SelectAnAreaOn;
    static constexpr UIStringId kStrApplyCrop = UIStringId::ApplyCrop;
    static constexpr UIStringId kStrRotate90 = UIStringId::Clockwise90Option;   // 顺时针90°
    static constexpr UIStringId kStrRotate270 = UIStringId::CounterClockwise90Option;  // 逆时针90°
    static constexpr UIStringId kStrFlipH = UIStringId::FlipHorizontal;
    static constexpr UIStringId kStrFlipV = UIStringId::FlipVertical;
    static constexpr UIStringId kStrJpegQuality = UIStringId::JPEGQuality;
    static constexpr UIStringId kStrQualityHint = UIStringId::HigherQualityUsuallyMeans;

    static inline const uint32_t kColors[] = {
        0xFFFF3B30, 0xFFFFCC00, 0xFF34C759, 0xFF0A84FF,
        0xFFFFFFFF, 0xFF000000, 0xFFFF2D95, 0xFFAF52DE,
    };

    bool visible_ = false;
    bool focusRequested_ = false;

    std::wstring sourcePath_;
    jark::AnnotatorDocument document_;

    ImTextureID canvasTexture_ = 0;
    bool textureDirty_ = true;

    // 视图（固定适应窗口，不缩放）
    float fitScale_ = 1.0f;
    float viewScale_ = 1.0f;
    ImVec4 canvasRect_{ 0.0f, 0.0f, 0.0f, 0.0f }; // x, y, w, h
    ImVec4 imageRect_{ 0.0f, 0.0f, 0.0f, 0.0f };  // x, y, w, h

    // 交互
    bool drawingShape_ = false;
    bool selecting_ = false;
    cv::Point cropStart_{};
    cv::Rect cropSelection_{};
    bool hasSelection_ = false;

    bool textPlaced_ = false;
    cv::Point textAnchor_{};
    std::string textInput_;

    uint32_t toolIndex_ = 0;
    uint32_t colorIndex_ = 0;
    int lineWidth_ = 6;
    int fontSize_ = 40;
    bool filled_ = false;
    int jpegQuality_ = 95; // 同一进程重开编辑器时沿用；PNG 等无损格式忽略此值。

    std::string statusText_;
    double statusUntil_ = 0.0;
    bool statusToastActive_ = false;
};
