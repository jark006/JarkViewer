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

    void open(std::vector<std::wstring> files) {
        // 标题栏关闭不会取消正在处理的任务；重新打开只恢复显示，不能与 worker 争写结果。
        if (running_) {
            visible_ = focusRequested_ = true;
            lastPolledAsyncRevision_ = asyncRevision_.load(std::memory_order_acquire);
            jark::ui::UiHost::instance().requestUiFrames();
            return;
        }
        if (worker_.joinable())
            worker_.join();
        files_ = std::move(files);
        std::sort(files_.begin(), files_.end(), [](const std::wstring& a, const std::wstring& b) {
            return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
            });

        fileNames_.clear();
        for (const auto& file : files_)
            fileNames_.push_back(jarkUtils::wstringToUtf8(std::filesystem::path(file).filename().wstring()));

        selected_.clear();
        for (size_t i = 0; i < files_.size(); ++i)
            selected_.insert(i);

        finished_ = false;
        startFailed_ = false;
        result_ = {};
        progressValue_ = 0;
        progressMax_ = (std::max)(size_t{ 1 }, files_.size());

        {   // 新的文件列表要重新取缩放预览的样张尺寸
            std::lock_guard lock(previewMutex_);
            previewPath_.clear();
            previewRequest_.clear();
            previewSource_ = {};
            previewLoading_ = false;
        }

        visible_ = true;
        focusRequested_ = true;
        lastPolledAsyncRevision_ = asyncRevision_.load(std::memory_order_acquire);
        jark::ui::UiHost::instance().requestUiFrames();
    }

    void close() {
        visible_ = false;
        jark::ui::UiHost::instance().requestUiFrames();
    }
    bool visible() const { return visible_; }

    bool pollAsyncChange() {
        if (!visible_)
            return false;
        const uint64_t revision = asyncRevision_.load(std::memory_order_acquire);
        if (revision == lastPolledAsyncRevision_)
            return false;
        lastPolledAsyncRevision_ = revision;
        return true;
    }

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

    void draw() {
        if (!visible_)
            return;

        const float scale = jark::ui::UiHost::instance().scale();
        ImGui::SetNextWindowSize(
            jark::ui::fitWindowSizeToMonitorWorkArea({ 700.0f * scale, 580.0f * scale }), ImGuiCond_FirstUseEver);
        if (focusRequested_) {
            ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, { 0.5f, 0.5f });
            ImGui::SetNextWindowFocus();
            focusRequested_ = false;
        }

        bool open = true;
        auto& host = jark::ui::UiHost::instance();
        if (!host.beginModalWindow(title().c_str(), &open, { 640.0f * scale, 460.0f * scale })) {
            if (!open)
                close();
            host.endModalWindow(visible_);
            return;
        }

        drawFileList(scale);
        ImGui::Separator();
        drawTaskPanel(scale);
        ImGui::Separator();
        drawActions(scale);

        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::IsKeyPressed(ImGuiKey_Escape) && !running_)
            close();

        if (!open)
            close();
        host.endModalWindow(visible_);
    }

private:
    BatchWindow() = default;
    ~BatchWindow() { shutdown(); }

    static std::string title() {
        return jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Batch).c_str()) + "###batch";
    }

    static const char* ui(UIStringId id) { return getUIString(id); }

    // —— 文件列表 ——

    void drawFileList(float scale) {
        ImGui::TextUnformatted(ui(kStrFileList));

        const float listHeight = 180.0f * scale;
        if (ImGui::BeginChild("batchFiles", { 0, listHeight }, ImGuiChildFlags_Borders)) {
            for (size_t index = 0; index < fileNames_.size(); ++index) {
                bool checked = selected_.contains(index);
                if (ImGui::Checkbox((fileNames_[index] + "##" + std::to_string(index)).c_str(), &checked)) {
                    if (checked)
                        selected_.insert(index);
                    else
                        selected_.erase(index);
                }
            }
        }
        ImGui::EndChild();

        if (ImGui::Button(ui(UIStringId::SelectAll), { 120.0f * scale, 0 })) {
            for (size_t i = 0; i < files_.size(); ++i)
                selected_.insert(i);
        }
        ImGui::SameLine();
        if (ImGui::Button(ui(UIStringId::ClearAll), { 120.0f * scale, 0 }))
            selected_.clear();

        ImGui::SameLine();
        ImGui::TextDisabled("%zu / %zu", selected_.size(), files_.size());
    }

    // —— 任务参数 ——

    void drawTaskPanel(float scale) {
        const char* taskNames[] = { ui(kStrConvert), ui(kStrScale), ui(kStrRename), ui(kStrRotate) };

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(ui(kStrTask));
        ImGui::SameLine();

        for (int index = 0; index < 4; ++index) {
            if (index > 0)
                ImGui::SameLine();
            if (ImGui::RadioButton((std::string(taskNames[index]) + "##task").c_str(),
                taskIndex_ == static_cast<uint32_t>(index)))
                taskIndex_ = static_cast<uint32_t>(index);
        }

        ImGui::Spacing();

        switch (taskIndex_) {
        case 1:
            options_.task = jark::BatchTask::Scale;
            options_.outputExtension.clear(); // 缩放保持原格式，不转格式
            drawScalePanel(scale);
            break;
        case 2: options_.task = jark::BatchTask::Rename; drawRenamePanel(scale); break;
        case 3: options_.task = jark::BatchTask::Rotate; drawRotatePanel(scale); break;
        default:
            options_.task = jark::BatchTask::Convert;
            drawConvertPanel(scale);
            break;
        }
    }

    void drawConvertPanel(float scale) {
        const char* formats[] = { "png", "jpg", "webp", "bmp", "tif", ui(kStrOriginalVideo) };
        int format = static_cast<int>(formatIndex_);
        ImGui::SetNextItemWidth((formatIndex_ == kVideoFormatIndex ? 260.0f : 140.0f) * scale);
        if (ImGui::Combo(ui(kStrOutputFormat), &format, formats, IM_ARRAYSIZE(formats)))
            formatIndex_ = static_cast<uint32_t>(format);
        if (formatIndex_ == kVideoFormatIndex) {
            options_.task = jark::BatchTask::ExportVideo;
            options_.outputExtension.clear();
            ImGui::TextWrapped("%s", ui(kStrOriginalVideoHint));
            drawOutputSection(scale);
            return;
        }
        options_.outputExtension = jarkUtils::utf8ToWstring(formats[formatIndex_]);

        ImGui::Checkbox(ui(kStrApplyAdjust), &options_.applyAdjustments);
        if (options_.applyAdjustments) {
            ImGui::Indent(20.0f * scale);

            const char* colorModes[] = { ui(kStrColor), ui(kStrGray), ui(kStrDocument), ui(kStrDither) };
            int colorMode = static_cast<int>(colorModeIndex_);
            ImGui::SetNextItemWidth(200.0f * scale);
            if (ImGui::Combo(ui(kStrColorMode), &colorMode, colorModes, IM_ARRAYSIZE(colorModes))) {
                colorModeIndex_ = static_cast<uint32_t>(colorMode);
                options_.colorMode = colorModeIndex_;
            }

            ImGui::SetNextItemWidth(220.0f * scale);
            ImGui::SliderInt(ui(kStrBrightness), &options_.brightness, 0, 200, "%d");
            ImGui::SetNextItemWidth(220.0f * scale);
            ImGui::SliderInt(ui(kStrContrast), &options_.contrast, 0, 200, "%d");

            ImGui::Unindent(20.0f * scale);
        }

        drawOutputSection(scale);
    }

    // —— 缩放 ——

    void drawScalePanel(float scale) {
        const char* modeNames[] = { ui(kStrByPercent), ui(kStrByWidth), ui(kStrByHeight),
                                    ui(kStrCustomSize), ui(kStrMaxLongEdge) };
        const char* algorithmNames[] = { ui(kStrAuto), ui(kStrNearest), ui(kStrBilinear),
                                         ui(kStrArea), ui(kStrCubic), "Lanczos" };

        int mode = static_cast<int>(scaleModeIndex_);
        ImGui::SetNextItemWidth(140.0f * scale);
        if (ImGui::Combo(ui(kStrScaleMode), &mode, modeNames, IM_ARRAYSIZE(modeNames))) {
            scaleModeIndex_ = static_cast<uint32_t>(mode);
            options_.scaleMode = static_cast<jark::ScaleMode>(scaleModeIndex_);
        }

        ImGui::SameLine(0.0f, 24.0f * scale);
        int algorithm = static_cast<int>(scaleAlgorithmIndex_);
        ImGui::SetNextItemWidth(140.0f * scale);
        if (ImGui::Combo(ui(kStrResample), &algorithm, algorithmNames, IM_ARRAYSIZE(algorithmNames))) {
            scaleAlgorithmIndex_ = static_cast<uint32_t>(algorithm);
            options_.scaleAlgorithm = static_cast<jark::ScaleAlgorithm>(scaleAlgorithmIndex_);
        }

        const auto inputSize = [&](const char* label, int* value, int maximum) {
            ImGui::SetNextItemWidth(120.0f * scale);
            if (ImGui::InputInt(label, value))
                *value = std::clamp(*value, 1, maximum);
            };

        switch (options_.scaleMode) {
        case jark::ScaleMode::Percent:
            inputSize(ui(kStrPercent), &options_.scalePercent, 1000);
            ImGui::SameLine();
            ImGui::TextDisabled("1 - 1000%%");
            break;
        case jark::ScaleMode::Width:
            inputSize(ui(kStrWidth), &options_.scaleWidth, 30000);
            break;
        case jark::ScaleMode::Height:
            inputSize(ui(kStrHeight), &options_.scaleHeight, 30000);
            break;
        case jark::ScaleMode::Stretch:
            inputSize(ui(kStrWidth), &options_.scaleWidth, 30000);
            ImGui::SameLine(0.0f, 16.0f * scale);
            inputSize(ui(kStrHeight), &options_.scaleHeight, 30000);
            break;
        default:
            inputSize(ui(kStrLongEdge), &options_.scaleMaxEdge, 30000);
            break;
        }

        drawScalePreview(scale);

        drawOutputSection(scale);
    }

    // 输出分辨率预览：样张取第一个选中文件（没有选中就用列表第一张）。
    // 取尺寸要整图解码（几十毫秒到几百毫秒），放到常驻工作线程，界面只读缓存。
    void drawScalePreview(float scale) {
        const std::wstring sample = previewSampleFile();
        if (sample.empty())
            return;

        bool wakePreviewThread = false;
        bool loading = false;
        jark::ImageSize source;
        {
            std::lock_guard lock(previewMutex_);
            if (previewPath_ != sample) {
                previewPath_ = sample;
                previewSource_ = {};
                previewLoading_ = true;
                previewRequest_ = sample;
                wakePreviewThread = true;
            }
            source = previewSource_;
            loading = previewLoading_;
        }
        if (wakePreviewThread) {
            ensurePreviewThread();
            previewCv_.notify_one();
        }

        const std::string name = jarkUtils::wstringToUtf8(
            std::filesystem::path(sample).filename().wstring());

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(ui(kStrPreview));
        ImGui::SameLine();
        if (source.empty()) {
            ImGui::TextDisabled("%s  %s", name.c_str(),
                loading ? ui(kStrLoading) : ui(kStrUnreadableImage));
            return;
        }

        const jark::ImageSize target = jark::scaledSize(source, options_);
        ImGui::TextDisabled("%s  %d × %d → %d × %d", name.c_str(),
            source.width, source.height, target.width, target.height);
    }

    std::wstring previewSampleFile() const {
        if (!selected_.empty()) {
            const size_t index = *selected_.begin(); // std::set 有序：文件列表中排最前的那个
            if (index < files_.size())
                return files_[index];
        }
        return files_.empty() ? std::wstring() : files_.front();
    }

    void ensurePreviewThread() {
        if (previewThread_.joinable())
            return;

        previewThread_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                std::wstring path;
                {
                    std::unique_lock lock(previewMutex_);
                    previewCv_.wait(lock, [this, stop] { return stop.stop_requested() || !previewRequest_.empty(); });
                    if (stop.stop_requested())
                        return;
                    path = std::move(previewRequest_);
                    previewRequest_.clear();
                }

                jark::ImageSize size;
                bool ok = false;
                try {
                    ok = jark::loadImageSize(path, size);
                }
                catch (const std::exception& error) {
                    JARK_LOG("batch preview failed: {}", error.what());
                }

                {
                    std::lock_guard lock(previewMutex_);
                    if (previewPath_ == path) { // 期间换了样张就丢掉这次结果
                        previewSource_ = ok ? size : jark::ImageSize{};
                        previewLoading_ = false;
                    }
                }
                asyncRevision_.fetch_add(1, std::memory_order_release);
            }
            });
    }

    void drawOutputSection(float scale) {
        // 缩放保持输入格式；混合选择时此参数只作用于 JPEG / WebP 输出。
        const bool lossyOutput = options_.task == jark::BatchTask::Convert
            ? options_.outputExtension == L"jpg" || options_.outputExtension == L"webp"
            : options_.task == jark::BatchTask::Scale && std::any_of(selected_.begin(), selected_.end(), [this](size_t index) {
                if (index >= files_.size())
                    return false;
                auto extension = std::filesystem::path(files_[index]).extension().wstring();
                std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
                return extension == L".jpg" || extension == L".jpeg" || extension == L".webp";
                });
        if (lossyOutput) {
            ImGui::SetNextItemWidth(220.0f * scale);
            ImGui::SliderInt(ui(kStrLossyQuality), &options_.jpegQuality, 1, 100, "%d", ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", ui(kStrQualityHint));
        }
        ImGui::Checkbox(ui(kStrOverwrite), &options_.overwrite);

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(ui(kStrOutputDir));
        ImGui::SameLine();
        if (ImGui::Button(ui(kStrChooseDir), { 140.0f * scale, 0 }))
            chooseOutputDirectory();
        ImGui::SameLine();
        if (ImGui::Button(ui(kStrSameDir), { 160.0f * scale, 0 }))
            outputDirectory_.clear();

        if (!outputDirectory_.empty())
            ImGui::TextDisabled("%s", jarkUtils::wstringToUtf8(outputDirectory_).c_str());
    }

    void drawRenamePanel(float scale) {
        ImGui::SetNextItemWidth(220.0f * scale);
        ImGui::InputText(ui(kStrPrefix), &renamePrefix_);

        ImGui::SetNextItemWidth(120.0f * scale);
        int start = options_.renameStart;
        // 标签尾巴带 "##renameStart"：ID 与显示文本解耦，换语言时也不会与别的控件撞 ID
        if (ImGui::InputInt((std::string(ui(kStrStartNumber)) + "##renameStart").c_str(), &start))
            options_.renameStart = (std::max)(0, start);

        ImGui::SameLine();
        ImGui::SetNextItemWidth(120.0f * scale);
        int digits = options_.renameDigits;
        if (ImGui::InputInt(ui(kStrDigits), &digits))
            options_.renameDigits = std::clamp(digits, 1, 8);

        const std::wstring extension = files_.empty() ? std::wstring()
            : std::filesystem::path(files_.front()).extension().wstring();
        ImGui::TextDisabled("%s", (std::string(renamePrefix_) +
            std::format("{:0{}}", options_.renameStart, options_.renameDigits) +
            jarkUtils::wstringToUtf8(extension)).c_str());
    }

    void drawRotatePanel(float scale) {
        const char* rotations[] = { ui(kStrNoRotation), ui(kStrRotate90), "180°", ui(kStrRotate270) };
        int rotation = static_cast<int>(rotationIndex_);
        ImGui::SetNextItemWidth(200.0f * scale);
        if (ImGui::Combo(ui(kStrRotate), &rotation, rotations, IM_ARRAYSIZE(rotations))) {
            rotationIndex_ = static_cast<uint32_t>(rotation);
            options_.rotationDegrees = static_cast<int>(rotationIndex_) * 90;
        }

        ImGui::Checkbox(ui(kStrFlipH), &options_.flipHorizontal);
        ImGui::SameLine();
        ImGui::Checkbox(ui(kStrFlipV), &options_.flipVertical);
    }

    // —— 进度与操作 ——

    void drawActions(float scale) {
        const float buttonWidth = 150.0f * scale;

        ImGui::BeginDisabled(running_ || selected_.empty());
        if (ImGui::Button(ui(kStrStart), { buttonWidth, 0 }))
            startBatch();
        ImGui::EndDisabled();

        ImGui::SameLine();
        ImGui::BeginDisabled(!running_);
        if (ImGui::Button(ui(kStrCancel), { buttonWidth, 0 }))
            cancelRequested_ = true;
        ImGui::EndDisabled();

        ImGui::SameLine();
        ImGui::BeginDisabled(running_);
        if (ImGui::Button(ui(kStrClose), { buttonWidth, 0 }))
            close();
        ImGui::EndDisabled();

        const float progress = progressMax_ > 0
            ? static_cast<float>(progressValue_) / static_cast<float>(progressMax_)
            : 0.0f;
        ImGui::ProgressBar(progress, { ImGui::GetContentRegionAvail().x, 0 });

        if (startFailed_)
            ImGui::TextColored({ 1.0f, 0.45f, 0.35f, 1.0f }, "%s", ui(kStrSelectFirst));
        else if (running_)
            ImGui::TextUnformatted(ui(kStrProcessing));
        else if (finished_) {
            ImGui::TextUnformatted(std::vformat(getUIString(kStrFinished),
                std::make_format_args(result_.succeeded, result_.skipped, result_.failed)).c_str());
            for (const auto& message : result_.messages)
                ImGui::TextDisabled("%s", jarkUtils::wstringToUtf8(message).c_str());
        }
    }

    void chooseOutputDirectory() {
        const std::wstring chosen = jarkUtils::SelectFolder(jark::ui::UiHost::instance().dialogOwner());
        if (!chosen.empty())
            outputDirectory_ = chosen;
    }

    void startBatch() {
        if (running_)
            return;

        std::vector<std::wstring> targets;
        for (const auto index : selected_) {
            if (index < files_.size())
                targets.push_back(files_[index]);
        }

        if (targets.empty()) {
            startFailed_ = true;
            return;
        }
        startFailed_ = false;

        // 按当前任务构造独立参数快照，杜绝跨标签页共享 options_ 导致的静默覆盖或调色/旋转参数串用，
        // 同时将色彩管理全局设置快照进 options，避免工作线程无锁读取主线程可修改的全局状态。
        jark::BatchOptions options{};
        options.task = options_.task;
        options.enableColorManagement = GlobalVar::settingParameter.enableColorManagement;
        switch (options_.task) {
        case jark::BatchTask::Convert:
            options.outputDirectory = outputDirectory_;
            options.outputExtension = options_.outputExtension;
            options.jpegQuality = options_.jpegQuality;
            options.overwrite = options_.overwrite;
            options.applyAdjustments = options_.applyAdjustments;
            if (options_.applyAdjustments) {
                options.brightness = options_.brightness;
                options.contrast = options_.contrast;
                options.colorMode = options_.colorMode;
                options.invertColors = options_.invertColors;
            }
            break;
        case jark::BatchTask::ExportVideo:
            options.outputDirectory = outputDirectory_;
            options.outputExtension.clear();
            options.overwrite = options_.overwrite;
            break;
        case jark::BatchTask::Scale:
            options.outputDirectory = outputDirectory_;
            options.outputExtension.clear();
            options.jpegQuality = options_.jpegQuality;
            options.overwrite = options_.overwrite;
            options.scaleMode = options_.scaleMode;
            options.scaleAlgorithm = options_.scaleAlgorithm;
            options.scalePercent = options_.scalePercent;
            options.scaleWidth = options_.scaleWidth;
            options.scaleHeight = options_.scaleHeight;
            options.scaleMaxEdge = options_.scaleMaxEdge;
            break;
        case jark::BatchTask::Rename:
            options.renamePrefix = jarkUtils::utf8ToWstring(renamePrefix_);
            options.renameStart = options_.renameStart;
            options.renameDigits = options_.renameDigits;
            options.overwrite = false; // 重命名面板不提供覆盖选项，永不继承其它页的覆盖勾选
            break;
        case jark::BatchTask::Rotate:
            options.outputDirectory.clear(); // 旋转面板不提供输出目录，始终按就地旋转执行
            options.outputExtension.clear();
            options.jpegQuality = options_.jpegQuality;
            options.rotationDegrees = options_.rotationDegrees;
            options.flipHorizontal = options_.flipHorizontal;
            options.flipVertical = options_.flipVertical;
            break;
        }

        running_ = true;
        cancelRequested_ = false;
        finished_ = false;
        progressValue_ = 0;
        progressMax_ = targets.size();
        result_ = {};

        if (worker_.joinable())
            worker_.join();
        worker_ = std::jthread([this, targets, options]() {
            try {
                result_ = jark::runBatch(targets, options,
                    [this](size_t current, size_t total, const std::wstring&) {
                        progressValue_ = current;
                        progressMax_ = total ? total : 1;
                        asyncRevision_.fetch_add(1, std::memory_order_release);
                        return !cancelRequested_.load();
                    });
            }
            catch (const std::exception& error) {
                result_.failed++;
                result_.messages.push_back(jarkUtils::utf8ToWstring(error.what()));
            }
            {
                // 处理可能改写了源文件（就地缩放等），预览要重新取尺寸
                std::lock_guard lock(previewMutex_);
                previewPath_.clear();
            }
            finished_ = true;
            running_ = false; // 发布结果与预览状态，界面只在此后读取
            asyncRevision_.fetch_add(1, std::memory_order_release);
            });
    }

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
