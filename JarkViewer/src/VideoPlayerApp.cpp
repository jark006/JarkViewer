#include "VideoPlayerApp.h"

#include "AudioSpectrumAnalyzer.h"
#include "FormatSniffer.h"
#include "InfoScreen.h"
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
constexpr int64_t kRecordRevolutionMs = 30000;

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

VideoPlayerApp::~VideoPlayerApp() {
    logPlaybackStatistics();
}

HRESULT VideoPlayerApp::Initialize(HINSTANCE hInstance) {
    // 标题要在建窗口之前定下来（窗口一出现就该带着文件名）
    updateWindowCaption();
    return D3D11App::Initialize(hInstance);
}

void VideoPlayerApp::OnDeviceCreated() {
    if (!startupPath_.empty())
        startFile(startupPath_);
}

DWORD VideoPlayerApp::frameWaitMilliseconds() const {
    if (playback_.waitingForFrame() || playback_.isScrubbing())
        return 0;
    if (playback_.isPlaying())
        return 0;
    return 50; // 消息会提前唤醒；暂停画面没有轮询或持续呈现的必要
}

void VideoPlayerApp::startFile(const std::wstring& path) {
    logPlaybackStatistics();
    frame_ = {};
    ++frameToken_;
    viewFrameSize_ = {};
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
        startFile(path);
        return;
    }

    // 图片不归播放器：交给 wWinMain 换成看图窗口（按内容换窗口）
    handoffPath_ = path;
    JARK_LOG("播放器: 图片交给看图窗口 {}", jarkUtils::wstringToUtf8(path));
    requestExit();
}

void VideoPlayerApp::requestExit() {
    PostMessageW(m_hWnd, WM_DESTROY, 0, 0);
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

    const cv::Size size{ (std::max)(1, winWidth), (std::max)(1, winHeight) };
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

void VideoPlayerApp::updateFitView() {
    viewFrameSize_ = frame_.size();
    viewWinWidth_ = winWidth;
    viewWinHeight_ = winHeight;

    if (frame_.empty() || winWidth <= 0 || winHeight <= 0)
        return;

    // 适应窗口：整幅可见（条带是浮在上面的，不挤压画面）
    const cv::Size frameSize = frame_.size();
    const double scale = (std::min)(static_cast<double>(winWidth) / frameSize.width,
        static_cast<double>(winHeight) / frameSize.height);

    view_ = {};
    view_.imageWidth = frameSize.width;
    view_.imageHeight = frameSize.height;
    view_.zoomBase = ZOOM_BASE;
    view_.zoom = (std::max)(int64_t{ 1 }, static_cast<int64_t>(std::llround(scale * ZOOM_BASE)));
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
        playback_.fallbackToSoftware();
        frame_ = {};
        viewFrameSize_ = {};
        placeholderStamp_ = 0;
        placeholderDirty_ = true;
        return;
    }
    // 软解帧只准备显示矩形，避免 4K BGR→BGRA、整帧上传/mip 成为 UI 线程瓶颈。
    // 解码与暂停保留原始分辨率，缩放规则仍按原视图决定，显示块最终只做 1:1 采样。
    const auto geometry = jark::imageGeometry(view_, { winWidth, winHeight }, frame_.size());
    const cv::Size size((std::max)(1, static_cast<int>(std::llround(geometry.renderedSize.width))),
        (std::max)(1, static_cast<int>(std::llround(geometry.renderedSize.height))));
    cv::Mat scaled;
    const bool shrinking = view_.zoom < ZOOM_BASE;
    const bool smooth = shrinking || !GlobalVar::settingParameter.disableZoomSmoothing;
    if (size == frame_.image.size())
        scaled = frame_.image;
    else
        cv::resize(frame_.image, scaled, size, 0.0, 0.0,
            smooth ? (shrinking ? cv::INTER_AREA : cv::INTER_LINEAR) : cv::INTER_NEAREST);
    auto copiedView = view_;
    copiedView.imageWidth = size.width;
    copiedView.imageHeight = size.height;
    copiedView.zoom = ZOOM_BASE;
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
    recordPlaybackTime(now);

    if (playback_.isOpen()) {
        jark::VideoFrame frame;
        if (playback_.takeFrame(frame)) {
            frame_ = std::move(frame);
            ++frameToken_;
            canvasChanged = true; // 新帧
            newVideoFrame = true;
        }

        if (!frame_.empty() && (frame_.size() != viewFrameSize_ ||
            winWidth != viewWinWidth_ || winHeight != viewWinHeight_)) {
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
            placeholder_.copyTo(mainCanvas);
            PresentCanvas(mainCanvas.ptr(), mainCanvas.cols, mainCanvas.rows, (int)mainCanvas.step);
        }
    }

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

    const cv::Rect area = jark::audioSpectrumRect({ winWidth, winHeight }, uiScale());
    if (area.width <= 0 || area.height <= 0)
        return;

    const ImU32 color = themeColor(GlobalVar::currentTheme.CHECK);
    ImDrawList* draw = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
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

    const cv::Rect area = jark::audioCoverRect({ winWidth, winHeight }, uiScale());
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
    auto* draw = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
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

void VideoPlayerApp::DrawUi() {
    jark::ui::UiHost::instance().setUiVisible(true);
    drawAudioSpectrum();
    drawAudioCover();

    // 打开失败：只有占位画面，没有条带
    if (!playback_.isOpen())
        return;

    auto* draw = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const auto pos = [&](float x, float y) { return ImVec2(origin.x + x, origin.y + y); };
    const float scale = uiScale();
    const ImU32 background = ImGui::GetColorU32(ImGuiCol_PopupBg, 0.82f);
    const ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
    // 进度条就是条带右侧整块、两个色调：已播 = 主题强调色（深），未播 = 它往白色拉的浅色调。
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
        const float bx = x + 18.0f * scale;
        const float boxW = 7.0f * scale;
        const float boxH = 10.0f * scale;
        const float coneH = 18.0f * scale;

        // 喇叭：方块 + 向右张开的三角
        draw->AddRectFilled(pos(bx, cy - boxH / 2.0f), pos(bx + boxW, cy + boxH / 2.0f), text);
        draw->AddTriangleFilled(
            pos(bx + boxW, cy - coneH / 2.0f), pos(bx + boxW, cy + coneH / 2.0f),
            pos(bx + boxW * 2.4f, cy), text);

        if (playback_.volumePercent() > 0) {
            // 两道声波
            for (int i = 1; i <= 2; ++i) {
                const float radius = (5.0f + 4.0f * i) * scale;
                draw->PathArcTo(pos(bx + boxW * 2.4f, cy), radius, -0.72f, 0.72f, 16);
                draw->PathStroke(text, 0, 1.6f * scale);
            }
        }
        else {
            // 静音：一道叉
            const float r = 6.0f * scale;
            const ImVec2 cx = pos(bx + boxW * 3.4f, cy);
            draw->AddLine(ImVec2(cx.x - r, cx.y - r), ImVec2(cx.x + r, cx.y + r), text, 1.6f * scale);
            draw->AddLine(ImVec2(cx.x - r, cx.y + r), ImVec2(cx.x + r, cx.y - r), text, 1.6f * scale);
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
    if (playButtonPressed_ || playButtonHovered_) {
        draw->AddRectFilled(pos(button.x, button.y), pos(button.x + button.width, button.y + button.height),
            ImGui::GetColorU32(playButtonPressed_ ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered));
    }
    const ImVec2 center = pos(button.x + button.width / 2.0f, button.y + button.height / 2.0f);
    const float iconHalf = button.height * 0.17f;
    if (playback_.isPlaying()) {
        const float barW = iconHalf * 0.55f;
        const float gap = iconHalf * 0.42f;
        draw->AddRectFilled(ImVec2(center.x - gap - barW, center.y - iconHalf),
            ImVec2(center.x - gap, center.y + iconHalf), text);
        draw->AddRectFilled(ImVec2(center.x + gap, center.y - iconHalf),
            ImVec2(center.x + gap + barW, center.y + iconHalf), text);
    }
    else {
        draw->AddTriangleFilled(
            ImVec2(center.x - iconHalf * 0.62f, center.y - iconHalf),
            ImVec2(center.x - iconHalf * 0.62f, center.y + iconHalf),
            ImVec2(center.x + iconHalf * 1.02f, center.y), text);
    }

    // —— 右侧全是进度条：条带右侧整块就是进度条，占满高度、没有内边距与圆角 ——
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

void VideoPlayerApp::drawInfoPanel() {
    if (!infoPanelVisible()) {
        infoPanelRect_ = {}; // 不画时也要清掉矩形，否则滚轮还会落到"看不见的面板"上
        return;
    }

    ImDrawList* drawList = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const auto pos = [&](float x, float y) { return ImVec2(origin.x + x, origin.y + y); };
    const float scale = uiScale();
    const float padding = static_cast<float>(dp(12));
    const float panelWidth = (winWidth - padding * 2.0f) / 4.0f;
    const float panelHeight = winHeight - padding * 2.0f - barHeight();
    infoPanelRect_ = { padding, padding, panelWidth, panelHeight };

    drawList->AddRectFilled(pos(padding, padding), pos(padding + panelWidth, padding + panelHeight),
        themeColor(GlobalVar::currentTheme.BG_DEEP, 0.82f), 8.0f * scale);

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
    return showsAudioScreen() || draggingBar_ || mouseInside_;
}

cv::Rect2f VideoPlayerApp::playButtonRect() const {
    const float height = barHeight();
    return { 0.0f, static_cast<float>(winHeight) - height, height, height };
}

cv::Rect2f VideoPlayerApp::trackRect() const {
    // 条带右侧整块就是进度条：贴着播放按钮、一直到窗口右边缘，高度就是整个条带
    const float height = barHeight();
    return { height, static_cast<float>(winHeight) - height,
        (std::max)(1.0f, static_cast<float>(winWidth) - height), height };
}

int64_t VideoPlayerApp::trackValueToMs(int x) const {
    const int64_t duration = playback_.durationMs();
    if (duration <= 0)
        return 0;

    const cv::Rect2f track = trackRect();
    const double ratio = std::clamp((x - track.x) / std::max(1.0, static_cast<double>(track.width)), 0.0, 1.0);
    return static_cast<int64_t>(std::llround(ratio * static_cast<double>(duration)));
}

// —— 输入 ——

void VideoPlayerApp::OnMouseDown(WPARAM btnState, int x, int y, WPARAM wParam) {
    if (btnState == WM_MBUTTONDOWN) {
        toggleInfoPanel();
        return;
    }
    if (btnState != WM_LBUTTONDOWN)
        return;

    // 手势只归属于按下命中的区域，不能遗留上一轮按钮/画布状态。
    canvasPressed_ = false;
    playButtonPressed_ = false;
    OnMouseMove(btnState, x, y);
    if (barHit(y) && x >= 0 && x < winWidth && playback_.isOpen()) {
        const cv::Rect2f button = playButtonRect();
        if (x >= button.x && x < button.x + button.width && y >= button.y && y < button.y + button.height) {
            playButtonPressed_ = true;
            SetCapture(m_hWnd);
            markPresentRequested();
            return;
        }

        if (playback_.durationMs() > 0) {
            // 按住进度条：拖动期间只出关键帧预览（节流），松手才精确跳转
            draggingBar_ = true;
            SetCapture(m_hWnd);
            playback_.beginScrub(trackValueToMs(x));
            markPresentRequested();
        }
        return;
    }

    // 按下发生在画面上：抬起时算一次"单击画面" = 播放/暂停（见 OnMouseUp）
    canvasPressed_ = x >= 0 && y >= 0 && x < winWidth && y < winHeight && playback_.isOpen();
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
    const bool playPressed = playButtonPressed_;
    const bool canvasPressed = canvasPressed_;
    // ReleaseCapture 同步重入 WM_CAPTURECHANGED：先结束归属，避免重复 endScrub 或误切播放。
    draggingBar_ = false;
    playButtonPressed_ = false;
    canvasPressed_ = false;
    if (GetCapture() == m_hWnd)
        ReleaseCapture();

    if (scrubbing) {
        playback_.endScrub(trackValueToMs(x));
        markPresentRequested();
        return;
    }
    if (playPressed) {
        const cv::Rect2f button = playButtonRect();
        if (x >= button.x && x < button.x + button.width && y >= button.y && y < button.y + button.height)
            playback_.togglePlay();
        markPresentRequested();
        return;
    }

    // 画面上单击 = 播放/暂停（按下也在画面上才算，避免"按在条带上、抬在画面上"被当成单击）
    if (canvasPressed) {
        const bool inside = x >= 0 && y >= 0 && x < winWidth && y < winHeight && playback_.isOpen();
        if (inside && !barHit(y)) {
            playback_.togglePlay();
            markPresentRequested();
        }
    }
}

bool VideoPlayerApp::OnMouseRelease(WPARAM button, int x, int y, WPARAM state) {
    if (button != WM_LBUTTONUP || !(draggingBar_ || playButtonPressed_ || canvasPressed_))
        return false;
    OnMouseUp(button, x, y, state);
    return true;
}

void VideoPlayerApp::OnPointerCancel() {
    canvasPressed_ = false; // 失焦/失捕获：这次按下不再算单击
    const bool playPressed = playButtonPressed_;
    playButtonPressed_ = false;
    const bool scrubbing = draggingBar_;
    draggingBar_ = false;
    if (GetCapture() == m_hWnd)
        ReleaseCapture();
    if (scrubbing)
        playback_.endScrub(playback_.scrubTargetMs()); // 按当前目标收尾，不留悬挂的拖动状态
    if (scrubbing || playPressed)
        markPresentRequested();
}

void VideoPlayerApp::OnMouseMove(WPARAM btnState, int x, int y) {
    (void)btnState;

    const bool inside = x >= 0 && y >= 0 && x < winWidth && y < winHeight;
    const bool inBar = barHit(y);
    const bool overButton = inBar && playback_.isOpen() &&
        x >= playButtonRect().x && x < playButtonRect().x + playButtonRect().width &&
        y >= playButtonRect().y && y < playButtonRect().y + playButtonRect().height;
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

    const bool barIsVisible = barVisible();
    if (barIsVisible != barWasVisible)
        markPresentRequested(); // 显隐是瞬时的：进入条带要立刻画出来，移开要立刻擦掉
    barShown_ = barIsVisible;
}

void VideoPlayerApp::OnMouseLeave() {
    mouseInside_ = false;
    playButtonHovered_ = false;
    markPresentRequested();
}

void VideoPlayerApp::OnMouseWheel(UINT nFlags, short zDelta, int x, int y) {
    (void)nFlags;

    // 信息面板内的滚轮只滚面板内容，不穿透成音量（与看图那边 EXIF 面板同一套规则）
    if (infoPanelHit(x, y)) {
        infoPanelScroll_ -= zDelta / static_cast<float>(WHEEL_DELTA) * dp(66);
        infoPanelScroll_ = (std::clamp)(infoPanelScroll_, 0.0f, infoPanelMaxScroll_);
        markPresentRequested();
        return;
    }

    // 滚轮调音量，与 W/S 同一个步进（5%）
    const int notches = zDelta == 0 ? 0 : (zDelta > 0 ? 1 : -1) * (std::max)(1, std::abs(zDelta) / WHEEL_DELTA);
    playback_.adjustVolume(notches * jark::VideoPlayback::kVolumeStepPercent);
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

        case 'W':   // Ctrl+W 退出
            requestExit();
            break;

        default:
            // 其余 Ctrl 组合键一律吞掉（播放器没有设置/打印/编辑那套窗口）
            break;
        }
        return;
    }

    switch (keyValue) {
    case VK_SPACE: // 播放/暂停；停在结尾时按它从头重播
        playback_.togglePlay();
        markPresentRequested();
        break;

    // 播放中 ±5 秒；暂停中单帧前进/后退
    case VK_LEFT:
    case 'A':
        if (playback_.isPaused())
            playback_.stepFrame(-1);
        else
            playback_.nudge(-jark::VideoPlayback::kNudgeMs);
        markPresentRequested();
        break;

    case VK_RIGHT:
    case 'D':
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
        playback_.seekTo(0);
        markPresentRequested();
        break;

    case VK_END:
        playback_.seekTo(playback_.durationMs());
        markPresentRequested();
        break;

    case VK_UP:
    case 'W':
        playback_.adjustVolume(jark::VideoPlayback::kVolumeStepPercent);
        volumeOsdUntilMs_ = steadyNowMs() + kVolumeOsdDurationMs;
        markPresentRequested();
        break;

    case VK_DOWN:
    case 'S':
        playback_.adjustVolume(-jark::VideoPlayback::kVolumeStepPercent);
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
