#pragma once

// 批量处理窗口（ImGui 版）：转换格式、提取实况视频、缩放、重命名、旋转翻转。
// 处理逻辑仍在 BatchProcessor（可脱离界面验证），界面由主窗口的 DrawUi() 每帧驱动。

#include "BatchProcessor.h"
#include "Localization.h"
#include "UiHost.h"
#include "jarkUtils.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>


class BatchWindow {
public:
    static BatchWindow& instance() {
        static BatchWindow window;
        return window;
    }

    void open(std::vector<std::wstring> files);

    void close() {
        visible_ = false;
        jark::ui::UiHost::instance().requestUiFrames();
    }
    bool visible() const { return visible_; }

    bool pollAsyncChange();

    // 看图窗口退出/切到播放器前停止并回收，不能让 detached 线程跨过单例与日志析构。
    void shutdown() {
        cancelRequested_ = true;
        if (worker_.joinable())
            worker_.join();
        if (previewThread_.joinable()) {
            {
                std::lock_guard lock(previewMutex_);
                previewThread_.request_stop();
            }
            previewCv_.notify_all();
            previewThread_.join();
        }
        visible_ = false;
    }

    void draw();

private:
    BatchWindow() = default;
    ~BatchWindow() { shutdown(); }

    static std::string title() {
        return jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Batch).c_str()) + "###batch";
    }

    static const char* ui(UIStringId id) { return getUIString(id); }

    // —— 文件列表 ——

    void drawFileList(float scale);

    // —— 任务参数 ——

    void drawTaskPanel(float scale);

    void drawConvertPanel(float scale);

    // —— 缩放 ——

    void drawScalePanel(float scale);

    // 输出分辨率预览：样张取第一个选中文件（没有选中就用列表第一张）。
    // 取尺寸要整图解码（几十毫秒到几百毫秒），放到常驻工作线程，界面只读缓存。
    void drawScalePreview(float scale);

    std::wstring previewSampleFile() const;

    void ensurePreviewThread();

    void drawOutputSection(float scale);

    void drawRenamePanel(float scale);

    void drawRotatePanel(float scale);

    // —— 进度与操作 ——

    void drawActions(float scale);

    void chooseOutputDirectory() {
        const std::wstring chosen = jarkUtils::SelectFolder(jark::ui::UiHost::instance().dialogOwner());
        if (!chosen.empty())
            outputDirectory_ = chosen;
    }

    void startBatch();

    static constexpr uint32_t kVideoFormatIndex = 5;

    // 字符串表 ID（与 stringRes.cpp 中批量处理段落对应）
    static constexpr UIStringId kStrFileList = UIStringId::FilesToProcess;
    static constexpr UIStringId kStrConvert = UIStringId::Convert;
    static constexpr UIStringId kStrRename = UIStringId::Rename1;
    static constexpr UIStringId kStrRotate = UIStringId::RotateFlip;
    static constexpr UIStringId kStrOutputFormat = UIStringId::OutputFormat;
    static constexpr UIStringId kStrColor = UIStringId::Color1;
    static constexpr UIStringId kStrGray = UIStringId::Grayscale;
    static constexpr UIStringId kStrDocument = UIStringId::BWDocument;
    static constexpr UIStringId kStrDither = UIStringId::BWDither;
    static constexpr UIStringId kStrStart = UIStringId::Start;
    static constexpr UIStringId kStrCancel = UIStringId::Cancel;
    static constexpr UIStringId kStrOutputDir = UIStringId::OutputFolder;
    static constexpr UIStringId kStrChooseDir = UIStringId::ChooseFolder;
    static constexpr UIStringId kStrSameDir = UIStringId::SameFolderAsSource;
    static constexpr UIStringId kStrPrefix = UIStringId::NamePrefix;
    static constexpr UIStringId kStrNoRotation = UIStringId::NoRotation;
    static constexpr UIStringId kStrRotate90 = UIStringId::Clockwise90Option;
    static constexpr UIStringId kStrRotate270 = UIStringId::CounterClockwise90Option;
    static constexpr UIStringId kStrFlipH = UIStringId::FlipHorizontal;
    static constexpr UIStringId kStrFlipV = UIStringId::FlipVertical;
    static constexpr UIStringId kStrOverwrite = UIStringId::OverwriteExisting;
    static constexpr UIStringId kStrSelectFirst = UIStringId::SelectFilesFirst;
    static constexpr UIStringId kStrProcessing = UIStringId::Processing;
    static constexpr UIStringId kStrFinished = UIStringId::DoneOkSkippedFailed;
    static constexpr UIStringId kStrTask = UIStringId::Task;
    static constexpr UIStringId kStrApplyAdjust = UIStringId::ApplyAdjustments;
    static constexpr UIStringId kStrColorMode = UIStringId::ColorMode;
    static constexpr UIStringId kStrBrightness = UIStringId::Brightness;
    static constexpr UIStringId kStrContrast = UIStringId::Contrast;
    static constexpr UIStringId kStrClose = UIStringId::Close;  // 关闭
    static constexpr UIStringId kStrDigits = UIStringId::Digits; // 序号位数

    // 缩放任务（窄表新增条目，追加在表尾）
    static constexpr UIStringId kStrScale = UIStringId::Scale;        // 缩放
    static constexpr UIStringId kStrScaleMode = UIStringId::ResizeMode;    // 缩放方式
    static constexpr UIStringId kStrByPercent = UIStringId::ByPercent;    // 按百分比
    static constexpr UIStringId kStrByWidth = UIStringId::ByWidth;      // 按宽度
    static constexpr UIStringId kStrByHeight = UIStringId::ByHeight;     // 按高度
    static constexpr UIStringId kStrCustomSize = UIStringId::CustomSize;   // 自定义宽高
    static constexpr UIStringId kStrMaxLongEdge = UIStringId::MaxLongEdge;  // 限制长边
    static constexpr UIStringId kStrPercent = UIStringId::Percent;      // 百分比
    static constexpr UIStringId kStrWidth = UIStringId::Width2;        // 宽度
    static constexpr UIStringId kStrHeight = UIStringId::Height;       // 高度
    static constexpr UIStringId kStrLongEdge = UIStringId::LongEdge;     // 长边
    static constexpr UIStringId kStrResample = UIStringId::Resampling;     // 缩放算法
    static constexpr UIStringId kStrAuto = UIStringId::Auto;         // 自动
    static constexpr UIStringId kStrNearest = UIStringId::Nearest;      // 最近邻
    static constexpr UIStringId kStrBilinear = UIStringId::Bilinear;     // 双线性
    static constexpr UIStringId kStrArea = UIStringId::Area;         // 面积平均
    static constexpr UIStringId kStrCubic = UIStringId::Cubic;        // 三次插值
    static constexpr UIStringId kStrPreview = UIStringId::Preview;      // 预览
    static constexpr UIStringId kStrLoading = UIStringId::Loading1;      // 读取中...
    static constexpr UIStringId kStrUnreadableImage = UIStringId::CannotReadThisImage; // 无法读取该图像

    // 重命名任务（窄表新增条目，追加在表尾）
    // 序号起点**不能**借用 kStrStart（70 =「开始处理」）：ImGui 的控件 ID 由标签文本派生，
    // 两者同标签就同 ID，输入框与「开始处理」按钮会互相抢焦点/命中。
    static constexpr UIStringId kStrStartNumber = UIStringId::StartNumber;  // 起始序号
    static constexpr UIStringId kStrLossyQuality = UIStringId::JPEGWebpQuality;
    static constexpr UIStringId kStrQualityHint = UIStringId::HigherQualityUsuallyMeans;
    static constexpr UIStringId kStrOriginalVideo = UIStringId::LivePhotoVideoMP4;
    static constexpr UIStringId kStrOriginalVideoHint = UIStringId::ExtractsTheOriginalVideo;

    bool visible_ = false;
    bool focusRequested_ = false;

    std::vector<std::wstring> files_;
    std::vector<std::string> fileNames_;
    std::set<size_t> selected_;

    jark::BatchOptions options_;
    std::string renamePrefix_ = "image_";
    std::wstring outputDirectory_;

    uint32_t taskIndex_ = 0;
    uint32_t formatIndex_ = 0;
    uint32_t scaleModeIndex_ = 1;       // 默认「按宽度」
    uint32_t scaleAlgorithmIndex_ = 0;  // 默认「自动」
    uint32_t rotationIndex_ = 0;
    uint32_t colorModeIndex_ = 0;

    std::atomic<bool> running_{ false };
    std::atomic<bool> cancelRequested_{ false };
    std::atomic<size_t> progressValue_{ 0 };
    std::atomic<size_t> progressMax_{ 1 };
    std::atomic<uint64_t> asyncRevision_{ 0 };
    uint64_t lastPolledAsyncRevision_ = 0;
    std::jthread worker_;
    jark::BatchResult result_;
    bool finished_ = false;
    bool startFailed_ = false;

    // 输出分辨率预览：工作线程解码样张取尺寸，界面线程只读写这几个字段
    std::mutex previewMutex_;
    std::condition_variable previewCv_;
    std::wstring previewPath_;
    std::wstring previewRequest_;
    jark::ImageSize previewSource_;
    bool previewLoading_ = false;
    std::jthread previewThread_;
};
