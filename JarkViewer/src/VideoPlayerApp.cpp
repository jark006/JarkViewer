#include "VideoPlayerApp.h"

#include "AudioSpectrumAnalyzer.h"
#include "FormatSniffer.h"
#include "InfoScreen.h"
#include "SettingWindow.h"
#include "UiHost.h"
#include "jarkUtils.h"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>

// main.cpp 里的应用名（"JarkViewer"）：标题统一成 `文件名 - JarkViewer`，不新增文案
extern std::wstring_view appName;

namespace {

constexpr int64_t kVolumeOsdDurationMs = 1200;
constexpr float kBarHeightLogical = 50.0f;   // 与看图里动图播放条同高
constexpr int kCoverTextureSlot = 5;
constexpr UIStringId kPlaylistTitle = UIStringId::Playlist;
constexpr UIStringId kPlaylistRefresh = UIStringId::RefreshList;
constexpr UIStringId kPlaylistSkipped = UIStringId::CannotPlaySkipped;
constexpr int64_t kRecordRevolutionMs = 30000;
constexpr int64_t kCursorHideDelayMs = 3000;
constexpr int64_t kTaskbarUpdateIntervalMs = 250;
constexpr size_t kMaxPlaylistHistory = 1000;

int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 主题色（0xAARRGGBB）→ ImU32，alphaScale 用来做半透明（与看图那边的 imColor 同一个语义）
ImU32 themeColor(uint32_t argb, float alphaScale = 1.0f) {
    const int alpha = static_cast<int>(((argb >> 24) & 0xFF) * alphaScale);
    return IM_COL32((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF, alpha);
}

// mm:ss（超过一小时 h:mm:ss）
std::string formatTime(int64_t ms) {
    const int64_t totalSeconds = (std::max)(int64_t{ 0 }, ms) / 1000;
    const int64_t hours = totalSeconds / 3600;
    const int64_t minutes = (totalSeconds % 3600) / 60;
    const int64_t seconds = totalSeconds % 60;
    if (hours > 0)
        return std::format("{}:{:02d}:{:02d}", hours, minutes, seconds);
    return std::format("{:02d}:{:02d}", minutes, seconds);
}

} // namespace

VideoPlayerApp::VideoPlayerApp() = default;

bool VideoPlayerApp::hasVisibleWindows() const {
    return contextMenuVisible() || playerContextMenuOpen_ || SettingWindow::instance().visible();
}

bool VideoPlayerApp::needsUiFrame() const {
    auto& ui = jark::ui::UiHost::instance();
    return contextMenuVisible() || playerContextMenuOpen_ ||
        ui.hasPendingUiFrames() || ui.wantsContinuousUiFrames();
}

VideoPlayerApp::~VideoPlayerApp() {
    logPlaybackStatistics();
}

HRESULT VideoPlayerApp::Initialize(HINSTANCE hInstance) {
    // 标题要在建窗口之前定下来（窗口一出现就该带着文件名）
    updateWindowCaption();
    return D3D11App::Initialize(hInstance);
}

void VideoPlayerApp::OnDeviceCreated() {
    playback_.setVolumePercent(static_cast<int>(GlobalVar::settingParameter.playerVolumePercent));
    if (!startupPath_.empty())
        dispatchPath(startupPath_);
}

void VideoPlayerApp::OnTaskbarButtonCreated() {
    if (m_destroying)
        return;
    // 必须等任务栏按钮就绪；Explorer 重建按钮时重新取得接口并强制同步。
    taskbar_.Reset();
    HRESULT hr = CoCreateInstance(__uuidof(TaskbarList), nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(taskbar_.ReleaseAndGetAddressOf()));
    if (SUCCEEDED(hr))
        hr = taskbar_->HrInit();
    if (FAILED(hr)) {
        taskbar_.Reset();
        JARK_LOG("播放器: 任务栏进度初始化失败 hr=0x{:08X}", static_cast<uint32_t>(hr));
        return;
    }
    updateTaskbarProgress(true);
}

void VideoPlayerApp::OnDestroy() {
    if (m_destroying)
        return;
    if (taskbar_)
        taskbar_->SetProgressState(m_hWnd, TBPF_NOPROGRESS);
    taskbar_.Reset();
    D3D11App::OnDestroy();
}

void VideoPlayerApp::updateTaskbarProgress(bool force) {
    if (!taskbar_ || m_destroying)
        return;

    const int64_t duration = playback_.durationMs();
    const TBPFLAG state = !playback_.isOpen() || playback_.atEnd() || duration <= 0
        ? TBPF_NOPROGRESS : (playback_.isPlaying() ? TBPF_NORMAL : TBPF_PAUSED);
    const int64_t now = steadyNowMs();
    const bool stateChanged = state != taskbarState_;
    // 任务栏不必跟随屏幕刷新率；暂停/恢复、EOF 和换片则立即同步。
    if (!force && !stateChanged && now - taskbarUpdatedAtMs_ < kTaskbarUpdateIntervalMs)
        return;
    taskbarUpdatedAtMs_ = now;

    const int64_t position = state == TBPF_NOPROGRESS ? 0 : std::clamp(
        playback_.isScrubbing() ? playback_.scrubTargetMs() : playback_.positionMs(), int64_t{ 0 }, duration);
    HRESULT hr = S_OK;
    if (state != TBPF_NOPROGRESS && (force || position != taskbarPositionMs_ || duration != taskbarDurationMs_))
        hr = taskbar_->SetProgressValue(m_hWnd, static_cast<ULONGLONG>(position), static_cast<ULONGLONG>(duration));
    // SetProgressValue 可以使隐藏的进度进入 NORMAL，故先设数值，再设暂停状态。
    if (SUCCEEDED(hr) && (force || stateChanged))
        hr = taskbar_->SetProgressState(m_hWnd, state);
    if (FAILED(hr)) {
        JARK_LOG("播放器: 任务栏进度更新失败 hr=0x{:08X}", static_cast<uint32_t>(hr));
        taskbar_.Reset(); // Shell 不可用时继续播放，等按钮重建通知后重新接入。
        return;
    }
    taskbarState_ = state;
    taskbarPositionMs_ = position;
    taskbarDurationMs_ = duration;
}

void VideoPlayerApp::adjustPlaybackVolume(int deltaPercent) {
    playback_.adjustVolume(deltaPercent);
    GlobalVar::settingParameter.playerVolumePercent =
        static_cast<uint32_t>(playback_.volumePercent());
}

DWORD VideoPlayerApp::frameWaitMilliseconds() const {
    if (needsUiFrame() || pendingAutoIndex_ >= 0 || playback_.waitingForFrame() || playback_.isScrubbing())
        return 0;
    if (playback_.subtitles().isLoading())
        return 50;
    if (playback_.isPlaying())
        return 0;
    return 50; // 消息会提前唤醒；暂停画面没有轮询或持续呈现的必要
}

void VideoPlayerApp::startFile(const std::wstring& path) {
    OnPointerCancel();
    pendingAutoIndex_ = -1;
    pendingAutoAttempts_ = 0;
    endHandled_ = false;
    logPlaybackStatistics();
    frame_ = {};
    ++frameToken_;
    viewFrameSize_ = {};
    // 立即释放上一部视频滞留在 GPU 渲染器里的 AVFrame/D3D11VA 纹理数组显存池。
    if (m_gpuCanvas)
        m_gpuCanvas->clear();
    m_gpuCanvasActive = false;
    volumeOsdUntilMs_ = 0;
    draggingBar_ = false;
    canvasPressed_ = false;
    playButtonPressed_ = false;
    playButtonHovered_ = false;
    jark::ui::UiHost::instance().releaseTexture(kCoverTextureSlot);
    coverTexture_ = 0;
    coverTextureSize_ = 0;

    // 换片：关掉旧播放器、位置归零（音量保持不变）
    playback_.open(path, m_pD3DDevice);
    updateTaskbarProgress(true);
    subtitleLoadWasPending_ = playback_.subtitles().isLoading();
    videoFramesPresented_ = 0;
    playingTimeMs_ = 0;
    pausedTimeMs_ = 0;
    timingAtMs_ = steadyNowMs();
    timingPlaying_ = playback_.isPlaying();
    placeholder_ = cv::Mat(); // 上一片的静态画面不能留：换新片那一瞬间会露出来
    placeholderStamp_ = 0;    // 指纹里没有文件名，换片一律重画（失败占位 / 纯音频画面）
    placeholderDirty_ = true;
    infoPanelScroll_ = 0.0f;  // 信息面板换成新文件的内容：滚回顶部（开关状态保留）

    updateWindowCaption();
    updateFitView();
    markPresentRequested();
}

void VideoPlayerApp::dispatchPath(const std::wstring& path) {
    if (path.empty())
        return;

    if (jark::isPlayerFile(path)) {
        rebuildPlaylist(path);
        playPlaylistItem(playlistCurrent_);
        return;
    }

    // 图片不归播放器：交给 wWinMain 换成看图窗口（按内容换窗口）
    handoffPath_ = path;
    JARK_LOG("播放器: 图片交给看图窗口 {}", jarkUtils::wstringToUtf8(path));
    requestExit();
}

void VideoPlayerApp::requestExit() {
    PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
}

void VideoPlayerApp::recordPlaybackTime(int64_t now) {
    if (timingAtMs_ != 0) {
        const int64_t elapsed = (std::max)(int64_t{ 0 }, now - timingAtMs_);
        if (timingPlaying_)
            playingTimeMs_ += elapsed;
        else
            pausedTimeMs_ += elapsed;
    }
    timingAtMs_ = now;
    timingPlaying_ = playback_.isPlaying();
}

void VideoPlayerApp::updateCursorVisibility(int64_t now) {
    const auto revealCursor = [this] {
        if (!cursorHidden_)
            return;
        cursorHidden_ = false;
        POINT screen{};
        if (GetCursorPos(&screen) && WindowFromPoint(screen) == m_hWnd)
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    };

    if (!m_hWnd || IsIconic(m_hWnd) || hasVisibleWindows()) {
        cursorPositionValid_ = false;
        revealCursor();
        return;
    }

    POINT screen{};
    POINT client{};
    RECT clientRect{};
    if (!GetCursorPos(&screen) || !GetClientRect(m_hWnd, &clientRect)) {
        cursorPositionValid_ = false;
        revealCursor();
        return;
    }
    client = screen;
    const bool inClient = ScreenToClient(m_hWnd, &client) && PtInRect(&clientRect, client) &&
        WindowFromPoint(screen) == m_hWnd;
    if (!inClient) {
        cursorPositionValid_ = false;
        revealCursor();
        return;
    }

    if (!cursorPositionValid_ || screen.x != lastCursorScreenPosition_.x || screen.y != lastCursorScreenPosition_.y) {
        lastCursorScreenPosition_ = screen;
        cursorPositionValid_ = true;
        cursorLastMovedMs_ = now;
        revealCursor();
        return;
    }

    if (!cursorHidden_ && now - cursorLastMovedMs_ >= kCursorHideDelayMs) {
        cursorHidden_ = true;
        SetCursor(nullptr);
    }
}

void VideoPlayerApp::logPlaybackStatistics() {
    if (timingAtMs_ == 0)
        return;
    recordPlaybackTime(steadyNowMs());
    JARK_LOG("player presentation: file={} video_frames={} playing_ms={} paused_ms={} pts_ms={}",
        jarkUtils::wstringToUtf8(playback_.fileName()), videoFramesPresented_,
        playingTimeMs_, pausedTimeMs_, playback_.framePtsMs());
}

void VideoPlayerApp::updateWindowCaption() {
    const std::wstring& name = playback_.fileName();
    m_wndCaption = name.empty()
        ? std::format(L"{}", appName)
        : std::format(L"{} - {}", name, appName);
    if (m_hWnd)
        SetWindowTextW(m_hWnd, m_wndCaption.c_str());
}

// 现在画的是"纯音频画面"吗（打开了但没有视频轨）：条带是否常驻、要不要叠频谱，都看它
bool VideoPlayerApp::showsAudioScreen() const {
    return playback_.isOpen() && !playback_.hasVideo();
}

void VideoPlayerApp::updatePlaceholder() {
    // 需要"静态画面"的两种情况：打开失败（失败占位）、以及没有视频轨（纯音频）。
    // 播视频时这里什么都不做——画面由帧提供
    PlaceholderKind kind = PlaceholderKind::None;
    if (!playback_.isOpen())
        kind = playback_.error() == jark::VideoPlayback::Error::FileMissing
            ? PlaceholderKind::FileMissing : PlaceholderKind::DecodeFailed;
    else if (showsAudioScreen())
        kind = PlaceholderKind::Audio;

    if (kind == PlaceholderKind::None)
        return;

    const cv::Size size{ (std::max)(1, winWidth - static_cast<int>(playlistWidth())), (std::max)(1, winHeight) };
    const uint64_t stamp = jark::infoScreenStamp(size, uiScale(), 0);
    if (stamp == placeholderStamp_)
        return;

    // 指纹里没有文件名（换片要靠 startFile 把 stamp 清掉），这里只管内容与尺寸
    placeholderStamp_ = stamp;
    // InfoScreen 从路径提取大字文件名，小字保留完整路径；传 basename 会让两行重复。
    // 相对命令行路径在静态底板重建时解析，避免每帧查询文件系统。
    std::error_code error;
    const auto absolutePath = std::filesystem::absolute(playback_.filePath(), error).lexically_normal();
    placeholder_ = jark::renderInfoScreen(kind, error ? playback_.filePath() : absolutePath.native(),
        size, uiScale(), 0, true);
    placeholderDirty_ = true;
}

cv::Size VideoPlayerApp::videoViewportSize() const {
    if (!showPlaylist_)
        return { (std::max)(1, winWidth), (std::max)(1, winHeight) };
    // 展开播放列表时右侧栏与底部控件条均常驻，向下取整排除两者，避免 1 像素压边。
    const int availableWidth = (std::max)(1,
        static_cast<int>(std::floor(static_cast<double>(winWidth) - playlistWidth())));
    const int availableHeight = (std::max)(1,
        static_cast<int>(std::floor(static_cast<double>(winHeight) - barHeight())));
    return { availableWidth, availableHeight };
}

void VideoPlayerApp::updateFitView() {
    viewFrameSize_ = frame_.size();
    viewWinWidth_ = winWidth;
    viewWinHeight_ = winHeight;
    viewViewportSize_ = videoViewportSize();

    if (frame_.empty() || winWidth <= 0 || winHeight <= 0)
        return;

    // 收起列表时视频占满整窗（条带悬浮不挤压画面）；
    // 展开列表时排除右侧播放列表与常驻底部控件条，再等比缩放并居中显示。
    const cv::Size frameSize = frame_.size();
    const cv::Size viewport = viewViewportSize_;
    const double scale = (std::min)(
        static_cast<double>(viewport.width) / frameSize.width,
        static_cast<double>(viewport.height) / frameSize.height);

    view_ = {};
    view_.imageWidth = frameSize.width;
    view_.imageHeight = frameSize.height;
    view_.zoomBase = ZOOM_BASE;
    view_.zoom = (std::max)(int64_t{ 1 }, static_cast<int64_t>(std::llround(scale * ZOOM_BASE)));
    if (showPlaylist_) {
        // 避免四舍五入后超出可用区域 1 像素而被播放列表边界或底部控件遮挡。
        while (view_.zoom > 1) {
            const double factor = static_cast<double>(view_.zoom) / ZOOM_BASE;
            if (static_cast<int>(std::llround(frameSize.width * factor)) <= viewport.width &&
                static_cast<int>(std::llround(frameSize.height * factor)) <= viewport.height)
                break;
            --view_.zoom;
        }
        const auto centeredGeometry = jark::imageGeometry(view_, { winWidth, winHeight }, frameSize);
        const int renderedWidth = static_cast<int>(std::round(centeredGeometry.renderedSize.width));
        const int renderedHeight = static_cast<int>(std::round(centeredGeometry.renderedSize.height));
        const int targetX = (std::max)(0, (viewport.width - renderedWidth) / 2);
        const int targetY = (std::max)(0, (viewport.height - renderedHeight) / 2);
        view_.slideX = targetX - centeredGeometry.origin.x;
        view_.slideY = targetY - centeredGeometry.origin.y;
    }
    view_.border = false; // 播放器不画图像边框
}

// 硬解帧保持在 GPU，软件帧上传后也由同一渲染器采样。窗口变化只改变几何，
// 暂停帧无需重新解码、回读或按窗口尺寸生成副本。
void VideoPlayerApp::drawFitFrame() {
    if (frame_.empty() || mainCanvas.empty())
        return;

    if (frame_.gpu) {
        if (PresentGpuVideoFrame(frame_.gpu, view_))
            return;
        // GPU 转换失败要重新软解，不能在正常路径偷偷回读而掩盖高 CPU。
        if (m_gpuCanvas)
            m_gpuCanvas->clear();
        m_gpuCanvasActive = false;
        playback_.fallbackToSoftware();
        frame_ = {};
        viewFrameSize_ = {};
        placeholderStamp_ = 0;
        placeholderDirty_ = true;
        return;
    }
    // 软件解码器已直接输出 BGRA，GPU 按原始视图缩放，避免 UI 再做 resize/cvtColor。
    if (PresentImage(frame_.image, view_, frameToken_))
        return;
    // 超出设备纹理上限或 GPU 不可用时保留按显示矩形准备 CPU 位图的兜底。
    const auto geometry = jark::imageGeometry(view_, { winWidth, winHeight }, frame_.size());
    const cv::Size size((std::max)(1, static_cast<int>(std::llround(geometry.renderedSize.width))),
        (std::max)(1, static_cast<int>(std::llround(geometry.renderedSize.height))));
    cv::Mat scaled;
    const bool smooth = jark::useSmoothSampling(view_, GlobalVar::settingParameter.enableZoomSmoothing);
    if (size == frame_.image.size())
        scaled = frame_.image;
    else
        cv::resize(frame_.image, scaled, size, 0.0, 0.0,
            smooth ? (view_.zoom < ZOOM_BASE ? cv::INTER_AREA : cv::INTER_LINEAR) : cv::INTER_NEAREST);
    auto copiedView = view_;
    copiedView.imageWidth = size.width;
    copiedView.imageHeight = size.height;
    copiedView.zoom = ZOOM_BASE;
    // 对齐原始几何原点，确保软件帧与 GPU 帧/字幕在展开列表时的边界逐像素一致。
    copiedView.slideX = geometry.origin.x - static_cast<int>(std::round((winWidth - size.width) / 2.0));
    copiedView.slideY = geometry.origin.y - static_cast<int>(std::round((winHeight - size.height) / 2.0));
    if (PresentImage(scaled, copiedView, frameToken_))
        return;
    // CPU 画布只在软件设备/无法建立图像管线时使用；界面仍由 D3D11/WARP 呈现。
    jark::drawImageToCanvas(scaled, mainCanvas, copiedView);
    PresentCanvas(mainCanvas.ptr(), mainCanvas.cols, mainCanvas.rows, (int)mainCanvas.step);
}

void VideoPlayerApp::DrawScene() {
    if (!windowReady_)
        return;

    bool canvasChanged = false;
    bool newVideoFrame = false;
    const int64_t now = steadyNowMs();
    const bool subtitlesLoading = playback_.subtitles().isLoading();
    if (subtitleLoadWasPending_ && !subtitlesLoading)
        markPresentRequested();
    subtitleLoadWasPending_ = subtitlesLoading;
    updateCursorVisibility(now);
    recordPlaybackTime(now);
    if (SettingWindow::instance().pollAsyncChange())
        jark::ui::UiHost::instance().requestUiFrames();
    jark::ui::UiHost::instance().pollPeriodicUiRefresh();
    // 右键菜单或待处理的模态工具窗事件按需驱动出帧；静止的设置窗口不再在暂停时持续空刷。
    if (needsUiFrame())
        markPresentRequested();

    // 每个显示节拍最多尝试一个文件，坏文件串不会在一帧中形成重开循环。
    if (pendingAutoIndex_ >= 0) {
        const int next = pendingAutoIndex_;
        const int attemptsRemaining = pendingAutoAttempts_;
        pendingAutoIndex_ = -1;
        pendingAutoAttempts_ = 0;
        if (next < static_cast<int>(playlist_.size())) {
            // 自动连播跳过坏文件时不污染历史；只有成功起播或所有重试耗尽停留时才记入历史。
            playPlaylistItem(next, false);
            if (playback_.isOpen()) {
                recordPlaylistHistory(playlist_[playlistCurrent_]);
            }
            else {
                playlistNotice_ = std::format("{}: {}", getUIString(kPlaylistSkipped), playlistNames_[playlistCurrent_]);
                playlistNoticeUntilMs_ = now + 2500;
                if (attemptsRemaining > 1) {
                    pendingAutoAttempts_ = attemptsRemaining - 1;
                    pendingAutoIndex_ = automaticNextPlaylistIndex();
                }
                if (pendingAutoIndex_ < 0 && playlistCurrent_ >= 0 &&
                    playlistCurrent_ < static_cast<int>(playlist_.size())) {
                    recordPlaylistHistory(playlist_[playlistCurrent_]);
                }
            }
        }
    }
    if (playlistNoticeUntilMs_ && now >= playlistNoticeUntilMs_) {
        playlistNoticeUntilMs_ = 0;
        markPresentRequested();
    }

    if (playback_.isOpen()) {
        jark::VideoFrame frame;
        if (playback_.takeFrame(frame)) {
            frame_ = std::move(frame);
            ++frameToken_;
            canvasChanged = true; // 新帧
            newVideoFrame = true;
        }

        if (!playback_.atEnd())
            endHandled_ = false;
        else if (!endHandled_) {
            endHandled_ = true;
            const int next = automaticNextPlaylistIndex();
            if (next == playlistCurrent_ && playlistMode_ == PlaylistMode::Loop) {
                playback_.seekTo(playback_.startTimeMs());
                playback_.resume();
            }
            else {
                pendingAutoIndex_ = next;
                pendingAutoAttempts_ = next >= 0 ? static_cast<int>(playlist_.size()) : 0;
            }
            markPresentRequested();
        }

        if (!frame_.empty() && (frame_.size() != viewFrameSize_ ||
            winWidth != viewWinWidth_ || winHeight != viewWinHeight_ ||
            videoViewportSize() != viewViewportSize_)) {
            updateFitView();
            canvasChanged = true;
        }
    }

    // 音量提示到点后要自己擦掉（之后不会再有事件把它冲掉）
    if (volumeOsdUntilMs_ != 0 && now >= volumeOsdUntilMs_) {
        volumeOsdUntilMs_ = 0;
        markPresentRequested();
    }

    if (canvasChanged && !frame_.empty()) {
        drawFitFrame();
    }
    else if (frame_.empty()) {
        // 静态底板只在文件/尺寸/DPI/主题变化时上传；频谱在 ImGui 浮层更新。
        updatePlaceholder();
        if (placeholderDirty_ && !placeholder_.empty()) {
            placeholderDirty_ = false;
            canvasChanged = true;
            mainCanvas.setTo(jarkUtils::to_cv_scalar(GlobalVar::currentTheme.BG_DEEP));
            placeholder_.copyTo(mainCanvas(cv::Rect(0, 0, placeholder_.cols, placeholder_.rows)));
            PresentCanvas(mainCanvas.ptr(), mainCanvas.cols, mainCanvas.rows, (int)mainCanvas.step);
        }
    }

    // 独立于条带显隐与 Present，最小化后仍由 Run 推进任务栏进度。
    updateTaskbarProgress();

    // 视频画面按媒体帧更新；常驻音频频谱和可见进度条有自己的低成本节拍。
    const bool animatedUi = playback_.isPlaying() && (showsAudioScreen() || barVisible());
    if (animatedUi)
        markPresentRequested();
    const bool requested = consumePresentRequest();
    if (canvasChanged || requested) {
        PresentFrame();
        if (newVideoFrame && !frame_.empty() && m_framePresented)
            ++videoFramesPresented_;
    }
}

// 纯音频的静态底板留在 GPU，频谱用 ImGui 矩形叠加，不再为每根条上传整窗像素。
//
// 电平取的是"播放位置处"的那一帧（MediaPlayer 里带时间戳的环形缓冲），不是解码线程
// 最新算出来的那一帧——解码提前约 2 秒，用最新那帧频谱会比听到的声音早出一两秒。
// 条是底部对齐的（均衡器那套视觉），静音时留一条最小高度当地平线，不然整块底板是空的。
void VideoPlayerApp::drawAudioSpectrum() {
    if (!showsAudioScreen() || mainCanvas.empty())
        return;

    constexpr int kBandCount = jark::AudioSpectrumAnalyzer::kDefaultBandCount;
    float bands[kBandCount] = {};
    playback_.readSpectrum(bands); // 取不到（还没数据）就是全 0，画出来是一条地平线

    const cv::Rect area = jark::audioSpectrumRect({ winWidth - static_cast<int>(playlistWidth()), winHeight }, uiScale());
    if (area.width <= 0 || area.height <= 0)
        return;

    const ImU32 color = themeColor(GlobalVar::currentTheme.CHECK);
    ImDrawList* draw = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const int gap = (std::max)(1, static_cast<int>(std::lround(2.0f * uiScale())));
    const int barWidth = (std::max)(1, (area.width - gap * (kBandCount - 1)) / kBandCount);
    const int floorHeight = (std::max)(2, static_cast<int>(std::lround(3.0f * uiScale())));

    for (int band = 0; band < kBandCount; ++band) {
        const double level = std::clamp(static_cast<double>(bands[band]), 0.0, 1.0);
        const int height = (std::max)(floorHeight, static_cast<int>(std::lround(level * area.height)));
        const int x = area.x + band * (barWidth + gap);
        if (x + barWidth > area.x + area.width)
            break; // 窗口特别窄时宁可少画几段，也不要画到外面
        draw->AddRectFilled(
            ImVec2(origin.x + x, origin.y + area.y + area.height - height),
            ImVec2(origin.x + x + barWidth, origin.y + area.y + area.height), color);
    }
}

void VideoPlayerApp::drawAudioCover() {
    if (!showsAudioScreen())
        return;

    const cv::Rect area = jark::audioCoverRect({ winWidth - static_cast<int>(playlistWidth()), winHeight }, uiScale());
    const int diameter = area.width;
    if (diameter <= 1)
        return;
    if (!playback_.coverImage().empty() && (!coverTexture_ || coverTextureSize_ != diameter)) {
        const cv::Mat& source = playback_.coverImage();
        const int side = (std::min)(source.cols, source.rows);
        const cv::Rect crop((source.cols - side) / 2, (source.rows - side) / 2, side, side);
        cv::Mat resized, disc;
        cv::resize(source(crop), resized, { diameter, diameter }, 0, 0,
            diameter < side ? cv::INTER_AREA : cv::INTER_LINEAR);
        cv::cvtColor(resized, disc, cv::COLOR_BGR2BGRA);
        const float radius = diameter * 0.5f;
        // 一次性圆形 alpha 遮罩，保留一像素覆盖率边缘；每帧仅旋转四个顶点。
        // CPU/WARP 也不需要逐帧 resize、warpAffine 或上传整窗像素。
        for (int y = 0; y < diameter; ++y) {
            auto* row = disc.ptr<cv::Vec4b>(y);
            for (int x = 0; x < diameter; ++x) {
                const float distance = std::hypot(x + 0.5f - radius, y + 0.5f - radius);
                row[x][3] = static_cast<uint8_t>(std::lround(255.0f * std::clamp(radius - distance, 0.0f, 1.0f)));
            }
        }
        coverTexture_ = jark::ui::UiHost::instance().textureFromImage(disc, kCoverTextureSlot);
        coverTextureSize_ = diameter;
    }
    auto* draw = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const ImVec2 center(origin.x + area.x + diameter * 0.5f, origin.y + area.y + diameter * 0.5f);
    const float radius = diameter * 0.5f;
    const float angle = static_cast<float>(playingTimeMs_ % kRecordRevolutionMs) *
        (2.0f * 3.14159265358979323846f / kRecordRevolutionMs);
    const float sine = std::sin(angle), cosine = std::cos(angle);
    const auto corner = [&](float x, float y) {
        return ImVec2(center.x + cosine * x - sine * y, center.y + sine * x + cosine * y);
    };
    draw->AddCircleFilled(ImVec2(center.x, center.y + 2.0f * uiScale()), radius + 2.0f * uiScale(),
        IM_COL32(0, 0, 0, 35));
    if (coverTexture_) {
        draw->AddImageQuad(coverTexture_, corner(-radius, -radius), corner(radius, -radius),
            corner(radius, radius), corner(-radius, radius));
    }
    else {
        // 无封面/坏封面也显示同尺寸唱片：几何纹路和旋转音符无需位图或逐帧纹理上传。
        draw->AddCircleFilled(center, radius, IM_COL32(20, 21, 24, 255));
        for (int groove = 0; groove < 6; ++groove)
            draw->AddCircle(center, radius * (0.47f + groove * 0.08f), IM_COL32(62, 64, 69, 200),
                0, uiScale());
        draw->AddCircleFilled(center, radius * 0.34f, themeColor(GlobalVar::currentTheme.CHECK));
        const ImU32 note = IM_COL32(240, 243, 248, 255);
        const float r = radius * 0.12f;
        draw->AddLine(corner(-r, r), corner(-r, -r), note, (std::max)(1.0f, radius * 0.025f));
        draw->AddLine(corner(r, r * 0.6f), corner(r, -r * 1.4f), note, (std::max)(1.0f, radius * 0.025f));
        draw->AddLine(corner(-r, -r), corner(r, -r * 1.4f), note, (std::max)(1.0f, radius * 0.04f));
        draw->AddCircleFilled(corner(-r * 1.35f, r), r * 0.45f, note);
        draw->AddCircleFilled(corner(r * 0.65f, r * 0.6f), r * 0.45f, note);
    }
    draw->AddCircle(center, radius, IM_COL32(95, 97, 102, 95), 0, uiScale());
}

void VideoPlayerApp::drawSubtitle() {
    if (!playback_.isOpen() || !playback_.hasVideo())
        return;
    const auto cue = playback_.subtitles().cueAt(playback_.positionMs());
    if (!cue || cue->text.empty())
        return;

    // 字幕绘在背景列表（控件/列表/信息面板/右键菜单之下，视频画面之上），不遮盖播放器 UI。
    auto* draw = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    const ImVec2 viewport = ImGui::GetMainViewport()->Pos;
    const auto geometry = jark::imageGeometry(view_, { winWidth, winHeight }, frame_.size());
    if (geometry.renderedSize.width <= 0.0 || geometry.renderedSize.height <= 0.0)
        return;

    const float dpiScale = uiScale();
    // Movie subtitles are commonly about 5% of the displayed picture height.
    // Keep a readable floor for small windows and cap the size for unusually large displays.
    float fontSize = std::clamp(static_cast<float>(geometry.renderedSize.height) * 0.052f,
        24.0f * dpiScale, 64.0f * dpiScale);
    // Use nearly the entire image width. A fixed percentage here can wrap a line
    // that visually has room, especially at lower video scales and subtitle sizes.
    const float outline = 1.5f * dpiScale;
    const float maxWidth = (std::max)(1.0f,
        static_cast<float>(geometry.renderedSize.width) - 2.0f * outline);
    ImVec2 unwrappedSize = ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f,
        cue->text.c_str(), nullptr);
    // When a line only misses the available width by a small amount, reduce the
    // font slightly before wrapping. The readable minimum still bounds this fit.
    const float fittedFontSize = unwrappedSize.x > 0.0f
        ? fontSize * maxWidth / unwrappedSize.x : fontSize;
    if (unwrappedSize.x > maxWidth && fittedFontSize >= 24.0f * dpiScale) {
        fontSize = fittedFontSize;
        unwrappedSize = ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f,
            cue->text.c_str(), nullptr);
    }
    const bool wrapText = unwrappedSize.x > maxWidth;
    const ImVec2 textSize = wrapText
        ? ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, maxWidth, cue->text.c_str(), nullptr)
        : unwrappedSize;
    const float wrapWidth = wrapText ? maxWidth : 0.0f;
    const float x = viewport.x + static_cast<float>(geometry.origin.x) +
        (static_cast<float>(geometry.renderedSize.width) - textSize.x) * 0.5f;
    const float margin = static_cast<float>(geometry.renderedSize.height) * 0.04f;
    const float imageBottom = static_cast<float>(geometry.origin.y + geometry.renderedSize.height);
    const float y = viewport.y + imageBottom - textSize.y - margin;

    // Draw a compact black outline around white text for legibility over bright scenes.
    constexpr ImVec2 offsets[] = {
        {-1.0f, -1.0f}, {0.0f, -1.0f}, {1.0f, -1.0f},
        {-1.0f,  0.0f},                    {1.0f,  0.0f},
        {-1.0f,  1.0f}, {0.0f,  1.0f}, {1.0f,  1.0f},
    };
    for (const ImVec2 offset : offsets) {
        draw->AddText(ImGui::GetFont(), fontSize,
            ImVec2(x + offset.x * outline, y + offset.y * outline),
            IM_COL32(0, 0, 0, 255), cue->text.c_str(), nullptr, wrapWidth);
    }
    draw->AddText(ImGui::GetFont(), fontSize, ImVec2(x, y),
        IM_COL32(255, 255, 255, 255), cue->text.c_str(), nullptr, wrapWidth);
}

void VideoPlayerApp::DrawUi() {
    jark::ui::UiHost::instance().setUiVisible(true);
    drawAudioSpectrum();
    drawAudioCover();
    drawSubtitle();

    drawPlaylist(); // 失败文件也保留选片入口
    drawPlayerContextMenu();
    SettingWindow::instance().draw();

    auto* draw = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    auto* foreground = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const auto pos = [&](float x, float y) { return ImVec2(origin.x + x, origin.y + y); };
    const float scale = uiScale();
    const ImU32 background = ImGui::GetColorU32(ImGuiCol_PopupBg, 0.82f);
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
    const auto drawControlHighlight = [&](const cv::Rect2f& rect, bool pressed, bool hovered) {
        if (!pressed && !hovered)
            return;
        const ImVec2 minimum = pos(rect.x, rect.y);
        const ImVec2 maximum = pos(rect.x + rect.width, rect.y + rect.height);
        if (pressed) {
            draw->AddRectFilled(minimum, maximum, ImGui::GetColorU32(ImGuiCol_Text, 0.20f));
            draw->AddRect(pos(rect.x + 0.5f * scale, rect.y + 0.5f * scale),
                pos(rect.x + rect.width - 0.5f * scale, rect.y + rect.height - 0.5f * scale),
                ImGui::GetColorU32(ImGuiCol_Text, 0.55f), 0.0f, 0, scale);
        }
        else {
            draw->AddRectFilled(minimum, maximum, ImGui::GetColorU32(ImGuiCol_Text, 0.10f));
        }
    };
    // 进度条占据播放控制与列表开关之间；已播与未播使用两个色调。
    // 强调色在两套主题里都是"与背景对比的那一档"（深色主题偏深、浅色主题偏浅），
    // 往白色拉只会更浅，所以"左深右浅"两种主题下都成立。
    // **两层都和条带一样半透明**（同一个 α，深浅关系不变）：画面透出来一点，
    // 与条带底（PopupBg × 0.82）是同一套叠色语义，别改成不透明
    constexpr float kTrackAlpha = 0.45f;
    const ImVec4 accent = ImGui::ColorConvertU32ToFloat4(ImGui::GetColorU32(ImGuiCol_CheckMark));
    const ImU32 trackPlayed = ImGui::GetColorU32(ImGuiCol_CheckMark, kTrackAlpha);
    const ImU32 trackUnplayed = ImGui::GetColorU32(ImVec4(
        accent.x + (1.0f - accent.x) * 0.55f,
        accent.y + (1.0f - accent.y) * 0.55f,
        accent.z + (1.0f - accent.z) * 0.55f, kTrackAlpha));

    // —— 媒体信息面板（中键 / I / Tab）：先画，条带再压在上面 ——
    // 条带在播放器里是唯一的操作入口，不能被面板盖住
    drawInfoPanel();

    // —— 音量提示：手绘小喇叭 + 百分数字（不新增多语言文案）——
    if (volumeOsdUntilMs_ != 0) {
        const float w = 132.0f * scale;
        const float h = 44.0f * scale;
        const float x = (static_cast<float>(winWidth) - w) / 2.0f;
        const float y = static_cast<float>(winHeight) * 0.10f;
        draw->AddRectFilled(pos(x, y), pos(x + w, y + h), background, 6.0f * scale);

        const float cy = y + h / 2.0f;
        const float speakerLeft = x + 18.0f * scale;
        const float speakerTip = speakerLeft + 16.0f * scale;
        // Side-view speaker silhouette: flat-backed cabinet, narrow neck and flared cone.
        const ImVec2 speaker[] = {
            pos(speakerLeft, cy - 4.0f * scale),
            pos(speakerLeft + 6.0f * scale, cy - 4.0f * scale),
            pos(speakerTip, cy - 11.0f * scale),
            pos(speakerTip, cy + 11.0f * scale),
            pos(speakerLeft + 6.0f * scale, cy + 4.0f * scale),
            pos(speakerLeft, cy + 4.0f * scale),
        };
        draw->AddConvexPolyFilled(speaker, static_cast<int>(std::size(speaker)), text);

        if (playback_.volumePercent() > 0) {
            // Two open-right arcs read as sound waves radiating from the cone.
            for (const float radius : { 5.0f, 9.0f }) {
                draw->PathArcTo(pos(speakerLeft + 14.0f * scale, cy), radius * scale,
                    -0.82f, 0.82f, 16);
                draw->PathStroke(text, 0, 1.8f * scale);
            }
        }
        else {
            // Muted: cross the sound-wave area while leaving the speaker body intact.
            const float muteLeft = speakerTip + 5.0f * scale;
            const float muteRight = speakerTip + 13.0f * scale;
            const float muteHalfHeight = 5.0f * scale;
            draw->AddLine(pos(muteLeft, cy - muteHalfHeight), pos(muteRight, cy + muteHalfHeight), text, 2.0f * scale);
            draw->AddLine(pos(muteLeft, cy + muteHalfHeight), pos(muteRight, cy - muteHalfHeight), text, 2.0f * scale);
        }

        const std::string percent = std::format("{}%", playback_.volumePercent());
        const ImVec2 size = ImGui::CalcTextSize(percent.c_str());
        draw->AddText(pos(x + w - 14.0f * scale - size.x, cy - size.y / 2.0f), text, percent.c_str());
    }

    // 音乐条带常驻；视频才按悬停瞬时显隐，拖动期间保持可见。
    if (!barVisible())
        return;

    const float barTop = static_cast<float>(winHeight) - barHeight();
    draw->AddRectFilled(pos(0.0f, barTop),
        pos(static_cast<float>(winWidth), static_cast<float>(winHeight)), background);

    // —— 播放/暂停按钮：正方形，图标手绘（不依赖字体里有没有 ▶ / ⏸）——
    const cv::Rect2f button = playButtonRect();
    drawControlHighlight(button, playButtonPressed_, playButtonHovered_);
    const ImU32 playText = ImGui::GetColorU32(playback_.isOpen() ? ImGuiCol_Text : ImGuiCol_TextDisabled);
    const ImVec2 center = pos(button.x + button.width / 2.0f, button.y + button.height / 2.0f);
    const float iconHalf = button.height * 0.17f;
    if (playback_.isPlaying()) {
        const float barW = iconHalf * 0.55f;
        const float gap = iconHalf * 0.42f;
        draw->AddRectFilled(ImVec2(center.x - gap - barW, center.y - iconHalf),
            ImVec2(center.x - gap, center.y + iconHalf), playText);
        draw->AddRectFilled(ImVec2(center.x + gap, center.y - iconHalf),
            ImVec2(center.x + gap + barW, center.y + iconHalf), playText);
    }
    else {
        draw->AddTriangleFilled(
            ImVec2(center.x - iconHalf * 0.62f, center.y - iconHalf),
            ImVec2(center.x - iconHalf * 0.62f, center.y + iconHalf),
            ImVec2(center.x + iconHalf * 1.02f, center.y), playText);
    }

    for (const int index : { 0, 2, 3, 4 }) {
        const auto rect = controlButtonRect(index);
        const bool enabled = controlButtonEnabled(index);
        const ImU32 color = ImGui::GetColorU32(enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled);
        if (enabled)
            drawControlHighlight(rect, pressedControl_ == index, hoveredControl_ == index);
        const float cx = rect.x + rect.width / 2.0f;
        const float cy = rect.y + rect.height / 2.0f;
        const float half = rect.height * 0.17f;
        if (index == 3) {
            if (playlistMode_ == PlaylistMode::Sequential || playlistMode_ == PlaylistMode::Reverse) {
                const float direction = playlistMode_ == PlaylistMode::Sequential ? 1.0f : -1.0f;
                for (int row = -1; row <= 1; ++row) {
                    const float y = cy + row * half * 0.8f;
                    draw->AddCircleFilled(pos(cx - half, y), 1.4f * scale, color);
                    draw->AddLine(pos(cx - half * 0.55f, y), pos(cx + half * 0.25f, y), color, 1.7f * scale);
                }
                const float tipX = cx + direction * half * 1.05f;
                draw->AddTriangleFilled(pos(tipX, cy), pos(tipX - direction * half * 0.55f, cy - half * 0.45f),
                    pos(tipX - direction * half * 0.55f, cy + half * 0.45f), color);
            }
            else if (playlistMode_ == PlaylistMode::Loop) {
                const float radius = half * 0.9f;
                draw->PathArcTo(pos(cx, cy), radius, -2.45f, 0.55f, 16);
                draw->PathStroke(color, 0, 2.0f * scale);
                draw->AddTriangleFilled(pos(cx + radius * 0.86f, cy + radius * 0.53f),
                    pos(cx + radius * 0.36f, cy + radius * 0.42f),
                    pos(cx + radius * 0.77f, cy + radius * 0.02f), color);
                draw->PathArcTo(pos(cx, cy), radius, 0.69f, 3.69f, 16);
                draw->PathStroke(color, 0, 2.0f * scale);
                draw->AddTriangleFilled(pos(cx - radius * 0.86f, cy - radius * 0.51f),
                    pos(cx - radius * 0.36f, cy - radius * 0.42f),
                    pos(cx - radius * 0.77f, cy - radius * 0.02f), color);
            }
            else {
                const float endAX = cx + half;
                const float endAY = cy + half * 0.8f;
                const float endBY = cy - half * 0.8f;
                const ImVec2 startA = pos(cx - half, cy - half * 0.8f);
                const ImVec2 endA = pos(endAX, endAY);
                const ImVec2 startB = pos(cx - half, cy + half * 0.8f);
                const ImVec2 endB = pos(endAX, endBY);
                draw->AddLine(startA, endA, color, 1.8f * scale);
                draw->AddLine(startB, endB, color, 1.8f * scale);
                draw->AddTriangleFilled(endA, pos(endAX - half * 0.55f, endAY - half * 0.1f),
                    pos(endAX - half * 0.1f, endAY - half * 0.55f), color);
                draw->AddTriangleFilled(endB, pos(endAX - half * 0.55f, endBY + half * 0.1f),
                    pos(endAX - half * 0.1f, endBY + half * 0.55f), color);
            }
        }
        else if (index == 4) {
            for (int row = -1; row <= 1; ++row) {
                draw->AddCircleFilled(pos(cx - half, cy + row * half), 1.5f * scale, color);
                draw->AddLine(pos(cx - half * 0.4f, cy + row * half), pos(cx + half, cy + row * half), color, 2.0f * scale);
            }
        }
        else {
            const float direction = index == 0 ? -1.0f : 1.0f;
            draw->AddTriangleFilled(pos(cx + direction * half * 0.7f, cy),
                pos(cx - direction * half * 0.7f, cy - half), pos(cx - direction * half * 0.7f, cy + half), color);
            draw->AddLine(pos(cx + direction * half, cy - half), pos(cx + direction * half, cy + half), color, 2.0f * scale);
        }
    }

    // —— 中间进度条：占满条带高度，没有内边距与圆角 ——
    const cv::Rect2f track = trackRect();
    const int64_t duration = playback_.durationMs();
    const bool seekable = duration > 0; // 时长未知：只有未播色，不可拖不可点

    const int64_t shown = seekable
        ? (playback_.isScrubbing() ? playback_.scrubTargetMs() : playback_.positionMs())
        : playback_.positionMs();
    float filled = 0.0f;
    if (seekable)
        filled = track.width * static_cast<float>(std::clamp(
            static_cast<double>(shown) / static_cast<double>(duration), 0.0, 1.0));

    // 两段**各铺一层**：已播只铺左边那段、未播只铺右边那段。
    // 别写成"整条先铺浅色、再往上盖深色"——两层半透明叠在已播段里会互相透色，
    // α 一低两块就糊在一起（实测已播/未播亮度只差 15，看着像一种颜色）
    if (filled < track.width)
        draw->AddRectFilled(pos(track.x + filled, track.y),
            pos(track.x + track.width, track.y + track.height), trackUnplayed);
    if (filled > 0.0f)
        draw->AddRectFilled(pos(track.x, track.y),
            pos(track.x + filled, track.y + track.height), trackPlayed);

    // 时间文字水平、竖直居中压在条上（整块都是进度条，只能叠上去），底下垫一层深色
    // 才在"已播深 / 未播浅"两种底色上都看得清
    const std::string timeText = seekable
        ? std::format("{} / {}", formatTime(shown), formatTime(duration))
        : std::format("{} / --:--", formatTime(shown));
    const ImVec2 textSize = ImGui::CalcTextSize(timeText.c_str());
    const ImVec2 textPos = pos(track.x + (track.width - textSize.x) / 2.0f,
        static_cast<float>(winHeight) - barHeight() / 2.0f - textSize.y / 2.0f);
    const float padX = 6.0f * scale;
    const float padY = 2.0f * scale;
    draw->AddRectFilled(ImVec2(textPos.x - padX, textPos.y - padY),
        ImVec2(textPos.x + textSize.x + padX, textPos.y + textSize.y + padY),
        IM_COL32(0, 0, 0, 140), 3.0f * scale);
    draw->AddText(textPos, IM_COL32(255, 255, 255, 235), timeText.c_str());

    // Draw the mode hint after all player overlays. ImGui's regular tooltip window
    // can be composited below the foreground draw list when the window is maximized.
    if (hoveredControl_ == 3 && !playerContextMenuOpen_) {
        const char* label = playlistModeLabel();
        const ImVec2 labelSize = ImGui::CalcTextSize(label);
        const float padding = 7.0f * scale;
        const float hintWidth = labelSize.x + padding * 2.0f;
        const float hintHeight = labelSize.y + padding * 2.0f;
        const cv::Rect2f modeButton = controlButtonRect(3);
        const float edgePadding = 4.0f * scale;
        const float hintX = std::clamp(modeButton.x + (modeButton.width - hintWidth) * 0.5f,
            edgePadding, (std::max)(edgePadding, static_cast<float>(winWidth) - hintWidth - edgePadding));
        const float hintY = (std::max)(edgePadding, modeButton.y - hintHeight - 4.0f * scale);
        foreground->AddRectFilled(pos(hintX, hintY), pos(hintX + hintWidth, hintY + hintHeight),
            ImGui::GetColorU32(ImGuiCol_PopupBg, 0.96f), 4.0f * scale);
        foreground->AddRect(pos(hintX, hintY), pos(hintX + hintWidth, hintY + hintHeight),
            ImGui::GetColorU32(ImGuiCol_Border, 0.9f), 4.0f * scale, 0, scale);
        foreground->AddText(pos(hintX + padding, hintY + padding), text, label);
    }
}

// —— 媒体信息面板 ——
//
// 样式照看图那边那个 EXIF 面板：左侧四分之一宽的圆角面板、文本按宽度折行、滚轮滚动、
// 折行与滚动条那套算法直接复用 `jark::ui::drawWrappedText`。内容由 VideoPlayback::
// infoText()（文件属性 + 容器/流信息）给出，这里只负责排版。
//
// 底部给条带留出高度：条带是播放器唯一的操作入口，压住文字就没法一边看信息一边拖进度
void VideoPlayerApp::toggleInfoPanel() {
    showInfo_ = !showInfo_;
    markPresentRequested();
}

bool VideoPlayerApp::infoPanelVisible() const {
    return showInfo_ && playback_.isOpen() && !playback_.infoText().empty();
}

bool VideoPlayerApp::infoPanelHit(int x, int y) const {
    return infoPanelVisible() && !infoPanelRect_.empty() &&
        static_cast<float>(x) >= infoPanelRect_.x &&
        static_cast<float>(x) < infoPanelRect_.x + infoPanelRect_.width &&
        static_cast<float>(y) >= infoPanelRect_.y &&
        static_cast<float>(y) < infoPanelRect_.y + infoPanelRect_.height;
}

bool VideoPlayerApp::infoPanelCloseHit(int x, int y) const {
    return infoPanelVisible() && !infoPanelCloseRect_.empty() &&
        static_cast<float>(x) >= infoPanelCloseRect_.x &&
        static_cast<float>(x) < infoPanelCloseRect_.x + infoPanelCloseRect_.width &&
        static_cast<float>(y) >= infoPanelCloseRect_.y &&
        static_cast<float>(y) < infoPanelCloseRect_.y + infoPanelCloseRect_.height;
}

void VideoPlayerApp::drawInfoPanel() {
    if (!infoPanelVisible()) {
        infoPanelRect_ = {}; // 不画时也要清掉矩形，否则滚轮还会落到"看不见的面板"上
        infoPanelCloseRect_ = {};
        infoPanelCloseHovered_ = false;
        return;
    }

    ImDrawList* drawList = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const auto pos = [&](float x, float y) { return ImVec2(origin.x + x, origin.y + y); };
    const float scale = uiScale();
    const float padding = static_cast<float>(dp(12));
    const float panelWidth = (winWidth - playlistWidth() - padding * 2.0f) / 4.0f;
    const float panelHeight = winHeight - padding * 2.0f - barHeight();
    infoPanelRect_ = { padding, padding, panelWidth, panelHeight };
    const float closeSize = 18.0f * scale;
    infoPanelCloseRect_ = { padding + panelWidth - closeSize - 4.0f * scale,
        padding + 4.0f * scale, closeSize, closeSize };

    drawList->AddRectFilled(pos(padding, padding), pos(padding + panelWidth, padding + panelHeight),
        themeColor(GlobalVar::currentTheme.BG_DEEP, 0.82f), 8.0f * scale);

    // Match the EXIF panel close control: muted gray at rest, red backing on hover.
    if (infoPanelCloseHovered_)
        drawList->AddRectFilled(pos(infoPanelCloseRect_.x, infoPanelCloseRect_.y),
            pos(infoPanelCloseRect_.x + infoPanelCloseRect_.width,
                infoPanelCloseRect_.y + infoPanelCloseRect_.height),
            IM_COL32(200, 55, 55, 230), 5.0f * scale);
    const float closeInset = 5.0f * scale;
    const ImU32 closeColor = infoPanelCloseHovered_
        ? ImGui::GetColorU32(ImGuiCol_Text)
        : ImGui::GetColorU32(ImGuiCol_TextDisabled);
    drawList->AddLine(pos(infoPanelCloseRect_.x + closeInset, infoPanelCloseRect_.y + closeInset),
        pos(infoPanelCloseRect_.x + infoPanelCloseRect_.width - closeInset,
            infoPanelCloseRect_.y + infoPanelCloseRect_.height - closeInset), closeColor, 1.5f * scale);
    drawList->AddLine(pos(infoPanelCloseRect_.x + infoPanelCloseRect_.width - closeInset,
            infoPanelCloseRect_.y + closeInset),
        pos(infoPanelCloseRect_.x + closeInset,
            infoPanelCloseRect_.y + infoPanelCloseRect_.height - closeInset), closeColor, 1.5f * scale);

    const float contentLeft = padding + dp(10);
    const float contentRight = padding + panelWidth - dp(10);
    const float contentTop = padding + dp(8);
    const float textBottom = padding + panelHeight - dp(8);
    const float textViewHeight = textBottom - contentTop;
    const auto& text = playback_.infoText();

    // 先量总高（draw=false）再按滚动偏移画，屏外的行直接跳过
    const float totalHeight = jark::ui::drawWrappedText(nullptr, origin, contentLeft, 0.0f, contentRight,
        0.0f, 0.0f, text, 0, false);
    infoPanelMaxScroll_ = (std::max)(0.0f, totalHeight - textViewHeight);
    infoPanelScroll_ = (std::clamp)(infoPanelScroll_, 0.0f, infoPanelMaxScroll_);

    drawList->PushClipRect(pos(contentLeft, contentTop), pos(contentRight, textBottom), true);
    jark::ui::drawWrappedText(drawList, origin, contentLeft, contentTop - infoPanelScroll_, contentRight,
        contentTop, textBottom, text, themeColor(GlobalVar::currentTheme.FG), true);
    drawList->PopClipRect();

    // 滚动条：贴在面板右缘（与 EXIF 面板同一套画法）
    if (infoPanelMaxScroll_ > 0.5f) {
        const float thumbHeight = (std::max)(static_cast<float>(dp(24)),
            textViewHeight * textViewHeight / totalHeight);
        const float thumbTop = contentTop + (textViewHeight - thumbHeight) * (infoPanelScroll_ / infoPanelMaxScroll_);
        drawList->AddRectFilled(pos(contentRight + dp(2), contentTop), pos(contentRight + dp(4), textBottom),
            themeColor(GlobalVar::currentTheme.FG, 0.15f));
        drawList->AddRectFilled(pos(contentRight + dp(2), thumbTop), pos(contentRight + dp(4), thumbTop + thumbHeight),
            themeColor(GlobalVar::currentTheme.FG, 0.45f));
    }
}

// —— 条带几何 ——

// 列表只有路径和一次转换的文件名，不打开邻项的解码器或文件映射。
void VideoPlayerApp::rebuildPlaylist(const std::wstring& path, bool refreshing) {
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error).lexically_normal();
    const std::wstring current = error ? path : absolute.native();
    const int oldIndex = playlistCurrent_;
    std::vector<std::wstring> files;
    const bool audio = jark::isAudioFile(current);
    const auto directory = std::filesystem::path(current).parent_path();
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
        const auto candidate = it->path().native();
        if (!(audio ? jark::isAudioFile(candidate) : jark::isVideoFile(candidate)))
            continue;
        const DWORD attributes = GetFileAttributesW(candidate.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
            continue;
        if (audio ? jark::isAudioFile(candidate) : jark::isVideoFile(candidate))
            files.push_back(candidate);
    }
    if (error)
        JARK_LOG("播放器: 列表枚举失败 {}: {}", jarkUtils::wstringToUtf8(directory.native()), error.message());
    int unused = -1;
    jarkUtils::sortImageFileList(files, 0, unused);
    const auto match = std::find_if(files.begin(), files.end(), [&](const auto& file) {
        return CompareStringOrdinal(file.c_str(), -1, current.c_str(), -1, TRUE) == CSTR_EQUAL;
    });
    playlistTemporary_ = -1;
    if (match == files.end()) {
        // 已打开的文件即使被删除/隐藏也不能让当前项丢失；离开它时移除临时项。
        playlistCurrent_ = refreshing ? std::clamp(oldIndex, 0, static_cast<int>(files.size())) : 0;
        files.insert(files.begin() + playlistCurrent_, current);
        playlistTemporary_ = playlistCurrent_;
    }
    else {
        playlistCurrent_ = static_cast<int>(match - files.begin());
    }
    playlist_ = std::move(files);
    playlistNames_.clear();
    playlistLabels_.clear();
    playlistFailed_.assign(playlist_.size(), false);
    for (const auto& file : playlist_)
        playlistNames_.push_back(jarkUtils::wstringToUtf8(std::filesystem::path(file).filename().native()));
    playlistSelected_ = playlistCurrent_;
    playlistScroll_ = 0.0f;
    lastPlaylistClick_ = -1;
    pendingAutoIndex_ = -1;
    pendingAutoAttempts_ = 0;
    if (refreshing) {
        playlistFailed_[playlistCurrent_] = !playback_.isOpen();
        prunePlaylistHistory();
        if (playlistCurrent_ >= 0 && playlistCurrent_ < static_cast<int>(playlist_.size())) {
            const auto& currentPath = playlist_[playlistCurrent_];
            const bool matchesPos = playlistHistoryPos_ >= 0 &&
                playlistHistoryPos_ < static_cast<int>(playlistHistory_.size()) &&
                CompareStringOrdinal(playlistHistory_[playlistHistoryPos_].c_str(), -1,
                    currentPath.c_str(), -1, TRUE) == CSTR_EQUAL;
            if (!matchesPos)
                recordPlaylistHistory(currentPath);
        }
    }
    else {
        playlistHistory_.clear();
        playlistHistoryPos_ = -1;
    }
    if (refreshing && playback_.atEnd())
        endHandled_ = false; // 刷新不能吞掉已经调度、尚未执行的 EOF 换片。
    ensurePlaylistItemVisible(playlistCurrent_);
    markPresentRequested();
}

int VideoPlayerApp::findPlaylistIndex(const std::wstring& path) const {
    for (int i = 0; i < static_cast<int>(playlist_.size()); ++i) {
        if (CompareStringOrdinal(playlist_[i].c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL)
            return i;
    }
    return -1;
}

void VideoPlayerApp::recordPlaylistHistory(const std::wstring& path) {
    if (path.empty())
        return;
    if (playlistHistoryPos_ >= 0 && playlistHistoryPos_ < static_cast<int>(playlistHistory_.size())) {
        if (CompareStringOrdinal(playlistHistory_[playlistHistoryPos_].c_str(), -1,
            path.c_str(), -1, TRUE) == CSTR_EQUAL)
            return;
        playlistHistory_.resize(static_cast<size_t>(playlistHistoryPos_) + 1);
    }
    else {
        playlistHistory_.clear();
    }
    playlistHistory_.push_back(path);
    playlistHistoryPos_ = static_cast<int>(playlistHistory_.size()) - 1;
    if (playlistHistory_.size() > kMaxPlaylistHistory) {
        const size_t overflow = playlistHistory_.size() - kMaxPlaylistHistory;
        playlistHistory_.erase(playlistHistory_.begin(),
            playlistHistory_.begin() + static_cast<ptrdiff_t>(overflow));
        playlistHistoryPos_ = (std::max)(0, playlistHistoryPos_ - static_cast<int>(overflow));
    }
}

void VideoPlayerApp::prunePlaylistHistory() {
    std::vector<std::wstring> cleaned;
    cleaned.reserve(playlistHistory_.size());
    int newPos = -1;
    for (int i = 0; i < static_cast<int>(playlistHistory_.size()); ++i) {
        const auto& entry = playlistHistory_[i];
        if (findPlaylistIndex(entry) >= 0) {
            const bool sameAsLast = !cleaned.empty() &&
                CompareStringOrdinal(cleaned.back().c_str(), -1, entry.c_str(), -1, TRUE) == CSTR_EQUAL;
            if (!sameAsLast)
                cleaned.push_back(entry);
        }
        if (i <= playlistHistoryPos_ && !cleaned.empty())
            newPos = static_cast<int>(cleaned.size()) - 1;
    }
    playlistHistory_ = std::move(cleaned);
    playlistHistoryPos_ = newPos;
}

std::pair<int, int> VideoPlayerApp::playlistHistoryStep(int delta) const {
    if (delta == 0 || playlistHistoryPos_ < 0 ||
        playlistHistoryPos_ >= static_cast<int>(playlistHistory_.size()))
        return { -1, -1 };
    const int step = delta < 0 ? -1 : 1;
    for (int pos = playlistHistoryPos_ + step;
        pos >= 0 && pos < static_cast<int>(playlistHistory_.size());
        pos += step) {
        const int index = findPlaylistIndex(playlistHistory_[pos]);
        if (index >= 0 && index != playlistCurrent_)
            return { pos, index };
    }
    return { -1, -1 };
}

void VideoPlayerApp::playPlaylistItem(int index, bool recordHistory) {
    if (index < 0 || index >= static_cast<int>(playlist_.size()))
        return;
    bool removedTemporary = false;
    if (playlistTemporary_ >= 0 && playlistTemporary_ != index) {
        const int removed = playlistTemporary_;
        playlist_.erase(playlist_.begin() + removed);
        playlistNames_.erase(playlistNames_.begin() + removed);
        playlistFailed_.erase(playlistFailed_.begin() + removed);
        if (index > removed)
            --index;
        playlistTemporary_ = -1;
        removedTemporary = true;
    }
    playlistCurrent_ = index;
    playlistSelected_ = index;
    startFile(playlist_[index]);
    playlistFailed_[index] = !playback_.isOpen();
    if (recordHistory)
        recordPlaylistHistory(playlist_[index]);
    if (removedTemporary)
        prunePlaylistHistory();
    if (!playlistHovered_)
        ensurePlaylistItemVisible(index);
}

int VideoPlayerApp::randomOtherPlaylistIndex() {
    const int count = static_cast<int>(playlist_.size());
    if (count <= 1 || playlistCurrent_ < 0 || playlistCurrent_ >= count)
        return -1;
    std::uniform_int_distribution<int> chooseOther(0, count - 2);
    int index = chooseOther(playlistRandom_);
    if (index >= playlistCurrent_)
        ++index;
    return index;
}

void VideoPlayerApp::switchPlaylistItem(int direction) {
    if (playlistMode_ == PlaylistMode::Random) {
        if (direction < 0) {
            const auto [historyPos, index] = playlistHistoryStep(-1);
            if (index >= 0) {
                playlistHistoryPos_ = historyPos;
                playPlaylistItem(index, false);
            }
            return;
        }
        if (direction > 0) {
            const auto [historyPos, index] = playlistHistoryStep(1);
            if (index >= 0) {
                playlistHistoryPos_ = historyPos;
                playPlaylistItem(index, false);
            }
            else {
                playPlaylistItem(randomOtherPlaylistIndex(), true);
            }
            return;
        }
        return;
    }
    playPlaylistItem(playlistCurrent_ + direction, true);
}

int VideoPlayerApp::automaticNextPlaylistIndex() {
    const int count = static_cast<int>(playlist_.size());
    if (count <= 0 || playlistCurrent_ < 0 || playlistCurrent_ >= count)
        return -1;

    switch (playlistMode_) {
    case PlaylistMode::Sequential:
        return playlistCurrent_ + 1 < count ? playlistCurrent_ + 1 : -1;
    case PlaylistMode::Reverse:
        return playlistCurrent_ > 0 ? playlistCurrent_ - 1 : -1;
    case PlaylistMode::Loop:
        return (playlistCurrent_ + 1) % count;
    case PlaylistMode::Random:
        return count <= 1 ? playlistCurrent_ : randomOtherPlaylistIndex();
    }
    return -1;
}

void VideoPlayerApp::cyclePlaylistMode() {
    switch (playlistMode_) {
    case PlaylistMode::Sequential: playlistMode_ = PlaylistMode::Reverse; break;
    case PlaylistMode::Reverse: playlistMode_ = PlaylistMode::Loop; break;
    case PlaylistMode::Loop: playlistMode_ = PlaylistMode::Random; break;
    case PlaylistMode::Random: playlistMode_ = PlaylistMode::Sequential; break;
    }
    markPresentRequested();
}

const char* VideoPlayerApp::playlistModeLabel() const {
    switch (playlistMode_) {
    case PlaylistMode::Sequential: return getUIString(UIStringId::PlaylistModeSequential);
    case PlaylistMode::Reverse: return getUIString(UIStringId::PlaylistModeReverse);
    case PlaylistMode::Loop: return getUIString(UIStringId::PlaylistModeLoop);
    case PlaylistMode::Random: return getUIString(UIStringId::PlaylistModeRandom);
    }
    return getUIString(UIStringId::PlaylistModeSequential);
}

float VideoPlayerApp::playlistWidth() const {
    return showPlaylist_ ? (std::min)(280.0f * uiScale(), winWidth * 0.4f) : 0.0f;
}

cv::Rect2f VideoPlayerApp::playlistRect() const {
    return { winWidth - playlistWidth(), 0.0f, playlistWidth(),
        (std::max)(0.0f, winHeight - barHeight()) };
}

bool VideoPlayerApp::playlistHit(int x, int y) const {
    const auto rect = playlistRect();
    return showPlaylist_ && x >= rect.x && x < rect.x + rect.width && y >= 0 && y < rect.height;
}

int VideoPlayerApp::playlistItemAt(int x, int y) const {
    const float header = static_cast<float>(dp(40));
    if (!playlistHit(x, y) || y < header)
        return -1;
    const int index = static_cast<int>((y - header + playlistScroll_) / static_cast<float>(dp(32)));
    return index < static_cast<int>(playlist_.size()) ? index : -1;
}

float VideoPlayerApp::playlistScrollMaximum() const {
    if (!showPlaylist_)
        return 0.0f;
    const float viewport = (std::max)(1.0f, playlistRect().height - static_cast<float>(dp(40)));
    const float content = static_cast<float>(playlist_.size()) * static_cast<float>(dp(32));
    return (std::max)(0.0f, content - viewport);
}

cv::Rect2f VideoPlayerApp::playlistScrollTrackRect() const {
    if (playlistScrollMaximum() <= 0.0f)
        return {};
    const float top = static_cast<float>(dp(40));
    const float height = playlistRect().height - top;
    if (height <= 0.0f)
        return {};
    return { static_cast<float>(winWidth - dp(14)), top, static_cast<float>(dp(14)), height };
}

cv::Rect2f VideoPlayerApp::playlistScrollThumbRect() const {
    const cv::Rect2f track = playlistScrollTrackRect();
    if (track.empty())
        return {};
    const float content = static_cast<float>(playlist_.size()) * static_cast<float>(dp(32));
    const float thumbHeight = (std::min)(track.height,
        (std::max)(static_cast<float>(dp(32)), track.height * track.height / content));
    const float range = track.height - thumbHeight;
    const float fraction = playlistScrollMaximum() > 0.0f
        ? std::clamp(playlistScroll_ / playlistScrollMaximum(), 0.0f, 1.0f) : 0.0f;
    const float inset = static_cast<float>(dp(2));
    return { track.x + inset, track.y + range * fraction,
        (std::max)(1.0f, track.width - inset * 2.0f), thumbHeight };
}

void VideoPlayerApp::updatePlaylistScrollFromPointer(int y) {
    const cv::Rect2f track = playlistScrollTrackRect();
    const cv::Rect2f thumb = playlistScrollThumbRect();
    const float travel = track.height - thumb.height;
    if (track.empty() || thumb.empty() || travel <= 0.0f)
        return;
    const float fraction = std::clamp(
        (static_cast<float>(y) - playlistScrollbarDragOffset_ - track.y) / travel, 0.0f, 1.0f);
    const float next = playlistScrollMaximum() * fraction;
    if (std::abs(next - playlistScroll_) > 0.5f) {
        playlistScroll_ = next;
        lastPlaylistClick_ = -1;
        markPresentRequested();
    }
}

void VideoPlayerApp::ensurePlaylistItemVisible(int index) {
    const float height = (std::max)(1.0f, playlistRect().height - static_cast<float>(dp(40)));
    const float row = static_cast<float>(dp(32));
    const float top = index * row;
    if (top < playlistScroll_)
        playlistScroll_ = top;
    else if (top + row > playlistScroll_ + height)
        playlistScroll_ = top + row - height;
    playlistScroll_ = std::clamp(playlistScroll_, 0.0f, playlistScrollMaximum());
}

void VideoPlayerApp::togglePlaylist() {
    OnPointerCancel();
    showPlaylist_ = !showPlaylist_;
    playlistFocused_ = false;
    playlistHovered_ = false;
    lastPlaylistClick_ = -1;
    if (showPlaylist_)
        ensurePlaylistItemVisible(playlistCurrent_);
    updateFitView();
    placeholderStamp_ = 0;
    placeholderDirty_ = true;
    if (!frame_.empty())
        drawFitFrame();
    markPresentRequested();
}

void VideoPlayerApp::drawPlaylist() {
    auto* draw = ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const auto pos = [&](double x, double y) { return ImVec2(origin.x + static_cast<float>(x), origin.y + static_cast<float>(y)); };
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
    if (playlistNoticeUntilMs_) {
        const float right = (std::max)(1.0f, winWidth - playlistWidth() - static_cast<float>(dp(12)));
        draw->AddRectFilled(pos(static_cast<float>(dp(8)), static_cast<float>(dp(8))), pos(right, static_cast<float>(dp(44))), ImGui::GetColorU32(ImGuiCol_PopupBg));
        draw->PushClipRect(pos(static_cast<float>(dp(8)), static_cast<float>(dp(8))), pos(right, static_cast<float>(dp(44))), true);
        draw->AddText(pos(static_cast<float>(dp(16)), static_cast<float>(dp(16))), text, playlistNotice_.c_str());
        draw->PopClipRect();
    }
    if (!showPlaylist_)
        return;
    const auto rect = playlistRect();
    const float row = static_cast<float>(dp(32));
    const float top = static_cast<float>(dp(40));
    const float height = (std::max)(1.0f, rect.height - top);
    const float maximum = playlistScrollMaximum();
    playlistScroll_ = std::clamp(playlistScroll_, 0.0f, maximum);
    draw->AddRectFilled(pos(rect.x, 0), pos(winWidth, rect.height), ImGui::GetColorU32(ImGuiCol_WindowBg));
    draw->AddLine(pos(rect.x, 0), pos(rect.x, rect.height), ImGui::GetColorU32(ImGuiCol_Border));
    const std::string heading = std::format("{}  {} / {}", getUIString(kPlaylistTitle), playlistCurrent_ + 1, playlist_.size());
    draw->PushClipRect(pos(rect.x + static_cast<float>(dp(8)), 0), pos(winWidth - static_cast<float>(dp(8)), top), true);
    draw->AddText(pos(rect.x + static_cast<float>(dp(12)), static_cast<float>(dp(12))), text, heading.c_str());
    draw->PopClipRect();
    draw->PushClipRect(pos(rect.x, top), pos(winWidth, rect.height), true);
    const int first = static_cast<int>(playlistScroll_ / row);
    const int last = (std::min)(static_cast<int>(playlist_.size()), first + static_cast<int>(height / row) + 2);
    for (int index = first; index < last; ++index) {
        const float y = top + index * row - playlistScroll_;
        if (index == playlistSelected_)
            draw->AddRectFilled(pos(rect.x + static_cast<float>(dp(2)), y), pos(winWidth - static_cast<float>(dp(2)), y + row),
                ImGui::GetColorU32(playlistFocused_ ? ImGuiCol_Header : ImGuiCol_HeaderHovered));
        if (playlistFailed_[index]) {
            draw->AddText(pos(rect.x + static_cast<float>(dp(8)), y + static_cast<float>(dp(7))), IM_COL32(235, 100, 90, 255), "!");
        }
        else if (index == playlistCurrent_) {
            const float x = rect.x + static_cast<float>(dp(12)), cy = y + row / 2;
            const ImU32 accent = themeColor(GlobalVar::currentTheme.CHECK);
            if (playback_.isPlaying())
                draw->AddTriangleFilled(pos(x - static_cast<float>(dp(3)), cy - static_cast<float>(dp(5))), pos(x - static_cast<float>(dp(3)), cy + static_cast<float>(dp(5))), pos(x + static_cast<float>(dp(5)), cy), accent);
            else
                draw->AddRectFilled(pos(x - static_cast<float>(dp(3)), cy - static_cast<float>(dp(4))), pos(x + static_cast<float>(dp(4)), cy + static_cast<float>(dp(4))), accent);
        }
        const auto& name = playlistNames_[index];
        const float available = rect.width - static_cast<float>(dp(40));
        if (playlistLabels_.size() != playlistNames_.size() || playlistLabelWidth_ != available ||
            playlistLabelFontSize_ != ImGui::GetFontSize() || playlistLabelFont_ != ImGui::GetFont()) {
            playlistLabels_.assign(playlistNames_.size(), {});
            playlistLabelWidth_ = available;
            playlistLabelFontSize_ = ImGui::GetFontSize();
            playlistLabelFont_ = ImGui::GetFont();
        }
        auto& label = playlistLabels_[index];
        if (label.empty()) {
            label = name;
            if (ImGui::CalcTextSize(label.c_str()).x > available) {
                while (!label.empty() && ImGui::CalcTextSize((label + "...").c_str()).x > available) {
                    size_t end = label.size() - 1;
                    while (end && (static_cast<unsigned char>(label[end]) & 0xc0) == 0x80)
                        --end;
                    label.resize(end); // 按 UTF-8 字符裁短，不能拆开中文或表情编码。
                }
                label += "...";
            }
        }
        draw->AddText(pos(rect.x + static_cast<float>(dp(26)), y + (row - ImGui::GetFontSize()) / 2), text, label.c_str());
    }
    draw->PopClipRect();
    const cv::Rect2f scrollbarTrack = playlistScrollTrackRect();
    const cv::Rect2f scrollbarThumb = playlistScrollThumbRect();
    if (!scrollbarTrack.empty() && !scrollbarThumb.empty()) {
        const float railWidth = static_cast<float>(dp(2));
        const float railLeft = scrollbarTrack.x + (scrollbarTrack.width - railWidth) * 0.5f;
        draw->AddRectFilled(pos(railLeft, scrollbarTrack.y),
            pos(railLeft + railWidth, scrollbarTrack.y + scrollbarTrack.height),
            ImGui::GetColorU32(ImGuiCol_ScrollbarBg, 0.45f), railWidth * 0.5f);
        draw->AddRectFilled(pos(scrollbarThumb.x, scrollbarThumb.y),
            pos(scrollbarThumb.x + scrollbarThumb.width, scrollbarThumb.y + scrollbarThumb.height),
            ImGui::GetColorU32(draggingPlaylistScrollbar_ ? ImGuiCol_ScrollbarGrabActive : ImGuiCol_ScrollbarGrab),
            static_cast<float>(dp(4)));
    }
    POINT mouse{};
    if (GetCursorPos(&mouse) && ScreenToClient(m_hWnd, &mouse)) {
        const int hovered = playlistItemAt(mouse.x, mouse.y);
        if (hovered >= 0) {
            // 列表在前景层，普通 ImGui tooltip 会被它盖住，因此同层绘制完整名称。
            const float width = (std::max)(1.0f, (std::min)(static_cast<float>(winWidth - dp(24)),
                ImGui::CalcTextSize(playlistNames_[hovered].c_str()).x + static_cast<float>(dp(16))));
            const float textHeight = ImGui::CalcTextSize(playlistNames_[hovered].c_str(), nullptr, false,
                (std::max)(1.0f, width - static_cast<float>(dp(16)))).y;
            const float x = std::clamp(static_cast<float>(mouse.x), 0.0f, (std::max)(0.0f, winWidth - width));
            const float y = (std::max)(0.0f, (std::min)(static_cast<float>(mouse.y + dp(24)), rect.height - textHeight - static_cast<float>(dp(16))));
            draw->AddRectFilled(pos(x, y), pos(x + width, y + textHeight + static_cast<float>(dp(16))), ImGui::GetColorU32(ImGuiCol_PopupBg));
            draw->AddText(nullptr, 0.0f, pos(x + static_cast<float>(dp(8)), y + static_cast<float>(dp(8))), text, playlistNames_[hovered].c_str(),
                nullptr, (std::max)(1.0f, width - static_cast<float>(dp(16))));
        }
    }
}

cv::Rect2f VideoPlayerApp::controlButtonRect(int index) const {
    const float height = barHeight();
    return { index == 4 ? winWidth - height : index * height, winHeight - height, height, height };
}

int VideoPlayerApp::controlButtonAt(int x, int y) const {
    if (!barHit(y) || x < 0 || x >= winWidth)
        return -1;
    for (int index = 0; index < 5; ++index) {
        const auto rect = controlButtonRect(index);
        if (x >= rect.x && x < rect.x + rect.width)
            return index;
    }
    return -1;
}

bool VideoPlayerApp::controlButtonEnabled(int index) const {
    const int count = static_cast<int>(playlist_.size());
    if (playlistMode_ == PlaylistMode::Random) {
        switch (index) {
        case 0: return playlistHistoryStep(-1).second >= 0;
        case 1: return playback_.isOpen();
        case 2: return count > 1 && playlistCurrent_ >= 0 && playlistCurrent_ < count;
        case 3:
        case 4: return true;
        default: return false;
        }
    }
    switch (index) {
    case 0: return playlistCurrent_ > 0;
    case 1: return playback_.isOpen();
    case 2: return playlistCurrent_ >= 0 && playlistCurrent_ + 1 < count;
    case 3:
    case 4: return true;
    default: return false;
    }
}

float VideoPlayerApp::barHeight() const {
    return kBarHeightLogical * uiScale();
}

bool VideoPlayerApp::barHit(int y) const {
    return y >= 0 && y < winHeight && y >= winHeight - static_cast<int>(std::lround(barHeight()));
}

bool VideoPlayerApp::barVisible() const {
    // 纯音频画面（没有帧可看）下条带**常驻**：整幅画面就剩它一个能看、能操作的东西，
    // 藏起来等于把进度和时间也藏了。
    // 视频仍是"鼠标进入即显示、移开立即隐藏"（不做淡出），拖动把手期间不隐藏
    return showPlaylist_ || !playback_.isOpen() || showsAudioScreen() || draggingBar_ || mouseInside_;
}

cv::Rect2f VideoPlayerApp::playButtonRect() const {
    const float height = barHeight();
    return { height, static_cast<float>(winHeight) - height, height, height };
}

cv::Rect2f VideoPlayerApp::trackRect() const {
    // 左侧四个按钮，右侧一个列表开关，剩余宽度都是进度条。
    const float height = barHeight();
    return { height * 4.0f, static_cast<float>(winHeight) - height,
        (std::max)(1.0f, static_cast<float>(winWidth) - height * 5.0f), height };
}

int64_t VideoPlayerApp::trackValueToMs(int x) const {
    const int64_t duration = playback_.durationMs();
    if (duration <= 0)
        return 0;

    const cv::Rect2f track = trackRect();
    const double ratio = std::clamp((x - track.x) / std::max(1.0, static_cast<double>(track.width)), 0.0, 1.0);
    return static_cast<int64_t>(std::llround(ratio * static_cast<double>(duration)));
}

void VideoPlayerApp::drawPlayerContextMenu() {
    if (playerContextMenuPending_) {
        ImGui::SetNextWindowPos({ static_cast<float>(playerContextMenuPosition_.x),
            static_cast<float>(playerContextMenuPosition_.y) }, ImGuiCond_Always);
        ImGui::OpenPopup("###playerContextMenu");
        playerContextMenuPending_ = false;
    }
    if (!playerContextMenuOpen_)
        return;
    if (!ImGui::BeginPopup("###playerContextMenu")) {
        // BeginPopup is authoritative for whether this frame can display the menu.
        // A stale ImGui popup-stack entry must not keep the main window input-blocked.
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        jark::ui::UiHost::instance().requestUiFrames();
        return;
    }
    const auto localizedLabel = [](UIStringWideId id) {
        std::wstring label = getUIStringW(id).str();
        std::erase(label, L'&'); // ImGui does not interpret the Win32 menu mnemonic marker.
        return jarkUtils::wstringToUtf8(label);
    };

    if (playerContextMenuOnPlaylist_) {
        if (ImGui::MenuItem(getUIString(kPlaylistRefresh))) {
            playerContextMenuOpen_ = false;
            playerContextMenuOnPlaylist_ = false;
            rebuildPlaylist(playback_.filePath(), true);
        }
        ImGui::Separator();
    }

    if (ImGui::MenuItem(getUIString(playback_.isPlaying()
            ? UIStringId::PausePlayback : UIStringId::ResumePlayback), nullptr, false, playback_.isOpen())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        playback_.togglePlay();
        markPresentRequested();
    }
    if (ImGui::MenuItem(getUIString(UIStringId::PreviousMediaFile), nullptr, false,
            controlButtonEnabled(0))) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        switchPlaylistItem(-1);
    }
    if (ImGui::MenuItem(getUIString(UIStringId::NextMediaFile), nullptr, false,
            controlButtonEnabled(2))) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        switchPlaylistItem(1);
    }

    if (ImGui::BeginMenu(getUIString(UIStringId::PlaybackMode), !playlist_.empty())) {
        if (ImGui::MenuItem(getUIString(UIStringId::PlaylistModeSequential), nullptr,
                playlistMode_ == PlaylistMode::Sequential))
            playlistMode_ = PlaylistMode::Sequential;
        if (ImGui::MenuItem(getUIString(UIStringId::PlaylistModeReverse), nullptr,
                playlistMode_ == PlaylistMode::Reverse))
            playlistMode_ = PlaylistMode::Reverse;
        if (ImGui::MenuItem(getUIString(UIStringId::PlaylistModeLoop), nullptr,
                playlistMode_ == PlaylistMode::Loop))
            playlistMode_ = PlaylistMode::Loop;
        if (ImGui::MenuItem(getUIString(UIStringId::PlaylistModeRandom), nullptr,
                playlistMode_ == PlaylistMode::Random))
            playlistMode_ = PlaylistMode::Random;
        ImGui::EndMenu();
        markPresentRequested();
    }

    ImGui::Separator();
    if (ImGui::MenuItem(getUIString(kPlaylistTitle), nullptr, showPlaylist_)) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        togglePlaylist();
    }
    if (ImGui::MenuItem(getUIString(UIStringId::PlayerMediaInformation), nullptr,
            showInfo_, playback_.isOpen())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        toggleInfoPanel();
    }
    const auto& audioStreams = playback_.audioStreams();
    if (audioStreams.size() > 1 && ImGui::BeginMenu(getUIString(UIStringId::AudioTrack))) {
        for (size_t i = 0; i < audioStreams.size(); ++i) {
            const auto& stream = audioStreams[i];
            std::string label = stream.title.empty()
                ? std::format("{} {}", getUIString(UIStringId::AudioTrack), i + 1)
                : stream.title;
            if (!stream.language.empty())
                label += std::format(" [{}]", stream.language);
            if (!stream.codec.empty())
                label += std::format(" · {}", stream.codec);
            if (stream.channels > 0)
                label += std::format(" · {} ch", stream.channels);
            label += std::format("##audio{}", i);
            if (ImGui::MenuItem(label.c_str(), nullptr,
                    stream.streamIndex == playback_.selectedAudioStreamIndex())) {
                playerContextMenuOpen_ = false;
                playerContextMenuOnPlaylist_ = false;
                if (playback_.selectAudioStream(stream.streamIndex)) {
                    infoPanelScroll_ = 0.0f;
                    markPresentRequested();
                }
            }
        }
        ImGui::EndMenu();
    }
    const auto& subtitleTracks = playback_.subtitles().trackSummaries();
    // 纯音频播放界面不渲染视频字幕，仅在存在视频轨时显示字幕菜单。
    if (playback_.hasVideo() && ImGui::BeginMenu("字幕 / Subtitles", playback_.isOpen())) {
        if (ImGui::MenuItem("关闭 / Off", nullptr, playback_.subtitles().selected() < 0)) {
            playback_.subtitles().select(-1);
            markPresentRequested();
        }
        for (size_t i = 0; i < subtitleTracks.size(); ++i) {
            const auto& track = subtitleTracks[i];
            const std::string label = std::format("{}##sub{}",
                track.external ? std::format("外置 {}", track.format) : track.name, i);
            if (ImGui::MenuItem(label.c_str(), nullptr,
                    playback_.subtitles().selected() == static_cast<int>(i))) {
                playback_.subtitles().select(static_cast<int>(i));
                markPresentRequested();
            }
        }
        ImGui::EndMenu();
    }
    if (ImGui::MenuItem(getUIString(UIStringId::CopyMediaPath), nullptr, false, playback_.isOpen())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        jarkUtils::copyToClipboard(playback_.filePath());
    }
    ImGui::Separator();
    if (ImGui::MenuItem(getUIString(UIStringId::OpenMediaFile))) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        const std::wstring picked = jarkUtils::SelectMediaFile(m_hWnd);
        if (!picked.empty())
            dispatchPath(picked);
    }
    ImGui::Separator();
    if (ImGui::MenuItem(localizedLabel(UIStringWideId::Fullscreen).c_str())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        jarkUtils::ToggleFullScreen(m_hWnd);
        markPresentRequested();
    }
    if (ImGui::MenuItem(localizedLabel(UIStringWideId::Settings1).c_str())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        SettingWindow::instance().open(0);
        markPresentRequested();
    }
    if (ImGui::MenuItem(localizedLabel(UIStringWideId::Help).c_str())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        SettingWindow::instance().open(2);
        markPresentRequested();
    }
    if (ImGui::MenuItem(localizedLabel(UIStringWideId::About).c_str())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        SettingWindow::instance().open(3);
        markPresentRequested();
    }
    ImGui::Separator();
    if (ImGui::MenuItem(localizedLabel(UIStringWideId::Exit).c_str())) {
        playerContextMenuOpen_ = false;
        playerContextMenuOnPlaylist_ = false;
        requestExit();
    }
    ImGui::EndPopup();
}

// —— 输入 ——

void VideoPlayerApp::OnMouseDown(WPARAM btnState, int x, int y, WPARAM wParam) {
    if (btnState == WM_RBUTTONDOWN) {
        playerContextMenuOnPlaylist_ = playlistHit(x, y);
        playlistFocused_ = playerContextMenuOnPlaylist_;
        playerContextMenuPosition_ = { x, y };
        ClientToScreen(m_hWnd, &playerContextMenuPosition_);
        playerContextMenuPending_ = true;
        playerContextMenuOpen_ = true;
        markPresentRequested();
        return;
    }
    if (btnState == WM_MBUTTONDOWN) {
        toggleInfoPanel();
        return;
    }
    if (btnState != WM_LBUTTONDOWN)
        return;

    canvasPressed_ = false;
    playButtonPressed_ = false;
    pressedControl_ = -1;
    pressedPlaylistItem_ = -1;
    OnMouseMove(btnState, x, y);
    if (infoPanelCloseHit(x, y)) {
        toggleInfoPanel();
        infoPanelRect_ = {};
        infoPanelCloseRect_ = {};
        infoPanelCloseHovered_ = false;
        return;
    }
    playlistFocused_ = playlistHit(x, y);
    if (playlistFocused_) {
        const cv::Rect2f scrollbarTrack = playlistScrollTrackRect();
        if (!scrollbarTrack.empty() && x >= scrollbarTrack.x && x < scrollbarTrack.x + scrollbarTrack.width) {
            const cv::Rect2f scrollbarThumb = playlistScrollThumbRect();
            lastPlaylistClick_ = -1;
            if (y >= scrollbarThumb.y && y < scrollbarThumb.y + scrollbarThumb.height) {
                draggingPlaylistScrollbar_ = true;
                playlistScrollbarDragOffset_ = y - scrollbarThumb.y;
                SetCapture(m_hWnd);
            }
            else {
                const float page = (std::max)(1.0f, scrollbarTrack.height);
                playlistScroll_ = std::clamp(playlistScroll_ + (y < scrollbarThumb.y ? -page : page),
                    0.0f, playlistScrollMaximum());
            }
            markPresentRequested();
            return;
        }
        pressedPlaylistItem_ = playlistItemAt(x, y);
        if (pressedPlaylistItem_ >= 0) {
            playlistSelected_ = pressedPlaylistItem_;
            SetCapture(m_hWnd);
        }
        markPresentRequested();
        return;
    }
    lastPlaylistClick_ = -1;
    if (barHit(y) && x >= 0 && x < winWidth) {
        const int control = controlButtonAt(x, y);
        if (control >= 0) {
            if (controlButtonEnabled(control)) {
                pressedControl_ = control;
                playButtonPressed_ = control == 1;
                SetCapture(m_hWnd);
                markPresentRequested();
            }
            return;
        }
        const auto track = trackRect();
        if (x >= track.x && x < track.x + track.width && playback_.durationMs() > 0) {
            draggingBar_ = true;
            SetCapture(m_hWnd);
            playback_.beginScrub(trackValueToMs(x));
            markPresentRequested();
        }
        return;
    }

    // 按下发生在画面上：抬起时算一次"单击画面" = 播放/暂停（见 OnMouseUp）
    canvasPressed_ = x >= 0 && y >= 0 && x < winWidth && y < winHeight && playback_.isOpen() && !infoPanelHit(x, y);
    if (!canvasPressed_)
        return;

    // 画布中央双击 = 全屏（与看图模式同一套判定）。两次单击各切一次播放/暂停，
    // 双击正好抵消，所以双击之后只会多出一次很短的停顿
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastClickTimestamp_).count();
    lastClickTimestamp_ = now;
    if (10 < elapsed && elapsed < 300)
        jarkUtils::ToggleFullScreen(m_hWnd);
}

void VideoPlayerApp::OnMouseUp(WPARAM btnState, int x, int y, WPARAM wParam) {
    if (btnState != WM_LBUTTONUP)
        return;

    const bool scrubbing = draggingBar_;
    const bool scrollingPlaylist = draggingPlaylistScrollbar_;
    if (scrollingPlaylist)
        updatePlaylistScrollFromPointer(y);
    const int control = pressedControl_;
    const int item = pressedPlaylistItem_;
    const bool canvasPressed = canvasPressed_;
    // 释放捕获会同步重入取消回调：先清除手势归属，再执行换片。
    draggingBar_ = false;
    draggingPlaylistScrollbar_ = false;
    pressedControl_ = -1;
    pressedPlaylistItem_ = -1;
    playButtonPressed_ = false;
    canvasPressed_ = false;
    if (GetCapture() == m_hWnd)
        ReleaseCapture();

    if (scrubbing) {
        playback_.endScrub(trackValueToMs(x));
        markPresentRequested();
        return;
    }
    if (scrollingPlaylist) {
        markPresentRequested();
        return;
    }
    if (item >= 0) {
        if (item == playlistItemAt(x, y)) {
            const int64_t now = steadyNowMs();
            if (item == lastPlaylistClick_ && now - lastPlaylistClickMs_ <= GetDoubleClickTime()) {
                lastPlaylistClick_ = -1;
                if (item == playlistCurrent_ && playback_.isOpen()) {
                    if (playback_.isPaused())
                        playback_.resume(); // 暂停继续，EOF 重播；播放中不调用播放器。
                }
                else
                    playPlaylistItem(item);
            }
            else {
                lastPlaylistClick_ = item;
                lastPlaylistClickMs_ = now;
            }
        }
        markPresentRequested();
        return;
    }
    if (control >= 0) {
        if (control == controlButtonAt(x, y) && controlButtonEnabled(control)) {
            switch (control) {
            case 0: switchPlaylistItem(-1); break;
            case 1: playback_.togglePlay(); break;
            case 2: switchPlaylistItem(1); break;
            case 3: cyclePlaylistMode(); break;
            case 4: togglePlaylist(); break;
            }
        }
        markPresentRequested();
        return;
    }

    // 画面上单击 = 播放/暂停（按下也在画面上才算，避免"按在条带上、抬在画面上"被当成单击）
    if (canvasPressed) {
        const bool inside = x >= 0 && y >= 0 && x < winWidth && y < winHeight && playback_.isOpen();
        if (inside && !barHit(y) && !playlistHit(x, y) && !infoPanelHit(x, y)) {
            playback_.togglePlay();
            markPresentRequested();
        }
    }
}

bool VideoPlayerApp::OnMouseRelease(WPARAM button, int x, int y, WPARAM state) {
    if (button != WM_LBUTTONUP || !(draggingBar_ || draggingPlaylistScrollbar_ || pressedControl_ >= 0 ||
        pressedPlaylistItem_ >= 0 || canvasPressed_))
        return false;
    OnMouseUp(button, x, y, state);
    return true;
}

void VideoPlayerApp::OnPointerCancel() {
    canvasPressed_ = false; // 失焦/失捕获：这次按下不再算单击
    const bool playPressed = pressedControl_ >= 0 || pressedPlaylistItem_ >= 0;
    const bool scrollPressed = draggingPlaylistScrollbar_;
    pressedControl_ = -1;
    pressedPlaylistItem_ = -1;
    playButtonPressed_ = false;
    const bool scrubbing = draggingBar_;
    draggingBar_ = false;
    draggingPlaylistScrollbar_ = false;
    if (GetCapture() == m_hWnd)
        ReleaseCapture();
    if (scrubbing)
        playback_.endScrub(playback_.scrubTargetMs()); // 按当前目标收尾，不留悬挂的拖动状态
    if (scrubbing || playPressed || scrollPressed)
        markPresentRequested();
}

void VideoPlayerApp::OnMouseMove(WPARAM btnState, int x, int y) {
    (void)btnState;

    const bool inside = x >= 0 && y >= 0 && x < winWidth && y < winHeight;
    cursorPositionValid_ = false;
    cursorLastMovedMs_ = steadyNowMs();
    if (cursorHidden_) {
        cursorHidden_ = false;
        if (inside)
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
    const bool closeHovered = infoPanelCloseHit(x, y);
    if (infoPanelCloseHovered_ != closeHovered) {
        infoPanelCloseHovered_ = closeHovered;
        markPresentRequested();
    }
    const bool inBar = barHit(y);
    const bool overButton = inBar && playback_.isOpen() &&
        x >= playButtonRect().x && x < playButtonRect().x + playButtonRect().width &&
        y >= playButtonRect().y && y < playButtonRect().y + playButtonRect().height;
    const int hovered = controlButtonAt(x, y);
    if (hoveredControl_ != hovered || playlistHovered_ != playlistHit(x, y)) {
        hoveredControl_ = hovered;
        playlistHovered_ = playlistHit(x, y);
        markPresentRequested();
    }
    if (playlistHovered_)
        markPresentRequested(); // 暂停时悬停完整文件名也需要呈现。
    const bool barWasVisible = barShown_;
    mouseInside_ = inside && inBar;

    if (playButtonHovered_ != overButton) {
        playButtonHovered_ = overButton;
        markPresentRequested();
    }

    if (draggingBar_) {
        playback_.updateScrub(trackValueToMs(x)); // 只保留最新目标，丢掉的中间事件不用补偿
        // 拖动已经暂停播放，纯音频也没有新视频帧。目标变化必须独立请求界面出帧，
        // 进度和时间才会立即跟随鼠标；解码预览仍保留节流，呈现仍遵守显示器期限。
        markPresentRequested();
    }
    if (draggingPlaylistScrollbar_)
        updatePlaylistScrollFromPointer(y);

    const bool barIsVisible = barVisible();
    if (barIsVisible != barWasVisible)
        markPresentRequested(); // 显隐是瞬时的：进入条带要立刻画出来，移开要立刻擦掉
    barShown_ = barIsVisible;
}

void VideoPlayerApp::OnMouseLeave() {
    mouseInside_ = false;
    cursorPositionValid_ = false;
    cursorHidden_ = false;
    infoPanelCloseHovered_ = false;
    playlistHovered_ = false;
    hoveredControl_ = -1;
    playButtonHovered_ = false;
    markPresentRequested();
}

void VideoPlayerApp::OnMouseWheel(UINT nFlags, short zDelta, int x, int y) {
    (void)nFlags;

    // WM_MOUSEWHEEL 的坐标是屏幕坐标，命中测试面板前须先转换到客户区坐标。
    POINT clientPt{ x, y };
    if (m_hWnd && ScreenToClient(m_hWnd, &clientPt)) {
        x = clientPt.x;
        y = clientPt.y;
    }

    if (playlistHit(x, y)) {
        playlistScroll_ = std::clamp(playlistScroll_ -
            zDelta / static_cast<float>(WHEEL_DELTA) * dp(96), 0.0f, playlistScrollMaximum());
        lastPlaylistClick_ = -1;
        markPresentRequested();
        return;
    }

    // 信息面板内的滚轮只滚面板内容，不穿透成音量（与看图那边 EXIF 面板同一套规则）
    if (infoPanelHit(x, y)) {
        infoPanelScroll_ -= zDelta / static_cast<float>(WHEEL_DELTA) * dp(66);
        infoPanelScroll_ = (std::clamp)(infoPanelScroll_, 0.0f, infoPanelMaxScroll_);
        markPresentRequested();
        return;
    }

    // 滚轮调音量，与 W/S 同一个步进（5%）
    const int notches = zDelta == 0 ? 0 : (zDelta > 0 ? 1 : -1) * (std::max)(1, std::abs(zDelta) / WHEEL_DELTA);
    adjustPlaybackVolume(notches * jark::VideoPlayback::kVolumeStepPercent);
    volumeOsdUntilMs_ = steadyNowMs() + kVolumeOsdDurationMs;
    markPresentRequested();
}

void VideoPlayerApp::OnKeyDown(WPARAM keyValue) {
    if (GetKeyState(VK_CONTROL) & 0x8000) {
        switch (keyValue) {
        case 'O': { // Ctrl+O 换片（选到图片就交给看图窗口）
            const std::wstring picked = jarkUtils::SelectFile(m_hWnd);
            if (!picked.empty())
                dispatchPath(picked);
        } break;

        case VK_LEFT: switchPlaylistItem(-1); break;
        case VK_RIGHT: switchPlaylistItem(1); break;

        case 'W':   // Ctrl+W 退出
            requestExit();
            break;

        default:
            // 其余 Ctrl 组合键一律吞掉（播放器没有设置/打印/编辑那套窗口）
            break;
        }
        return;
    }

    if (showPlaylist_ && playlistFocused_ && !playlist_.empty()) {
        if (keyValue == VK_UP || keyValue == VK_DOWN) {
            playlistSelected_ = std::clamp(playlistSelected_ + (keyValue == VK_UP ? -1 : 1),
                0, static_cast<int>(playlist_.size()) - 1);
            ensurePlaylistItemVisible(playlistSelected_);
            lastPlaylistClick_ = -1;
            markPresentRequested();
            return;
        }
        if (keyValue == VK_RETURN) {
            if (playlistSelected_ == playlistCurrent_ && playback_.isOpen()) {
                if (playback_.isPaused())
                    playback_.resume();
            }
            else
                playPlaylistItem(playlistSelected_);
            markPresentRequested();
            return;
        }
    }

    const bool scrubbing = draggingBar_ || playback_.isScrubbing();
    switch (keyValue) {
    case 'L': togglePlaylist(); break;
    case VK_SPACE: // 播放/暂停；停在结尾时按它从头重播（拖动进度条期间屏蔽以免冲突）
        if (scrubbing)
            break;
        playback_.togglePlay();
        markPresentRequested();
        break;

    // 播放中 ±5 秒；暂停中单帧前进/后退
    case VK_LEFT:
    case 'A':
        if (scrubbing)
            break;
        if (playback_.isPaused())
            playback_.stepFrame(-1);
        else
            playback_.nudge(-jark::VideoPlayback::kNudgeMs);
        markPresentRequested();
        break;

    case VK_RIGHT:
    case 'D':
        if (scrubbing)
            break;
        if (playback_.isPaused())
            playback_.stepFrame(1);
        else
            playback_.nudge(jark::VideoPlayback::kNudgeMs);
        markPresentRequested();
        break;

    case VK_TAB:
    case 'I': // 媒体信息面板（与看图窗口的 EXIF 面板同一个键）
        toggleInfoPanel();
        break;

    case VK_HOME:
        if (scrubbing)
            break;
        playback_.seekTo(0);
        markPresentRequested();
        break;

    case VK_END:
        if (scrubbing || !playback_.hasKnownDuration())
            break;
        playback_.seekTo(playback_.durationMs());
        markPresentRequested();
        break;

    case VK_UP:
    case 'W':
        adjustPlaybackVolume(jark::VideoPlayback::kVolumeStepPercent);
        volumeOsdUntilMs_ = steadyNowMs() + kVolumeOsdDurationMs;
        markPresentRequested();
        break;

    case VK_DOWN:
    case 'S':
        adjustPlaybackVolume(-jark::VideoPlayback::kVolumeStepPercent);
        volumeOsdUntilMs_ = steadyNowMs() + kVolumeOsdDurationMs;
        markPresentRequested();
        break;

    case 'F':
    case VK_F11:
        jarkUtils::ToggleFullScreen(m_hWnd);
        markPresentRequested();
        break;

    case VK_ESCAPE:
        if (jarkUtils::IsFullScreen()) {
            jarkUtils::SetFullScreen(m_hWnd, false);
            markPresentRequested();
        }
        else {
            requestExit();
        }
        break;

    default:
        // 未绑定的键一律吞掉：播放器里不存在"顺势落到看图那套分支"这回事
        JARK_LOG("播放器键位: 0x{:04x}", static_cast<uint64_t>(keyValue));
        break;
    }
}

void VideoPlayerApp::OnDropFiles(WPARAM wParam) {
    HDROP drop = reinterpret_cast<HDROP>(wParam);
    std::wstring path;

    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    if (count > 0) {
        const UINT length = DragQueryFileW(drop, 0, nullptr, 0);
        path.resize(length);
        DragQueryFileW(drop, 0, path.data(), length + 1);
    }
    DragFinish(drop);

    dispatchPath(path); // 视频换片；图片交回 wWinMain 换成看图窗口
}

void VideoPlayerApp::OnResize(UINT width, UINT height) {
    if (width == 0 || height == 0)
        return;

    if (winWidth == static_cast<int>(width) && winHeight == static_cast<int>(height))
        return;

    winWidth = static_cast<int>(width);
    winHeight = static_cast<int>(height);
    windowReady_ = true;

    if (mainCanvas.cols != winWidth || mainCanvas.rows != winHeight) {
        mainCanvas = cv::Mat(winHeight, winWidth, CV_8UC4);
        CreateWindowSizeDependentResources();
        placeholderDirty_ = true;
    }

    // DrawScene 会按新尺寸重建适应几何，暂停也复用保留帧；音乐底板及 ImGui 同帧重排。
    // 重采样/上传留给共享显示节拍，不能被高频 WM_SIZE 绕过；模态循环也会推进 DrawScene。
    markPresentRequested();
}

void VideoPlayerApp::OnDpiChanged() {
    updateFitView();
    placeholderDirty_ = true;
    if (!frame_.empty())
        drawFitFrame();
    markPresentRequested();
}
