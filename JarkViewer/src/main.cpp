#include "jarkUtils.h"

#include "BatchWindow.h"
#include "BackgroundService.h"
#include "UiHost.h"
#include "EditorWindow.h"
#include "CanvasRenderer.h"
#include "HdrImage.h"
#include "ImageResampler.h"
#include "InfoScreen.h"
#include "NavigationOverlay.h"
#include "ThumbnailService.h"
#include "DecodeProbe.h"
#include "Localization.h"
#include "MediaPlayer.h"
#include "VectorImage.h"
#include "TextRenderer.h"
#include "FormatSniffer.h"
#include "ImageDatabase.h"
#include "PackedImage.h"
#include "MappedFileReader.h"
#include "PrintWindow.h"
#include "RenameWindow.h"
#include "SettingWindow.h"
#include "VideoPlayerApp.h"

#include "D3D11App.h"
#include <future>
#include <optional>
#include <random>
#include <ppl.h>
#include <concrt.h>


std::wstring_view appName = L"JarkViewer";
std::wstring_view appVersion = L"v2.1"; // 仅作 UI 展示，更新检查不解析此字符串
constinit int appVersionCode = 20100; // 主版本*10000 + 次版本*100 + 修订版本，更新比较以此为准

std::wstring_view RepositoryLink = L"https://github.com/jark006/JarkViewer";
std::wstring_view BaiduLink = L"https://pan.baidu.com/s/1ka7p__WVw2du3mnOfqWceQ?pwd=6666"; // 密码 6666
std::wstring_view LanzouLink = L"https://jark006.lanzout.com/b0ko7mczg"; // 密码 6666


static constexpr auto generate_zoom_list() {
    // 原始缩放级别数组（2^10 到 2^22）
    constexpr std::array<int64_t, 13> base = {
        1 << 10, 1 << 11, 1 << 12, 1 << 13, 1 << 14,
        1 << 15, 1 << 16, 1 << 17, 1 << 18, 1 << 19,
        1 << 20, 1 << 21, 1 << 22
    };
    constexpr double baseScale = 1.148698354997035;// std::pow(2.0, 0.2);

    std::array<int64_t, 5 * base.size() - 4> result{};

    size_t index = 0;
    for (size_t i = 0; i < base.size(); ++i) {
        result[index++] = base[i];

        if (i < base.size() - 1) {
            result[index++] = (int64_t)(base[i] * baseScale);
            result[index++] = (int64_t)(base[i] * baseScale * baseScale);
            result[index++] = (int64_t)(base[i] * baseScale * baseScale * baseScale);
            result[index++] = (int64_t)(base[i] * baseScale * baseScale * baseScale * baseScale);
        }
    }
    return result;
}


struct CurImageParameter {
    static constexpr auto ZOOM_LIST = generate_zoom_list();
    static constexpr int64_t ZOOM_BASE = ::ZOOM_BASE; // 100%缩放

    int64_t zoomTarget;     // 设定的缩放比例
    int64_t zoomCur;        // 动画播放过程的缩放比例，动画完毕后的值等于zoomTarget
    // 当前图源的身份（每次 Init 自增）。平滑重采样块的键里要带上它：只用位图的裸指针
    // 做键时，缓存淘汰变积极之后会出现"旧图释放 → 新图正好落在同一地址 + 尺寸/视图参数
    // 全都相同"（同尺寸扫描件翻页时的缩放值就是同一个），于是复用了上一张的重采样块。
    uint64_t sourceToken = 0;
    int curFrameIdx;        // 小于0则单张静态图像，否则为动画当前帧索引
    int curFrameIdxMax;     // 若是动画则为帧数量
    int curFrameDelay;      // 当前帧延迟
    Cood slideCur, slideTarget;
    std::shared_ptr<ImageAsset> imageAssetPtr;

    vector<int64_t> zoomList;
    int zoomIndex = 0;
    int zoomIndexFix = 0;
    int zoomIndex100percent = 0;
    bool isAnimationPause = false;
    int width = 0;
    int height = 0;
    int rotation = 0; // 旋转： 0正常， 1逆90度， 2：180度， 3顺90度
    int exifRotationApplied = 0; // 本次查看期间已写入文件方向的旋转量

    CurImageParameter() {
        Init();
    }

    void Init(int winWidth = 0, int winHeight = 0) {

        ++sourceToken; // 换图（以及重排视图）都算一次图源变更，见 sourceToken 的说明
        curFrameIdx = 0;
        curFrameDelay = 0;

        slideCur = 0;
        slideTarget = 0;
        rotation = 0;
        exifRotationApplied = 0;
        isAnimationPause = false;

        if (imageAssetPtr) {
            curFrameIdxMax = imageAssetPtr->format == ImageFormat::Animated ? (int)imageAssetPtr->frames.size() - 1 : 1;

            int imageWidth = 0;
            int imageHeight = 0;
            if (imageAssetPtr->vectorSource) {
                // 矢量图以文档尺寸为基准（位图分辨率随后按缩放按需变化）
                imageWidth = imageAssetPtr->vectorSource->intrinsicWidth;
                imageHeight = imageAssetPtr->vectorSource->intrinsicHeight;
            }
            else if (imageAssetPtr->format == ImageFormat::Animated && !imageAssetPtr->frames.empty()) {
                imageWidth = imageAssetPtr->frames[0].cols;
                imageHeight = imageAssetPtr->frames[0].rows;
            }
            else {
                const cv::Size size = imageAssetPtr->imageSize();
                imageWidth = size.width;
                imageHeight = size.height;
            }

            applyViewForSize(imageWidth, imageHeight, winWidth, winHeight);
        }
        else {
            curFrameIdxMax = 0;
            applyViewForSize(0, 0, winWidth, winHeight);
        }
    }

    // 按给定名义尺寸重算缩放与居中（Init 使用图像尺寸，视频播放使用视频尺寸）
    void applyViewForSize(int imageWidth, int imageHeight, int winWidth, int winHeight) {
        width = imageWidth;
        height = imageHeight;

        if (width > 0 && height > 0 && winWidth > 0 && winHeight > 0) {
            //适应显示窗口宽高的缩放比例
            int64_t zoomFitWindow = std::min(winWidth * ZOOM_BASE / width, winHeight * ZOOM_BASE / height);
            zoomTarget = (height > winHeight || width > winWidth) ? zoomFitWindow :
                (GlobalVar::settingParameter.isOneToOnePreferred ? ZOOM_BASE : zoomFitWindow);
            zoomCur = zoomTarget;

            zoomList = std::vector<int64_t>(ZOOM_LIST.begin(), ZOOM_LIST.end());
            if (!std::ranges::binary_search(ZOOM_LIST, zoomFitWindow) || 
                zoomFitWindow < ZOOM_LIST.front() || 
                zoomFitWindow > ZOOM_LIST.back())
                zoomList.emplace_back(zoomFitWindow);
            std::sort(zoomList.begin(), zoomList.end());
            auto it = std::find(zoomList.begin(), zoomList.end(), zoomTarget);
            zoomIndex = (it != zoomList.end()) ? (int)std::distance(zoomList.begin(), it) : (int)(ZOOM_LIST.size() / 2);

            it = std::find(zoomList.begin(), zoomList.end(), zoomFitWindow);
            zoomIndexFix = (it != zoomList.end()) ? (int)std::distance(zoomList.begin(), it) : zoomIndex;
            it = std::find(zoomList.begin(), zoomList.end(), ZOOM_BASE);
            zoomIndex100percent = (it != zoomList.end()) ? (int)std::distance(zoomList.begin(), it) : zoomIndex;
        }
        else {
            zoomList = std::vector<int64_t>(ZOOM_LIST.begin(), ZOOM_LIST.end());
            zoomIndex = (int)(ZOOM_LIST.size() / 2);
            zoomIndexFix = zoomIndex;
            zoomIndex100percent = zoomIndex;
            zoomTarget = ZOOM_BASE;
            zoomCur = ZOOM_BASE;
        }
    }

    void updateZoomList(int winWidth = 0, int winHeight = 0) {
        if (winHeight == 0 || winWidth == 0 || imageAssetPtr == nullptr)
            return;

        //适应显示窗口宽高的缩放比例
        int64_t zoomFitWindow = (rotation == 0 || rotation == 2)?
            std::min(winWidth * ZOOM_BASE / width, winHeight * ZOOM_BASE / height):
            std::min(winWidth * ZOOM_BASE / height, winHeight * ZOOM_BASE / width);

        zoomList = std::vector<int64_t>(ZOOM_LIST.begin(), ZOOM_LIST.end());
        if (!std::ranges::binary_search(ZOOM_LIST, zoomFitWindow) ||
            zoomFitWindow < ZOOM_LIST.front() ||
            zoomFitWindow > ZOOM_LIST.back())
            zoomList.emplace_back(zoomFitWindow);
        else {
            if (zoomIndex >= zoomList.size())
                zoomIndex = (int)zoomList.size() - 1;
        }
        std::sort(zoomList.begin(), zoomList.end());

        auto it = std::find(zoomList.begin(), zoomList.end(), zoomFitWindow);
        zoomIndexFix = (it != zoomList.end()) ? (int)std::distance(zoomList.begin(), it) : zoomIndex;
        it = std::find(zoomList.begin(), zoomList.end(), ZOOM_BASE);
        zoomIndex100percent = (it != zoomList.end()) ? (int)std::distance(zoomList.begin(), it) : zoomIndex;
    }

    void slideTargetRotateLeft() {
        slideTarget = { slideTarget.y, -slideTarget.x };
        slideCur = slideTarget;
    }

    void slideTargetRotateRight() {
        slideTarget = { -slideTarget.y, slideTarget.x };
        slideCur = slideTarget;
    }
};


// 主窗口叠加按钮的图标资源：file/mainRes.png 是一张 200x200 的雪碧图，图标按 96DPI 设计。
// 贴图交给 ImGui 按当前 DPI 拉伸绘制（保持原有的缩放机制），这里只负责切片与上传。
class OverlayIcons {
public:
    struct Slice {
        float x, y, w, h; // 在雪碧图中的位置与尺寸（96DPI 基准）
    };

    static constexpr Slice rotateLeft{ 0.0f, 0.0f, 50.0f, 50.0f };
    static constexpr Slice rotateRight{ 50.0f, 0.0f, 50.0f, 50.0f };
    static constexpr Slice printer{ 0.0f, 50.0f, 50.0f, 50.0f };
    static constexpr Slice setting{ 50.0f, 50.0f, 50.0f, 50.0f };
    static constexpr Slice leftArrow{ 100.0f, 0.0f, 50.0f, 100.0f };
    static constexpr Slice rightArrow{ 150.0f, 0.0f, 50.0f, 100.0f };
    static constexpr Slice barPlaying{ 0.0f, 100.0f, 200.0f, 50.0f }; // 播放中：条上是暂停按钮
    static constexpr Slice barPaused{ 0.0f, 150.0f, 200.0f, 50.0f };  // 已暂停：条上是继续按钮

    // 上传雪碧图（只上传一次；贴图还没准备好时返回 0，调用方跳过绘制）
    ImTextureID texture() {
        if (texture_ == 0 && !sheet_.empty())
            texture_ = jark::ui::UiHost::instance().textureFromImage(sheet_, textureSlot);
        return texture_;
    }

    // uv 半像素内缩：放大绘制时边缘的双线性采样会掺进相邻格——播放条是亮的，
    // 会把打印/设置图标的下边缘拉出一条亮线
    static constexpr ImVec2 uv0(const Slice& slice) {
        return { (slice.x + 0.5f) / sheetWidth, (slice.y + 0.5f) / sheetHeight };
    }

    static constexpr ImVec2 uv1(const Slice& slice) {
        return { (slice.x + slice.w - 0.5f) / sheetWidth, (slice.y + slice.h - 0.5f) / sheetHeight };
    }

private:
    static constexpr float sheetWidth = 200.0f;
    static constexpr float sheetHeight = 200.0f;
    static constexpr int textureSlot = 3; // 纹理槽：1=打印预览、2=编辑画布

    static cv::Mat loadSheet() {
        auto rc = jarkUtils::GetResource(IDB_PNG_MAIN_RES, L"PNG");
        if (!rc.size || !rc.ptr)
            return {};

        cv::Mat pngData(1, static_cast<int>(rc.size), CV_8UC1, static_cast<uint8_t*>(rc.ptr));
        return cv::imdecode(pngData, cv::IMREAD_UNCHANGED);
    }

    cv::Mat sheet_ = loadSheet();
    ImTextureID texture_ = 0;
};


class JarkViewerApp : public D3D11App {
public:

    OperateQueue operateQueue;
    jark::ui::NavigationOverlay navigation;
    uint64_t navigationImageVersion = 1;
    uint64_t directoryVersion = 1;
    int homeButtonState = 0; // 主页「打开图片」按钮：0 普通 / 1 悬停 / 2 按下

    CursorPos cursorPos = CursorPos::centerArea;
    CursorPos cursorPosLast = CursorPos::centerArea;
    ShowExtraUI extraUIFlag = ShowExtraUI::none;
    bool mouseIsPressing = false;
    bool ctrlIsPressing = false;
    bool smoothShift = false;
    bool showExif = false;
    // 缩放/平移动画状态按实例保存并基于真实经过时间 dt 归一化，避免跨窗口交接残留与刷新率相关速度差异
    bool zoomAnimActive_ = false;
    double zoomAnimProgress_ = 1.0;
    int64_t zoomAnimInit_ = 0;
    int64_t zoomAnimTarget_ = 0;
    Cood slideAnimInit_{};
    Cood slideAnimTarget_{};
    std::chrono::steady_clock::time_point zoomAnimLastTick_{};
    // EXIF 面板的附加信息与滚动状态（按 sourceToken 追踪，消除裸指针 ABA 失配）
    uint64_t panelInfoToken_ = 0;
    std::array<std::array<uint32_t, 256>, 3> histogram_{};
    uint32_t histogramPeak_ = 0;
    bool histogramReady_ = false;
    std::string panelColorSpace_;
    cv::Rect2f exifPanelRect_{};
    cv::Rect2f exifPanelClose_{};
    bool exifPanelCloseHovered_ = false;
    bool exifPanelClosePressed_ = false;
    float exifPanelScroll_ = 0.0f;
    float exifPanelMaxScroll_ = 0.0f;
    uint64_t prefetchSkips_ = 0;  // 因"当前图太大"跳过邻图预取的次数（EXIF 面板要显示）
    Cood mousePos, mousePressPos;
    ImageDatabase imgDB;

    int curFileIdx = -1;         // 文件在路径列表的索引
    vector<wstring> imgFileList; // 工作目录下所有图像文件路径

    TextRenderer textDrawer;       // 给Mat绘制文字
    std::unique_ptr<jark::MediaPlayer> mediaPlayer; // 实况照片/视频的实时播放
    cv::Mat playbackFrame;                          // 播放中的当前帧
    jark::GpuVideoFrame gpuPlaybackFrame;            // 同设备硬解帧，不回读 CPU
    bool liveSoftwareFallback_ = false;
    bool liveFallbackResumePending_ = false;
    float livePlaybackVolume_ = 0.0f;
    cv::Mat gpuFallbackSource_, gpuFallbackImage_;
    jark::ViewState gpuFallbackInputView_, gpuFallbackView_;
    cv::Size gpuFallbackCanvas_;
    uint64_t gpuFallbackToken_ = 0;
    bool gpuFallbackNative_ = false;
    bool gpuFallbackPacked_ = false;
    std::future<cv::Mat> fullImageTask_;
    std::function<void(const cv::Mat&)> fullImageAction_;
    std::chrono::steady_clock::time_point fullImageStart_{};
    const ImageAsset* playedAsset = nullptr;        // 已播放过的资源（每张图只自动播一次）
    const ImageAsset* lastSeenAsset = nullptr;      // 用于检测切图
    int lastSeenFileIndex = -1;

    // 「实况」角标：贴图片左上角显示，悬停就重播并出声（主动操作，设置静音也出声）
    bool currentIsLivePhoto_ = false;
    bool liveBadgeVisible_ = false;
    bool liveBadgeHovered_ = false;
    bool liveReplaySound_ = false;
    cv::Rect2f liveBadgeRect_{};

    bool liveBadgeHit(int x, int y) const {
        return liveBadgeVisible_ &&
            x >= liveBadgeRect_.x && x < liveBadgeRect_.x + liveBadgeRect_.width &&
            y >= liveBadgeRect_.y && y < liveBadgeRect_.y + liveBadgeRect_.height;
    }

    bool exifPanelCloseHit(int x, int y) const {
        return showExif && !hidesOverlayUi() &&
            x >= exifPanelClose_.x && x < exifPanelClose_.x + exifPanelClose_.width &&
            y >= exifPanelClose_.y && y < exifPanelClose_.y + exifPanelClose_.height;
    }

    CurImageParameter curPar;
    std::chrono::steady_clock::time_point lastClickTimestamp{}, lastWinResizeTimestamp{};

    JarkViewerApp() {
        m_wndCaption = std::format(L"{} {}", appName, appVersion);
    }

    // 文字尺寸跟随窗口所在显示器的 DPI（100%:16 150%:24 200%:32）
    void updateTextDrawerScale() {
        const UINT dpi = static_cast<UINT>(std::lround(96.0f * uiScale()));
        textDrawer.setSize(dpi >= 168 ? 32 : (dpi >= 144 ? 24 : 16));
    }

    void OnDpiChanged() override {
        CancelCanvasTransition();
        updateTextDrawerScale();
        if (hasInitWinSize)
            operateQueue.push({ ActionENUM::refresh });
    }

    bool needsUiFrame() const {
        auto& ui = jark::ui::UiHost::instance();
        return contextMenuVisible() || ui.hasPendingUiFrames() || ui.wantsContinuousUiFrames();
    }

    DWORD frameWaitMilliseconds() const override {
        if (fullImageTask_.valid())
            return 0;
        if (compareMode_)
            return needsUiFrame() ? 0 : 50;
        if ((m_gpuCanvas && m_gpuCanvas->transitioning()) || pendingLoad_ || mediaPlayer || curPar.zoomCur != curPar.zoomTarget || curPar.slideCur != curPar.slideTarget ||
            (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated && !curPar.isAnimationPause))
            return 0;
        return needsUiFrame() ? 0 : 50;
    }

    ~JarkViewerApp() {
        if (frameExportThread_.joinable()) {
            frameExportThread_.request_stop();
            frameExportThread_.join();
        }
        if (fullImageTask_.valid())
            fullImageTask_.wait();
        backgroundService_.shutdown();
        BatchWindow::instance().shutdown();
        jark::ThumbnailService::instance().shutdown();
        navigation.releaseTextures();
    }

    // ---- 启动路径：首图解码与 D3D 设备创建并行 ----
    std::wstring startupFilePath_;
    std::wstring handoffPath_; // 交给播放器窗口的文件（见 initOpenFile）
    bool startupFilePrepared_ = false;
    std::chrono::steady_clock::time_point appStart_ = std::chrono::steady_clock::now();

    long long startupMs() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - appStart_).count();
    }

    void setStartupFile(std::wstring path) { startupFilePath_ = std::move(path); }

    // 退出时若想把某个文件交给"另一个窗口"打开（拖入/选中了视频），由 wWinMain 取走它
    // 换成播放器窗口。图片永远不走这条路。
    std::wstring takeHandoffPath() { return std::exchange(handoffPath_, {}); }

    bool hasPendingExifRotation() const {
        if (((curPar.rotation - curPar.exifRotationApplied) & 3) == 0 || pendingLoad_ || !curPar.imageAssetPtr ||
            curFileIdx < 0 || curFileIdx >= static_cast<int>(imgFileList.size()))
            return false;

        const ImageAsset& asset = *curPar.imageAssetPtr;
        if (asset.format != ImageFormat::Still || (asset.primaryFrame.empty() && !asset.packedImage) ||
            !asset.frames.empty() || asset.videoSource || asset.hdrImage || asset.vectorSource ||
            asset.placeholder != PlaceholderKind::None || !asset.canSaveExifRotation)
            return false;
        return true;
    }

    bool applyPendingExifRotation() {
        if (!hasPendingExifRotation())
            return true;

        const std::wstring& path = imgFileList[curFileIdx];
        std::error_code error;
        const auto currentSize = std::filesystem::file_size(path, error);
        if (error || currentSize != curPar.imageAssetPtr->exifRotationFileSize)
            return false;
        const auto currentWriteTime = std::filesystem::last_write_time(path, error);
        if (error || currentWriteTime.time_since_epoch().count() !=
            curPar.imageAssetPtr->exifRotationWriteTime)
            return false;

        std::vector<uint8_t> rewritten;
        {
            // 原子替换前释放映射；Windows 不会替换仍被不共享删除权限的句柄打开的文件。
            jark::MappedFileReader source(path);
            if (source.isEmpty() ||
                !ImageDatabase::rewriteExifOrientation(source.view(),
                    (curPar.rotation - curPar.exifRotationApplied) & 3, rewritten))
                return false;
        }

        if (!jarkUtils::writeFileAtomically(path, rewritten))
            return false;

        curPar.exifRotationApplied = curPar.rotation;

        // 当前界面仍持有旧像素；之后再次访问时必须从新方向重新解码，不能复用旧缓存。
        imgDB.clear();
        jark::ThumbnailService::instance().invalidate(path);
        return true;
    }

    void requestPendingExifRotation(std::function<void(bool)> continuation) {
        if (!hasPendingExifRotation()) {
            continuation(true);
            return;
        }
        if (rotationPromptActive_)
            return;
        rotationPromptActive_ = true;
        jark::ui::DialogService::instance().question(
            jark::ui::dialogText(UIStringWideId::Tips),
            jark::ui::dialogText(UIStringWideId::ApplyRotationBeforeLeaving),
            { jark::ui::DialogButton::Yes, jark::ui::DialogButton::No, jark::ui::DialogButton::Cancel },
            jark::ui::DialogButton::Cancel,
            [this, continuation = std::move(continuation)](jark::ui::DialogResult result) mutable {
                rotationPromptActive_ = false;
                if (result == jark::ui::DialogResult::No) {
                    continuation(true); // 放弃本次旋转并继续。
                    return;
                }
                if (result != jark::ui::DialogResult::Yes) {
                    continuation(false);
                    return;
                }
                if (applyPendingExifRotation()) {
                    continuation(true);
                    return;
                }
                jark::ui::DialogService::instance().notice(UIStringWideId::RotationApplyFailed,
                    jark::ui::DialogSeverity::Error, UIStringWideId::Error);
                continuation(false);
            });
    }

    // 窗口句柄刚创建、D3D 设备还没建：先把首图解码派发出去（只派发不等待），
    // 建 D3D 设备/交换链的几十毫秒里解码在后台线程上并行跑。等待与收尾仍由 initOpenFile 完成。
    void OnWindowCreated() override {
        imgDB.setColorManagementWindow(m_hWnd); // 显示器 ICC 靠窗口所在显示器，派发前先设好
        prepareFileList(startupFilePath_);
        if (curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size())) {
            imgDB.requestPreloadBatch({ imgFileList[curFileIdx],
                imgFileList[static_cast<size_t>(curFileIdx + 1) % imgFileList.size()] });
        }
        startupFilePrepared_ = true;
        jarkUtils::startupTraceMark("window ready, decode dispatched");
        JARK_LOG("startup: decode dispatched at {} ms (before device creation)", startupMs());
    }

    HRESULT InitWindow(HINSTANCE hInstance) {
        const HRESULT hr = D3D11App::Initialize(hInstance);
        if (FAILED(hr))
            return hr;

        if (m_pD3DDevice == nullptr)
            return E_FAIL;

        imgDB.setColorManagementWindow(m_hWnd);
        jark::ThumbnailService::instance().initialize(
            std::filesystem::path(GlobalVar::settingPath).parent_path() / L"JarkViewer.thumbnail");

        updateTextDrawerScale();
        jarkUtils::startupTraceMark("device and UI ready");

        return S_OK;
    }

    // 主页/解码失败等占位资源：不再是资源图，画面由 InfoScreen 按当前语言与主题实时绘制
    static ImageAsset placeholderAsset(PlaceholderKind kind, std::wstring detail = {}, std::string exifInfo = {}) {
        ImageAsset asset;
        asset.format = ImageFormat::Still;
        asset.placeholder = kind;
        asset.placeholderDetail = std::move(detail);
        asset.exifInfo = std::move(exifInfo);
        return asset;
    }

    bool isHomeScreen() const {
        return curPar.imageAssetPtr && curPar.imageAssetPtr->placeholder == PlaceholderKind::Home;
    }

    // 主页「打开图片」按钮命中：把客户区坐标逆变换回画布像素（考虑缩放/平移/旋转）
    bool homeButtonHit(int x, int y) const {
        if (!isHomeScreen() || curPar.imageAssetPtr->primaryFrame.empty())
            return false;

        const auto geometry = jark::imageGeometry(viewState(), { winWidth, winHeight });
        if (geometry.scale <= 0.0 || geometry.nominalSize.empty())
            return false;

        const int nominalX = static_cast<int>((x - geometry.origin.x) / geometry.scale);
        const int nominalY = static_cast<int>((y - geometry.origin.y) / geometry.scale);
        const cv::Size bitmap = curPar.imageAssetPtr->primaryFrame.size();
        cv::Point source;
        switch (curPar.rotation & 3) {
        case 1: source = { bitmap.width - 1 - nominalY, nominalX }; break;
        case 2: source = { bitmap.width - 1 - nominalX, bitmap.height - 1 - nominalY }; break;
        case 3: source = { nominalY, bitmap.height - 1 - nominalX }; break;
        default: source = { nominalX, nominalY }; break;
        }
        return jark::homeButtonRect({ winWidth, winHeight }, uiScale()).contains(source);
    }

    void setHomeButtonState(int state) {
        if (homeButtonState == state)
            return;
        homeButtonState = state;
        if (isHomeScreen()) {
            curPar.imageAssetPtr->placeholderStamp = 0; // 交给 DrawScene 按新状态重绘按钮
            markPresentRequested();
        }
    }

    void openImageFromHome() {
        wstring filePath = jarkUtils::SelectFile(m_hWnd);
        if (!filePath.empty()) {
            initOpenFile(filePath);
            operateQueue.push({ ActionENUM::refresh });
        }
    }

    // 尺寸、DPI、语言、主题或按钮状态变化时重新绘制当前占位画面。
    // 返回 0=无变化；1=仅内容变化；2=尺寸也变化（调用方需要重新 Init 视图）
    int updatePlaceholderImage() {
        ImageAsset* asset = curPar.imageAssetPtr.get();
        if (!asset || asset->placeholder == PlaceholderKind::None)
            return 0;

        const cv::Size size{ winWidth, winHeight };
        const int interaction = asset->placeholder == PlaceholderKind::Home ? homeButtonState : 0;
        const uint64_t stamp = jark::infoScreenStamp(size, uiScale(), interaction);
        if (asset->placeholderStamp == stamp)
            return 0;

        const bool sizeChanged = asset->primaryFrame.empty() || asset->primaryFrame.size() != size;
        asset->placeholderStamp = stamp;
        asset->primaryFrame = jark::renderInfoScreen(asset->placeholder, asset->placeholderDetail,
            size, uiScale(), interaction);
        return sizeChanged ? 2 : 1;
    }

    // 打开图片的前半段：清缓存、扫同目录、建列表、放占位（不碰视图状态）。
    // 启动路径在 OnWindowCreated() 里先跑这一段并派发解码，随后 initOpenFile 只消费结果；
    // 其它时机的打开由 initOpenFile 连着后半段一起跑。
    void prepareFileList(wstring filePath) {
        namespace fs = std::filesystem;

        CancelCanvasTransition();

        curFileIdx = -1;
        imgFileList.clear();
        imgDB.clear();
        homeButtonState = 0;
        stopMediaPlayback();
        updateNavigationDirectory();

        if (filePath.empty()) {
            imgFileList.emplace_back(m_wndCaption);
            curFileIdx = 0;
            imgDB.put(m_wndCaption, placeholderAsset(PlaceholderKind::Home, {}, getUIString(UIStringId::UseCtrlOOr)));
            return;
        }

        std::error_code fsError;
        fs::path fullPath = fs::absolute(filePath, fsError);
        if (fsError)
            fullPath = fs::path(filePath);
        wstring openFileName = fullPath.filename().wstring();

        auto workDir = fullPath.parent_path();
        std::error_code existsError;
        if (!workDir.empty() && fs::exists(workDir, existsError) && !existsError) {
            std::vector<std::wstring> filePaths;
            std::error_code dirError;
            for (auto it = fs::directory_iterator(workDir, fs::directory_options::skip_permission_denied, dirError);
                 !dirError && it != fs::directory_iterator();
                 it.increment(dirError)) {
                const auto& entry = *it;
                std::error_code entryError;
                if (!entry.is_regular_file(entryError) || entryError)
                    continue;

                std::wstring ext = entry.path().extension().wstring();
                if (ext.length() < 2)
                    continue;

                ext = ext.substr(1);
                std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

                if (ImageDatabase::supportExt.contains(ext) || ImageDatabase::supportRaw.contains(ext)) {
                    filePaths.emplace_back(entry.path().wstring());
                }
            }

            // 排序方式由设置决定（名称自然序 / 修改时间 / 文件大小）；先把打开的这张定位出来，
            // 排序时把它的下标一起带过去
            int index = -1;
            for (size_t i = 0; i < filePaths.size(); ++i) {
                if (fs::path(filePaths[i]).filename() == openFileName) {
                    index = static_cast<int>(i);
                    break;
                }
            }
            jarkUtils::sortImageFileList(filePaths, GlobalVar::settingParameter.sortMode, index);
            curFileIdx = index;

            for (auto& filePath : filePaths)
                imgFileList.emplace_back(std::move(filePath));
        }
        else {
            curFileIdx = -1;
        }

        if (curFileIdx < 0) { // 显式打开的文件可能没有常见后缀，仍交给加载器按内容识别。
            imgFileList.emplace_back(fullPath.wstring());
            curFileIdx = (int)imgFileList.size() - 1;

            auto dotPos = filePath.rfind(L'.');
            auto ext = wstring((dotPos != std::wstring::npos && dotPos < filePath.size() - 1) ?
                filePath.substr(dotPos + 1) : filePath);
            for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));

            // 视频文件不加占位，交给加载器当动态照片处理(仅解码前 MAX_VIDEO_FRAMES 帧)
            if (!ImageDatabase::videoExt.contains(ext)) {
                std::error_code readableError;
                const bool readable = std::filesystem::exists(fullPath, readableError) && !readableError &&
                    GetFileAttributesW(fullPath.c_str()) != INVALID_FILE_ATTRIBUTES;
                // 可读文件不能提前占住缓存，否则 requestPreload 会跳过真实解码，文件头识别也无从执行。
                if (!readable) {
                    imgDB.put(fullPath.wstring(), placeholderAsset(PlaceholderKind::FileMissing,
                        fullPath.wstring(), getUIString(UIStringId::ImageFormatNotSupported)));
                }
            }
        }
    }

    // 打开图片的后半段：请求解码（不阻塞；未就绪则主页垫底 + "加载中"浮标，
    // 就绪后由 updatePendingLoad 走 adoptCurrentImage 收尾）、刷新占位、初始化视图
    void finishOpenFile() {
        if (imgFileList.empty() || curFileIdx < 0 || curFileIdx >= static_cast<int>(imgFileList.size()))
            return;
        if (auto asset = requestCurrentImage(imgFileList[(curFileIdx + 1) % imgFileList.size()]))
            curPar.imageAssetPtr = std::move(asset);
        updatePlaceholderImage();
        curPar.Init(winWidth, winHeight);
        updateNavigationDirectory();
    }

    void initOpenFile(wstring filePath, bool rotationChecked = false) {
        // 打开另一张普通图片会替换当前视图；先处理当前图尚未应用的旋转。
        // 媒体交接本身会请求关闭窗口，由 OnRequestClose 统一询问，避免弹两次。
        if (!jark::isPlayerFile(filePath) && !rotationChecked) {
            requestPendingExifRotation([this, filePath = std::move(filePath)](bool proceed) mutable {
                if (proceed)
                    initOpenFile(std::move(filePath), true);
            });
            return;
        }

        // 视频与音频归独立播放器：看图窗口不播媒体（拖放 / Ctrl+O / 主页按钮都可能拿到），
        // 记下路径、关掉本窗口，由 wWinMain 换成播放器窗口——规则只有一个：
        // 媒体永远在播放器里播（音频只是没有画面），看图窗口里不存在"半套播放器"
        if (jark::isPlayerFile(filePath)) {
            handoffPath_ = filePath;
            JARK_LOG("看图: 媒体交给播放器窗口 {}", jarkUtils::wstringToUtf8(filePath));
            operateQueue.push({ ActionENUM::requestExit });
            return;
        }

        if (startupFilePrepared_ && filePath == startupFilePath_) {
            // 启动路径：OnWindowCreated() 已抢在 D3D 设备创建前扫描目录并派发解码。
            // 这里不能再跑前半段——imgDB.clear() 会把在途解码作废——直接等结果收尾。
            startupFilePrepared_ = false;
            finishOpenFile();
            jarkUtils::startupTraceMark("open handled");
            JARK_LOG("startup: open handled at {} ms", startupMs());
            return;
        }

        prepareFileList(std::move(filePath));
        finishOpenFile();
    }

    inline void handleAnimationControl(int x, int y) {
        // 按钮ID  0:上一帧  1:暂停/继续  2:下一帧  3:保存该帧（宽度按 DPI 缩放，与播放条资源图一致）
        int buttonIdx = (x + dp(100) - winWidth / 2) / dp(50);
        if (buttonIdx < 0 || 3 < buttonIdx || !curPar.imageAssetPtr || curPar.imageAssetPtr->format != ImageFormat::Animated)
            return;

        if (curPar.isAnimationPause) {
            switch (buttonIdx) {
            case 0: {
                if (--curPar.curFrameIdx < 0)
                    curPar.curFrameIdx = curPar.curFrameIdxMax;
                operateQueue.push({ ActionENUM::refresh });
            }break;
            case 1: {
                curPar.isAnimationPause = !curPar.isAnimationPause;
                operateQueue.push({ ActionENUM::refresh });
            }break;
            case 2: {
                if (++curPar.curFrameIdx > curPar.curFrameIdxMax)
                    curPar.curFrameIdx = 0;
                operateQueue.push({ ActionENUM::refresh });
            }break;
            case 3: {
                auto [filePath, isJPG] = jarkUtils::saveImageDialogW(getUIStringW(UIStringWideId::SaveTheCurrentFrame).c_str(), m_hWnd);
                if (filePath.length() <= 2)
                    break;

                cv::Mat img = currentSourceImage();
                if (img.empty())
                    break;

                // JPG 不支持透明通道：先按白底合成再编码，避免透明区域发黑或失真；统一走原子写。
                cv::Mat toEncode = img;
                if (isJPG && img.type() == CV_8UC4) {
                    cv::Mat bgr(img.size(), CV_8UC3);
                    for (int row = 0; row < img.rows; ++row) {
                        const auto* src = img.ptr<cv::Vec4b>(row);
                        auto* dst = bgr.ptr<cv::Vec3b>(row);
                        for (int col = 0; col < img.cols; ++col) {
                            const int a = src[col][3];
                            const int inv = 255 - a;
                            dst[col][0] = static_cast<uchar>((src[col][0] * a + 255 * inv + 127) / 255);
                            dst[col][1] = static_cast<uchar>((src[col][1] * a + 255 * inv + 127) / 255);
                            dst[col][2] = static_cast<uchar>((src[col][2] * a + 255 * inv + 127) / 255);
                        }
                    }
                    toEncode = std::move(bgr);
                }

                std::vector<uchar> buffer;
                const bool ok = cv::imencode(isJPG ? ".jpg" : ".png", toEncode, buffer) &&
                    jarkUtils::writeFileAtomically(filePath, { buffer.data(), buffer.size() });
                if (!ok) {
                    jark::ui::DialogService::instance().error(
                        jark::ui::dialogText(UIStringWideId::Error),
                        jarkUtils::wstringToUtf8(filePath));
                }
            }break;
            }
        }
        else {
            if (buttonIdx == 1) {
                curPar.isAnimationPause = !curPar.isAnimationPause;
                operateQueue.push({ ActionENUM::refresh });
            }
        }
    }

    void syncNavigation() {
        const bool hasImage = curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size()) &&
            imgFileList[curFileIdx] != m_wndCaption;
        // blocked=true 会把浮层整个停用（不画、也不吃鼠标）：幻灯片播放期间与"有二级窗口/
        // 没图"同一种状态
        navigation.sync(viewState(), { winWidth, winHeight }, uiScale(),
            GlobalVar::settingParameter.showNavigator,
            anyWindowVisible() || !hasImage || hidesOverlayUi(),
            navigationImageVersion, curFileIdx);
    }

    void updateNavigationDirectory(bool imageChanged = true) {
        ++directoryVersion;
        if (imageChanged)
            ++navigationImageVersion;
        navigation.setDirectory(imgFileList.size() == 1 && imgFileList[0] == m_wndCaption
            ? std::vector<std::wstring>{} : imgFileList, curFileIdx);
    }

    static unsigned pointerButton(WPARAM message) {
        if (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP) return 1;
        if (message == WM_RBUTTONDOWN || message == WM_RBUTTONUP) return 2;
        if (message == WM_MBUTTONDOWN || message == WM_MBUTTONUP) return 4;
        return 8;
    }

    bool applyNavigationEvent(const jark::ui::NavigationOverlay::Event& event) {
        if (event.redraw)
            markPresentRequested();
        if (event.handled) {
            extraUIFlag = ShowExtraUI::none;
            cursorPosLast = cursorPos = CursorPos::centerArea;
        }
        // 鸟瞰面板右上角的 ✕：收起鸟瞰图，等同取消设置里的「显示鸟瞰图」勾选（随退出统一写盘）
        if (event.closeNavigator)
            GlobalVar::settingParameter.showNavigator = false;
        if (event.selected >= 0 && event.selected != curFileIdx)
            operateQueue.push({ ActionENUM::jumpToImage, event.selected, 0, directoryVersion });
        if (event.slide)
            operateQueue.push({ ActionENUM::navigateImage, event.slide->x, event.slide->y, navigationImageVersion });
        return event.handled;
    }

    bool OnMouseRelease(WPARAM button, int x, int y, WPARAM state) override {
        const auto event = navigation.mouseUp(pointerButton(button));
        if (event.handled) {
            mouseIsPressing = false;
            applyNavigationEvent(event);
            applyNavigationEvent(navigation.mouseMove({ x, y }, false));
            return true;
        }
        if (button == WM_LBUTTONUP)
            mouseIsPressing = false; // 即使这次抬起被二级窗口拦截，也结束旧的画布拖动
        return false;
    }

    void OnPointerCancel() override {
        compareDragging_ = false;
        navigation.cancel();
        setHomeButtonState(0);
        mouseIsPressing = false;
        exifPanelClosePressed_ = false;
        exifPanelCloseHovered_ = false;
        ctrlIsPressing = false;
        extraUIFlag = ShowExtraUI::none;
        cursorPosLast = cursorPos = CursorPos::centerArea;
        markPresentRequested();
    }

    void OnMouseDown(WPARAM btnState, int x, int y, WPARAM wParam) override {
        if (compareMode_) {
            const int slot = compareSlotAt(x, y);
            if (slot >= 0)
                compareSelected_ = slot;
            if (btnState == WM_RBUTTONDOWN) {
                openContextMenu(x, y);
                return;
            }
            if (btnState == WM_LBUTTONDOWN && slot >= 0) {
                compareDragging_ = true;
                compareLastPointer_ = { x, y };
                SetCapture(m_hWnd);
            }
            return;
        }
        syncNavigation();
        if (!mouseIsPressing && applyNavigationEvent(navigation.mouseDown({ x, y }, pointerButton(btnState))))
            return;
        if (btnState == WM_LBUTTONDOWN && exifPanelCloseHit(x, y)) {
            exifPanelClosePressed_ = true;
            showExif = false;
            exifPanelRect_ = {};
            exifPanelClose_ = {};
            exifPanelCloseHovered_ = false;
            markPresentRequested();
            return;
        }
        // 按下前重算旧按钮命中，不能依赖上一条 mousemove 的位置。
        OnMouseMove(btnState, x, y);

        // 「实况」角标消费自己的左键按下（悬停已经触发重播），不进入画布拖动/双击全屏
        if ((uint64_t)btnState == WM_LBUTTONDOWN && liveBadgeHit(x, y))
            return;

        switch ((uint64_t)btnState)
        {
        case WM_LBUTTONDOWN: {//左键
            if (isHomeScreen() && homeButtonHit(x, y)) { // 主页「打开图片」按钮：按下并显示按压态
                setHomeButtonState(2);
                return;
            }
            if (cursorPos == CursorPos::centerArea) {
                auto now = std::chrono::steady_clock::now();
                auto elapsed = duration_cast<std::chrono::milliseconds>(now - lastClickTimestamp).count();
                lastClickTimestamp = now;

                if (10 < elapsed && elapsed < 300) { // 10 ~ 300 ms
                    jarkUtils::ToggleFullScreen(m_hWnd);
                }
                else {
                    mouseIsPressing = true;
                }
            }

            mousePressPos = { x, y };

            if (cursorPos == CursorPos::leftEdge)
                operateQueue.push({ ActionENUM::preImg });
            else if (cursorPos == CursorPos::rightEdge)
                operateQueue.push({ ActionENUM::nextImg });
            else if (cursorPos == CursorPos::leftUp)
                operateQueue.push({ ActionENUM::rotateLeft });
            else if (cursorPos == CursorPos::rightUp)
                operateQueue.push({ ActionENUM::rotateRight });
            else if (cursorPos == CursorPos::leftDown)
                operateQueue.push({ ActionENUM::printImage });
            else if (cursorPos == CursorPos::rightDown)
                operateQueue.push({ ActionENUM::setting, 0 });
            else if (cursorPos == CursorPos::centerTop) {
                handleAnimationControl(x, y);
            }
            return;
        }

        case WM_RBUTTONDOWN: {//右键
            return;
        }

        case WM_MBUTTONDOWN: {//中键
            operateQueue.push({ ActionENUM::toggleExif });
            return;
        }

        case WM_XBUTTONDOWN: {//侧键
            WORD xButton = GET_XBUTTON_WPARAM(wParam);
            if (xButton == XBUTTON1) {
                operateQueue.push({ ActionENUM::nextImg });
            }
            else if (xButton == XBUTTON2) {
                operateQueue.push({ ActionENUM::preImg });
            }
            return;
        }

        default: {
            JARK_LOG("{} KeyValue: 0x{:04x}", __FUNCTION__, (uint64_t)btnState);
        }break;
        }
    }

    void OnMouseUp(WPARAM btnState, int x, int y, WPARAM wParam) override {
        if (compareMode_) {
            if (btnState == WM_LBUTTONUP) {
                compareDragging_ = false;
                if (GetCapture() == m_hWnd)
                    ReleaseCapture();
                markPresentRequested();
            }
            return;
        }
        switch ((uint64_t)btnState)
        {
        case WM_LBUTTONUP: {//左键
            if (exifPanelClosePressed_) {
                exifPanelClosePressed_ = false;
                return;
            }
            mouseIsPressing = false;
            if (homeButtonState == 2) { // 主页按钮：在按钮内抬起才算点击，等同 Ctrl+O
                const bool inside = homeButtonHit(x, y);
                setHomeButtonState(inside ? 1 : 0);
                if (inside)
                    openImageFromHome();
                return;
            }
            operateQueue.push({ ActionENUM::refresh });
            return;
        }

        case WM_RBUTTONUP: {//右键：只弹右键菜单（退出走 Ctrl+W / ESC / 菜单项）
            // WM_CONTEXTMENU 的 lParam 约定为屏幕坐标；WndProc 再转回客户区定位 Popup。
            POINT point{ x, y };
            ClientToScreen(m_hWnd, &point);
            PostMessageW(m_hWnd, WM_CONTEXTMENU, 0, MAKELPARAM(point.x, point.y));
            return;
        }

        case WM_MBUTTONUP: {//中键
            return;
        }

        case WM_XBUTTONUP: {//侧键
            //WORD xButton = GET_XBUTTON_WPARAM(wParam);
            //if (xButton == XBUTTON1){}
            //else if (xButton == XBUTTON2){}
            return;
        }

        default: {
            JARK_LOG("{} KeyValue: 0x{:04x}", __FUNCTION__, (uint64_t)btnState);
        }break;
        }
    }

    void OnMouseMove(WPARAM btnState, int x, int y) override {
        if (compareMode_) {
            const int slot = compareSlotAt(x, y);
            if (!compareDragging_ && slot >= 0 && slot != compareSelected_) {
                compareSelected_ = slot;
                markPresentRequested();
            }
            if (compareDragging_ && compareSelected_ >= 0 && compareSelected_ < static_cast<int>(compareSlots_.size())) {
                const int dx = x - compareLastPointer_.x;
                const int dy = y - compareLastPointer_.y;
                compareLastPointer_ = { x, y };
                const cv::Rect rect = compareRects_[compareSelected_];
                if (!rect.empty() && !compareImageSizes_[compareSelected_].empty()) {
                    compareCenter_ = jark::comparisonPanCenter(compareCenter_, compareImageSizes_[compareSelected_],
                        compareSlots_[compareSelected_].rotation, rect.size(), compareZoom_, { dx, dy });
                    markPresentRequested();
                }
            }
            return;
        }
        mousePos = { x, y };
        syncNavigation();
        if (applyNavigationEvent(navigation.mouseMove({ x, y }, mouseIsPressing)))
            return;

        const bool overExifClose = exifPanelCloseHit(x, y);
        if (exifPanelCloseHovered_ != overExifClose) {
            exifPanelCloseHovered_ = overExifClose;
            markPresentRequested();
        }

        // 「实况」角标悬停：进入的瞬间重播并出声（悬停本身就是"想听"的主动操作，设置静音也出声）
        const bool overBadge = liveBadgeHit(x, y);
        if (overBadge != liveBadgeHovered_) {
            liveBadgeHovered_ = overBadge;
            markPresentRequested(); // 高亮反馈/擦除
            if (overBadge && currentIsLivePhoto_ && curPar.imageAssetPtr && curPar.imageAssetPtr->videoSource) {
                stopMediaPlayback();
                playedAsset = nullptr;   // 从头再播
                liveReplaySound_ = true; // 这次出声
                operateQueue.push({ ActionENUM::refresh });
            }
        }

        if (isHomeScreen()) { // 主页「打开图片」按钮的悬停/按下反馈
            const int desired = homeButtonHit(x, y)
                ? (homeButtonState == 2 && mouseIsPressing ? 2 : 1) : 0;
            setHomeButtonState(desired);
        }

        const int edgeWidth = dp(50);   // 悬停热区宽度按 DPI 缩放，与按钮资源图一致
        const int edgeHeight = dp(50);
        const int centerTopWidth = dp(100);

        if (mouseIsPressing) {
            cursorPos = CursorPos::centerArea;
        }
        else {
            if (winWidth >= dp(500)) {
                if (0 <= x && x < edgeWidth) {
                    if (0 <= y && y < (winHeight / 4)) {
                        cursorPos = CursorPos::leftUp;
                    }
                    else if ((winHeight / 4) <= y && y < (winHeight * 3 / 4)) {
                        cursorPos = CursorPos::leftEdge;
                    }
                    else if ((winHeight * 3 / 4) <= y && y < (winHeight)) {
                        cursorPos = CursorPos::leftDown;
                    }
                }
                else if (((winWidth - edgeWidth) < x && x <= winWidth)) {
                    if (0 <= y && y < (winHeight / 4)) {
                        cursorPos = CursorPos::rightUp;
                    }
                    else if ((winHeight / 4) <= y && y < (winHeight * 3 / 4)) {
                        cursorPos = CursorPos::rightEdge;
                    }
                    else if ((winHeight * 3 / 4) <= y && y < (winHeight)) {
                        cursorPos = CursorPos::rightDown;
                    }
                }
                else {
                    cursorPos = CursorPos::centerArea;
                }
            }
            else {
                if (0 <= x && x < (winWidth / 4)) {
                    if (0 <= y && y < (winHeight / 4)) {
                        cursorPos = CursorPos::leftUp;
                    }
                    else if ((winHeight / 4) <= y && y < (winHeight * 3 / 4)) {
                        cursorPos = CursorPos::leftEdge;
                    }
                    else if ((winHeight * 3 / 4) <= y && y < (winHeight)) {
                        cursorPos = CursorPos::leftDown;
                    }
                }
                else if ((winWidth * 3 / 4) < x && x <= winWidth) {
                    if (0 <= y && y < (winHeight / 4)) {
                        cursorPos = CursorPos::rightUp;
                    }
                    else if ((winHeight / 4) <= y && y < (winHeight * 3 / 4)) {
                        cursorPos = CursorPos::rightEdge;
                    }
                    else if ((winHeight * 3 / 4) <= y && y < (winHeight)) {
                        cursorPos = CursorPos::rightDown;
                    }
                }
                else {
                    cursorPos = CursorPos::centerArea;
                }
            }

            if (y < edgeHeight && abs(x - winWidth / 2) < centerTopWidth) {
                cursorPos = CursorPos::centerTop;
            }
        }

        if (cursorPosLast != cursorPos) {
            const ShowExtraUI previousExtraUI = extraUIFlag;
            switch (cursorPos)
            {
            case CursorPos::leftUp:
                extraUIFlag = ShowExtraUI::rotateLeftButton;
                break;

            case CursorPos::leftDown:
                extraUIFlag = ShowExtraUI::printer;
                break;

            case CursorPos::leftEdge:
                extraUIFlag = ShowExtraUI::leftArrow;
                break;

            case CursorPos::centerTop:
                extraUIFlag = (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated)
                    ? ShowExtraUI::animationBar : ShowExtraUI::none;
                break;

            case CursorPos::centerArea:
                extraUIFlag = ShowExtraUI::none;
                break;

            case CursorPos::rightEdge:
                extraUIFlag = ShowExtraUI::rightArrow;
                break;

            case CursorPos::rightDown:
                extraUIFlag = ShowExtraUI::setting;
                break;

            case CursorPos::rightUp:
                extraUIFlag = ShowExtraUI::rotateRightButton;
                break;
            }

            cursorPosLast = cursorPos;
            // 浮层显隐不改变图像纹理：仅排画布 refresh 会被 GPU 按需呈现跳过，
            // 尤其是 uiVisible 仍为 false 的首次悬停。直接请求一帧界面并复用现有画布。
            if (previousExtraUI != extraUIFlag)
                markPresentRequested();
        }

        if (mouseIsPressing) {
            auto slideDelta = mousePos - mousePressPos;
            mousePressPos = mousePos;
            operateQueue.push({ ActionENUM::slide, slideDelta.x, slideDelta.y });
        }
    }

    void OnMouseLeave() override {
        navigation.mouseLeave();
        mousePos = { -1, -1 };
        exifPanelCloseHovered_ = false;
        setHomeButtonState(0);
        liveBadgeHovered_ = false;
        cursorPosLast = cursorPos = CursorPos::centerArea;
        extraUIFlag = ShowExtraUI::none;
        if (GetCapture() != m_hWnd)
            mouseIsPressing = false;
        markPresentRequested();
    }

    void OnMouseWheel(UINT nFlags, short zDelta, int x, int y) override {
        POINT clientPoint{ x, y };
        ScreenToClient(m_hWnd, &clientPoint);
        if (compareMode_) {
            const int slot = compareSlotAt(clientPoint.x, clientPoint.y);
            if (slot >= 0)
                compareSelected_ = slot;
            const double oldZoom = compareZoom_;
            const double factor = zDelta > 0 ? 1.2 : (1.0 / 1.2);
            compareZoom_ = std::clamp(compareZoom_ * std::pow(factor,
                static_cast<double>((std::max)(1, std::abs(zDelta) / WHEEL_DELTA))), 0.05, 64.0);
            if (slot >= 0 && slot < static_cast<int>(compareSlots_.size()) && oldZoom > 0.0) {
                const cv::Rect rect = compareRects_[slot];
                cv::Size size = compareImageSizes_[slot];
                if (compareSlots_[slot].rotation & 1)
                    std::swap(size.width, size.height);
                if (!rect.empty() && size.width > 0 && size.height > 0) {
                    const double fit = (std::min)(rect.width / static_cast<double>(size.width),
                        rect.height / static_cast<double>(size.height));
                    const double oldScale = fit * oldZoom;
                    const double newScale = fit * compareZoom_;
                    const double offsetX = clientPoint.x - (rect.x + rect.width / 2.0);
                    const double offsetY = clientPoint.y - (rect.y + rect.height / 2.0);
                    const double anchorX = compareCenter_.x + offsetX / (size.width * oldScale);
                    const double anchorY = compareCenter_.y + offsetY / (size.height * oldScale);
                    compareCenter_.x = std::clamp(anchorX - offsetX / (size.width * newScale), 0.0, 1.0);
                    compareCenter_.y = std::clamp(anchorY - offsetY / (size.height * newScale), 0.0, 1.0);
                    compareCenter_ = jark::comparisonPanCenter(compareCenter_, compareImageSizes_[slot],
                        compareSlots_[slot].rotation, rect.size(), compareZoom_, {});
                }
            }
            markPresentRequested();
            return;
        }
        syncNavigation();
        if (applyNavigationEvent(navigation.mouseWheel({ clientPoint.x, clientPoint.y }, zDelta)))
            return;

        // EXIF 面板内的滚轮只滚面板内容，不穿透成画布缩放
        if (showExif && !hidesOverlayUi() &&
            static_cast<float>(clientPoint.x) >= exifPanelRect_.x &&
            static_cast<float>(clientPoint.x) < exifPanelRect_.x + exifPanelRect_.width &&
            static_cast<float>(clientPoint.y) >= exifPanelRect_.y &&
            static_cast<float>(clientPoint.y) < exifPanelRect_.y + exifPanelRect_.height) {
            exifPanelScroll_ -= zDelta / static_cast<float>(WHEEL_DELTA) * dp(66);
            exifPanelScroll_ = (std::clamp)(exifPanelScroll_, 0.0f, exifPanelMaxScroll_);
            markPresentRequested();
            return;
        }

        // 滚轮自带坐标，直接当成最新鼠标位置：锚在光标下那一点缩放，也免去"窗口刚移动/
        // 刚聚焦、还没收到 WM_MOUSEMOVE 时用旧坐标"的问题
        mousePos = { clientPoint.x, clientPoint.y };

        switch (cursorPos)
        {
        case CursorPos::centerArea:
            operateQueue.push({ zDelta < 0 ? ActionENUM::zoomOut : ActionENUM::zoomIn,
                clientPoint.x, clientPoint.y });
            break;

        case CursorPos::leftEdge:
        case CursorPos::rightEdge:
            operateQueue.push({ zDelta < 0 ? ActionENUM::nextImg : ActionENUM::preImg });
            break;

        case CursorPos::leftDown:
        case CursorPos::rightDown:
            break;

        case CursorPos::leftUp:
        case CursorPos::rightUp:
            operateQueue.push({ zDelta < 0 ? ActionENUM::rotateRight : ActionENUM::rotateLeft });
            break;
        }
    }

    void OnKeyDown(WPARAM keyValue) override {
        if (compareMode_) {
            if (keyValue == VK_ESCAPE) {
                leaveCompareMode();
                return;
            }
            if (keyValue == VK_DELETE) {
                removeSelectedCompareImage();
                return;
            }
            if ((GetKeyState(VK_CONTROL) & 0x8000) && keyValue == 'O') {
                addComparisonPaths(jarkUtils::SelectFiles(m_hWnd));
                return;
            }
            return;
        }
        if (ctrlIsPressing) {
            switch (keyValue)
            {
            case 'O': { // Ctrl + O  打开图片
                wstring filePath = jarkUtils::SelectFile(m_hWnd);
                if (!filePath.empty()) {
                    initOpenFile(filePath);
                    operateQueue.push({ ActionENUM::refresh });
                }
                ctrlIsPressing = false; // 上面弹出窗口导致收不到CTRL键释放的消息
            }break;

            case 'B': { // Ctrl + B 批量处理
                operateQueue.push({ ActionENUM::batchProcess });
                ctrlIsPressing = false; // 上面弹出窗口导致收不到CTRL键释放的消息
            }break;

            case 'E': { // Ctrl + E 图像编辑与标注
                operateQueue.push({ ActionENUM::editImage });
                ctrlIsPressing = false; // 上面弹出窗口导致收不到CTRL键释放的消息
            }break;

            case 'S': { // Ctrl + S  动图或实况图视频 批量保存每一帧到png图片
                if (!curPar.imageAssetPtr || curFileIdx < 0 || curFileIdx >= static_cast<int>(imgFileList.size()))
                    break;
                auto& frames = curPar.imageAssetPtr->frames;
                if (frames.empty())
                    break;

                const auto imageAsset = curPar.imageAssetPtr;
                const auto sourcePath = imgFileList[curFileIdx];
                const auto saveFrames = [this, sourcePath, imageAsset] {
                    if (frameExportThread_.joinable()) {
                        frameExportThread_.request_stop();
                        frameExportThread_.join();
                    }
                    frameExportThread_ = std::jthread([](std::stop_token stopToken, std::wstring filePath, std::shared_ptr<ImageAsset> imageAssetPtr) {
                        if (!imageAssetPtr)
                            return;
                        const auto& frames = imageAssetPtr->frames;
                        auto dotIdx = filePath.find_last_of(L'.');
                        const auto slashIdx = filePath.find_last_of(L"\\/");
                        if (dotIdx == std::wstring::npos || (slashIdx != std::wstring::npos && dotIdx < slashIdx))
                            dotIdx = filePath.size();
                        const std::wstring prefix = filePath.substr(0, dotIdx);

                        for (size_t i = 0; i < frames.size() && !stopToken.stop_requested(); ++i) {
                            if (frames[i].empty())
                                continue;
                            std::vector<uchar> buffer;
                            try {
                                if (cv::imencode(".png", frames[i], buffer)) {
                                    const std::wstring outPath = std::format(L"{}_{:04d}.png", prefix, i + 1);
                                    if (!jarkUtils::writeFileAtomically(outPath, { buffer.data(), buffer.size() }))
                                        JARK_LOG("批量导帧原子写失败: {}", jarkUtils::wstringToUtf8(outPath));
                                }
                            }
                            catch (const std::exception& e) {
                                JARK_LOG("批量导帧异常: {}", e.what());
                            }
                        }
                    }, sourcePath, imageAsset);
                };
                jark::ui::DialogService::instance().question(
                    jark::ui::dialogText(UIStringWideId::SaveEachFrameTo),
                    jarkUtils::wstringToUtf8(std::format(L"{}{}", getUIStringW(UIStringWideId::BatchSaveEachFrames).c_str(), frames.size())),
                    { jark::ui::DialogButton::Yes, jark::ui::DialogButton::No }, jark::ui::DialogButton::Yes,
                    [saveFrames](jark::ui::DialogResult result) { if (result == jark::ui::DialogResult::Yes) saveFrames(); });
                ctrlIsPressing = false; // 上面弹出窗口导致收不到CTRL键释放的消息
            }break;

            case 'C': { // Ctrl + C  复制到剪贴板
                copyCurrentImage();
                ctrlIsPressing = false;
            }break;

            case 'P': { // Ctrl + P 打印
                operateQueue.push({ ActionENUM::printImage });
                ctrlIsPressing = false;
            }break;

            case 'W': { // Ctrl + W 退出
                operateQueue.push({ ActionENUM::requestExit });
                ctrlIsPressing = false;
            }break;

            case 'R': { // Ctrl + R 重命名当前图片
                operateQueue.push({ ActionENUM::renameImage });
                ctrlIsPressing = false; // 重命名窗口会接管焦点，主窗口收不到 CTRL 释放消息。
            }break;

            default: {
                // 没绑定的组合键：顺手清掉状态。界面窗口会吃掉 CTRL 释放消息，
                // 不清的话后续所有按键都会被当成“按住 Ctrl 的组合键”而失灵。
                ctrlIsPressing = false;
            }break;
            }
        }
        else {
            // 只反转看图窗口的 WASD 位移，保留各轴边界与旋转后的尺寸计算。
            const int panStep = ((winHeight + winWidth) / 16) *
                (GlobalVar::settingParameter.reverseWasdPan ? -1 : 1);
            switch (keyValue)
            {

            case 'J': { // 上一帧
                if (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated && curPar.isAnimationPause) {
                    curPar.curFrameIdx--;
                    if (curPar.curFrameIdx < 0)
                        curPar.curFrameIdx = curPar.curFrameIdxMax;
                    operateQueue.push({ ActionENUM::refresh });
                }
            }break;

            case 'K': { // 动图 暂停/继续
                if (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated) {
                    curPar.isAnimationPause = !curPar.isAnimationPause;
                    operateQueue.push({ ActionENUM::refresh });
                }
            }break;

            case 'L': { // 下一帧
                if (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated && curPar.isAnimationPause) {
                    curPar.curFrameIdx++;
                    if (curPar.curFrameIdx > curPar.curFrameIdxMax)
                        curPar.curFrameIdx = 0;
                    operateQueue.push({ ActionENUM::refresh });
                }
            }break;

            case VK_CONTROL: {
                ctrlIsPressing = true;
            }break;

            case 'C': { // 复制图像信息到剪贴板
                if (curPar.imageAssetPtr)
                    jarkUtils::copyToClipboard(jarkUtils::utf8ToWstring(curPar.imageAssetPtr->exifInfo));
            }break;

            case 'F':
            case VK_F11: {
                jarkUtils::ToggleFullScreen(m_hWnd);
            }break;

            case 'P': { // 幻灯片播放开关
                operateQueue.push({ ActionENUM::slideshow });
            }break;

            case 'Q': {
                operateQueue.push({ ActionENUM::rotateLeft });
            }break;

            case 'E': {
                operateQueue.push({ ActionENUM::rotateRight });
            }break;

            case 'W': {
                const int newTargetYMax = (int)(((curPar.rotation == 0 or curPar.rotation == 2) ?
                    curPar.height : curPar.width) * curPar.zoomTarget / 2 / curPar.ZOOM_BASE);
                int newTargetY = curPar.slideTarget.y + panStep;
                newTargetY = std::clamp(newTargetY, -newTargetYMax, newTargetYMax);
                curPar.slideTarget.y = newTargetY;
                smoothShift = true;
            }break;

            case 'S': {
                const int newTargetYMax = (int)(((curPar.rotation == 0 or curPar.rotation == 2) ?
                    curPar.height : curPar.width) * curPar.zoomTarget / 2 / curPar.ZOOM_BASE);
                int newTargetY = curPar.slideTarget.y - panStep;
                newTargetY = std::clamp(newTargetY, -newTargetYMax, newTargetYMax);
                curPar.slideTarget.y = newTargetY;
                smoothShift = true;
            }break;

            case 'A': {
                const int newTargetXMax = (int)(((curPar.rotation == 0 || curPar.rotation == 2) ?
                    curPar.width : curPar.height) * curPar.zoomTarget / 2 / curPar.ZOOM_BASE);
                int newTargetX = curPar.slideTarget.x + panStep;
                newTargetX = std::clamp(newTargetX, -newTargetXMax, newTargetXMax);
                curPar.slideTarget.x = newTargetX;
                smoothShift = true;
            }break;

            case 'D': {
                const int newTargetXMax = (int)(((curPar.rotation == 0 || curPar.rotation == 2) ?
                    curPar.width : curPar.height) * curPar.zoomTarget / 2 / curPar.ZOOM_BASE);
                int newTargetX = curPar.slideTarget.x - panStep;
                newTargetX = std::clamp(newTargetX, -newTargetXMax, newTargetXMax);
                curPar.slideTarget.x = newTargetX;
                smoothShift = true;
            }break;

            case VK_OEM_PLUS:
            case VK_ADD:
            case VK_UP: {
                // 方向键与加减键以窗口客户区中心为锚点，由绘制时的视图状态计算偏移。
                operateQueue.push({ ActionENUM::zoomIn, kActionPointNone, kActionPointNone });
            }break;

            case VK_OEM_MINUS:
            case VK_SUBTRACT:
            case VK_DOWN: {
                operateQueue.push({ ActionENUM::zoomOut, kActionPointNone, kActionPointNone });
            }break;

            case '5':
            case VK_NUMPAD5: {
                operateQueue.push({ ActionENUM::zoomFix });
            }break;

            case VK_OEM_4: // [
            case VK_PRIOR:
            case VK_LEFT: {
                operateQueue.push({ ActionENUM::preImg });
            }break;

            case VK_OEM_6: // ]
            case VK_NEXT:
            case VK_RIGHT: {
                operateQueue.push({ ActionENUM::nextImg });
            }break;

            case VK_HOME: {
                operateQueue.push({ ActionENUM::firstImg });
            }break;

            case VK_END: {
                operateQueue.push({ ActionENUM::finalImg });
            }break;

            case VK_SPACE: {
                if (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Still && !curPar.imageAssetPtr->frames.empty()) {
                    curPar.imageAssetPtr->format = ImageFormat::Animated;
                    curPar.Init(winWidth, winHeight);
                    operateQueue.push({ ActionENUM::refresh });
                }
                else if (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated) {
                    curPar.isAnimationPause = !curPar.isAnimationPause;
                    operateQueue.push({ ActionENUM::refresh });
                }
                else if (curPar.imageAssetPtr && currentIsLivePhoto_ && curPar.imageAssetPtr->videoSource &&
                    !curPar.imageAssetPtr->videoSource->data.empty()) {
                    // 实况照片：播放中按空格马上切回静态图；正在显示静态图则从头播放（主动操作，出声）
                    if (mediaPlayer) {
                        JARK_LOG("实况播放手动停止，切回静态图");
                        stopMediaPlayback();
                        playedAsset = curPar.imageAssetPtr.get(); // 手动停止后不再自动续播
                        liveReplaySound_ = false;
                        curPar.Init(winWidth, winHeight); // 恢复静态图的名义尺寸与适应缩放
                    }
                    else {
                        playedAsset = nullptr;
                        liveReplaySound_ = true;
                    }
                    operateQueue.push({ ActionENUM::refresh });
                }
                else {
                    operateQueue.push({ ActionENUM::nextImg });
                }
            }break;

            case VK_TAB:
            case 'I': {
                operateQueue.push({ ActionENUM::toggleExif });
            }break;

            case VK_F1: {
                operateQueue.push({ ActionENUM::setting, 2 });
            }break;

            case VK_F2: {
                operateQueue.push({ ActionENUM::renameImage });
            }break;

            case VK_ESCAPE: { // 主画面 ESC：全屏先回到窗口模式；工具窗口仍保留自己的关闭行为。
                if (jarkUtils::IsFullScreen()) {
                    stopSlideshow(); // 手动进入全屏后启动的幻灯片也要停止，避免窗口化后继续翻页。
                    jarkUtils::SetFullScreen(m_hWnd, false);
                    operateQueue.push({ ActionENUM::refresh });
                }
                else if (closeTopWindow())
                    operateQueue.push({ ActionENUM::refresh });
                else
                    operateQueue.push({ ActionENUM::requestExit });
            }break;

            case VK_DELETE: { //DELETE
                operateQueue.push({ ActionENUM::deleteImg });
            }

            default: {
                JARK_LOG("{} KeyValue: 0x{:04x}", __FUNCTION__, (uint64_t)keyValue);
            }break;
            }
        }
    }

    void OnKeyUp(WPARAM keyValue) override {
        switch (keyValue)
        {
        case VK_CONTROL: {
            ctrlIsPressing = false;
        }break;

        default: {
            JARK_LOG("{} KeyValue: 0x{:04x}", __FUNCTION__, (uint64_t)keyValue);
        }break;
        }
    }

    void OnDropFiles(WPARAM wParam) override {
        wstring path;
        std::vector<std::wstring> droppedPaths;
        HDROP hDrop = (HDROP)wParam;
        UINT fileCount = DragQueryFileW(hDrop, 0xFFFFFFFF, NULL, 0);

        if (compareMode_) {
            for (UINT i = 0; i < fileCount && droppedPaths.size() < 4; ++i) {
                const UINT length = DragQueryFileW(hDrop, i, nullptr, 0);
                std::wstring filePath(static_cast<size_t>(length) + 1, L'\0');
                DragQueryFileW(hDrop, i, filePath.data(), length + 1);
                filePath.resize(length);
                droppedPaths.push_back(std::move(filePath));
            }
        }
        else if (0 < fileCount) { // 普通看图拖入多文件时仍打开首个
            wchar_t filePath[4096] = {};
            DragQueryFileW(hDrop, 0, filePath, 4096);
            path = filePath;
        }
        DragFinish(hDrop);

        if (compareMode_) {
            addComparisonPaths(droppedPaths);
        }
        else if (!path.empty()) {
            initOpenFile(path);
            operateQueue.push({ ActionENUM::refresh });
        }
    }

    int compareSlotAt(int x, int y) const {
        for (size_t i = 0; i < compareSlots_.size() && i < compareRects_.size(); ++i)
            if (compareRects_[i].contains(cv::Point(x, y)))
                return static_cast<int>(i);
        return -1;
    }

    void addComparisonPaths(const std::vector<std::wstring>& paths, bool replaceSelected = false) {
        if (paths.empty())
            return;
        size_t first = 0;
        if (replaceSelected && compareSelected_ >= 0 && compareSelected_ < static_cast<int>(compareSlots_.size())) {
            compareSlots_[compareSelected_] = { paths.front(), {}, 0 };
            imgDB.requestPreload(paths.front());
            first = 1;
        }
        for (; first < paths.size() && compareSlots_.size() < 4; ++first) {
            const bool duplicate = std::any_of(compareSlots_.begin(), compareSlots_.end(), [&](const CompareSlot& slot) {
                return CompareStringOrdinal(slot.path.c_str(), -1, paths[first].c_str(), -1, TRUE) == CSTR_EQUAL;
            });
            if (duplicate)
                continue;
            imgDB.requestPreload(paths[first]);
            compareSlots_.push_back({ paths[first], {}, 0 });
        }
        compareSelected_ = std::clamp(compareSelected_, 0, static_cast<int>(compareSlots_.size()) - 1);
        markPresentRequested();
    }

    void beginCompareMode() {
        if (compareMode_ || pendingLoad_ || curFileIdx < 0 || curFileIdx >= static_cast<int>(imgFileList.size()) ||
            imgFileList[curFileIdx] == m_wndCaption || !curPar.imageAssetPtr ||
            curPar.imageAssetPtr->placeholder != PlaceholderKind::None)
            return;
        const auto selected = jarkUtils::SelectFiles(m_hWnd);
        if (selected.empty())
            return;
        compareSlots_.clear();
        compareSlots_.push_back({ imgFileList[curFileIdx], curPar.imageAssetPtr, curPar.rotation });
        compareSelected_ = 0;
        addComparisonPaths(selected);
        if (compareSlots_.size() < 2) {
            compareSlots_.clear();
            return;
        }
        stopSlideshow();
        stopMediaPlayback();
        animClockArmed = false;
        delayRemain = 0;
        compareCenter_ = { 0.5, 0.5 };
        compareZoom_ = 1.0;
        compareMode_ = true;
        SetComparisonModeActive(true);
        markPresentRequested();
    }

    void leaveCompareMode() {
        if (!compareMode_)
            return;
        compareMode_ = false;
        compareDragging_ = false;
        compareSlots_.clear();
        SetComparisonModeActive(false);
        animClockArmed = false;
        delayRemain = 0;
        presentCurrentImage();
        markPresentRequested();
    }

    void removeSelectedCompareImage() {
        if (compareSlots_.size() <= 2 || compareSelected_ < 0 || compareSelected_ >= static_cast<int>(compareSlots_.size()))
            return;
        compareSlots_.erase(compareSlots_.begin() + compareSelected_);
        compareSelected_ = std::min(compareSelected_, static_cast<int>(compareSlots_.size()) - 1);
        markPresentRequested();
    }

    bool renderCompareMode() {
        compareRendererUnavailable_ = false;
        if (compareSlots_.size() < 2 || compareSlots_.size() > 4 || winWidth <= 0 || winHeight <= 0)
            return false;
        bool anyHdr = false;
        std::vector<ComparisonCanvasItem> items;
        items.reserve(compareSlots_.size());
        const auto layout = jark::comparisonLayout({ winWidth, winHeight }, compareSlots_.size());
        if (layout.size() != compareSlots_.size())
            return false;
        for (size_t i = 0; i < compareSlots_.size(); ++i) {
            const cv::Rect rect = layout[i];
            compareRects_[i] = rect;
            auto& slot = compareSlots_[i];
            if (!slot.asset)
                slot.asset = imgDB.tryGetPtr(slot.path);
            const bool available = slot.asset && slot.asset->placeholder == PlaceholderKind::None;
            const cv::Mat* source = available && slot.asset->hdrImage && slot.asset->hdrImage->isValid()
                ? &slot.asset->hdrImage->baseImage
                : available && slot.asset->format == ImageFormat::Animated && !slot.asset->frames.empty()
                    ? &slot.asset->frames.front()
                    : available ? &slot.asset->primaryFrame : nullptr;
            cv::Size imageSize = source ? source->size() : cv::Size(1, 1);
            if (available && slot.asset->vectorSource)
                imageSize = { slot.asset->vectorSource->intrinsicWidth, slot.asset->vectorSource->intrinsicHeight };
            if (available && slot.asset->packedImage)
                imageSize = slot.asset->packedImage->size();
            auto view = jark::comparisonViewState(imageSize, slot.rotation, rect.size(), compareZoom_, compareCenter_);
            if (available && slot.asset->packedImage) {
                const auto& packed = *slot.asset->packedImage;
                source = jark::selectDisplayLevel(imageSize, slot.asset->displayPyramid,
                    static_cast<double>(view.zoom) / view.zoomBase);
                const auto geometry = jark::imageGeometry(view, rect.size(), imageSize);
                if (geometry.visible.empty()) {
                    slot.croppedImage.release();
                    source = &slot.asset->displayPyramid.back();
                }
                else {
                    // 第一层仍可能宽于纹理限制，只提交当前格子实际需要的部分。
                    const auto crop = visibleImageCrop(source ? source->size() : imageSize, geometry, view);
                    if (slot.crop != crop || slot.croppedImage.empty() || source != slot.croppedLevel) {
                        slot.croppedImage = source ? (*source)(crop) : readPackedRegion(packed, crop);
                        slot.crop = crop;
                        slot.croppedLevel = source;
                    }
                    source = &slot.croppedImage;
                }
            }
            if (!source || source->empty()) {
                const uint32_t color = GlobalVar::currentTheme.BG;
                compareFallback_[i] = cv::Mat(1, 1, CV_8UC4, cv::Scalar((color >> 16) & 255,
                    (color >> 8) & 255, color & 255, 255));
                source = &compareFallback_[i];
                compareSlotUnavailable_[i] = true;
            }
            else {
                compareSlotUnavailable_[i] = false;
            }
            compareImageSizes_[i] = imageSize;
            const bool hdr = slot.asset && slot.asset->hdrImage && slot.asset->hdrImage->isValid() && !compareSlotUnavailable_[i];
            anyHdr = anyHdr || hdr;
            items.push_back({ source, hdr ? slot.asset->hdrImage.get() : nullptr, view, rect,
                static_cast<uint64_t>(std::hash<std::wstring>{}(slot.path)) });
        }
        if (anyHdr)
            ensureSwapChainHdrMode(isHdrDisplayAvailable());
        else
            ensureSwapChainHdrMode(false);
        const bool rendered = PresentComparison(items);
        compareRendererUnavailable_ = !rendered;
        return rendered;
    }

    void drawComparisonOverlay() {
        ImDrawList* drawList = ImGui::GetForegroundDrawList(ImGui::GetMainViewport());
        const float scale = uiScale();
        for (size_t i = 0; i < compareSlots_.size() && i < compareRects_.size(); ++i) {
            const cv::Rect rect = compareRects_[i];
            if (rect.empty())
                continue;
            const ImU32 border = i == static_cast<size_t>(compareSelected_)
                ? ImGui::GetColorU32(ImGuiCol_CheckMark) : imColor(GlobalVar::currentTheme.FG, 0.45f);
            drawList->AddRect(uiPos(static_cast<float>(rect.x), static_cast<float>(rect.y)),
                uiPos(static_cast<float>(rect.x + rect.width), static_cast<float>(rect.y + rect.height)), border, 0.0f, 0, 2.0f * scale);
            const std::wstring name = std::filesystem::path(compareSlots_[i].path).filename().wstring();
            std::string label = jarkUtils::wstringToUtf8(name);
            if (compareSlotUnavailable_[i]) {
                label += " · ";
                label += compareSlots_[i].asset
                    ? getUIString(UIStringId::ImageDecodingFailed)
                    : getUIString(UIStringId::Loading2);
            }
            const float barHeight = 26.0f * scale;
            drawList->AddRectFilled(uiPos(static_cast<float>(rect.x), static_cast<float>(rect.y)),
                uiPos(static_cast<float>(rect.x + rect.width), static_cast<float>(rect.y) + barHeight),
                imColor(GlobalVar::currentTheme.BG_DEEP, 0.88f));
            drawList->PushClipRect(uiPos(static_cast<float>(rect.x + dp(8)), static_cast<float>(rect.y)),
                uiPos(static_cast<float>(rect.x + rect.width - dp(8)), static_cast<float>(rect.y) + barHeight), true);
            drawList->AddText(uiPos(static_cast<float>(rect.x + dp(8)), static_cast<float>(rect.y) + 5.0f * scale),
                imColor(GlobalVar::currentTheme.FG), label.c_str());
            drawList->PopClipRect();
        }
        if (compareRendererUnavailable_) {
            const std::string text = jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::CompareRendererUnavailable).str());
            const ImVec2 size = ImGui::CalcTextSize(text.c_str());
            drawList->AddText(uiPos((winWidth - size.x) * 0.5f, (winHeight - size.y) * 0.5f),
                imColor(GlobalVar::currentTheme.FG), text.c_str());
        }
    }

    void OnContextMenuCommand(WPARAM wParam) override {
        switch ((ContextMenu)wParam) {
        case ContextMenu::compareImages:
            beginCompareMode();
            break;
        case ContextMenu::addCompareImages:
            if (compareMode_)
                addComparisonPaths(jarkUtils::SelectFiles(m_hWnd));
            break;
        case ContextMenu::replaceCompareImage:
            if (compareMode_)
                addComparisonPaths(jarkUtils::SelectFiles(m_hWnd), true);
            break;
        case ContextMenu::removeCompareImage:
            removeSelectedCompareImage();
            break;
        case ContextMenu::exitCompareMode:
            leaveCompareMode();
            break;
        case ContextMenu::openNewImage: {
            wstring filePath = jarkUtils::SelectFile(m_hWnd);
            if (!filePath.empty()) {
                initOpenFile(filePath);
                operateQueue.push({ ActionENUM::refresh });
            }
        }break;

        case ContextMenu::copyImageInfo: {
            if (curPar.imageAssetPtr)
                jarkUtils::copyToClipboard(jarkUtils::utf8ToWstring(curPar.imageAssetPtr->exifInfo));
        }break;

        case ContextMenu::copyImagePath: {
            if (curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size()))
                jarkUtils::copyToClipboard(imgFileList[curFileIdx]);
        }break;

        case ContextMenu::copyImageData: {
            copyCurrentImage();
        }break;

        case ContextMenu::exportVideo: {
            exportCurrentVideo();
        }break;

        case ContextMenu::setDesktopBackground:
        case ContextMenu::setLockScreenBackground: {
            if (canSetBackground()) {
                const auto target = static_cast<ContextMenu>(wParam) == ContextMenu::setDesktopBackground ?
                    jark::BackgroundTarget::Desktop : jark::BackgroundTarget::LockScreen;
                if (!backgroundService_.start(imgFileList[curFileIdx], curPar.rotation, target))
                    break;
                backgroundStatus_ = getUIString(kStrSettingBackground);
                backgroundStatusUntil_ = std::chrono::steady_clock::time_point::max();
                markPresentRequested();
            }
        }break;

        case ContextMenu::toggleExifDisplay: {
            operateQueue.push({ ActionENUM::toggleExif });
        }break;

        case ContextMenu::openContainerFloder: {
            if (curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size()))
                jarkUtils::openFileLocation(imgFileList[curFileIdx]);
        }break;

        case ContextMenu::renameImage: {
            operateQueue.push({ ActionENUM::renameImage });
        }break;

        case ContextMenu::copyToTarget: {
            copyOrMoveCurrentImage(false);
        }break;

        case ContextMenu::moveToTarget: {
            copyOrMoveCurrentImage(true);
        }break;

        case ContextMenu::openWithEditor: {
            openWithExternalEditor();
        }break;

        case ContextMenu::deleteImage: {
            operateQueue.push({ ActionENUM::deleteImg });
        }break;

        case ContextMenu::openFileProperties: {
            if (curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size()))
                jarkUtils::openFileProperties(imgFileList[curFileIdx]);
        }break;

        case ContextMenu::printImage: {
            operateQueue.push({ ActionENUM::printImage });
        }break;

        case ContextMenu::batchProcess: {
            operateQueue.push({ ActionENUM::batchProcess });
        }break;

        case ContextMenu::editImage: {
            operateQueue.push({ ActionENUM::editImage });
        }break;

        case ContextMenu::slideshow: {
            operateQueue.push({ ActionENUM::slideshow });
        }break;

        case ContextMenu::toggleFullScreen: {
            jarkUtils::ToggleFullScreen(m_hWnd);
        }break;

        case ContextMenu::openSetting: {
            operateQueue.push({ ActionENUM::setting, 0 });
        }break;

        case ContextMenu::openHelp: {
            operateQueue.push({ ActionENUM::setting, 2 });
        }break;

        case ContextMenu::aboutSoftware: {
            operateQueue.push({ ActionENUM::setting, 3 });
        }break;

        case ContextMenu::exitSoftware: {
            operateQueue.push({ ActionENUM::requestExit });
        }break;

        default:
            break;
        }
    }

    void OnResize(UINT width, UINT height) override {
        ++navigationImageVersion;
        navigation.cancel();
        if (width == 0 || height == 0)
            return;

        if (winWidth == width && winHeight == height)
            return;

        CancelCanvasTransition();

        winWidth = width;
        winHeight = height;

        if (winWidth != mainCanvas.cols || winHeight != mainCanvas.rows) {
            mainCanvas = cv::Mat(winHeight, winWidth, CV_8UC4);
            CreateWindowSizeDependentResources();
        }

        if (hasInitWinSize) {
            curPar.updateZoomList(winWidth, winHeight);
            presentCurrentImage();
        }
        else {
            hasInitWinSize = true;
            curPar.Init(winWidth, winHeight);

            uint32_t* ptrStart = (uint32_t*)mainCanvas.ptr();
            uint32_t* ptrEnd = ptrStart + winHeight * winWidth;
            std::fill(ptrStart, ptrEnd, GlobalVar::currentTheme.BG);
        }

        if (m_gpuCanvasActive)
            PresentFrame();
        else
            updateMainCanvas();
        operateQueue.push({ ActionENUM::refresh });
    }

    jark::ViewState viewState() const {
        jark::ViewState view;
        view.imageWidth = curPar.width;
        view.imageHeight = curPar.height;
        view.zoom = curPar.zoomCur;
        view.zoomBase = curPar.ZOOM_BASE;
        view.slideX = curPar.slideCur.x;
        view.slideY = curPar.slideCur.y;
        view.rotation = curPar.rotation;
        // 主页/解码失败是界面画面，不画"图像边框"
        view.border = !(curPar.imageAssetPtr && curPar.imageAssetPtr->placeholder != PlaceholderKind::None);
        return view;
    }

    void drawCanvas(const cv::Mat& srcImg, cv::Mat& canvas) const {
        jark::ViewState view = viewState();
        if (curPar.imageAssetPtr && curPar.imageAssetPtr->packedImage) {
            drawPackedImage(*curPar.imageAssetPtr, view, canvas);
            return;
        }
        // 矢量图放大超过全幅光栅化上限时改用可视区域的高清块（覆盖当前可视区域才用）
        if (const jark::VectorImage* detail = activeVectorDetail(canvas.size())) {
            view.sourcePreRotated = true;
            view.sourceLeft = detail->detailLeft;
            view.sourceTop = detail->detailTop;
            view.sourceWidth = detail->detailWidth;
            view.sourceHeight = detail->detailHeight;
            jark::drawImageToCanvas(detail->detailFrame, canvas, view);
            return;
        }
        // 软件设备也复用后台显示层级，避免缩小/平移时在 UI 上反复扫描十几亿原像素。
        // 名义几何仍取原图尺寸，100% 及以上由选层函数返回原图，不降低细节分辨率。
        const auto& samplingSource = curPar.imageAssetPtr &&
            srcImg.data == curPar.imageAssetPtr->primaryFrame.data
            ? jark::selectDisplaySource(srcImg, curPar.imageAssetPtr->displayPyramid,
                static_cast<double>(view.zoom) / view.zoomBase) : srcImg;
        // 画面静止时用平滑重采样块（放大 Lanczos / 缩小面积平均）
        if (const jark::ResampledView* block = activeSmoothBlock(samplingSource, canvas.size())) {
            view.sourcePreRotated = true;
            view.sourceLeft = block->left;
            view.sourceTop = block->top;
            view.sourceWidth = block->width;
            view.sourceHeight = block->height;
            jark::drawImageToCanvas(block->image, canvas, view);
            return;
        }
        jark::drawImageToCanvas(samplingSource, canvas, view);
    }

    static cv::Rect visibleImageCrop(cv::Size size, const jark::CanvasGeometry& geometry,
        jark::ViewState& view) {
        const int width = view.rotation & 1 ? size.height : size.width;
        const int height = view.rotation & 1 ? size.width : size.height;
        const double marginX = (std::max)(8.0, geometry.visible.width * width * 0.25);
        const double marginY = (std::max)(8.0, geometry.visible.height * height * 0.25);
        const int left = std::clamp(static_cast<int>(std::floor(geometry.visible.x * width - marginX)), 0, width - 1);
        const int top = std::clamp(static_cast<int>(std::floor(geometry.visible.y * height - marginY)), 0, height - 1);
        const int right = std::clamp(static_cast<int>(std::ceil((geometry.visible.x + geometry.visible.width) * width + marginX)), left + 1, width);
        const int bottom = std::clamp(static_cast<int>(std::ceil((geometry.visible.y + geometry.visible.height) * height + marginY)), top + 1, height);
        view.sourceLeft = static_cast<double>(left) / width;
        view.sourceTop = static_cast<double>(top) / height;
        view.sourceWidth = static_cast<double>(right - left) / width;
        view.sourceHeight = static_cast<double>(bottom - top) / height;

        switch (view.rotation & 3) {
        case 1: return { size.width - bottom, left, bottom - top, right - left };
        case 2: return { size.width - right, size.height - bottom, right - left, bottom - top };
        case 3: return { top, size.height - right, bottom - top, right - left };
        default: return { left, top, right - left, bottom - top };
        }
    }

    static cv::Mat readPackedRegion(const jark::PackedImage& packed, const cv::Rect& crop) {
        try {
            return packed.decodeRegion(crop);
        }
        catch (const cv::Exception& error) {
            JARK_LOG("巨幅位图可视区解压失败：{}", error.what());
        }
        catch (const std::bad_alloc&) {
            JARK_LOG("巨幅位图可视区解压内存不足");
        }
        return {};
    }

    void drawPackedImage(const ImageAsset& asset, const jark::ViewState& view, cv::Mat& canvas) const {
        const auto& packed = *asset.packedImage;
        const auto geometry = jark::imageGeometry(view, canvas.size(), packed.size());
        if (const auto* level = jark::selectDisplayLevel(packed.size(), asset.displayPyramid, geometry.scale)) {
            jark::drawImageToCanvas(*level, canvas, view);
            return;
        }
        if (jark::useSmoothSampling(view, GlobalVar::settingParameter.enableZoomSmoothing)) {
            const auto sampled = jark::resampleVisibleRegion(packed, view, canvas.size());
            if (sampled.valid) {
                auto sampledView = view;
                sampledView.sourcePreRotated = true;
                sampledView.sourceLeft = sampled.left;
                sampledView.sourceTop = sampled.top;
                sampledView.sourceWidth = sampled.width;
                sampledView.sourceHeight = sampled.height;
                jark::drawImageToCanvas(sampled.image, canvas, sampledView);
                return;
            }
        }
        if (!geometry.visible.empty()) {
            auto regionView = view;
            const cv::Mat region = readPackedRegion(packed, visibleImageCrop(packed.size(), geometry, regionView));
            if (!region.empty()) {
                jark::drawImageToCanvas(region, canvas, regionView);
                return;
            }
        }
        if (!asset.displayPyramid.empty())
            jark::drawImageToCanvas(asset.displayPyramid.back(), canvas, view);
    }

    bool presentLargeImage(const cv::Mat& source, const jark::ViewState& view, cv::Size canvasSize,
        const jark::HdrImageData* hdr = nullptr, const jark::PackedImage* packed = nullptr) {
        const cv::Size size = packed ? packed->size() : source.size();
        const auto geometry = jark::imageGeometry(view, canvasSize, size);
        if (geometry.scale <= 0.0 || geometry.visible.empty())
            return false;
        const bool sameSource = gpuFallbackNative_ && gpuFallbackPacked_ == (packed != nullptr) &&
            curPar.sourceToken == gpuFallbackToken_ &&
            source.data == gpuFallbackSource_.data && source.size() == gpuFallbackSource_.size() &&
            source.type() == gpuFallbackSource_.type() && view.rotation == gpuFallbackView_.rotation;
        const auto& region = gpuFallbackView_;
        constexpr double tolerance = 1e-9;
        const bool covered = sameSource && geometry.visible.x >= region.sourceLeft - tolerance &&
            geometry.visible.y >= region.sourceTop - tolerance &&
            geometry.visible.x + geometry.visible.width <= region.sourceLeft + region.sourceWidth + tolerance &&
            geometry.visible.y + geometry.visible.height <= region.sourceTop + region.sourceHeight + tolerance;
        jark::ViewState blockView = view;
        cv::Mat blockImage;
        if (covered) {
            blockImage = gpuFallbackImage_;
            blockView.sourceLeft = region.sourceLeft;
            blockView.sourceTop = region.sourceTop;
            blockView.sourceWidth = region.sourceWidth;
            blockView.sourceHeight = region.sourceHeight;
        }
        else {
            // 裁定原像素范围，余量让连续平移及小幅缩放复用同一纹理。
            const auto crop = visibleImageCrop(size, geometry, blockView);
            blockImage = packed ? readPackedRegion(*packed, crop) : source(crop);
        }
        const bool presented = hdr ? PresentHdrImage(*hdr, blockImage, blockView, curPar.sourceToken)
            : PresentImage(blockImage, blockView, curPar.sourceToken);
        if (!presented)
            return false;
        gpuFallbackNative_ = true;
        gpuFallbackSource_ = source;
        gpuFallbackImage_ = blockImage;
        gpuFallbackView_ = blockView;
        gpuFallbackToken_ = curPar.sourceToken;
        gpuFallbackPacked_ = packed != nullptr;
        return true;
    }

    bool presentCurrentImage() {
        if (compareMode_)
            return renderCompareMode();
        jark::ViewState view = viewState();
        const cv::Size canvasSize(winWidth, winHeight);
        if (curPar.imageAssetPtr && curPar.imageAssetPtr->packedImage && playbackFrame.empty()) {
            const auto& asset = *curPar.imageAssetPtr;
            const auto& packed = *asset.packedImage;
            ensureSwapChainHdrMode(false);
            if (m_gpuCanvas) {
                const auto* level = jark::selectDisplayLevel(packed.size(), asset.displayPyramid,
                    static_cast<double>(view.zoom) / view.zoomBase);
                if (level ? presentLargeImage(*level, view, canvasSize)
                          : presentLargeImage({}, view, canvasSize, nullptr, &packed))
                    return true;
            }
            drawPackedImage(asset, view, mainCanvas);
            PresentCanvas(mainCanvas.ptr(), mainCanvas.cols, mainCanvas.rows, static_cast<int>(mainCanvas.step));
            return false;
        }
        if (gpuPlaybackFrame.texture) {
            if (PresentGpuVideoFrame(gpuPlaybackFrame, view))
                return true;
            // 设备/格式不支持直接呈现时回到同一播放位置，旧纹理继续显示至软解首帧到达。
            if (mediaPlayer && !liveSoftwareFallback_ && curPar.imageAssetPtr->videoSource) {
                const auto position = mediaPlayer->positionMs();
                const bool paused = mediaPlayer->isPaused();
                liveSoftwareFallback_ = true;
                liveFallbackResumePending_ = false;
                // 在线程启动前暂停输出，先完成目标位置的音频裁样/视频落点，避免重开短暂播文件开头。
                if (mediaPlayer->start(curPar.imageAssetPtr->videoSource->data, livePlaybackVolume_, m_pD3DDevice, true, true) &&
                    mediaPlayer->seek(position)) {
                    liveFallbackResumePending_ = !paused;
                }
                else {
                    stopMediaPlayback();
                    playedAsset = curPar.imageAssetPtr.get();
                }
                gpuPlaybackFrame = {};
                JARK_LOG("实况 GPU 呈现不可用，回退软解 position={}ms", position);
            }
            return true;
        }
        cv::Mat source = currentSourceImage();
        if (const jark::VectorImage* detail = activeVectorDetail({ winWidth, winHeight })) {
            source = detail->detailFrame;
            view.sourcePreRotated = true;
            view.sourceLeft = detail->detailLeft;
            view.sourceTop = detail->detailTop;
            view.sourceWidth = detail->detailWidth;
            view.sourceHeight = detail->detailHeight;
        }
        const auto* hdr = curPar.imageAssetPtr && source.data == curPar.imageAssetPtr->primaryFrame.data
            ? curPar.imageAssetPtr->hdrImage.get() : nullptr;
        const bool wantHdr = GlobalVar::settingParameter.enableHdrDisplay && hdr &&
            hdr->isValid() && !view.sourcePreRotated && isHdrDisplayAvailable();
        if (ensureSwapChainHdrMode(wantHdr) && wantHdr) {
            if (!hdr->displayPyramid.empty()) {
                const double scale = static_cast<double>(view.zoom) / view.zoomBase;
                const auto& displaySource = jark::selectDisplaySource(hdr->baseImage, hdr->displayPyramid, scale);
                if (presentLargeImage(displaySource, view, canvasSize, hdr))
                    return true;
            }
            if (PresentHdrImage(*hdr, hdr->baseImage, view, curPar.sourceToken)) {
                gpuFallbackSource_.release();
                gpuFallbackImage_.release();
                gpuFallbackNative_ = false;
                return true;
            }
            ensureSwapChainHdrMode(false);
        }
        if (m_gpuCanvas && curPar.imageAssetPtr && !curPar.imageAssetPtr->displayPyramid.empty() &&
            source.data == curPar.imageAssetPtr->primaryFrame.data && !view.sourcePreRotated) {
            const double scale = static_cast<double>(view.zoom) / view.zoomBase;
            const auto& displaySource = jark::selectDisplaySource(source, curPar.imageAssetPtr->displayPyramid, scale);
            if (presentLargeImage(displaySource, view, canvasSize))
                return true;
        }
        if (PresentImage(source, view, curPar.sourceToken)) {
            gpuFallbackSource_.release();
            gpuFallbackImage_.release();
            gpuFallbackNative_ = false;
            return true;
        }
        if (!gpuFallbackNative_ && source.data == gpuFallbackSource_.data && source.size() == gpuFallbackSource_.size() &&
            source.type() == gpuFallbackSource_.type() && view == gpuFallbackInputView_ &&
            canvasSize == gpuFallbackCanvas_ && curPar.sourceToken == gpuFallbackToken_ && !gpuFallbackImage_.empty()) {
            if (PresentImage(gpuFallbackImage_, gpuFallbackView_, curPar.sourceToken))
                return true;
        }
        // 大于纹理限制的源图只把所需区域变成 GPU 块，100%/最近邻放大直接裁原像素。
        if (m_gpuCanvas && !source.empty() && !view.sourcePreRotated) {
            cv::Mat blockImage;
            jark::ViewState blockView = view;
            if (jark::useSmoothSampling(view, GlobalVar::settingParameter.enableZoomSmoothing)) {
                const auto block = jark::resampleVisibleRegion(source, view, canvasSize);
                if (block.valid) {
                    blockImage = block.image;
                    blockView.sourcePreRotated = true;
                    blockView.sourceLeft = block.left;
                    blockView.sourceTop = block.top;
                    blockView.sourceWidth = block.width;
                    blockView.sourceHeight = block.height;
                }
            }
            else {
                const auto geometry = jark::imageGeometry(view, canvasSize, source.size());
                const int rotatedWidth = view.rotation & 1 ? source.rows : source.cols;
                const int rotatedHeight = view.rotation & 1 ? source.cols : source.rows;
                const int left = std::clamp(static_cast<int>(std::floor(geometry.visible.x * rotatedWidth)) - 2, 0, rotatedWidth - 1);
                const int top = std::clamp(static_cast<int>(std::floor(geometry.visible.y * rotatedHeight)) - 2, 0, rotatedHeight - 1);
                const int right = std::clamp(static_cast<int>(std::ceil((geometry.visible.x + geometry.visible.width) * rotatedWidth)) + 2, left + 1, rotatedWidth);
                const int bottom = std::clamp(static_cast<int>(std::ceil((geometry.visible.y + geometry.visible.height) * rotatedHeight)) + 2, top + 1, rotatedHeight);
                cv::Rect crop(left, top, right - left, bottom - top);
                switch (view.rotation & 3) {
                case 1: crop = { source.cols - bottom, left, bottom - top, right - left }; break;
                case 2: crop = { source.cols - right, source.rows - bottom, right - left, bottom - top }; break;
                case 3: crop = { top, source.rows - right, bottom - top, right - left }; break;
                default: break;
                }
                blockImage = source(crop);
                blockView.sourceLeft = static_cast<double>(left) / rotatedWidth;
                blockView.sourceTop = static_cast<double>(top) / rotatedHeight;
                blockView.sourceWidth = static_cast<double>(right - left) / rotatedWidth;
                blockView.sourceHeight = static_cast<double>(bottom - top) / rotatedHeight;
            }
            if (!blockImage.empty() && PresentImage(blockImage, blockView, curPar.sourceToken)) {
                gpuFallbackSource_ = source;
                gpuFallbackImage_ = blockImage;
                gpuFallbackInputView_ = view;
                gpuFallbackView_ = blockView;
                gpuFallbackCanvas_ = canvasSize;
                gpuFallbackToken_ = curPar.sourceToken;
                gpuFallbackNative_ = false;
                return true;
            }
        }
        // 巨幅位图/旧设备保留可视区域 CPU 路径；不要求整张图能装进一张 D3D 纹理。
        drawCanvas(currentSourceImage(), mainCanvas);
        PresentCanvas(mainCanvas.ptr(), mainCanvas.cols, mainCanvas.rows, static_cast<int>(mainCanvas.step));
        return false;
    }

    // 静止视图的平滑重采样块。键里带上源位图与视图参数：任何一个变了就重算，
    // 动画中（zoomCur != zoomTarget 等）一律不用，避免每帧重采样。
    struct SmoothBlock {
        jark::ResampledView view;
        // 视图指纹：源位图 + 画布尺寸 + 缩放/平移/旋转，任一变化就作废重算
        struct Key {
            const uint8_t* sourceData = nullptr;
            cv::Size sourceSize{};
            int sourceType = -1;
            cv::Size canvasSize{};
            int64_t zoom = 0;
            int slideX = 0;
            int slideY = 0;
            int rotation = 0;
            uint64_t sourceToken = 0; // 图源身份，见 CurImageParameter::sourceToken

            bool operator==(const Key& other) const {
                return sourceData == other.sourceData && sourceSize == other.sourceSize &&
                    sourceType == other.sourceType && canvasSize == other.canvasSize &&
                    zoom == other.zoom && slideX == other.slideX && slideY == other.slideY &&
                    rotation == other.rotation && sourceToken == other.sourceToken;
            }
        };
        Key key;
        Key pending;           // 已经"预约"过重算的键（见下面的延迟一帧）
        bool hasPending = false;
        std::chrono::steady_clock::time_point lastBuild{};
    };
    mutable SmoothBlock smoothBlock_;
    // 平滑重采样预约了"下一帧再算"：稳定分支（只重画界面层那条路）要据此补一次完整绘制，
    // 否则永远轮不到重采样
    mutable bool smoothBlockWakeup_ = false;

    const jark::ResampledView* activeSmoothBlock(const cv::Mat& srcImg, cv::Size canvasSize) const {
        if (srcImg.empty() || srcImg.depth() != CV_8U || srcImg.channels() == 2)
            return nullptr;
        // 动图/实况视频每帧都在变，播放中不做重采样（停下来回到静态图自然就有了）
        if (!playbackFrame.empty() ||
            (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Animated))
            return nullptr;
        // 矢量图自己按可视区域出过高清块了，不再叠一层
        if (curPar.imageAssetPtr && curPar.imageAssetPtr->vectorSource)
            return nullptr;
        // 视图没停稳（缩放/平移动画中）先用逐帧路径
        if (curPar.zoomCur != curPar.zoomTarget || curPar.slideCur != curPar.slideTarget)
            return nullptr;

        const jark::ViewState view = viewState();
        if (!jark::shouldResample(view) ||
            !jark::useSmoothSampling(view, GlobalVar::settingParameter.enableZoomSmoothing))
            return nullptr;

        SmoothBlock& block = smoothBlock_;
        const SmoothBlock::Key key{
            srcImg.data, srcImg.size(), srcImg.type(), canvasSize,
            view.zoom, view.slideX, view.slideY, view.rotation, curPar.sourceToken };

        // 拖动窗口边框时画布尺寸每帧都在变：这一路先不重采样（否则每帧十几毫秒会拖慢缩放），
        // 等尺寸稳定下来再一次性算出来
        if (block.key.canvasSize != canvasSize && block.lastBuild != std::chrono::steady_clock::time_point{} &&
            std::chrono::steady_clock::now() - block.lastBuild < std::chrono::milliseconds(200))
            return nullptr;

        if (block.key == key)
            return block.view.valid ? &block.view : nullptr; // 算过就算过，失败也不再反复试

        // 重算要十几到几十毫秒（2K 画面）。停稳的那一帧先只"预约"，下一帧才真算：
        // 连续按方向键缩放时，每一步刚停稳就被下一步打断，预约随之作废、这段开销就省下了；
        // 真停下来时由稳定分支补一次完整绘制走到这里（稳定分支平时只重画界面层）
        if (!block.hasPending || !(block.pending == key)) {
            block.pending = key;
            block.hasPending = true;
            smoothBlockWakeup_ = true;
            markPresentRequested();
            return nullptr;
        }

        const auto begin = std::chrono::steady_clock::now();
        block.view = jark::resampleVisibleRegion(srcImg, view, canvasSize);
        const auto costMs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - begin).count() / 1000.0;
        block.key = key;
        block.hasPending = false;
        block.lastBuild = std::chrono::steady_clock::now();
        JARK_LOG("smooth zoom: {} ({}x{} at {:.2f}x, {:.1f}ms)", block.view.valid ? "resampled" : "skipped",
            block.view.image.cols, block.view.image.rows,
            static_cast<double>(view.zoom) / static_cast<double>(view.zoomBase), costMs);

        return block.view.valid ? &block.view : nullptr;
    }

    // 能用的高清块：旋转一致，且当前可视区域完全落在它覆盖的范围内；
    // 否则这一帧先用全幅位图（放大后偏糊，但不会缺块）
    const jark::VectorImage* activeVectorDetail(cv::Size canvasSize) const {
        if (!curPar.imageAssetPtr)
            return nullptr;

        const auto& vectorImage = curPar.imageAssetPtr->vectorSource;
        if (!vectorImage || vectorImage->detailFrame.empty() || vectorImage->detailRotation != curPar.rotation)
            return nullptr;

        const auto geometry = jark::imageGeometry(viewState(), canvasSize);
        if (geometry.visible.width <= 0.0 || geometry.visible.height <= 0.0)
            return nullptr;

        constexpr double TOLERANCE = 1e-6;
        const double right = geometry.visible.x + geometry.visible.width;
        const double bottom = geometry.visible.y + geometry.visible.height;
        if (geometry.visible.x < vectorImage->detailLeft - TOLERANCE ||
            geometry.visible.y < vectorImage->detailTop - TOLERANCE ||
            right > vectorImage->detailLeft + vectorImage->detailWidth + TOLERANCE ||
            bottom > vectorImage->detailTop + vectorImage->detailHeight + TOLERANCE)
            return nullptr;

        return vectorImage.get();
    }


    static cv::Scalar themeBgScalar() noexcept {
        const uint32_t bg = GlobalVar::currentTheme.BG;
        return cv::Scalar(bg & 0xFFu, (bg >> 8) & 0xFFu, (bg >> 16) & 0xFFu, 255);
    }

    static cv::Vec4b themeBgVec4b() noexcept {
        const uint32_t bg = GlobalVar::currentTheme.BG;
        return cv::Vec4b(static_cast<uint8_t>(bg & 0xFFu),
            static_cast<uint8_t>((bg >> 8) & 0xFFu),
            static_cast<uint8_t>((bg >> 16) & 0xFFu), 255);
    }

    cv::Mat rotateImage(const cv::Mat& image, double angle) {
        int width = image.cols;
        int height = image.rows;
        cv::Point2f center(width / 2.0f, height / 2.0f);

        cv::Mat rotationMatrix = cv::getRotationMatrix2D(center, angle, 1.0);

        cv::Mat rotatedImage;
        cv::warpAffine(image, rotatedImage, rotationMatrix, image.size(),
            cv::INTER_LINEAR, cv::BORDER_CONSTANT, themeBgScalar());

        return rotatedImage;
    }

    // 取对角线作为新画布的宽高，绘制好内容再旋转，最后截取画布。
    // 若直接使用原尺寸画布进行旋转，宽或高其中较小的那边旋转到较长那边时，会缺失部分内容
    void rotateCpuFallback(bool left) {
        if (winWidth < 2 || winHeight < 2 || mainCanvas.empty())
            return;
        const int maxEdge = static_cast<int>(std::ceil(std::hypot(
            static_cast<double>(winWidth), static_cast<double>(winHeight))));
        if (maxEdge < 2)
            return;
        cv::Mat srcImg = currentSourceImage();
        if (srcImg.empty())
            return;
        cv::Mat tmpCanvas(maxEdge, maxEdge, CV_8UC4, themeBgVec4b());
        drawCanvas(srcImg, tmpCanvas);
        const int halfEdge = (std::max)(1, tmpCanvas.cols / 2);
        cv::resize(tmpCanvas, tmpCanvas, cv::Size(halfEdge, halfEdge), 0, 0, cv::INTER_AREA);

        const int cropW = std::clamp(winWidth / 2, 1, tmpCanvas.cols);
        const int cropH = std::clamp(winHeight / 2, 1, tmpCanvas.rows);
        const int cropX = std::clamp((tmpCanvas.cols - cropW) / 2, 0, tmpCanvas.cols - cropW);
        const int cropY = std::clamp((tmpCanvas.rows - cropH) / 2, 0, tmpCanvas.rows - cropH);
        const cv::Rect cropRect(cropX, cropY, cropW, cropH);
        const int interp = curPar.zoomCur != curPar.ZOOM_BASE &&
            !jark::useSmoothSampling(viewState(), GlobalVar::settingParameter.enableZoomSmoothing)
            ? cv::INTER_NEAREST : cv::INTER_LINEAR;

        auto renderStep = [&](int angle) {
            const cv::Mat rotated = rotateImage(tmpCanvas, angle);
            if (cropRect.x + cropRect.width > rotated.cols || cropRect.y + cropRect.height > rotated.rows)
                return;
            cv::resize(rotated(cropRect), mainCanvas, mainCanvas.size(), 0, 0, interp);
            updateMainCanvas();
        };

        if (left) {
            for (int i = 0; i <= 90; i += (std::max)(1, (100 - i) / 6))
                renderStep(i);
        }
        else {
            for (int i = 0; i >= -90; i -= (std::max)(1, (100 + i) / 6))
                renderStep(i);
        }
    }

    void rotateLeftAnimation() {
        if (presentCurrentImage() && BeginCanvasRotation(+1)) {
            markPresentRequested();
            return;
        }
        // 仅在GPU不可用时保留离屏CPU兼容路径；正常入口不生成CPU画布或阻塞主循环。
        rotateCpuFallback(true);
    }

    void rotateRightAnimation() {
        if (presentCurrentImage() && BeginCanvasRotation(-1)) {
            markPresentRequested();
            return;
        }
        rotateCpuFallback(false);
    }

    void updateMainCanvas() {
        PresentCanvas(mainCanvas.ptr(), mainCanvas.cols, mainCanvas.rows, (int)mainCanvas.step);
        PresentFrame();
    }


    int64_t delayRemain = 0; // 当前帧剩余时长（微秒）
    std::chrono::steady_clock::time_point lastTimestamp = std::chrono::steady_clock::now();
    bool animClockArmed = false; // 动画计时是否已启动：起播/恢复播放时重新对齐计时起点，避免把加载或暂停的时长算进第一帧
    std::jthread frameExportThread_; // Ctrl+S 动图分帧导出受管后台线程，退出时可取消并 join


    // 标题栏：[序号/总数] 文件名 宽x高 (大小) 缩放% 旋转状态。
    // 文件名放最前（任务栏与 Alt+Tab 里一眼可见），全路径太长只会把有用信息挤出可视区；
    // 序号在总数到两位时补零，比例字体下不补零会随数字宽度左右跳动；
    // 动图逐帧浏览时把序号换成帧号；幻灯片播放时前面加播放标记。
    void updateWindowCaption() {
        if (curFileIdx < 0 || curFileIdx >= (int)imgFileList.size() || !curPar.imageAssetPtr)
            return;

        const std::wstring& path = imgFileList[curFileIdx];
        // 文件大小只在切图后查一次（标题每帧都重建，磁盘查询不能跟着每帧走）
        if (path != captionPathCache_) {
            captionPathCache_ = path;
            std::error_code errorCode;
            const auto bytes = std::filesystem::file_size(path, errorCode);
            captionBytes_ = errorCode ? 0 : bytes;
        }

        std::wstring counter;
        if (curPar.imageAssetPtr->format == ImageFormat::Animated && curPar.isAnimationPause) {
            counter = std::format(L"{} [{}/{}]",
                getUIStringW(UIStringWideId::FrameByFrame).c_str(),
                curPar.curFrameIdx + 1, curPar.curFrameIdxMax + 1);
        }
        else if (imgFileList.size() >= 10) {
            counter = std::format(L"[{:02}/{:02}]", curFileIdx + 1, imgFileList.size());
        }
        else {
            counter = std::format(L"[{}/{}]", curFileIdx + 1, imgFileList.size());
        }

        std::wstring str = std::format(L"{} {} {}x{}",
            counter,
            std::filesystem::path(path).filename().wstring(),
            curPar.width, curPar.height);

        const std::wstring sizeText = formatFileSize(captionBytes_);
        if (!sizeText.empty())
            str += std::format(L" ({})", sizeText);

        str += std::format(L" {}%", curPar.zoomCur * 100ULL / curPar.ZOOM_BASE);

        if (curPar.rotation) {
            str += L" ";
            str += (curPar.rotation == 1 ? getUIStringW(UIStringWideId::Rotate90Counterclockwise) : (curPar.rotation == 3 ? getUIStringW(UIStringWideId::Rotate90Clockwise) : getUIStringW(UIStringWideId::Rotate180)));
        }

        if (slideshowActive)
            str = L"▶ " + str;

        SetWindowTextW(m_hWnd, str.c_str());
    }

    // 标题栏文件大小缓存：路径没变就不重复查磁盘
    std::wstring captionPathCache_;
    uintmax_t captionBytes_ = 0;
    bool firstSceneDrawn_ = false; // 启动分段计时：首帧绘制时刻只记一次

    // —— 渐进加载：当前图的解码不阻塞主循环，先给预览或旧图，就绪后再无缝换清晰图 ——
    bool pendingLoad_ = false;                // 当前图正在后台解码
    std::wstring pendingLoadPath_;
    std::chrono::steady_clock::time_point pendingLoadStart_{};
    bool allowPreviewSwap_ = false;           // 等待期间是否允许缩略图预览顶替当前画面
    uint64_t previewVersion_ = 0;             // 已顶上画面的缩略图版本（防重复换）
    std::weak_ptr<jark::VectorImage> lastDetailVector_; // 上次出过区域高清块的矢量图（切图时释放其位图）

    // 文件大小的短文本（B/KB/MB/GB），0 表示取不到、不显示
    static std::wstring formatFileSize(uintmax_t bytes) {
        if (bytes == 0)
            return {};
        if (bytes < 1024)
            return std::format(L"{}B", bytes);
        if (bytes < 1024ull * 1024)
            return std::format(L"{:.1f}KB", bytes / 1024.0);
        if (bytes < 1024ull * 1024 * 1024)
            return std::format(L"{:.1f}MB", bytes / (1024.0 * 1024.0));
        return std::format(L"{:.2f}GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }

    // —— 幻灯片播放 ——

    bool slideshowActive = false;
    std::chrono::steady_clock::time_point slideshowNextAdvance{};

    // 幻灯片自己开的窗口全屏（进来之前就全屏的话，退出播放时不要还原）
    bool slideshowOwnsFullScreen = false;

    void toggleSlideshow() {
        slideshowActive = !slideshowActive;
        if (slideshowActive) {
            slideshowNextAdvance = std::chrono::steady_clock::now() +
                std::chrono::seconds(std::clamp<uint32_t>(GlobalVar::settingParameter.pptTimeout, 1, 300));

            // 幻灯片全屏播放
            slideshowOwnsFullScreen = !jarkUtils::IsFullScreen();
            if (slideshowOwnsFullScreen)
                jarkUtils::SetFullScreen(m_hWnd, true);

            JARK_LOG("幻灯片播放开始：顺序={} 间隔={}s", GlobalVar::settingParameter.pptOrder,
                GlobalVar::settingParameter.pptTimeout);
        }
        else {
            if (slideshowOwnsFullScreen) {
                jarkUtils::SetFullScreen(m_hWnd, false);
                slideshowOwnsFullScreen = false;
            }
            JARK_LOG("幻灯片播放结束");
        }
        updateWindowCaption();
        // 浮层（鸟瞰/预览带/EXIF…）在这一下里显示或消失，必须立刻重画一帧：
        // 本来就在全屏时不会走 WM_SIZE，画面稳定分支又不会自己出帧
        markPresentRequested();
    }

    // 播放结束（到点发现只有一张图时也要还原全屏）
    void stopSlideshow() {
        if (slideshowActive)
            toggleSlideshow();
    }

    // 到点后切换到下一张（顺序/逆序/随机由设置决定）
    void updateSlideshow() {
        if (!slideshowActive)
            return;

        if (imgFileList.size() <= 1) {
            stopSlideshow();
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now < slideshowNextAdvance)
            return;

        slideshowNextAdvance = now +
            std::chrono::seconds(std::clamp<uint32_t>(GlobalVar::settingParameter.pptTimeout, 1, 300));

        int direction = 1;
        int nextIndex = curFileIdx;
        switch (std::clamp<uint32_t>(GlobalVar::settingParameter.pptOrder, 0, 2)) {
        case 1: // 逆序
            direction = -1;
            if (curFileIdx <= 0) {
                if (GlobalVar::settingParameter.stopAtListEnd) {
                    stopSlideshow(); // 已放完第一张：结束播放，不绕到末尾
                    return;
                }
                nextIndex = (int)imgFileList.size() - 1;
            }
            else {
                --nextIndex;
            }
            break;

        case 2: { // 随机（不重复当前）
            static std::mt19937 generator(std::random_device{}());
            std::uniform_int_distribution<int> distribution(0, (int)imgFileList.size() - 2);
            const int candidate = distribution(generator);
            const int next = candidate >= curFileIdx ? candidate + 1 : candidate;
            direction = next > curFileIdx ? 1 : -1;
            nextIndex = next;
        } break;

        default: // 顺序
            if (curFileIdx >= (int)imgFileList.size() - 1) {
                if (GlobalVar::settingParameter.stopAtListEnd) {
                    stopSlideshow(); // 已放完最后一张：结束播放，不绕回开头
                    return;
                }
                nextIndex = 0;
            }
            else {
                ++nextIndex;
            }
            break;
        }

        switchToFile(nextIndex, direction);
    }

    // 切换当前图片到指定索引，并把画面按方向滑动切过去（direction: +1 下一张 / -1 上一张 / 0 直接切）
    void switchToFile(int newIndex, int direction, bool rotationChecked = false) {
        if (imgFileList.size() <= 1 || newIndex < 0 || newIndex >= (int)imgFileList.size() ||
            newIndex == curFileIdx)
            return;

        if (!rotationChecked && hasPendingExifRotation()) {
            if (slideshowActive)
                stopSlideshow();
            requestPendingExifRotation([this, newIndex, direction](bool proceed) {
                if (proceed)
                    switchToFile(newIndex, direction, true);
            });
            return;
        }

        const int requestedAnimation = GlobalVar::settingParameter.switchImageAnimationMode;
        bool transitionPrepared = false;
        if (direction != 0 && requestedAnimation != 0) {
            // GPU 正常看图不会生成 mainCanvas。切换前捕获当前 GPU 画布，不能读旧 CPU 缓冲。
            presentCurrentImage();
            transitionPrepared = BeginCanvasTransition(direction, requestedAnimation == 1);
        }
        else {
            CancelCanvasTransition();
        }

        // 播放过的实况图，状态会变成静态图，切走前恢复一下
        if (curPar.imageAssetPtr && curPar.imageAssetPtr->format == ImageFormat::Still && !curPar.imageAssetPtr->frames.empty()) {
            curPar.imageAssetPtr->format = ImageFormat::Animated;
        }

        stopMediaPlayback(); // 本次绘制就必须丢弃旧视频帧，不能等下一个主循环
        smoothBlock_ = {};   // 平滑重采样块只服务当前这张图，切走即释放（十几 MB）
        ++navigationImageVersion;
        curFileIdx = newIndex;

        const size_t nextIndex = direction > 0
            ? (curFileIdx + 1) % imgFileList.size()
            : (curFileIdx + imgFileList.size() - 1) % imgFileList.size();
        auto loadedAsset = requestCurrentImage(imgFileList[nextIndex]);
        const bool loaded = loadedAsset != nullptr; // move 之后不能再拿指针判断是否命中缓存
        if (loadedAsset)
            curPar.imageAssetPtr = std::move(loadedAsset);

        updatePlaceholderImage();
        curPar.Init(winWidth, winHeight);

        // 未就绪时不播切图动画（保留旧图停留，等 adoptCurrentImage 换入新图）
        const int animationMode = (!loaded || !transitionPrepared) ? 0 : requestedAnimation;
        JARK_LOG("切图动画: mode={} loaded={} direction={}", animationMode, loaded, direction);
        if (animationMode == 0)
            CancelCanvasTransition();

        lastTimestamp = std::chrono::steady_clock::now();
        delayRemain = 0;
        animClockArmed = false; // 新图重新对齐动画计时（下一帧起第一帧获得完整延迟）

        // 必须主动要求重画：切换可能在空闲状态发生（画面已稳定），否则主循环继续走空闲分支，
        // 屏幕停在上一张上——幻灯片播放到动图之后“就不再换图”就是这个原因
        operateQueue.push({ ActionENUM::refresh });
    }

    // 当前应显示的图像：视频播放中优先用播放帧，否则取动图当前帧/静态图
    cv::Mat currentSourceImage() const {
        if (!curPar.imageAssetPtr)
            return {};

        if (!playbackFrame.empty())
            return playbackFrame;

        if (curPar.imageAssetPtr->format == ImageFormat::Animated && !curPar.imageAssetPtr->frames.empty()) {
            const int frameIndex = std::clamp(curPar.curFrameIdx, 0,
                static_cast<int>(curPar.imageAssetPtr->frames.size()) - 1);
            return curPar.imageAssetPtr->frames[frameIndex];
        }

        if (curPar.imageAssetPtr->packedImage && !curPar.imageAssetPtr->displayPyramid.empty())
            return curPar.imageAssetPtr->displayPyramid.back();

        return curPar.imageAssetPtr->primaryFrame;
    }

    void withCurrentImage(std::function<void(const cv::Mat&)> action) {
        if (fullImageTask_.valid())
            return;
        const auto asset = curPar.imageAssetPtr;
        if (!asset || !asset->packedImage) {
            action(currentSourceImage());
            return;
        }

        // 编辑、打印和剪贴板需要连续像素。后台只还原调用时选中的图，窗口和剪贴板仍由 UI 线程操作。
        try {
            fullImageTask_ = std::async(std::launch::async, [asset] { return asset->materializePrimaryFrame(); });
            fullImageAction_ = std::move(action);
            fullImageStart_ = std::chrono::steady_clock::now();
            markPresentRequested();
        }
        catch (const std::exception& error) {
            JARK_LOG("无法启动原尺寸位图还原：{}", error.what());
            jark::ui::DialogService::instance().error(getUIString(UIStringId::Error),
                getUIString(UIStringId::ImageDecodingFailed));
        }
    }

    void finishFullImageAction() {
        if (!fullImageTask_.valid() ||
            fullImageTask_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            return;

        auto action = std::exchange(fullImageAction_, {});
        try {
            cv::Mat image = fullImageTask_.get();
            if (!image.empty()) {
                action(image);
                markPresentRequested();
                return;
            }
        }
        catch (const std::exception& error) {
            JARK_LOG("原尺寸位图还原或使用失败：{}", error.what());
        }
        jark::ui::DialogService::instance().error(getUIString(UIStringId::Error),
            getUIString(UIStringId::ImageDecodingFailed));
        markPresentRequested();
    }

    void copyCurrentImage() {
        if (curFileIdx < 0 || curFileIdx >= static_cast<int>(imgFileList.size()))
            return;
        withCurrentImage([path = imgFileList[curFileIdx]](const cv::Mat& image) {
            jarkUtils::copyImageToClipboard(image, path);
        });
    }

    // 实况照片/视频：需要时启动实时播放（含声音），一次播完后回到静态图
    void updateMediaPlayback() {
        if (!curPar.imageAssetPtr)
            return;

        const ImageAsset* assetPtr = curPar.imageAssetPtr.get();

        // 切换图片：重置播放状态，使重新进入本图时可以再播一次
        if (assetPtr != lastSeenAsset || curFileIdx != lastSeenFileIndex) {
            stopMediaPlayback();
            playedAsset = nullptr;
            lastSeenAsset = assetPtr;
            lastSeenFileIndex = curFileIdx;
            liveBadgeHovered_ = false;

            // 「实况」角标只给实况照片；直接打开的视频文件不带角标、也不受静音设置影响
            currentIsLivePhoto_ = false;
            if (assetPtr->videoSource && !assetPtr->videoSource->data.empty() &&
                curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size())) {
                std::wstring ext = std::filesystem::path(imgFileList[curFileIdx]).extension().wstring();
                if (!ext.empty())
                    ext = ext.substr(1);
                for (auto& c : ext)
                    c = static_cast<wchar_t>(std::towlower(c));
                currentIsLivePhoto_ = !ImageDatabase::videoExt.contains(ext);
            }
        }

        const auto& asset = *curPar.imageAssetPtr;
        if (!asset.videoSource || asset.videoSource->data.empty())
            return;

        if (mediaPlayer) {
            if (mediaPlayer->hasFinished()) {
                JARK_LOG("视频播放结束");
                stopMediaPlayback();
                playedAsset = assetPtr;              // 本图只自动播放一次
                curPar.Init(winWidth, winHeight);    // 恢复静态图的名义尺寸与适应缩放
                operateQueue.push({ ActionENUM::refresh });
                return;
            }

            jark::VideoFrame frame;
            if (mediaPlayer->acquireFrame(frame)) {
                playbackFrame = std::move(frame.image);
                gpuPlaybackFrame = std::move(frame.gpu);
                // acquireFrame 以当前 seek 序号同时检查声画准备状态；必须真的取得目标帧才能恢复。
                if (liveFallbackResumePending_ && !mediaPlayer->seekLandingPending()) {
                    liveFallbackResumePending_ = false;
                    mediaPlayer->resume();
                }
                operateQueue.push({ ActionENUM::refresh });
            }
            return;
        }

        if (playedAsset == assetPtr)
            return; // 已播放过（切换图片时会重置）

        auto player = jark::MediaPlayer::create();
        // 音量：视频文件是用户主动打开的、照常出声；实况照片按设置（默认静音）；
        // 悬停「实况」角标触发的重播一律出声
        const float volume = liveReplaySound_ ? 1.0f
            : (currentIsLivePhoto_ && !GlobalVar::settingParameter.livePhotoAutoPlaySound ? 0.0f : 1.0f);
        if (!player || !player->start(asset.videoSource->data, volume, m_pD3DDevice)) {
            JARK_LOG("视频播放启动失败，保持静态图");
            playedAsset = assetPtr;
            liveReplaySound_ = false;
            return;
        }

        JARK_LOG("视频播放开始，音频={} 音量={:.1f}", player->hasAudio(), volume);
        mediaPlayer = std::move(player);
        liveSoftwareFallback_ = false;
        liveFallbackResumePending_ = false;
        livePlaybackVolume_ = volume;
        liveReplaySound_ = false;

        // 播放期间以视频尺寸作为名义尺寸（实况照片的静态图与视频尺寸可能不同）
        int videoWidth = 0;
        int videoHeight = 0;
        if (mediaPlayer->getVideoSize(videoWidth, videoHeight) && videoWidth > 0 && videoHeight > 0 &&
            (videoWidth != curPar.width || videoHeight != curPar.height)) {
            curPar.applyViewForSize(videoWidth, videoHeight, winWidth, winHeight);
        }
    }

    void stopMediaPlayback() {
        // 主动空格/角标停止、切图及退出共用此入口，不能被迟到的回退落点再次恢复声音。
        liveFallbackResumePending_ = false;
        if (mediaPlayer) {
            mediaPlayer->stop();
            mediaPlayer.reset();
        }
        playbackFrame = cv::Mat();
        gpuPlaybackFrame = {};
    }

    // 当前图本身就大到"两张装不进缓存预算"时不再预取邻图（判定在 ImageAssetCache 里，
    // --probe --cache-test 钉着边界）：预算只管得住"可以不持有的"，当前图必须留着，
    // 硬把下一张解出来就是内存翻倍；而这种图的翻页本来就要重解码一两分钟，预取省下的
    // 那点时间远不值这个内存（巨幅扫描件连翻几张就爆内存，一半来自这里）。
    // 跳过的次数记在 prefetchSkips_ 里，EXIF 面板的缓存统计要看它（"翻页为什么慢"）。
    bool shouldPrefetchNeighbor() const {
        if (!curPar.imageAssetPtr)
            return true;
        return ImageAssetCache::shouldPrefetchNeighbor(
            curPar.imageAssetPtr->memoryBytes(), imgDB.byteBudgetBytes());
    }

    // 请求加载当前图（非阻塞）：命中缓存立即返回；否则进入等待状态并返回空，
    // 主循环由 updatePendingLoad() 每帧轮询收尾（超过 60 秒退回一次阻塞等待兜底）。
    std::shared_ptr<ImageAsset> requestCurrentImage(const std::wstring& nextPath) {
        const std::wstring& path = imgFileList[curFileIdx];
        if (shouldPrefetchNeighbor()) {
            imgDB.requestPreloadBatch({ path, nextPath });
        }
        else {
            ++prefetchSkips_;
            JARK_LOG("跳过邻图预取：当前图 {:.1f} MB > 缓存预算的一半 {:.1f} MB",
                curPar.imageAssetPtr ? curPar.imageAssetPtr->memoryBytes() / 1048576.0 : 0.0,
                imgDB.byteBudgetBytes() / 2097152.0);
            imgDB.requestPreloadBatch({ path });
        }
        if (auto ptr = imgDB.tryGetPtr(path)) {
            pendingLoad_ = false;
            return ptr;
        }
        beginPendingLoad(path);
        return nullptr;
    }

    void beginPendingLoad(const std::wstring& path) {
        pendingLoad_ = true;
        pendingLoadPath_ = path;
        pendingLoadStart_ = std::chrono::steady_clock::now();
        previewVersion_ = 0;

        // 当前没有真图可看（启动/主页/占位）时：主页画面垫底，缩略图就绪后顶上当模糊预览；
        // 切图时保留旧图更平滑，不给预览
        allowPreviewSwap_ = !(curPar.imageAssetPtr &&
            curPar.imageAssetPtr->placeholder == PlaceholderKind::None &&
            curPar.imageAssetPtr->format != ImageFormat::None);
        if (allowPreviewSwap_)
            curPar.imageAssetPtr = std::make_shared<ImageAsset>(
                placeholderAsset(PlaceholderKind::Home, {}, getUIString(UIStringId::UseCtrlOOr)));

        jark::ThumbnailService::instance().updateRequests({ path });
    }

    void updatePendingLoad() {
        // 解码完成（失败也会以空帧落缓存，交给占位逻辑显示失败原因）
        if (auto asset = imgDB.tryGetPtr(pendingLoadPath_)) {
            adoptCurrentImage(std::move(asset));
            return;
        }

        if (std::chrono::steady_clock::now() - pendingLoadStart_ > std::chrono::seconds(60)) {
            adoptCurrentImage(imgDB.getSafePtr(pendingLoadPath_, pendingLoadPath_));
            return;
        }

        // 缩略图先到：仅在没有真图可看时顶上（浅拷贝共享缩略图服务的只读像素）
        if (allowPreviewSwap_) {
            const auto thumbnail = jark::ThumbnailService::instance().get(pendingLoadPath_);
            if (!thumbnail.image.empty() && thumbnail.version != previewVersion_) {
                previewVersion_ = thumbnail.version;
                ImageAsset previewAsset{ ImageFormat::Still, thumbnail.image };
                curPar.imageAssetPtr = std::make_shared<ImageAsset>(std::move(previewAsset));
                updatePlaceholderImage();
                curPar.Init(winWidth, winHeight);
                operateQueue.push({ ActionENUM::refresh });
                JARK_LOG("progressive: 缩略图预览已顶上（原图仍在解码）");
            }
        }
    }

    // 挂起的加载完成：接管真图并做与同步路径相同的收尾
    void adoptCurrentImage(std::shared_ptr<ImageAsset> asset) {
        pendingLoad_ = false;
        pendingLoadPath_.clear();
        previewVersion_ = 0;
        allowPreviewSwap_ = false;
        curPar.imageAssetPtr = std::move(asset);
        updatePlaceholderImage();
        curPar.Init(winWidth, winHeight);
        if (!curPar.imageAssetPtr->displayPyramid.empty() && curFileIdx >= 0 &&
            curFileIdx < static_cast<int>(imgFileList.size())) {
            if (jark::ThumbnailService::instance().provideDecodedThumbnail(imgFileList[curFileIdx],
                curPar.imageAssetPtr->displayPyramid.back()))
                JARK_LOG("巨幅缩略图：复用已解码显示层级");
        }
        operateQueue.push({ ActionENUM::refresh });
        jarkUtils::startupTraceMark("image adopted"); // 每次切图/加载完成都留点，便于对照首帧时刻
        JARK_LOG("progressive: 原图接管");
    }

    // 重命名只改当前项路径；本次浏览沿用原顺序，重开目录或更改排序方式时再重排。
    void applyRename(const std::wstring& newPath) {
        if (curFileIdx < 0 || curFileIdx >= (int)imgFileList.size())
            return;

        const std::wstring oldPath = imgFileList[curFileIdx];

        std::error_code errorCode;
        std::filesystem::rename(oldPath, newPath, errorCode);
        if (errorCode) {
            auto errMsg = std::format(L"{} 0x{:08X}", getUIStringW(UIStringWideId::RenameFailedErrorCode).c_str(),
                static_cast<unsigned>(errorCode.value()));
            jark::ui::DialogService::instance().error(getUIString(UIStringId::Jarkviewer),
                jarkUtils::wstringToUtf8(errMsg));
            return;
        }

        jark::ThumbnailService::instance().invalidate(oldPath);
        jark::ThumbnailService::instance().invalidate(newPath);
        imgFileList[curFileIdx] = newPath;
        const bool retained = imgDB.renameKey(oldPath, newPath, pendingLoad_ ? nullptr : curPar.imageAssetPtr);
        if (pendingLoad_) {
            // 当前画面可能还是上一张或缩略预览，只改等待路径，真图仍由异步接管收尾。
            pendingLoadPath_ = newPath;
            previewVersion_ = 0;
            imgDB.requestPreload(newPath);
            if (allowPreviewSwap_)
                jark::ThumbnailService::instance().updateRequests({ newPath });
        }
        updateNavigationDirectory(false);
        JARK_LOG("rename: {} -> {} retained={} pending={}", jarkUtils::wstringToUtf8(oldPath),
            jarkUtils::wstringToUtf8(newPath), retained, pendingLoad_);
        operateQueue.push({ ActionENUM::refresh });
    }

    // 复制/移动当前图片到目标文件夹（首次使用时选择并记住）：目标不存在自动创建，
    // 重名按资源管理器习惯让到 "名 (2).ext"，绝不覆盖已有文件；移动成功后与删除一样
    // 从列表摘掉当前项并显示下一张。
    // 当前资源里内嵌的视频（实况照片的尾部视频 / 侧车视频 / 直接打开的视频文件）
    const jark::VideoSource* currentVideoSource() const {
        const ImageAsset* asset = curPar.imageAssetPtr.get();
        if (!asset || !asset->videoSource || asset->videoSource->data.empty())
            return nullptr;
        return asset->videoSource.get();
    }

    bool hasExportableVideo() const override {
        return currentVideoSource() != nullptr;
    }

    bool canSetBackground() const override {
        return !backgroundService_.busy() && !pendingLoad_ &&
            curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size()) &&
            imgFileList[curFileIdx] != m_wndCaption && curPar.imageAssetPtr &&
            curPar.imageAssetPtr->placeholder == PlaceholderKind::None &&
            (!curPar.imageAssetPtr->primaryFrame.empty() || !curPar.imageAssetPtr->frames.empty() ||
                curPar.imageAssetPtr->packedImage);
    }

    jark::BackgroundService backgroundService_;
    static constexpr UIStringId kStrSettingBackground = UIStringId::SettingBackground;
    static constexpr UIStringId kStrDesktopBackgroundSet = UIStringId::DesktopWallpaperSet;
    static constexpr UIStringId kStrLockBackgroundSet = UIStringId::LockScreenBackgroundSet;
    static constexpr UIStringWideId kStrBackgroundFailedW = UIStringWideId::FailedToSetBackground;
    static constexpr UIStringWideId kStrBackgroundFailureHintW = UIStringWideId::CheckThatTheImage;
    std::string backgroundStatus_;
    std::chrono::steady_clock::time_point backgroundStatusUntil_{};

    void updateBackgroundStatus() {
        // 工具窗禁用了主窗口，不能在它下面再弹错误框；失焦时也不抢回前台。
        if (!anyWindowVisible() && GetForegroundWindow() == m_hWnd) {
            if (auto result = backgroundService_.takeResult()) {
                if (result->succeeded) {
                    backgroundStatus_ = getUIString(result->target == jark::BackgroundTarget::Desktop ?
                        kStrDesktopBackgroundSet : kStrLockBackgroundSet);
                    backgroundStatusUntil_ = std::chrono::steady_clock::now() + std::chrono::seconds(4);
                }
                else {
                    backgroundStatus_.clear();
                    const auto text = std::format(L"{}\n0x{:08X}\n\n{}", getUIStringW(kStrBackgroundFailedW).c_str(),
                        static_cast<unsigned long>(result->error), getUIStringW(kStrBackgroundFailureHintW).c_str());
                    jark::ui::DialogService::instance().error(getUIString(UIStringId::Jarkviewer),
                        jarkUtils::wstringToUtf8(text));
                }
                markPresentRequested();
            }
        }
        if (!backgroundStatus_.empty() && std::chrono::steady_clock::now() >= backgroundStatusUntil_) {
            backgroundStatus_.clear();
            markPresentRequested();
        }
    }

    void drawBackgroundStatus() {
        if (backgroundStatus_.empty())
            return;
        const float padding = static_cast<float>(dp(10));
        const auto size = ImGui::CalcTextSize(backgroundStatus_.c_str());
        const ImVec2 top = uiPos((winWidth - size.x) * 0.5f - padding, static_cast<float>(dp(14)));
        auto* draw = ImGui::GetForegroundDrawList();
        draw->AddRectFilled(top, { top.x + size.x + padding * 2, top.y + size.y + padding * 2 },
            IM_COL32(30, 30, 30, m_hdrSwapChainActive ? 255 : 235), static_cast<float>(dp(5)));
        draw->AddText({ top.x + padding, top.y + padding }, IM_COL32_WHITE, backgroundStatus_.c_str());
    }

    // 导出实况照片/视频文件里的视频：数据本来就是完整容器（livp 解包的 .mov、
    // Android 尾部切片、Samsung 尾部 MP4、或整个视频文件），原样落盘即可。
    void exportCurrentVideo() {
        const jark::VideoSource* source = currentVideoSource();
        if (!source)
            return;

        const std::wstring extension = source->extension.empty() ? L"mp4" : source->extension;
        std::wstring defaultName;
        if (curFileIdx >= 0 && curFileIdx < (int)imgFileList.size())
            defaultName = std::filesystem::path(imgFileList[curFileIdx]).stem().wstring();
        if (defaultName.empty())
            defaultName = L"video";
        defaultName += L"." + extension;

        const std::wstring target = jarkUtils::saveVideoDialogW(
            getUIStringW(UIStringWideId::ExportVideo).str(), defaultName, extension, m_hWnd);
        if (target.empty())
            return; // 用户取消

        const bool ok = jarkUtils::writeFileAtomically(target, source->data);

        if (!ok) {
            auto errMsg = std::format(L"{} 0x{:08X}", getUIStringW(UIStringWideId::FailedToExportVideo).c_str(),
                static_cast<unsigned>(GetLastError()));
            jark::ui::DialogService::instance().error(getUIString(UIStringId::Jarkviewer),
                jarkUtils::wstringToUtf8(errMsg));
            return;
        }

        JARK_LOG("export video: {} ({} bytes)", jarkUtils::wstringToUtf8(target), source->data.size());
    }

    void copyOrMoveCurrentImage(bool move, bool rotationChecked = false) {
        if (curFileIdx < 0 || curFileIdx >= (int)imgFileList.size() ||
            imgFileList[curFileIdx] == m_wndCaption)
            return;

        if (GlobalVar::settingParameter.copyTargetDir.empty()) {
            const std::wstring chosen = jarkUtils::SelectFolder(m_hWnd);
            if (chosen.empty())
                return;
            GlobalVar::settingParameter.copyTargetDir = chosen;
        }

        const std::wstring target = GlobalVar::settingParameter.copyTargetDir;
        const std::filesystem::path source(imgFileList[curFileIdx]);
        std::error_code errorCode;

        const auto showError = [&]() {
            auto errMsg = std::format(L"{} 0x{:08X}", getUIStringW(move ? UIStringWideId::MoveFailedErrorCode : UIStringWideId::CopyFailedErrorCode).c_str(),
                static_cast<unsigned>(errorCode.value()));
            jark::ui::DialogService::instance().error(getUIString(UIStringId::Jarkviewer),
                jarkUtils::wstringToUtf8(errMsg));
        };

        std::filesystem::create_directories(target, errorCode); // 目标不存在自动创建（含多层）
        if (errorCode) {
            showError();
            return;
        }

        if (move && !rotationChecked && hasPendingExifRotation()) {
            requestPendingExifRotation([this](bool proceed) {
                if (proceed)
                    copyOrMoveCurrentImage(true, true);
            });
            return;
        }

        // 重名让路：a.png -> "a (2).png"；无扩展名文件直接追加 " (2)"
        const std::wstring ext = source.extension().wstring();
        std::filesystem::path destination = std::filesystem::path(target) / source.filename();
        for (int index = 2; std::filesystem::exists(destination, errorCode) && !errorCode && index < 10000; ++index) {
            destination = std::filesystem::path(target) /
                (source.stem().wstring() + std::format(L" ({})", index) + ext);
        }

        if (move) {
            std::filesystem::rename(source, destination, errorCode);
            if (errorCode) {
                // 跨盘移动 rename 会失败，退化为复制 + 删除
                errorCode.clear();
                std::filesystem::copy_file(source, destination, std::filesystem::copy_options::none, errorCode);
                if (!errorCode)
                    std::filesystem::remove(source, errorCode);
            }
        }
        else {
            std::filesystem::copy_file(source, destination, std::filesystem::copy_options::none, errorCode);
        }

        if (errorCode) {
            showError();
            return;
        }

        JARK_LOG("{}: {} -> {}", move ? "move" : "copy",
            jarkUtils::wstringToUtf8(source.wstring()), jarkUtils::wstringToUtf8(destination.wstring()));

        if (move) {
            // 与删除相同的收尾：从列表摘掉当前项、显示下一张
            jark::ThumbnailService::instance().invalidate(source.wstring());
            stopMediaPlayback();
            imgFileList.erase(imgFileList.begin() + curFileIdx);

            if (imgFileList.empty()) {
                imgFileList.emplace_back(m_wndCaption);
                curFileIdx = 0;
                imgDB.put(m_wndCaption, placeholderAsset(PlaceholderKind::Home, {}, getUIString(UIStringId::UseCtrlOOr)));
            }
            else if (curFileIdx >= (int)imgFileList.size()) {
                curFileIdx = (int)imgFileList.size() - 1;
            }

            if (auto asset = requestCurrentImage(imgFileList[(curFileIdx + 1) % imgFileList.size()])) {
                curPar.imageAssetPtr = std::move(asset);
                updatePlaceholderImage();
                curPar.Init(winWidth, winHeight);
            }
            updateNavigationDirectory();
            operateQueue.push({ ActionENUM::refresh });
        }
    }

    // 用外部编辑器打开当前图片；未设置过编辑器时先选择并记住。图片路径整体加引号
    // 传给编辑器（带空格的路径是常态），编辑器路径不经过命令行拆分。
    void openWithExternalEditor() {
        if (curFileIdx < 0 || curFileIdx >= (int)imgFileList.size() ||
            imgFileList[curFileIdx] == m_wndCaption)
            return;

        if (GlobalVar::settingParameter.externalEditor.empty()) {
            const std::wstring chosen = jarkUtils::SelectFile(m_hWnd, UIStringWideId::ChooseExternalEditor);
            if (chosen.empty())
                return;
            GlobalVar::settingParameter.externalEditor = chosen;
        }

        const std::wstring editor = GlobalVar::settingParameter.externalEditor;
        const std::wstring file = imgFileList[curFileIdx];
        const INT_PTR result = reinterpret_cast<INT_PTR>(ShellExecuteW(m_hWnd, L"open",
            editor.c_str(), (L"\"" + file + L"\"").c_str(), nullptr, SW_SHOWNORMAL));
        if (result <= 32) {
            auto errMsg = std::format(L"{} {}", getUIStringW(UIStringWideId::FailedToLaunchExternal).c_str(), result);
            jark::ui::DialogService::instance().error(getUIString(UIStringId::Jarkviewer),
                jarkUtils::wstringToUtf8(errMsg));
        }
    }

    // 矢量图（SVG）在缩放稳定后按需重新光栅化；返回 true 表示位图已更新、需要重绘
    bool refreshVectorRasterIfNeeded() {
        if (!curPar.imageAssetPtr)
            return false;

        // 高清块只服务当前这张图：切走后立刻释放上一张的，
        // 否则 LRU 里每张放大过的 SVG 都会攒一份几十 MB 的位图
        auto currentVector = curPar.imageAssetPtr->vectorSource;
        bool changed = false;
        if (auto previous = lastDetailVector_.lock(); previous && previous != currentVector) {
            previous->detailFrame.release();
            previous->detailRotation = -1;
            previous->detailLeft = previous->detailTop = previous->detailWidth = previous->detailHeight = 0.0;
        }
        lastDetailVector_ = currentVector;
        if (!currentVector)
            return false;

        const auto& vectorImage = *currentVector;
        const int intrinsicLongEdge = (std::max)(vectorImage.intrinsicWidth, vectorImage.intrinsicHeight);
        const int targetEdge = jark::vectorTargetEdge(
            *curPar.imageAssetPtr, curPar.zoomCur, CurImageParameter::ZOOM_BASE);

        changed = jark::refreshVectorRaster(*curPar.imageAssetPtr, targetEdge) || changed;
        // 放大超过全幅上限后，全幅位图（鸟瞰、缩略图、打印/批处理仍用它）已经榨不出细节，
        // 再按当前可视区域出一张 1:1 于屏幕的高清块；缩回上限以内就把它丢掉省内存。
        const double scale = static_cast<double>(curPar.zoomCur) / static_cast<double>(CurImageParameter::ZOOM_BASE);
        if (intrinsicLongEdge * scale > static_cast<double>(jark::VECTOR_RASTER_MAX_EDGE)) {
            changed = refreshVectorDetailTile() || changed;
        }
        else if (!vectorImage.detailFrame.empty()) {
            curPar.imageAssetPtr->vectorSource->detailFrame.release();
            curPar.imageAssetPtr->vectorSource->detailRotation = -1;
            changed = true;
        }

        if (changed) {
            if (curFileIdx >= 0 && curFileIdx < static_cast<int>(imgFileList.size()))
                imgDB.refreshBytes(imgFileList[curFileIdx]);
            operateQueue.push({ ActionENUM::refresh });
        }
        return changed;
    }

    // 按当前可视区域光栅化高清块（见 VectorImage::detailFrame）；返回 true 表示位图有变化
    bool refreshVectorDetailTile() {
        auto& vectorImage = *curPar.imageAssetPtr->vectorSource;
        const auto geometry = jark::imageGeometry(viewState(), { winWidth, winHeight });
        const int nominalW = geometry.nominalSize.width;
        const int nominalH = geometry.nominalSize.height;
        if (nominalW <= 0 || nominalH <= 0 || geometry.scale <= 0.0 ||
            geometry.visible.width <= 0.0 || geometry.visible.height <= 0.0)
            return false;

        // 复用判断只看**可视区域**：位图会带余量渲染，可视区域还在旧块里就不用重来，
        // 否则每帧都要重算（余量会被逐帧的微小移动一点点吃掉）
        constexpr double PAD = 0.25;
        const bool sameRotation = vectorImage.detailRotation == curPar.rotation &&
            !vectorImage.detailFrame.empty() && vectorImage.detailWidth > 0.0;
        const bool covers = sameRotation &&
            vectorImage.detailLeft <= geometry.visible.x + 1e-6 &&
            vectorImage.detailTop <= geometry.visible.y + 1e-6 &&
            vectorImage.detailLeft + vectorImage.detailWidth >= geometry.visible.x + geometry.visible.width - 1e-6 &&
            vectorImage.detailTop + vectorImage.detailHeight >= geometry.visible.y + geometry.visible.height - 1e-6;
        const double currentPixelsPerNominal = sameRotation
            ? vectorImage.detailFrame.cols / (vectorImage.detailWidth * nominalW) : 0.0;
        if (covers && currentPixelsPerNominal >= geometry.scale * 0.7)
            return false;

        const double padX = geometry.visible.width * PAD;
        const double padY = geometry.visible.height * PAD;
        const double left = std::clamp(geometry.visible.x - padX, 0.0, 1.0);
        const double top = std::clamp(geometry.visible.y - padY, 0.0, 1.0);
        const double right = std::clamp(geometry.visible.x + geometry.visible.width + padX, 0.0, 1.0);
        const double bottom = std::clamp(geometry.visible.y + geometry.visible.height + padY, 0.0, 1.0);
        if (right <= left || bottom <= top)
            return false;

        // 目标分辨率：一个屏幕像素对一个位图像素；长边超上限时整体缩小
        double pixelsPerNominal = geometry.scale;
        const double tileW = (right - left) * nominalW * pixelsPerNominal;
        const double tileH = (bottom - top) * nominalH * pixelsPerNominal;
        const double limit = static_cast<double>(jark::VECTOR_DETAIL_MAX_EDGE) / (std::max)(tileW, tileH);
        if (limit < 1.0)
            pixelsPerNominal *= limit;

        const int tileX0 = static_cast<int>(std::floor(left * nominalW));
        const int tileY0 = static_cast<int>(std::floor(top * nominalH));
        const int tileX1 = static_cast<int>(std::ceil(right * nominalW));
        const int tileY1 = static_cast<int>(std::ceil(bottom * nominalH));
        const int outW = (std::max)(1, static_cast<int>(std::lround((tileX1 - tileX0) * pixelsPerNominal)));
        const int outH = (std::max)(1, static_cast<int>(std::lround((tileY1 - tileY0) * pixelsPerNominal)));

        const auto begin = std::chrono::steady_clock::now();
        cv::Mat tile = jark::renderVectorImageRegion(vectorImage,
            cv::Rect2d(tileX0, tileY0, tileX1 - tileX0, tileY1 - tileY0), curPar.rotation, outW, outH);
        if (tile.empty())
            return false;
        JARK_LOG("矢量高清块：{}x{}，名义区域 ({},{})-({},{})，旋转 {}，{:.0f} ms",
            tile.cols, tile.rows, tileX0, tileY0, tileX1, tileY1, curPar.rotation,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());

        vectorImage.detailFrame = std::move(tile);
        vectorImage.detailRotation = curPar.rotation;
        vectorImage.detailLeft = static_cast<double>(tileX0) / nominalW;
        vectorImage.detailTop = static_cast<double>(tileY0) / nominalH;
        vectorImage.detailWidth = static_cast<double>(tileX1 - tileX0) / nominalW;
        vectorImage.detailHeight = static_cast<double>(tileY1 - tileY0) / nominalH;
        return true;
    }

    // —— 叠加界面：用 ImGui 的前景绘制列表贴 mainRes 雪碧图与信息面板 ——
    // 命中区域仍由 cursorPos 决定（见 OnMouseMove），这里只负责画。

    struct CompareSlot {
        std::wstring path;
        std::shared_ptr<ImageAsset> asset;
        int rotation = 0;
        cv::Rect crop;
        cv::Mat croppedImage;
        const cv::Mat* croppedLevel = nullptr;
    };
    bool compareMode_ = false;
    std::vector<CompareSlot> compareSlots_;
    std::array<cv::Rect, 4> compareRects_{};
    std::array<cv::Size, 4> compareImageSizes_{};
    std::array<cv::Mat, 4> compareFallback_{};
    std::array<bool, 4> compareSlotUnavailable_{};
    bool compareRendererUnavailable_ = false;
    cv::Point2d compareCenter_{ 0.5, 0.5 };
    double compareZoom_ = 1.0;
    int compareSelected_ = 0;
    bool compareDragging_ = false;
    cv::Point compareLastPointer_{};

    OverlayIcons overlayIcons;

    static ImU32 imColor(uint32_t argb, float alphaScale = 1.0f) {
        const int alpha = static_cast<int>(((argb >> 24) & 0xFF) * alphaScale);
        return IM_COL32((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF, alpha);
    }

    // 幻灯片播放期间画面上只留图片本身：鸟瞰图/底部预览带/EXIF 面板/悬停按钮/实况角标
    // 全部不画，对应的鼠标命中（预览带悬停、面板滚轮、角标重播）也一起停——
    // 否则"看不见的控件"还在吃鼠标。（按钮隐藏了但左右边缘点击换图仍然有效。）
    // ESC 停止播放后原样恢复，不改动任何设置项。
    bool hidesOverlayUi() const {
        return slideshowActive;
    }

    bool hasOverlayUi() const {
        return extraUIFlag != ShowExtraUI::none && winWidth >= dp(100) && winHeight >= dp(100) &&
            !hidesOverlayUi();
    }

    // 客户区坐标 → ImGui 坐标。多视口模式下主视口的原点是"客户区左上角在屏幕上的位置"，
    // 直接按客户区坐标绘制会让整个叠加层偏移（动画控制条甚至会有一半被顶到客户区上边）。
    static ImVec2 uiPos(float x, float y) {
        const ImVec2 origin = ImGui::GetMainViewport()->Pos;
        return { origin.x + x, origin.y + y };
    }

    // 把一块资源切片贴到客户区坐标 (x, y)：尺寸按 DPI 缩放，与热区保持一致
    void drawOverlayIcon(const OverlayIcons::Slice& slice, float x, float y, bool hdrOpaqueBackdrop) {
        const ImTextureID texture = overlayIcons.texture();
        if (texture == 0)
            return;

        const float scale = uiScale();
        if (m_hdrSwapChainActive && hdrOpaqueBackdrop) {
            const ImVec2 min = uiPos(x, y);
            const ImVec2 max = uiPos(x + slice.w * scale, y + slice.h * scale);
            const float radius = 7.0f * scale;
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            draw->AddRectFilled(min, max, IM_COL32(22, 24, 29, 255), radius);
            draw->AddRect(min, max, IM_COL32(224, 228, 236, 255), radius, 0, scale);
        }
        ImGui::GetForegroundDrawList()->AddImage(texture, uiPos(x, y),
            uiPos(x + slice.w * scale, y + slice.h * scale),
            OverlayIcons::uv0(slice), OverlayIcons::uv1(slice));
    }

    void drawOverlayUi() {
        if (!hasOverlayUi())
            return;

        const float scale = uiScale();
        const float winW = static_cast<float>(winWidth);
        const float winH = static_cast<float>(winHeight);

        // 左右边缘的图标：水平贴边，垂直居中于给定的中心线
        auto drawEdgeIcon = [&](const OverlayIcons::Slice& slice, bool rightEdge, float centerY) {
            const float x = rightEdge ? winW - slice.w * scale : 0.0f;
            drawOverlayIcon(slice, x, centerY - slice.h * scale * 0.5f, false);
        };

        switch (extraUIFlag) {
        case ShowExtraUI::rotateLeftButton:
            drawEdgeIcon(OverlayIcons::rotateLeft, false, winH * 0.125f);
            break;

        case ShowExtraUI::leftArrow:
            drawEdgeIcon(OverlayIcons::leftArrow, false, winH * 0.5f);
            break;

        case ShowExtraUI::printer:
            drawEdgeIcon(OverlayIcons::printer, false, winH * 0.875f);
            break;

        case ShowExtraUI::setting:
            drawEdgeIcon(OverlayIcons::setting, true, winH * 0.875f);
            break;

        case ShowExtraUI::rightArrow:
            drawEdgeIcon(OverlayIcons::rightArrow, true, winH * 0.5f);
            break;

        case ShowExtraUI::rotateRightButton:
            drawEdgeIcon(OverlayIcons::rotateRight, true, winH * 0.125f);
            break;

        case ShowExtraUI::animationBar: {
            // 整条 200x50：上一帧 / 暂停继续 / 下一帧 / 保存当前帧（热区按 4 段 50 宽切分）
            const OverlayIcons::Slice& bar = curPar.isAnimationPause
                ? OverlayIcons::barPaused : OverlayIcons::barPlaying;
            drawOverlayIcon(bar, (winW - bar.w * scale) * 0.5f, 0.0f, true);
        } break;
        }
    }

    // 等待解码的浮标：贴客户区左上角显示已等待秒数；"画面"本身由主页垫底或旧图停留
    void drawLoadingBadge() {
        // 幻灯片播放中不闪这个浮标：换图时若目标图还没落缓存就会亮一下（通常只亮 0.0s，
        // 但每张都闪，全屏播放里很扎眼）。加载本身照旧进行，只是不画。
        if ((!pendingLoad_ && !fullImageTask_.valid()) || hidesOverlayUi())
            return;

        const float scale = uiScale();
        const auto start = pendingLoad_ ? pendingLoadStart_ : fullImageStart_;
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const std::string label = std::format("{} {:.1f}s", getUIString(UIStringId::Loading2), elapsedMs / 1000.0);

        const float padX = 9.0f * scale;
        const float padY = 4.0f * scale;
        const ImVec2 textSize = ImGui::GetFont()->CalcTextSizeA(
            ImGui::GetFontSize(), FLT_MAX, 0.0f, label.c_str());
        const float x = 12.0f * scale;
        const float y = 12.0f * scale;

        ImDrawList* drawList = ImGui::GetForegroundDrawList();
        drawList->AddRectFilled(uiPos(x, y), uiPos(x + textSize.x + padX * 2.0f, y + textSize.y + padY * 2.0f),
            imColor(GlobalVar::currentTheme.BG_DEEP, m_hdrSwapChainActive ? 1.0f : 0.82f), 6.0f * scale);
        drawList->AddText(uiPos(x + padX, y + padY), imColor(GlobalVar::currentTheme.FG), label.c_str());
    }

    // 「实况」角标：贴图片左上角（放大裁切时夹回可视区内），半透明底 + 文字，悬停高亮；
    // 悬停的重播动作在 OnMouseMove 里（见 liveBadgeHit）。只标实况照片，视频文件不带。
    void drawLiveBadge() {
        liveBadgeVisible_ = false; // 角标不可见 = 不可点、不可悬停重播（liveBadgeHit 看它）

        if (!currentIsLivePhoto_ || !curPar.imageAssetPtr ||
            curPar.imageAssetPtr->placeholder != PlaceholderKind::None || hidesOverlayUi())
            return;

        const auto geometry = jark::imageGeometry(viewState(), { winWidth, winHeight });
        if (geometry.scale <= 0)
            return;

        const float scale = uiScale();
        const std::string label = getUIString(UIStringId::LIVE);
        const float padX = 9.0f * scale;
        const float padY = 4.0f * scale;
        const ImVec2 textSize = ImGui::GetFont()->CalcTextSizeA(
            ImGui::GetFontSize(), FLT_MAX, 0.0f, label.c_str());
        const float badgeW = textSize.x + padX * 2.0f;
        const float badgeH = textSize.y + padY * 2.0f;
        const float margin = 8.0f * scale;

        const float x = std::clamp(static_cast<float>(geometry.origin.x) + margin, margin,
            (std::max)(margin, winWidth - badgeW - margin));
        const float y = std::clamp(static_cast<float>(geometry.origin.y) + margin, margin,
            (std::max)(margin, winHeight - badgeH - margin));

        liveBadgeRect_ = { x, y, badgeW, badgeH };
        liveBadgeVisible_ = true;

        ImDrawList* drawList = ImGui::GetForegroundDrawList();
        const ImU32 background = liveBadgeHovered_
            ? ImGui::GetColorU32(ImGuiCol_ButtonHovered)
            : imColor(GlobalVar::currentTheme.BG_DEEP, m_hdrSwapChainActive ? 1.0f : 0.72f);
        drawList->AddRectFilled(uiPos(x, y), uiPos(x + badgeW, y + badgeH), background, 6.0f * scale);
        drawList->AddText(uiPos(x + padX, y + padY), imColor(GlobalVar::currentTheme.FG), label.c_str());
    }

    // EXIF 面板的附加信息（直方图/内嵌 ICC 简介名）：切图时算一次（直方图要遍历像素）
    void updateExifPanelExtras() {
        if (!curPar.imageAssetPtr || curPar.imageAssetPtr->placeholder != PlaceholderKind::None)
            return;
        if (panelInfoToken_ == curPar.sourceToken && curPar.sourceToken != 0)
            return;
        panelInfoToken_ = curPar.sourceToken;

        histogramReady_ = false;
        histogramPeak_ = 0;
        panelColorSpace_.clear();

        // RGB 直方图：二维网格按 sqrt(total / 4M) 采样（避免按总像素比值同时作用于 X/Y 造成平方级欠采样）
        const cv::Mat image = currentSourceImage();
        cv::Mat sampleImage;
        if (!image.empty()) {
            if (image.depth() == CV_8U)
                sampleImage = image;
            else if (image.depth() == CV_16U)
                image.convertTo(sampleImage, CV_8U, 1.0 / 257.0);
        }
        if (!sampleImage.empty() &&
            (sampleImage.channels() == 1 || sampleImage.channels() == 3 || sampleImage.channels() == 4)) {
            for (auto& channel : histogram_)
                channel.fill(0);
            const double totalPixels = static_cast<double>(sampleImage.rows) * static_cast<double>(sampleImage.cols);
            const int step = totalPixels > static_cast<double>(4u << 20)
                ? (std::max)(1, static_cast<int>(std::ceil(std::sqrt(totalPixels / static_cast<double>(4u << 20)))))
                : 1;
            const int channels = sampleImage.channels();
            for (int y = 0; y < sampleImage.rows; y += step) {
                const uint8_t* row = sampleImage.ptr<uint8_t>(y);
                if (channels == 1) {
                    for (int x = 0; x < sampleImage.cols; x += step) {
                        const uint8_t v = row[x];
                        ++histogram_[0][v];
                        ++histogram_[1][v];
                        ++histogram_[2][v];
                    }
                }
                else {
                    for (int x = 0; x < sampleImage.cols; x += step) {
                        const uint8_t* px = row + static_cast<size_t>(x) * channels;
                        ++histogram_[0][px[2]]; // R
                        ++histogram_[1][px[1]]; // G
                        ++histogram_[2][px[0]]; // B
                    }
                }
            }
            for (const auto& channel : histogram_) {
                for (uint32_t count : channel)
                    histogramPeak_ = (std::max)(histogramPeak_, count);
            }
            histogramReady_ = histogramPeak_ > 0;
        }

        if (!curPar.imageAssetPtr->iccProfile.empty())
            panelColorSpace_ = ColorManager::profileDescription(curPar.imageAssetPtr->iccProfile);
    }

    // RGB 直方图：三条通道半透明叠加（128 列、两档合一），底部一条基线
    void drawHistogram(ImDrawList* drawList, float left, float top, float right, float height) const {
        constexpr int kColumns = 128;
        constexpr ImU32 kChannelColors[3] = {
            IM_COL32(255, 82, 82, 128),
            IM_COL32(82, 255, 82, 128),
            IM_COL32(82, 82, 255, 128),
        };

        const float width = right - left;
        const float baseY = top + height;
        drawList->AddRectFilled(uiPos(left, top), uiPos(right, baseY), imColor(GlobalVar::currentTheme.BG, 0.45f));

        const float columnWidth = width / kColumns;
        for (int channel = 0; channel < 3; ++channel) {
            for (int column = 0; column < kColumns; ++column) {
                const uint32_t value = (std::max)(histogram_[channel][column * 2], histogram_[channel][column * 2 + 1]);
                if (value == 0)
                    continue;
                const float barHeight = static_cast<float>(value) / histogramPeak_ * (height - 2.0f);
                drawList->AddRectFilled(
                    uiPos(left + column * columnWidth, baseY - barHeight),
                    uiPos(left + (column + 1) * columnWidth, baseY), kChannelColors[channel]);
            }
        }
        drawList->AddLine(uiPos(left, baseY), uiPos(right, baseY), imColor(GlobalVar::currentTheme.FG, 0.35f));
    }

    // EXIF/AI 提示词面板：半透明底 + 直方图/色彩空间/质量头部 + 可滚动的折行文本
    void drawExifPanel() {
        exifPanelRect_ = {};
        exifPanelClose_ = {};
        exifPanelCloseHovered_ = false;
        if (hidesOverlayUi()) {
            return;
        }

        if (!showExif || winWidth < dp(100) || winHeight < dp(100))
            return;

        if (!curPar.imageAssetPtr || curPar.imageAssetPtr->exifInfo.empty())
            return;

        updateExifPanelExtras();

        ImDrawList* drawList = ImGui::GetForegroundDrawList();
        const float scale = uiScale();
        const float padding = static_cast<float>(dp(12));
        const float panelWidth = (winWidth - padding * 2.0f) / 4.0f;
        const float panelHeight = winHeight - padding * 2.0f;
        exifPanelRect_ = { padding, padding, panelWidth, panelHeight };
        const float closeSize = 18.0f * scale;
        exifPanelClose_ = { padding + panelWidth - closeSize - 4.0f * scale,
            padding + 4.0f * scale, closeSize, closeSize };
        exifPanelCloseHovered_ = exifPanelCloseHit(static_cast<int>(mousePos.x), static_cast<int>(mousePos.y));

        drawList->AddRectFilled(uiPos(padding, padding), uiPos(padding + panelWidth, padding + panelHeight),
            imColor(GlobalVar::currentTheme.BG_DEEP, m_hdrSwapChainActive ? 1.0f : 0.82f), 8.0f * scale);
        if (m_hdrSwapChainActive) {
            drawList->AddRect(uiPos(padding, padding), uiPos(padding + panelWidth, padding + panelHeight),
                imColor(GlobalVar::currentTheme.FG_DEEP, 0.35f), 8.0f * scale);
        }

        const float contentLeft = padding + dp(10);
        const float contentRight = padding + panelWidth - dp(10);
        float contentTop = padding + dp(8);

        // 头部：直方图与内嵌 ICC 的名字、JPEG 质量（都是"当前这张图"的附加信息）
        if (histogramReady_) {
            drawHistogram(drawList, contentLeft, contentTop, contentRight, static_cast<float>(dp(56)));
            contentTop += dp(56) + dp(6);
        }
        if (!panelColorSpace_.empty()) {
            const std::string line = std::format("{}: {}", getUIString(UIStringId::ColorSpaceLabel), panelColorSpace_);
            drawList->AddText(uiPos(contentLeft, contentTop), imColor(GlobalVar::currentTheme.FG), line.c_str());
            contentTop += ImGui::GetTextLineHeight();
        }
        if (curPar.imageAssetPtr->jpegQuality > 0) {
            const std::string line = formatUIString(UIStringId::JPEGQualityEstimate, curPar.imageAssetPtr->jpegQuality);
            drawList->AddText(uiPos(contentLeft, contentTop), imColor(GlobalVar::currentTheme.FG), line.c_str());
            contentTop += ImGui::GetTextLineHeight();
        }

        // 图像缓存的两行统计与其它界面文案共用多语言目录。
        // 用途是排查"翻页为什么慢 / 内存占到多少"：占了多少 vs 上限、真解码了几次、
        // 淘汰了几条、有多少次是因为"当前图太大"跳过了邻图预取。
        {
            const auto stats = imgDB.stats();
            const auto gb = [](size_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0); };
            // 字节上限理论上可以是不限（setByteBudget(0)），别把它打成天文数字
            const std::string budgetText = stats.budget == SIZE_MAX
                ? getUIString(UIStringId::Unlimited)
                : gb(stats.budget) >= 10.0 ? std::format("{:.1f}", gb(stats.budget))
                                           : std::format("{:.2f}", gb(stats.budget));
            const std::string line1 = formatUIString(UIStringId::ImageCacheUsage, stats.entries, stats.capacity,
                gb(stats.bytes), budgetText);
            const std::string line2 = formatUIString(UIStringId::ImageCacheCounters,
                stats.decodes, stats.evictions, prefetchSkips_);
            for (const std::string& line : { line1, line2 }) {
                drawList->AddText(uiPos(contentLeft, contentTop), imColor(GlobalVar::currentTheme.FG), line.c_str());
                contentTop += ImGui::GetTextLineHeight();
            }
        }
        if (contentTop > padding + dp(8)) {
            contentTop += dp(4);
            drawList->AddLine(uiPos(contentLeft, contentTop), uiPos(contentRight, contentTop),
                imColor(GlobalVar::currentTheme.FG, 0.25f));
            contentTop += dp(6);
        }

        // 文本区：先量总高再画（滚动偏移 + 裁剪区间），屏外的行直接跳过
        const float textBottom = padding + panelHeight - dp(8);
        const float textViewHeight = textBottom - contentTop;
        const std::string& text = curPar.imageAssetPtr->exifInfo;
        const float totalHeight = drawWrappedText(nullptr, contentLeft, 0.0f, contentRight,
            0.0f, 0.0f, text, 0, false);
        exifPanelMaxScroll_ = (std::max)(0.0f, totalHeight - textViewHeight);
        exifPanelScroll_ = (std::clamp)(exifPanelScroll_, 0.0f, exifPanelMaxScroll_);

        drawList->PushClipRect(uiPos(contentLeft, contentTop), uiPos(contentRight, textBottom), true);
        drawWrappedText(drawList, contentLeft, contentTop - exifPanelScroll_, contentRight,
            contentTop, textBottom, text, imColor(GlobalVar::currentTheme.FG), true);
        drawList->PopClipRect();

        // 滚动条：贴在面板右缘
        if (exifPanelMaxScroll_ > 0.5f) {
            const float thumbHeight = (std::max)(static_cast<float>(dp(24)), textViewHeight * textViewHeight / totalHeight);
            const float thumbTop = contentTop + (textViewHeight - thumbHeight) * (exifPanelScroll_ / exifPanelMaxScroll_);
            drawList->AddRectFilled(uiPos(contentRight + dp(2), contentTop),
                uiPos(contentRight + dp(4), textBottom), imColor(GlobalVar::currentTheme.FG, 0.15f));
            drawList->AddRectFilled(uiPos(contentRight + dp(2), thumbTop),
                uiPos(contentRight + dp(4), thumbTop + thumbHeight), imColor(GlobalVar::currentTheme.FG, 0.45f));
        }

        // 最后绘制关闭按钮，确保头部直方图和滚动内容不会覆盖它。
        if (!exifPanelClose_.empty()) {
            if (exifPanelCloseHovered_)
                drawList->AddRectFilled(uiPos(exifPanelClose_.x, exifPanelClose_.y),
                    uiPos(exifPanelClose_.x + exifPanelClose_.width,
                        exifPanelClose_.y + exifPanelClose_.height),
                    IM_COL32(200, 55, 55, 230), 5.0f * scale);
            const float inset = 5.0f * scale;
            const ImU32 closeColor = exifPanelCloseHovered_
                ? ImGui::GetColorU32(ImGuiCol_Text)
                : ImGui::GetColorU32(ImGuiCol_TextDisabled);
            drawList->AddLine(uiPos(exifPanelClose_.x + inset, exifPanelClose_.y + inset),
                uiPos(exifPanelClose_.x + exifPanelClose_.width - inset,
                    exifPanelClose_.y + exifPanelClose_.height - inset),
                closeColor, 1.5f * scale);
            drawList->AddLine(uiPos(exifPanelClose_.x + exifPanelClose_.width - inset,
                    exifPanelClose_.y + inset),
                uiPos(exifPanelClose_.x + inset,
                    exifPanelClose_.y + exifPanelClose_.height - inset),
                closeColor, 1.5f * scale);
        }
    }

    // 按宽度折行（CJK 逐字断行即可；拉丁文尽量在空格处断开）。draw=false 时只测量总高；
    // draw=true 时从 top 起画、clipTop/clipBottom 之外的行跳过（y 仍推进），配合滚动使用。
    // 实现在 jark::ui（播放器的媒体信息面板共用同一份），这里只是补上主视口原点换算。
    float drawWrappedText(ImDrawList* drawList, float left, float top, float right,
        float clipTop, float clipBottom, const std::string& text, ImU32 color, bool draw) {
        return jark::ui::drawWrappedText(drawList, ImGui::GetMainViewport()->Pos, left, top, right,
            clipTop, clipBottom, text, color, draw);
    }

    // 是否有界面窗口（设置/批量/打印/编辑/重命名）在显示
    static bool anyWindowVisible() {
        return SettingWindow::instance().visible() || BatchWindow::instance().visible() ||
            PrintWindow::instance().visible() || EditorWindow::instance().visible() ||
            RenameWindow::instance().visible() || jark::ui::DialogService::instance().blocksInput();
    }

    bool hasVisibleWindows() const override { return anyWindowVisible() || contextMenuVisible(); }

    // ESC 关掉最前面的一个界面窗口（窗口失焦时 ImGui 收不到 Esc，这里兜底）；返回是否关掉了
    static bool closeTopWindow() {
        if (RenameWindow::instance().visible()) {
            RenameWindow::instance().close();
            return true;
        }
        if (EditorWindow::instance().visible()) {
            EditorWindow::instance().close();
            return true;
        }
        if (PrintWindow::instance().visible()) {
            PrintWindow::instance().close();
            return true;
        }
        if (BatchWindow::instance().visible()) {
            BatchWindow::instance().close();
            return true;
        }
        if (SettingWindow::instance().visible()) {
            SettingWindow::instance().close();
            return true;
        }
        return false;
    }

    void DrawUi() override {
        if (compareMode_) {
            drawComparisonOverlay();
            drawContextMenu();
            jark::ui::DialogService::instance().draw();
            jark::ui::UiHost::instance().setUiVisible(contextMenuVisible() ||
                jark::ui::DialogService::instance().visible());
            return;
        }
        const bool windowVisibleBefore = anyWindowVisible();
        syncNavigation();

        drawOverlayUi();
        drawExifPanel();
        drawBackgroundStatus();
        drawLiveBadge();
        drawLoadingBadge();
        navigation.draw(currentSourceImage(), uiPos(0.0f, 0.0f), m_hdrSwapChainActive);
        SettingWindow::instance().draw();
        BatchWindow::instance().draw();
        PrintWindow::instance().draw();
        EditorWindow::instance().draw();
        RenameWindow::instance().draw();
        jark::ui::DialogService::instance().draw();
        drawContextMenu();

        // 重命名弹窗确认后由主窗口统一执行（改名 + 列表/缓存同步）
        if (auto renamed = RenameWindow::instance().takeConfirmedPath())
            applyRename(*renamed);

        // 在窗口绘制之后取可见性：本帧被关掉的窗口立刻把输入还给画布
        const bool windowVisible = anyWindowVisible() || contextMenuVisible();

        auto& uiHost = jark::ui::UiHost::instance();
        uiHost.setUiVisible(hasOverlayUi() || (showExif && !hidesOverlayUi()) || windowVisible ||
            !backgroundStatus_.empty() || fullImageTask_.valid() || jark::ui::DialogService::instance().visible());

        // 本帧刚被关掉的窗口还画在这一帧的画面里，要再补一帧把它擦掉；
        // 否则主循环直接进空闲分支，屏幕停在旧画面上，看起来就是“点了关闭按钮卡住”。
        if (windowVisibleBefore && !windowVisible)
            markPresentRequested();
    }

    void DrawScene() {
        updateBackgroundStatus();
        finishFullImageAction();
        if (!firstSceneDrawn_) {
            firstSceneDrawn_ = true;
            jarkUtils::startupTraceMark("first scene drawn");
        }

        if (pendingLoad_)
            updatePendingLoad();

        updateMediaPlayback(); // 实时播放推进（含音频时钟驱动的帧切换）
        updateSlideshow();     // 幻灯片按间隔自动切换

        // 主页/解码失败占位画面：尺寸、DPI、语言、主题或按钮状态变化时重新绘制
        if (const int placeholderChange = updatePlaceholderImage(); placeholderChange != 0) {
            if (placeholderChange == 2)
                curPar.Init(winWidth, winHeight); // 只有尺寸变化才需要重新布局视图（悬停反馈不动缩放）
            operateQueue.push({ ActionENUM::refresh });
        }

        if (jark::ThumbnailService::instance().consumeChanged())
            markPresentRequested();
        if (SettingWindow::instance().pollAsyncChange() ||
            BatchWindow::instance().pollAsyncChange() ||
            EditorWindow::instance().pollAsyncChange()) {
            jark::ui::UiHost::instance().requestUiFrames();
        }
        jark::ui::UiHost::instance().pollPeriodicUiRefresh();
        syncNavigation();

        if (GlobalVar::isNeedUpdateTheme) {
            GlobalVar::isNeedUpdateTheme = false;
            BOOL themeMode = GlobalVar::isCurrentUIDarkMode;
            DwmSetWindowAttribute(m_hWnd, 20, &themeMode, sizeof(BOOL));
            operateQueue.push({ ActionENUM::refresh });
        }

        if (GlobalVar::isNeedReloadImageCache) {
            GlobalVar::isNeedReloadImageCache = false;
            if (curFileIdx >= 0 && curFileIdx < (int)imgFileList.size()) {
                const auto currentPath = imgFileList[curFileIdx];
                imgDB.clear();
                ++navigationImageVersion;
                if (currentPath != m_wndCaption)
                    jark::ThumbnailService::instance().invalidate(currentPath);

                if (currentPath == m_wndCaption) {
                    imgDB.put(m_wndCaption, placeholderAsset(PlaceholderKind::Home, {}, getUIString(UIStringId::UseCtrlOOr)));
                    if (auto asset = requestCurrentImage(currentPath))
                        curPar.imageAssetPtr = std::move(asset);
                }
                else if (auto asset = requestCurrentImage(imgFileList[(curFileIdx + 1) % imgFileList.size()])) {
                    curPar.imageAssetPtr = std::move(asset);
                }

                updatePlaceholderImage();
                curPar.Init(winWidth, winHeight);
                operateQueue.push({ ActionENUM::refresh });
            }
        }

        if (GlobalVar::isNeedSortFileList) {
            GlobalVar::isNeedSortFileList = false;
            if (imgFileList.size() > 1) {
                // 只换顺序、不换图：缓存按路径索引，无需作废；当前图片的下标跟着走
                jarkUtils::sortImageFileList(imgFileList, GlobalVar::settingParameter.sortMode, curFileIdx);
                updateNavigationDirectory();
                operateQueue.push({ ActionENUM::refresh });
            }
        }

        if (!curPar.imageAssetPtr)
            return;

        auto operateAction = operateQueue.get();
        // 指令可能只改变EXIF/控制条等界面状态，图像纹理不变也必须呈现。
        // 统一在消费指令时请求刷新，避免依赖上一帧的uiVisible而漏掉首次显隐。
        if (operateAction.action != ActionENUM::none)
            markPresentRequested();
        if (operateAction.action != ActionENUM::none && operateAction.action != ActionENUM::refresh &&
            operateAction.action != ActionENUM::preImg && operateAction.action != ActionENUM::nextImg &&
            operateAction.action != ActionENUM::firstImg && operateAction.action != ActionENUM::finalImg &&
            operateAction.action != ActionENUM::rotateLeft && operateAction.action != ActionENUM::rotateRight)
            CancelCanvasTransition();
        if (operateAction.action == ActionENUM::none &&
            curPar.zoomCur == curPar.zoomTarget &&
            curPar.slideCur == curPar.slideTarget &&
            (curPar.imageAssetPtr->format != ImageFormat::Animated ||
                (curPar.imageAssetPtr->format == ImageFormat::Animated && curPar.isAnimationPause))) {

            // 画面已经稳定：此时才把矢量图升级到当前缩放需要的分辨率
            if (refreshVectorRasterIfNeeded())
                return;

            // 平滑重采样预约过"下一帧再算"：这一帧补一次完整绘制（下面只重画界面层，走不到画布）
            if (smoothBlockWakeup_) {
                smoothBlockWakeup_ = false;
                operateQueue.push({ ActionENUM::refresh });
            }

            // 有待处理的界面稳定帧/右键菜单/主动拖拽、或系统要求重绘时才继续出帧，
            // 静止显示的模态工具窗不按显示刷新率持续 Present，避免无意义重绘和部分 Win10 驱动下的翻转模型闪烁。
            const bool presentRequested = consumePresentRequest();
            // 等图期间也要持续出帧：浮标的秒数要跳、轮询也要靠 DrawScene 每帧执行
            if (compareMode_) {
                // Comparison assets are loaded asynchronously, and entering comparison clears the ordinary GPU canvas.
                // Prepare/present the comparison canvas here as well, otherwise this stable-view fast path leaves a blank window.
                presentCurrentImage();
                PresentUiOnly();
            }
            else if (needsUiFrame() || presentRequested || pendingLoad_ || fullImageTask_.valid() ||
                (m_gpuCanvasActive && m_gpuCanvas->transitioning()))
                PresentUiOnly();

            return;
        }

        if (operateAction.action == ActionENUM::batchProcess) {
            // 以当前目录里已识别的图片作为待处理列表
            std::vector<std::wstring> batchFiles;
            for (const auto& file : imgFileList) {
                if (file != m_wndCaption)
                    batchFiles.push_back(file);
            }

            if (batchFiles.empty())
                // 49：当前目录下没有可批量处理的图片（原来写的是 33，那是“关于”菜单项）
                jark::ui::DialogService::instance().notice(UIStringWideId::NoImagesToBatch);
            else
                BatchWindow::instance().open(std::move(batchFiles));
        }

        if (operateAction.action == ActionENUM::editImage) {
            const std::wstring path = (curFileIdx >= 0 && curFileIdx < (int)imgFileList.size())
                ? imgFileList[curFileIdx] : std::wstring();
            withCurrentImage([this, path](const cv::Mat& image) {
                if (!image.empty()) {
                    EditorWindow::instance().open(path, image);
                    operateQueue.push({ ActionENUM::refresh });
                }
            });
            return;
        }

        if (operateAction.action == ActionENUM::printImage) {
            withCurrentImage([rotation = curPar.rotation](const cv::Mat& image) {
                if (!image.empty())
                    PrintWindow::instance().open(image, rotation);
            });
            return;
        }

        if (operateAction.action == ActionENUM::setting) {
            SettingWindow::instance().open(operateAction.value1);
            operateQueue.push({ ActionENUM::refresh });
            return;
        }

        // 以下action均需要刷新画面
        auto clampSlideForZoom = [&](Cood slide, int64_t zoom) {
            const int srcW = (curPar.rotation == 0 || curPar.rotation == 2) ? curPar.width : curPar.height;
            const int srcH = (curPar.rotation == 0 || curPar.rotation == 2) ? curPar.height : curPar.width;
            const int slideXMax = (int)(srcW * zoom / 2 / curPar.ZOOM_BASE);
            const int slideYMax = (int)(srcH * zoom / 2 / curPar.ZOOM_BASE);

            slide.x = std::clamp(slide.x, -slideXMax, slideXMax);
            slide.y = std::clamp(slide.y, -slideYMax, slideYMax);
            return slide;
        };

        auto computeZoomSlide = [&](int64_t zoomNext, int anchorX, int anchorY) {
            Cood slideNext = curPar.slideCur;
            if (anchorX == kActionPointNone || anchorY == kActionPointNone) {
                // 平移量相对客户区中心，按同一比例缩放可固定中心下的图像位置。
                if (curPar.zoomCur > 0) {
                    const double ratio = static_cast<double>(zoomNext) / curPar.zoomCur;
                    slideNext.x = static_cast<int>(std::round(slideNext.x * ratio));
                    slideNext.y = static_cast<int>(std::round(slideNext.y * ratio));
                }
                return clampSlideForZoom(slideNext, zoomNext);
            }

            const int srcW = (curPar.rotation == 0 || curPar.rotation == 2) ? curPar.width : curPar.height;
            const int srcH = (curPar.rotation == 0 || curPar.rotation == 2) ? curPar.height : curPar.width;
            const double halfDiffW_old = (winWidth - (double)srcW * curPar.zoomCur / curPar.ZOOM_BASE) / 2.0;
            const double halfDiffH_old = (winHeight - (double)srcH * curPar.zoomCur / curPar.ZOOM_BASE) / 2.0;

            const int imgLeft = (int)std::round(curPar.slideCur.x + halfDiffW_old);
            const int imgTop = (int)std::round(curPar.slideCur.y + halfDiffH_old);
            const int imgRight = (int)std::round(imgLeft + (double)srcW * curPar.zoomCur / curPar.ZOOM_BASE);
            const int imgBottom = (int)std::round(imgTop + (double)srcH * curPar.zoomCur / curPar.ZOOM_BASE);

            if (anchorX >= imgLeft && anchorX < imgRight && anchorY >= imgTop && anchorY < imgBottom) {
                const double halfDiffW_new = (winWidth - (double)srcW * zoomNext / curPar.ZOOM_BASE) / 2.0;
                const double halfDiffH_new = (winHeight - (double)srcH * zoomNext / curPar.ZOOM_BASE) / 2.0;
                const double srcX = ((double)anchorX - curPar.slideCur.x - halfDiffW_old) * curPar.ZOOM_BASE / curPar.zoomCur;
                const double srcY = ((double)anchorY - curPar.slideCur.y - halfDiffH_old) * curPar.ZOOM_BASE / curPar.zoomCur;
                slideNext.x = (int)std::round(anchorX - halfDiffW_new - srcX * zoomNext / curPar.ZOOM_BASE);
                slideNext.y = (int)std::round(anchorY - halfDiffH_new - srcY * zoomNext / curPar.ZOOM_BASE);
            }
            return clampSlideForZoom(slideNext, zoomNext);
        };

        switch (operateAction.action) {
        case ActionENUM::jumpToImage: {
            if (operateAction.generation == directoryVersion && operateAction.value1 != curFileIdx)
                switchToFile(operateAction.value1, 0);
        } break;

        case ActionENUM::navigateImage: {
            if (operateAction.generation == navigationImageVersion && !anyWindowVisible()) {
                curPar.zoomTarget = curPar.zoomCur;
                curPar.slideTarget = curPar.slideCur = { operateAction.x, operateAction.y };
                smoothShift = false;
            }
        } break;

        case ActionENUM::preImg: {
            int targetIndex = curFileIdx;
            if (curFileIdx <= 0) {
                if (GlobalVar::settingParameter.stopAtListEnd)
                    break; // 已在第一张：停住，不绕到末尾
                targetIndex = (int)imgFileList.size() - 1;
            }
            else {
                --targetIndex;
            }
            switchToFile(targetIndex, -1);
        } break;

        case ActionENUM::nextImg: {
            int targetIndex = curFileIdx;
            if (curFileIdx >= (int)imgFileList.size() - 1) {
                if (GlobalVar::settingParameter.stopAtListEnd)
                    break; // 已在最后一张：停住，不绕回开头
                targetIndex = 0;
            }
            else {
                ++targetIndex;
            }
            switchToFile(targetIndex, +1);
        } break;

        case ActionENUM::firstImg: {
            if (curFileIdx == 0)
                break;
            switchToFile(0, -1);
        } break;

        case ActionENUM::finalImg: {
            if (curFileIdx == (int)imgFileList.size() - 1)
                break;
            switchToFile((int)imgFileList.size() - 1, +1);
        } break;

        case ActionENUM::slideshow: {
            toggleSlideshow();
        } break;

        case ActionENUM::slide: {
            curPar.slideTarget = clampSlideForZoom({
                curPar.slideTarget.x + operateAction.x,
                curPar.slideTarget.y + operateAction.y
                }, curPar.zoomTarget);
        } break;

        case ActionENUM::toggleExif: {
            showExif = !showExif;
        } break;

        case ActionENUM::zoomIn: {
            if (curPar.zoomIndex < curPar.zoomList.size() - 1) {
                curPar.zoomIndex++;

                auto zoomNext = curPar.zoomList[curPar.zoomIndex];
                if (curPar.zoomTarget && zoomNext != curPar.zoomTarget) {
                    curPar.slideTarget = computeZoomSlide(zoomNext, operateAction.x, operateAction.y);
                }
                curPar.zoomTarget = zoomNext;
                smoothShift = true;
            }
        } break;

        case ActionENUM::zoomOut: {
            // 不宜缩太小
            if (curPar.zoomTarget <= curPar.ZOOM_BASE && (curPar.zoomTarget * std::min(curPar.width, curPar.height) / curPar.ZOOM_BASE) < 4)
                break;

            if (curPar.zoomIndex > 0) {
                curPar.zoomIndex--;

                auto zoomNext = curPar.zoomList[curPar.zoomIndex];
                if (curPar.zoomTarget && zoomNext != curPar.zoomTarget) {
                    curPar.slideTarget = computeZoomSlide(zoomNext, operateAction.x, operateAction.y);
                }
                curPar.zoomTarget = zoomNext;
                smoothShift = true;
            }
        } break;

        case ActionENUM::zoomFix: {
            if (curPar.zoomIndex == curPar.zoomIndex100percent)
                curPar.zoomIndex = curPar.zoomIndexFix;
            else
                curPar.zoomIndex = curPar.zoomIndex100percent;

            auto zoomNext = curPar.zoomList[curPar.zoomIndex];
            if (curPar.zoomTarget && zoomNext != curPar.zoomTarget) {
                curPar.slideTarget = clampSlideForZoom(curPar.slideCur, zoomNext);
            }
            curPar.zoomTarget = zoomNext;
            smoothShift = true;
        } break;

        case ActionENUM::rotateLeft: {
            ++navigationImageVersion;
            navigation.cancel();
            if (GlobalVar::settingParameter.isAllowRotateAnimation) {
                rotateLeftAnimation();
            }
            else {
                CancelCanvasTransition();
            }
            curPar.rotation = (curPar.rotation + 1) & 0b11;
            curPar.slideTargetRotateLeft();
            curPar.updateZoomList(winWidth, winHeight);
        } break;

        case ActionENUM::rotateRight: {
            ++navigationImageVersion;
            navigation.cancel();
            if (GlobalVar::settingParameter.isAllowRotateAnimation) {
                rotateRightAnimation();
            }
            else {
                CancelCanvasTransition();
            }
            curPar.rotation = (curPar.rotation + 4 - 1) & 0b11;
            curPar.slideTargetRotateRight();
            curPar.updateZoomList(winWidth, winHeight);
        } break;

        case ActionENUM::deleteImg: {
            if (imgFileList.empty() || curFileIdx < 0 || curFileIdx >= (int)imgFileList.size()) { break; }

            std::wstring_view target = imgFileList[curFileIdx];
            std::error_code targetError;
            if (target == m_wndCaption || !std::filesystem::exists(std::filesystem::path(target), targetError) || targetError) {
                break;
            }

            if (GlobalVar::settingParameter.isNoteBeforeDelete && !deletePromptActive_ && !deletePromptChecked_) {
                deletePromptActive_ = true;
                const std::wstring targetCopy(target);
                jark::ui::DialogService::instance().question(
                    jark::ui::dialogText(UIStringWideId::Jarkviewer),
                    jarkUtils::wstringToUtf8(std::format(L"{}\n\n{}", getUIStringW(UIStringWideId::MoveTheFollowingFiles).c_str(), targetCopy)),
                    { jark::ui::DialogButton::Yes, jark::ui::DialogButton::No }, jark::ui::DialogButton::No,
                    [this](jark::ui::DialogResult result) {
                        deletePromptActive_ = false;
                        if (result == jark::ui::DialogResult::Yes) {
                            deletePromptChecked_ = true;
                            operateQueue.push({ ActionENUM::deleteImg });
                        }
                    });
                break;
            }
            if (hasPendingExifRotation() && !deleteRotationChecked_) {
                requestPendingExifRotation([this](bool proceed) {
                    if (proceed) {
                        deleteRotationChecked_ = true;
                        operateQueue.push({ ActionENUM::deleteImg });
                    }
                });
                break;
            }
            deleteRotationChecked_ = false;
            deletePromptChecked_ = false;

            std::wstring pathBuffer(target);
            pathBuffer.push_back(L'\0'); // SHFileOperation 需要双零终止

            SHFILEOPSTRUCTW fileOp{};
            fileOp.hwnd = m_hWnd;
            fileOp.wFunc = FO_DELETE;
            fileOp.pFrom = pathBuffer.c_str();
            fileOp.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;

            int opResult = SHFileOperationW(&fileOp);
            if (opResult != 0 || fileOp.fAnyOperationsAborted) {
                DWORD lastError = opResult != 0 ? (DWORD)opResult : GetLastError();
                auto errMsg = std::format(L"{} 0x{:08X}", getUIStringW(UIStringWideId::DeletionFailedErrorCode).c_str(), lastError);
                jark::ui::DialogService::instance().error(getUIString(UIStringId::Jarkviewer),
                    jarkUtils::wstringToUtf8(errMsg));
                break;
            }

            jark::ThumbnailService::instance().invalidate(std::wstring(target));
            stopMediaPlayback();
            imgFileList.erase(imgFileList.begin() + curFileIdx);

            if (imgFileList.empty()) {
                imgFileList.emplace_back(m_wndCaption);
                curFileIdx = 0;
                imgDB.put(m_wndCaption, placeholderAsset(PlaceholderKind::Home, {}, getUIString(UIStringId::UseCtrlOOr)));
            }
            else if (curFileIdx >= (int)imgFileList.size()) {
                curFileIdx = (int)imgFileList.size() - 1;
            }

            if (auto asset = requestCurrentImage(imgFileList[(curFileIdx + 1) % imgFileList.size()])) {
                curPar.imageAssetPtr = std::move(asset);
                updatePlaceholderImage();
                curPar.Init(winWidth, winHeight);
            }
            updateNavigationDirectory();
        } break;

        case ActionENUM::requestExit: {
            PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
        } break;

        case ActionENUM::renameImage: {
            if (curFileIdx >= 0 && curFileIdx < (int)imgFileList.size() && imgFileList[curFileIdx] != m_wndCaption)
                RenameWindow::instance().open(imgFileList[curFileIdx]);
        } break;
        }

        if (curPar.zoomCur != curPar.zoomTarget || curPar.slideCur != curPar.slideTarget) {
            if (GlobalVar::settingParameter.isAllowZoomAnimation && smoothShift) { // 按真实时间 dt 归一化的缩放/平移动画
                const auto now = std::chrono::steady_clock::now();
                if (!zoomAnimActive_ || zoomAnimTarget_ != curPar.zoomTarget || slideAnimTarget_ != curPar.slideTarget) {
                    zoomAnimActive_ = true;
                    zoomAnimProgress_ = 0.0;
                    zoomAnimInit_ = curPar.zoomCur;
                    zoomAnimTarget_ = curPar.zoomTarget;
                    slideAnimInit_ = curPar.slideCur;
                    slideAnimTarget_ = curPar.slideTarget;
                    zoomAnimLastTick_ = now;
                }
                const double dtSec = std::clamp(
                    std::chrono::duration<double>(now - zoomAnimLastTick_).count(), 0.001, 0.1);
                zoomAnimLastTick_ = now;
                // 时间常数约 45ms（60Hz 每帧推进 ~31%，320Hz 按真实时间等价平滑收敛）
                const double alpha = 1.0 - std::exp(-dtSec / 0.045);
                zoomAnimProgress_ += (1.0 - zoomAnimProgress_) * alpha;
                if (zoomAnimProgress_ >= 0.992) {
                    zoomAnimActive_ = false;
                    zoomAnimProgress_ = 1.0;
                    curPar.zoomCur = curPar.zoomTarget;
                    curPar.slideCur = curPar.slideTarget;
                    smoothShift = false;
                }
                else {
                    curPar.zoomCur = zoomAnimInit_ +
                        static_cast<int64_t>(std::llround((curPar.zoomTarget - zoomAnimInit_) * zoomAnimProgress_));
                    curPar.slideCur.x = static_cast<int>(std::llround(
                        slideAnimInit_.x + (curPar.slideTarget.x - slideAnimInit_.x) * zoomAnimProgress_));
                    curPar.slideCur.y = static_cast<int>(std::llround(
                        slideAnimInit_.y + (curPar.slideTarget.y - slideAnimInit_.y) * zoomAnimProgress_));
                }
            }
            else {
                zoomAnimActive_ = false;
                zoomAnimProgress_ = 1.0;
                curPar.zoomCur = curPar.zoomTarget;
                curPar.slideCur = curPar.slideTarget;
            }
        }
        else {
            zoomAnimActive_ = false;
            zoomAnimProgress_ = 1.0;
        }

        if (curPar.imageAssetPtr->format == ImageFormat::Animated &&
            curPar.curFrameIdx < (int)curPar.imageAssetPtr->frameDurations.size()) {
            curPar.curFrameDelay = curPar.imageAssetPtr->frameDurations[curPar.curFrameIdx];
        }

        presentCurrentImage();

        updateWindowCaption();

        const bool presentRequested = consumePresentRequest();
        if (!m_gpuCanvasActive || m_gpuCanvas->changed() || presentRequested ||
            anyWindowVisible() || jark::ui::UiHost::instance().uiVisible())
            PresentFrame();

        if (!compareMode_ && curPar.imageAssetPtr->format == ImageFormat::Animated && curPar.isAnimationPause == false) {
            // 起播/恢复播放时先把计时起点对齐到当下：否则加载耗时或暂停时长会被算进第一帧，
            // 表现为第一帧长时间不动
            if (!animClockArmed) {
                animClockArmed = true;
                delayRemain = (std::max)(int64_t(1), int64_t(curPar.curFrameDelay)) * 1000;
                lastTimestamp = std::chrono::steady_clock::now();
            }

            auto nowTimestamp = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(nowTimestamp - lastTimestamp);
            lastTimestamp = nowTimestamp;

            // 余量按微秒累计：不再在 UI 线程调用 sleep_for，刷新节拍完全交给 FramePacer 调度，
            // 避免阻塞窗口消息泵及破坏 120~320Hz 高刷时序。
            delayRemain -= elapsed.count();
            // 欠帧时循环推进并把“多走”的时间留给下一帧（加下一个帧延迟）。Windows 睡眠粒度
            // 约 15.6ms，若像原来那样每帧把余量丢弃重置，超时部分会逐帧累积成慢性慢放
            while (delayRemain <= 0) {
                if (curPar.imageAssetPtr->frameDurations.empty())
                    break;

                curPar.curFrameIdx++;
                if (curPar.curFrameIdx > curPar.curFrameIdxMax) {
                    curPar.curFrameIdx = 0;

                    // 动态帧播放完，若有主图，则是当前实况图像
                    if (!curPar.imageAssetPtr->primaryFrame.empty()) {
                        curPar.imageAssetPtr->format = ImageFormat::Still;
                        curPar.Init(winWidth, winHeight);
                        operateQueue.push({ ActionENUM::refresh });
                        break;
                    }
                }

                delayRemain += (std::max)(int64_t(1),
                    int64_t(curPar.imageAssetPtr->frameDurations[curPar.curFrameIdx])) * 1000;
            }
        }
        else {
            animClockArmed = false; // 暂停或非动画状态：作废旧计时，恢复播放时重新对齐
        }
    }

    void OnRequestExitOtherWindows() {
        // 系统关闭/同进程窗口交接也走各工具窗的收尾，先记住打印参数与关联选择，再保存设置。
        while (closeTopWindow()) {}
    }

    bool OnRequestClose() override {
        if (closeAfterRotationDecision_) {
            closeAfterRotationDecision_ = false;
            return true;
        }
        if (!hasPendingExifRotation())
            return true;
        if (!rotationPromptActive_) {
            requestPendingExifRotation([this](bool proceed) {
                if (proceed) {
                    closeAfterRotationDecision_ = true;
                    PostMessageW(m_hWnd, WM_CLOSE, 0, 0);
                }
                else {
                    handoffPath_.clear();
                }
            });
        }
        return false;
    }

    bool rotationPromptActive_ = false;
    bool deletePromptActive_ = false;
    bool deletePromptChecked_ = false;
    bool deleteRotationChecked_ = false;
    bool closeAfterRotationDecision_ = false;
};

int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPWSTR lpCmdLine,
    _In_ int nCmdShow)
{
    jarkUtils::startupTraceMark("begin"); // 分段计时的起点（JARKVIEWER_STARTUP_TRACE=<文件> 时启用）

#ifndef NDEBUG
    AllocConsole();
    FILE* stream;
    freopen_s(&stream, "CON", "w", stdout);//重定向标准输出流
    freopen_s(&stream, "CON", "w", stderr);//重定向错误输出流

    SetConsoleCP(CP_UTF8);
    SetConsoleOutputCP(CP_UTF8);
#endif

    // Release 下也可开启日志：命令行 --log 或环境变量 JARKVIEWER_LOG=1
    // （Debug 默认开启；开启后日志同时写入 %TEMP%\JarkViewer.log）
    {
        wchar_t envValue[8] = {};
        const DWORD envLength = ::GetEnvironmentVariableW(L"JARKVIEWER_LOG", envValue, 8);
        if (envLength > 0 && envLength < 8 && envValue[0] != L'0' && envValue[0] != 0)
            jarkUtils::setLogEnabled(true);
    }

    // 限制 PPL 默认调度器最多 4 线程, 必须在任何 concurrency::parallel_* 调用之前设置。
    {
        concurrency::SchedulerPolicy policy(2,
            concurrency::MinConcurrency, 1,
            concurrency::MaxConcurrency, 4);
        concurrency::Scheduler::SetDefaultSchedulerPolicy(policy);
    }

    Exiv2::enableBMFF();
    // 输入法不在这里禁用（ImmDisableIME 是线程级且不可撤销，那样界面里的文本框就永远打不了中文）：
    // 改由 UiHost 在窗口上挂/摘 IME 上下文——平时不挂（不干扰快捷键），有文本框聚焦时才挂回去。

    ::HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0);
    if (!SUCCEEDED(::CoInitialize(nullptr)))
        return 0;

    // 命令行解析：跳过 --log 等开关，第一个普通参数视为要打开的文件
    wstring filePath = lpCmdLine;
    std::optional<int> languageOverride;
    {
        int argCount = 0;
        if (LPWSTR* rawArgv = ::CommandLineToArgvW(::GetCommandLineW(), &argCount)) {
            std::vector<std::wstring> argList(rawArgv, rawArgv + argCount);
            ::LocalFree(rawArgv);

            // 无界面解码自检：--probe <文件...>，用于在无人眼参与时验证解码路由
            if (argList.size() > 1 && argList[1] == L"--probe") {
                // 保持 COM 已初始化：音频输出（XAudio2）与部分解码器依赖它
                const int exitCode = jark::runDecodeProbe(argList);
                ::CoUninitialize();
                return exitCode;
            }

            filePath.clear();
            for (size_t i = 1; i < argList.size(); ++i) {
                if (argList[i] == L"--log") {
                    jarkUtils::setLogEnabled(true);
                    continue;
                }
                if (argList[i] == L"--lang" && i + 1 < argList.size()) {
                    // 临时指定界面语言：编号与 Language 枚举一致，不写入持久设置。
                    // 记录待用：设置文件在窗口初始化时才会读入，那时才能覆盖
                    languageOverride = ::_wtoi(argList[++i].c_str());
                    continue;
                }
                if (filePath.empty())
                    filePath = argList[i];
            }
        }
        else {
            // 解析失败时退回旧的去引号逻辑
            if (!filePath.empty() && filePath.front() == '\"')
                filePath = filePath.substr(1);
            if (!filePath.empty() && filePath.back() == '\"')
                filePath.pop_back();
        }
    }

    // 命令行指定的语言要赶在窗口就绪之前生效（窗口一就绪就会扫描目录、放占位并派发解码，
    // 占位文案随 UI_LANG 走），但**不能在这里直接写 settingParameter**：设置文件是窗口对象
    // 构造时才读盘的，整体赋值会把这时的值冲掉。记成待应用的覆盖值，由 loadSettings 读完盘后再盖。
    if (languageOverride.has_value()) {
        GlobalVar::pendingLanguageOverride =
            static_cast<uint32_t>(jark::languageFromSetting(*languageOverride));
    }

    // 视频/音频归独立播放器窗口、图片归看图窗口，**二选一构造**，另一个对象根本不构造
    // （所以播放器里不会出现"按 P 进幻灯片"这类串味）。
    // 运行中拖放/ Ctrl+O 打开别的文件时，当前窗口退出并留下一个路径，循环据此
    // 换成另一个窗口——这就是"按内容换窗口"。
    std::wstring pendingPath = filePath;
    int exitCode = 0;
    for (;;) {
        if (jark::isPlayerFile(pendingPath)) {
            VideoPlayerApp player;
            player.setStartupFile(pendingPath);
            if (FAILED(player.Initialize(hInstance))) {
                jark::ui::DialogService::instance().noticeNative(UIStringWideId::WindowCreationFailed,
                    jark::ui::DialogSeverity::Error, UIStringWideId::Error);
                exitCode = 1;
                break;
            }
            player.Run();

            const std::wstring next = player.takeHandoffPath();
            if (next.empty())
                break;
            pendingPath = next;
        }
        else {
            JarkViewerApp app;
            app.setStartupFile(pendingPath);
            if (FAILED(app.InitWindow(hInstance))) {
                jark::ui::DialogService::instance().noticeNative(UIStringWideId::WindowCreationFailed,
                    jark::ui::DialogSeverity::Error, UIStringWideId::Error);
                exitCode = 1;
                break;
            }
            app.initOpenFile(pendingPath);
            app.Run();

            const std::wstring next = app.takeHandoffPath();
            if (next.empty())
                break;
            pendingPath = next;
        }
    }

    jark::UpdateService::instance().shutdown(); // 独立于窗口交接；退出时先取消并回收网络回调。
    ::CoUninitialize();
    return exitCode;
}
