#pragma once

// 设置窗口（ImGui 版）：常规 / 文件关联 / 帮助 / 关于 四个标签页。
//
// 与旧实现相比：
//   - 界面由 ImGui 绘制（深浅两套主题、DPI 缩放、控件观感统一由 UiHost 管）；
//   - 帮助页与关于页不再贴资源图，改为文字排版与可点击链接；
//   - 不再是独立窗口线程，由主窗口的 DrawUi() 每帧驱动。

#include "FileAssociationManager.h"
#include "ImageDatabase.h"
#include "Localization.h"
#include "UiHost.h"
#include "ThumbnailService.h"
#include "UpdateService.h"
#include "jarkUtils.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <set>
#include <string>
#include <vector>

extern std::wstring_view appVersion;
extern int appVersionCode;
extern std::wstring_view RepositoryLink;
extern std::wstring_view BaiduLink;
extern std::wstring_view LanzouLink;

class SettingWindow {
public:
    static SettingWindow& instance() {
        static SettingWindow window;
        return window;
    }

    void open(int tabIndex = 0);

    void close() {
        visible_ = false;
        finishAssociateTab();
        jark::ui::UiHost::instance().requestUiFrames();
    }

    bool visible() const { return visible_; }

    bool pollAsyncChange();

    void draw();

private:
    SettingWindow() = default;

    // —— 每帧状态检查（主题/语言/ICC 变化后的副作用）——

    void applySideEffects();

    void syncAsyncSnapshot();

    // —— 常规 ——

    void drawGeneralPage();

    // 一行「标签 + 单选项」
    void drawRadioRow(UIStringId labelId, const std::vector<std::string>& options, uint32_t* value, float indent);

    // —— 文件关联 ——

    void drawAssociatePage();

    void ensureExtensionList();

    void restoreDefaultExtensions();

    void applyFileAssociations();

    void finishAssociateTab();

    // —— 帮助 ——

    void drawHelpPage();

    static void drawHelpKeys(std::string_view keys);

    static void drawHelpSection(const char* id, UIStringId title, UIStringId body);

    // 按分隔符切片（返回视图，不复制字符串）
    static std::vector<std::string_view> splitViews(std::string_view text, std::string_view separator);

    // —— 关于 ——

    void drawAboutPage();

    void drawUpdateSection();

    static std::optional<UIStringId> updateErrorStringId(jark::UpdateError error);

    // 跨看图/播放器窗口交接时 D3D11 设备会重建，按 UiHost 上下文代际自动失效旧 SRV 指针。
    void invalidateTextures() {
        aboutIcon_ = 0;
        aboutIconTried_ = false;
        aboutIconGeneration_ = 0;
    }

    // 关于页的图标纹理：第一次用到时才解码上传
    ImTextureID aboutIconTexture();

    static constexpr UIStringId kStrShowNavigator = UIStringId::ShowNavigator;
    static constexpr UIStringId kStrThumbnailCache = UIStringId::ThumbnailCache;
    static constexpr UIStringId kStrClearCache = UIStringId::ClearCache;
    static constexpr UIStringId kStrClearingCache = UIStringId::Clearing;
    static constexpr UIStringId kStrCacheCleared = UIStringId::ThumbnailCacheCleared;
    static constexpr UIStringId kStrClearCacheFailed = UIStringId::CouldNotClearCache;
    static constexpr UIStringId kStrMemoryCacheOnly = UIStringId::CacheFolderIsNot;
    static constexpr UIStringId kStrSortMode = UIStringId::SortBy;
    static constexpr UIStringId kStrSortName = UIStringId::Name;
    static constexpr UIStringId kStrSortTime = UIStringId::DateModified;
    static constexpr UIStringId kStrSortSize = UIStringId::SortByFileSize;
    static constexpr UIStringId kStrStopAtLast = UIStringId::StopAtLastImage;
    static constexpr UIStringId kStrBlackFullscreen = UIStringId::BlackBackgroundInFullscreen;
    static constexpr UIStringId kStrSmoothZoom = UIStringId::SmoothEnlargedImages; // 放大时平滑插值
    static constexpr UIStringId kStrVideoHardwareDecode = UIStringId::HardwareVideoDecoding; // 视频硬件解码
    static constexpr UIStringId kStrReverseWasdPan = UIStringId::ReverseWASDPanning;
    static constexpr UIStringId kStrNetdiskHint = UIStringId::NetdiskDistributionExtractionCode;
    static constexpr UIStringId kStrAboutIntro = UIStringId::ALightweightNativeImage;
    static constexpr UIStringId kStrAboutLicense = UIStringId::License;
    static constexpr UIStringId kStrAboutComponents = UIStringId::OpenSourceComponents;

    // 关于页的三方开源组件清单（库名不翻译）
    static constexpr std::string_view kAboutComponents =
        "OpenCV · FFmpeg · libjxl · libheif · libavif · LibRaw · Exiv2 · LunaSVG · "
        "psd_sdk · Dear ImGui · stb · QOI · libwebp2 · DirectXTex · minizip · Lepton";

    // 帮助页文案；每行用 TAB 分隔「操作 / 按键」，| 分隔可替代的输入方式。
    static constexpr UIStringId kStrHelpTitle = UIStringId::ShortcutsAndControls;
    static constexpr UIStringId kStrHelpIntro = UIStringId::FindMouseControlsAnd;
    static constexpr UIStringId kStrHelpBrowse = UIStringId::BrowseImages;
    static constexpr UIStringId kStrHelpTools = UIStringId::FilesTools;
    static constexpr UIStringId kStrHelpPlayback = UIStringId::Playback;
    static constexpr UIStringId kStrHelpMouse = UIStringId::MouseControls;
    static constexpr UIStringId kStrHelpKeyboard = UIStringId::KeyboardShortcuts;
    static constexpr UIStringId kStrHelpAnimation = UIStringId::AnimationsLivePhotos;
    static constexpr UIStringId kStrHelpPlayer = UIStringId::VideoAudioPlayer;
    static constexpr UIStringId kStrHelpMouseRows = UIStringId::ZoomAroundThePointer;
    static constexpr UIStringId kStrHelpBrowseRows = UIStringId::PreviousNextImagePgup;
    static constexpr UIStringId kStrHelpToolRows = UIStringId::OpenAFileCtrl;
    static constexpr UIStringId kStrHelpAnimationRows = UIStringId::PauseResumeAnimationK;
    static constexpr UIStringId kStrHelpPlayerRows = UIStringId::PlayPauseSpaceClick;
    static constexpr UIStringId kStrHelpBrowseTip = UIStringId::HoverAtTheBottom;
    static constexpr UIStringId kStrHelpToolsTip = UIStringId::InPrintPreviewHover;
    static constexpr UIStringId kStrHelpPlaybackTip = UIStringId::AnimationsAndLivePhotos;

    bool visible_ = false;
    bool focusRequested_ = false;
    int activeTab_ = 0;
    int focusRequestedTab_ = -1;
    int helpCategory_ = 0;

    bool lastColorManagement_ = false;
    uint32_t lastUiMode_ = 0;
    uint32_t lastSortMode_ = 0;
    uint32_t lastLanguage_ = 0;

    std::vector<std::string> allSupportExt_;
    std::set<std::string> checkedExt_;

    ImTextureID aboutIcon_ = 0;
    bool aboutIconTried_ = false;
    uint64_t aboutIconGeneration_ = 0;
    bool updateBrowserFailed_ = false;
    std::string updateTestState_, updateTestTabs_;
    uint64_t lastPolledUpdateRevision_ = 0;
    size_t lastPolledThumbEntries_ = 0;
    uint64_t lastPolledThumbBytes_ = 0;
    bool lastPolledThumbDiskAvailable_ = true;
    jark::ClearState lastPolledThumbClearState_ = jark::ClearState::Idle;
    uint64_t lastPolledThumbClearVersion_ = 0;
};
