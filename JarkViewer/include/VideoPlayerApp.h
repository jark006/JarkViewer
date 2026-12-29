#pragma once

// 同目录媒体播放器窗口：一个独立于看图的顶层窗口，视频与音频分组浏览。
//
// `wWinMain` 按入参在「看图窗口」与它之间**二选一构造**，另一个对象根本不构造——
// 所以播放器里不可能出现"按 P 进幻灯片""按 Q 旋转图片"这类串味：两边不共享任何输入处理。
//
// 它只做三件事：把输入翻译成 VideoPlayback 的调用、把当前帧交给共享 GPU 渲染器、
// 按状态画底部条带和右侧列表（ImGui 前景绘制，只画不用它做输入捕获）。
// 没有视频帧时退化成 InfoScreen 静态画面：打不开 = 失败占位（保留选片入口）；
// 有音轨没视频轨 = 音频画面（静态底板 + 每帧叠上去的实时频谱，条带**常驻**）。
//
// 键位与条带规格见 docs/media-playback.md。
//
// 窗口几何（位置/大小/最大化/所在显示器）与看图窗口**共用同一份记忆**
// （SettingParameter::rect/showCmd/monitorDevice）：谁退出谁写、谁启动谁读，
// 所以"上次看视频调出来的窗口尺寸"会原样继承给下次看图，反之亦然。

#include "D3D11App.h"

#include <chrono>
#include <random>
#include <string>
#include <utility>
#include <vector>
#include <shobjidl.h>
#include <wrl/client.h>

#include "CanvasRenderer.h"
#include "VideoPlayback.h"

class VideoPlayerApp : public D3D11App {
public:
    VideoPlayerApp();
    ~VideoPlayerApp() override;

    // 启动要播放的文件（必须在 Initialize 之前设置：窗口标题要带上文件名）
    void setStartupFile(std::wstring path) { startupPath_ = std::move(path); }

    // 退出时若还想打开别的文件（拖入图片 / Ctrl+O 选到图片），由 wWinMain 取走它、
    // 据此决定下一轮开哪个窗口（视频→播放器，图片→看图）
    std::wstring takeHandoffPath() { return std::exchange(handoffPath_, {}); }

    // 不显示基类看图菜单；播放器自己的媒体菜单由右键输入处理。
    bool showsContextMenu() const override { return false; }
    bool shouldHideCursor() const override { return cursorHidden_; }

    HRESULT Initialize(HINSTANCE hInstance) override;
    void OnDeviceCreated() override;
    void OnTaskbarButtonCreated() override;
    void OnDestroy() override;
    DWORD frameWaitMilliseconds() const override;
    void DrawScene() override;
    void DrawUi() override;
    bool hasVisibleWindows() const override;
    bool needsUiFrame() const;

    void OnMouseDown(WPARAM btnState, int x, int y, WPARAM wParam) override;
    void OnMouseUp(WPARAM btnState, int x, int y, WPARAM wParam) override;
    bool OnMouseRelease(WPARAM button, int x, int y, WPARAM state) override;
    // 失焦/失捕获时收尾：把在拖的进度条按当前位置结束掉（不然把手会卡在拖动状态）
    void OnPointerCancel() override;
    void OnMouseMove(WPARAM btnState, int x, int y) override;
    void OnMouseLeave() override;
    void OnMouseWheel(UINT nFlags, short zDelta, int x, int y) override;
    void OnKeyDown(WPARAM keyValue) override;
    void OnKeyUp(WPARAM keyValue) override { (void)keyValue; }
    void OnDropFiles(WPARAM wParam) override;
    void OnContextMenuCommand(WPARAM wParam) override { (void)wParam; } // 播放器菜单直接执行 ImGui 项目
    void OnResize(UINT width, UINT height) override;
    void OnDpiChanged() override;
    void OnRequestExitOtherWindows() override {}

private:
    enum class PlaylistMode { Sequential, Reverse, Loop, Random };

    // 打开/换成另一个媒体文件（位置归零、音量保持不变）
    void startFile(const std::wstring& path);
    void adjustPlaybackVolume(int deltaPercent);
    // 拖入/选中的文件按内容决定去向：视频与音频换片、图片交接给看图窗口
    void dispatchPath(const std::wstring& path);
    void updateWindowCaption();
    void updateTaskbarProgress(bool force = false);
    // 静态画面：打开失败时的失败占位，或没有视频轨时的音频画面（播视频时什么都不画）
    void updatePlaceholder();
    // 媒体信息面板（中键 / I / Tab 切换；折行与滚动共用 jark::ui）
    void toggleInfoPanel();
    bool infoPanelVisible() const;
    bool infoPanelHit(int x, int y) const;
    bool infoPanelCloseHit(int x, int y) const;
    void drawInfoPanel();
    // 当前是不是"纯音频画面"（打开了但没有视频轨）：条带是否常驻也看它
    bool showsAudioScreen() const;
    cv::Size videoViewportSize() const;
    void updateFitView();
    // GPU 完成转换、旋转、采样和合成；CPU 帧只上传一次。
    void drawFitFrame();
    // 纯音频画面：用 ImGui 绘制频谱，静态底板不用重复上传。
    void drawAudioSpectrum();
    void drawAudioCover();
    void requestExit();
    void recordPlaybackTime(int64_t now);
    void updateCursorVisibility(int64_t now);
    void logPlaybackStatistics();
    void rebuildPlaylist(const std::wstring& path, bool refreshing = false);
    int findPlaylistIndex(const std::wstring& path) const;
    void recordPlaylistHistory(const std::wstring& path);
    void prunePlaylistHistory();
    std::pair<int, int> playlistHistoryStep(int delta) const;
    void playPlaylistItem(int index, bool recordHistory = true);
    void switchPlaylistItem(int direction);
    int randomOtherPlaylistIndex();
    int automaticNextPlaylistIndex();
    void cyclePlaylistMode();
    const char* playlistModeLabel() const;
    void togglePlaylist();
    void drawPlaylist();
    void drawPlayerContextMenu();
    void drawSubtitle();
    void ensurePlaylistItemVisible(int index);
    float playlistWidth() const;
    cv::Rect2f playlistRect() const;
    bool playlistHit(int x, int y) const;
    int playlistItemAt(int x, int y) const;
    float playlistScrollMaximum() const;
    cv::Rect2f playlistScrollTrackRect() const;
    cv::Rect2f playlistScrollThumbRect() const;
    void updatePlaylistScrollFromPointer(int y);
    cv::Rect2f controlButtonRect(int index) const;
    int controlButtonAt(int x, int y) const;
    bool controlButtonEnabled(int index) const;

    // —— 底部条带的几何（客户区坐标，全部按 uiScale 缩放）——
    float barHeight() const;
    bool barHit(int y) const;
    bool barVisible() const;
    cv::Rect2f playButtonRect() const;
    cv::Rect2f trackRect() const;
    int64_t trackValueToMs(int x) const;

    std::wstring startupPath_;
    std::wstring handoffPath_;
    std::vector<std::wstring> playlist_;
    std::vector<std::string> playlistNames_;
    std::vector<std::string> playlistLabels_;
    float playlistLabelWidth_ = -1.0f;
    float playlistLabelFontSize_ = 0.0f;
    const void* playlistLabelFont_ = nullptr;
    std::vector<bool> playlistFailed_;
    std::vector<std::wstring> playlistHistory_;
    int playlistHistoryPos_ = -1;
    int playlistCurrent_ = -1;
    int playlistSelected_ = -1;
    int playlistTemporary_ = -1;
    int pendingAutoIndex_ = -1;
    int pendingAutoAttempts_ = 0;
    PlaylistMode playlistMode_ = PlaylistMode::Sequential;
    std::mt19937 playlistRandom_{ std::random_device{}() };
    bool endHandled_ = false;
    bool showPlaylist_ = false;
    bool playlistFocused_ = false;
    bool playlistHovered_ = false;
    bool draggingPlaylistScrollbar_ = false;
    float playlistScrollbarDragOffset_ = 0.0f;
    float playlistScroll_ = 0.0f;
    int pressedControl_ = -1;
    int hoveredControl_ = -1;
    int pressedPlaylistItem_ = -1;
    int lastPlaylistClick_ = -1;
    int64_t lastPlaylistClickMs_ = 0;
    int64_t playlistNoticeUntilMs_ = 0;
    std::string playlistNotice_;
    bool playerContextMenuPending_ = false;
    bool playerContextMenuOpen_ = false;
    bool playerContextMenuOnPlaylist_ = false;
    POINT playerContextMenuPosition_{};

    jark::VideoPlayback playback_;
    // 只由 UI 线程使用；窗口销毁前清除，避免进程内交接到看图窗口时残留进度。
    Microsoft::WRL::ComPtr<ITaskbarList3> taskbar_;
    TBPFLAG taskbarState_ = TBPF_NOPROGRESS;
    int64_t taskbarPositionMs_ = -1;
    int64_t taskbarDurationMs_ = -1;
    int64_t taskbarUpdatedAtMs_ = 0;

    jark::VideoFrame frame_;         // 暂停/resize 保留完整 GPU 帧引用或 CPU 像素
    uint64_t frameToken_ = 0;        // 区分 CPU 像素地址被分配器复用的新帧
    cv::Mat placeholder_;            // 打开失败时的占位画面（Size/DPI 变化才重画）
    uint64_t coverTexture_ = 0;      // UiHost 拥有纹理，换片释放；只在封面/显示尺寸变化时上传
    int coverTextureSize_ = 0;
    uint64_t placeholderStamp_ = 0;
    jark::ViewState view_{};         // 适应窗口：名义尺寸 = 帧尺寸
    cv::Size viewFrameSize_{};       // 视图是按这个帧尺寸算的（换片/窗口变化要重算）
    int viewWinWidth_ = 0;
    int viewWinHeight_ = 0;
    cv::Size viewViewportSize_{};    // 上次适应视图时的可用显示区域（含列表/底栏排除与 DPI）
    bool placeholderDirty_ = true;
    int64_t videoFramesPresented_ = 0;
    int64_t playingTimeMs_ = 0;
    int64_t pausedTimeMs_ = 0;
    int64_t timingAtMs_ = 0;
    bool timingPlaying_ = false;

    // 媒体信息面板：是否打开、面板矩形（客户区坐标，不画时清空）与滚动位置
    bool showInfo_ = false;
    cv::Rect2f infoPanelRect_{};
    cv::Rect2f infoPanelCloseRect_{};
    bool infoPanelCloseHovered_ = false;
    float infoPanelScroll_ = 0.0f;
    float infoPanelMaxScroll_ = 0.0f;

    bool mouseInside_ = false;
    bool draggingBar_ = false;
    bool playButtonPressed_ = false;
    bool canvasPressed_ = false;     // 按下发生在画面（不在条带）上：抬起时算一次"单击画面"
    bool playButtonHovered_ = false;
    bool barShown_ = false;          // 上一帧条带是否可见（用来判断"该重画了"）
    bool windowReady_ = false;
    bool subtitleLoadWasPending_ = false;
    POINT lastCursorScreenPosition_{};
    int64_t cursorLastMovedMs_ = 0;
    bool cursorPositionValid_ = false;
    bool cursorHidden_ = false;
    // 双击画布中央 = 全屏（与看图模式同一套 10~300ms 判定）
    std::chrono::steady_clock::time_point lastClickTimestamp_{};

    int64_t volumeOsdUntilMs_ = 0;   // 音量提示的显示截止时刻（0 = 不显示）
};
