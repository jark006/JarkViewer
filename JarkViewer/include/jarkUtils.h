#pragma once

#include <iostream>
#include <format>
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <vector>
#include <queue>
#include <array>
#include <set>
#include <map>
#include <unordered_set>
#include <unordered_map>
#include <stdexcept>
#include <ranges>
#include <span>
#include <print>

using std::vector;
using std::string;
using std::wstring;
using std::string_view;
using std::wstring_view;
using std::set;
using std::map;
using std::unordered_set;
using std::unordered_map;

#include "framework.h"
#include "resource.h"

#include "psapi.h"
#include <dxgi.h>
#include <D3D11.h>
#include <wincodec.h>
#include <imm.h>
#include <commdlg.h>
#include <shellapi.h>
#include <winspool.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <mfapi.h>
#include <mfidl.h>
#include <shlwapi.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <shlobj.h>
#include <commctrl.h>
#include <strmif.h>

#define SECURITY_WIN32
#include <sspi.h>

#pragma comment(lib, "Psapi.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "Winmm.lib")
#pragma comment(lib ,"imm32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "Secur32.lib")
#pragma comment(lib, "Crypt32.lib")
#pragma comment(lib, "Cfgmgr32.lib")
#pragma comment(lib, "Iphlpapi.lib")
#pragma comment(lib, "Bcrypt.lib")
#pragma comment(lib, "Strmiids.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ntdll.lib")
#pragma comment(lib, "userenv.lib")

#include <opencv2/core.hpp>
#include <opencv2/opencv.hpp>
#include <opencv2/highgui.hpp>

#include "stringRes.h"
#include "Localization.h"

inline const int MIN_VIDEO_BUFF_SIZE = 65536; // 64KiB 视频数据最小尺寸，过小可能是无效数据
inline const int MAX_VIDEO_FRAMES = 120;      // 最大解码帧数，过大可能导致内存占用过高

inline constexpr int64_t ZOOM_BASE = 1 << 16; // 100% 缩放的定点基准（CurImageParameter 与矢量图光栅化共用）

struct ThemeColor {
    uint32_t FG_LIGHT;   // 文字颜色 浅
    uint32_t FG;         // 文字颜色
    uint32_t FG_DEEP;    // 文字颜色 深
    uint32_t BG_LIGHT;   // 背景颜色 浅
    uint32_t BG;         // 背景颜色
    uint32_t BG_DEEP;    // 背景颜色 深

    uint32_t BG_TAG;     // 标签栏背景
    uint32_t BG_BTN;     // 按钮背景
    uint32_t CHECK;      // 选中背景
    uint32_t BLACK_GRID; // 深色棋盘格子
    uint32_t WHITE_GRID; // 浅色棋盘格子

    uint32_t VER;        // 版本文字颜色
};

inline constexpr ThemeColor deepTheme{
    0xFFF6F8FE, 0xFFF1F3F9, 0xFFECEEF4, 0xFF666666, 0xFF1F2024, 0xFF1A1B1F,
    0xFF3E4048, 0xFF666666, 0xFF006AA4, 0xFF282828, 0xFF3C3C3C, 0xFFBCB4EF,
};
inline constexpr ThemeColor lightTheme{
    0xFF666666, 0xFF1F2024, 0xFF1A1B1F, 0xFFF6F8FE, 0xFFF1F3F9, 0xFFECEEF4,
    0xFFCDD7E8, 0xFFCDD7E8, 0xFF4CC2FF, 0xFFDDDDDD, 0xFFFFFFFF, 0xFF3C26BA,
};

// 运行时设置。持久化字段在 SettingsStore.cpp 按名称读写。
struct SettingParameter {
    static constexpr std::string_view defaultExtList{
        "apng,avif,bmp,gif,heic,heif,ico,jpeg,jpg,jxl,livp,png,svg,tif,tiff,webp" };

    RECT rect{};
    uint32_t showCmd = SW_MAXIMIZE;
    std::wstring monitorDevice;            // 最后使用的显示器设备名，空表示未记录

    bool isOneToOnePreferred = false;
    bool showNavigator = true;
    bool isAllowRotateAnimation = true;
    bool isAllowZoomAnimation = true;
    bool enableColorManagement = true;
    bool enableHdrDisplay = true;           // 新安装默认启用；设置文件里的显式关闭选项仍保留
    bool isNoteBeforeDelete = true;
    uint32_t switchImageAnimationMode = 0;  // 0: 无动画，1: 上下，2: 左右

    uint32_t pptOrder = 0;                  // 0: 顺序，1: 逆序，2: 随机
    uint32_t pptTimeout = 5;                // 1 ~ 300 秒
    uint32_t UI_Mode = 0;                   // 0: 跟随系统，1: 浅色，2: 深色
    uint32_t UI_LANG = static_cast<uint32_t>(jark::languageToSetting(jark::languageFromSystem()));

    bool livePhotoAutoPlaySound = false;    // 仅影响实况自动播放
    std::wstring copyTargetDir;
    std::wstring externalEditor;
    std::string extCheckedListStr{ defaultExtList };

    uint32_t sortMode = 0;                  // 0: 自然序，1: 修改时间，2: 文件大小
    bool stopAtListEnd = false;
    bool blackFullscreenBackground = false;
    bool enableZoomSmoothing = true;        // 仅控制 200% 及以上的放大插值
    bool allowVideoHardwareDecode = true;   // D3D11VA 不可用时回退软解
    uint32_t reverseWasdPan = 0;
    uint32_t playerVolumePercent = 50;      // 播放器音量：0 ~ 100
};

struct rcFileInfo {
    uint8_t* ptr = nullptr;
    size_t size = 0;
};

union intUnion {
    uint32_t u32;
    uint8_t u8[4];
    intUnion() :u32(0) {}
    intUnion(uint32_t n) :u32(n) {}
    intUnion(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
        u8[0] = b0;
        u8[1] = b1;
        u8[2] = b2;
        u8[3] = b3;
    }
    uint8_t& operator[](const int i) {
        return u8[i];
    }
    void operator=(const int i) {
        u32 = i;
    }
    void operator=(const uint32_t i) {
        u32 = i;
    }
    void operator=(const intUnion i) {
        u32 = i.u32;
    }
};

struct Cood {
    int x = 0;
    int y = 0;

    void operator+=(const Cood& other) {
        x += other.x;
        y += other.y;
    }

    void operator+=(const int num) {
        x += num;
        y += num;
    }

    Cood operator+(const Cood& other) const {
        return { x + other.x, y + other.y };
    }

    Cood operator-(const Cood& other) const {
        return { x - other.x, y - other.y };
    }

    Cood operator*(int num) const {
        return { x * num, y * num };
    }

    Cood operator/(int num) const {
        return { x / num, y / num };
    }

    bool operator==(const Cood& other) const {
        return (x == other.x) && (y == other.y);
    }

    bool operator==(const int num) const {
        return (x == num) && (y == num);
    }

    bool operator!=(const int num) const {
        return (x != num) || (y != num);
    }

    void operator=(const int num) {
        x = num;
        y = num;
    }
};

template <>
struct std::formatter<Cood> {
    constexpr auto parse(std::format_parse_context& ctx) {
        return ctx.begin();
    }
    auto format(const Cood& cood, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "(x={}, y={})", cood.x, cood.y);
    }
};

namespace jark {
    struct VectorImage;  // 矢量图源，定义见 VectorImage.h
    struct VideoSource;  // 内存中的视频源，定义见 MediaPlayer.h
    struct HdrImageData; // HDR 增益图或线性浮点源，定义见 HdrImage.h
    class PackedImage;    // 巨幅静态图的无损内存压缩像素，定义见 PackedImage.h
}

enum class ImageFormat {
    None = 0,       // 解码失败
    Still,          // 静态图: jpg/bmp ...
    Animated,       // 动态图: gif/apng ...
    //LivePhoto       // 实况图: livp/MVIMG ...
};

// 主页/解码失败等占位内容的类型：画面由 jark::renderInfoScreen 按当前语言、主题与 DPI 实时绘制，
// 不再是 home.png / tips.png 那样的固定资源图。
enum class PlaceholderKind : int {
    None = 0,
    Home,               // 打开软件但未指定图片时的主页
    UnsupportedFormat,  // 扩展名与文件头都不是受支持的格式
    DecodeFailed,       // 格式已知但解码失败（损坏、数据异常等）
    FileMissing,        // 文件不存在或无法读取
    Audio,              // 播放器里的纯音频文件（没有画面：静态底板 + 文件名/路径 + 实时频谱）
};

struct ImageAsset {
    ImageFormat format = ImageFormat::None;  // 图像类型：静态/动图/实况
    cv::Mat primaryFrame;                    // 静态图或实况的静态图
    std::vector<cv::Mat> frames;             // 动态图或实况的视频
    std::vector<int> frameDurations;         // 每帧时长
    string exifInfo;                         // 图像EXIF等信息（显示用文本）
    std::vector<uint8_t> iccProfile;         // 图像内嵌ICC配置文件
    std::shared_ptr<jark::VectorImage> vectorSource; // 矢量图源（SVG / WMF / EMF），按需重新光栅化
    std::shared_ptr<jark::VideoSource> videoSource;  // 视频源（实况照片/视频文件），用于实时播放
    std::shared_ptr<jark::HdrImageData> hdrImage;    // HDR 显示数据（Ultra HDR 增益图 / 线性浮点）
    int orientation = 1;                     // EXIF 方向（1~8），解码器已按此旋转像素
    int jpegQuality = 0;                     // JPEG 质量因子（量化表反推的近似值，0=未知/非 JPEG）
    bool canSaveExifRotation = false;        // 仅普通 JPEG/PNG/WebP 单张静态容器
    uint64_t exifRotationFileSize = 0;
    int64_t exifRotationWriteTime = 0;       // 确认前外部修改文件时拒绝用过期视图覆盖

    // 占位内容（主页/解码失败）：primaryFrame 为空时表示尚未生成（probe 等无界面场景保持为空，
    // 据此判定解码失败；界面层在尺寸/DPI/语言/主题变化时按 placeholderStamp 重新绘制）
    PlaceholderKind placeholder = PlaceholderKind::None;
    std::wstring placeholderDetail;          // 展示用补充信息（文件路径或扩展名）
    uint64_t placeholderStamp = 0;           // 生成 primaryFrame 时的 jark::infoScreenStamp

    // 巨幅不透明位图的显示层级，后台完成颜色转换后生成；压缩像素可按视口还原或在完整图像操作时展开。
    std::vector<cv::Mat> displayPyramid;

    // 常驻内存的估算（字节）：图像缓存按它做预算淘汰（见 ImageAssetCache；大图只按条数
    // 留缓存会爆内存）。同一块像素被多个成员共享（实况/动图的 primaryFrame 与 frames[0]
    // 是浅拷贝）时只算一次；只统计这个 asset 自己持有的部分——编辑器/打印窗口里的副本、
    // 缩略图服务的位图不在这里。实现见 jarkUtils.cpp。
    std::shared_ptr<jark::PackedImage> packedImage;
    cv::Size imageSize() const noexcept;
    cv::Mat materializePrimaryFrame() const;
    size_t memoryBytes() const noexcept;
};

enum class ActionENUM:int64_t {
    none = 0, slide, preImg, nextImg, firstImg, finalImg, zoomIn, zoomOut, zoomFix, toggleExif, toggleFullScreen, requestExit, refresh,
    rotateLeft, rotateRight, printImage, deleteImg, setting, batchProcess, editImage, slideshow, renameImage,
    jumpToImage, navigateImage
};

enum class CursorPos :int {
    centerArea = 0, leftUp, leftDown, leftEdge, rightEdge, rightDown, rightUp, centerTop,
};

enum class ShowExtraUI :int {
    none = 0, rotateLeftButton, printer, leftArrow, rightArrow, setting, rotateRightButton, animationBar
};

enum class ContextMenu :int {
    openNewImage = 1000, copyImageInfo, copyImagePath, copyImageData, toggleExifDisplay, openContainerFloder, deleteImage,
    openFileProperties, printImage, toggleFullScreen, openSetting, openHelp, aboutSoftware, exitSoftware, batchProcess,
    editImage, slideshow, renameImage, copyToTarget, moveToTarget, openWithEditor,
    exportVideo, setDesktopBackground, setLockScreenBackground, compareImages, addCompareImages,
    removeCompareImage, exitCompareMode, replaceCompareImage
};

// Action 未附带坐标的哨兵值，逐级缩放时表示以窗口客户区中心为锚点。
inline constexpr int kActionPointNone = INT32_MIN;

struct Action {
    ActionENUM action = ActionENUM::none;
    union {
        int x;
        int width;
        int value1;
    };
    union {
        int y;
        int height;
        int value2;
    };
    uint64_t generation = 0; // 导航动作所属的图像/目录，换图后不应用旧坐标
};


class OperateQueue {
private:
    std::queue<Action> queue;
    std::mutex mtx;

public:
    ActionENUM lastAction = ActionENUM::none;

    void push(Action action) {
        std::lock_guard<std::mutex> lock(mtx);

        if (!queue.empty() && action.action == ActionENUM::navigateImage &&
            queue.back().action == action.action && queue.back().generation == action.generation) {
            queue.back() = action; // 鸟瞰是绝对位置，不是可以相加的位移
        }
        else if (!queue.empty() && action.action == ActionENUM::slide) {
            Action& back = queue.back();

            if (back.action == ActionENUM::slide) {
                back.x += action.x;
                back.y += action.y;
            }
            else {
                queue.push(action);
            }
        }
        else {
            queue.push(action);
        }
    }

    Action get() {
        std::lock_guard<std::mutex> lock(mtx);

        if (queue.empty())
            return { ActionENUM::none };

        Action res = queue.front();
        queue.pop();
        lastAction = res.action;
        return res;
    }

    bool isNext(const ActionENUM actionEnum) {
        std::lock_guard<std::mutex> lock(mtx);

        if (queue.empty())
            return false;
        return queue.front().action == actionEnum;
    }
};

struct WinSize {
    int width = 600;
    int height = 400;
    WinSize(){}
    WinSize(int w, int h) :width(w), height(h) {}

    bool operator==(const WinSize size) const {
        return this->width == size.width && this->height == size.height;
    }
    bool operator!=(const WinSize size) const {
        return this->width != size.width || this->height != size.height;
    }
    bool isZero() const {
        return this->width == 0 && this->height == 0;
    }
};

struct MatPack {
    cv::Mat* matPtr = nullptr;
    wstring* titleStrPtr = nullptr;
    void clear() {
        matPtr = nullptr;
        titleStrPtr = nullptr;
    }
};

struct GlobalVar {
    static inline bool isNeedUpdateTheme = false;
    static inline bool isNeedReloadImageCache = false;
    static inline bool isNeedSortFileList = false;  // 排序设置变化：主窗口重排文件列表

    static inline bool isSystemDarkMode = false;    // 系统界面主题：深色/浅色
    static inline bool isCurrentUIDarkMode = false; // 应用实时界面主题：深色/浅色
    static inline ThemeColor currentTheme = deepTheme;

    static inline wstring settingPath;
    static inline SettingParameter settingParameter;

    // 命令行 `--lang` 的临时语言覆盖。设置文件是在**窗口对象构造时**才读盘的，而读盘是整体
    // 赋值（`settingParameter = tmp`），会把窗口创建之前设好的值冲掉——所以命令行只在这里记下
    // 待应用的覆盖值，由 `loadSettings()` 读完盘后再盖上去（见 D3D11App::loadSettings）。
    static inline std::optional<uint32_t> pendingLanguageOverride;
    // 临时覆盖生效时，设置文件里原本的语言：退出写盘要写回它，否则临时语言会被记住
    static inline std::optional<uint32_t> persistedLanguage;
};

class jarkUtils {
public:

    // 日志开关：Debug 构建默认开启（输出到控制台）；Release 构建默认关闭，
    // 可用命令行 `--log` 或环境变量 JARKVIEWER_LOG=1 打开（同时写入日志文件）。
    static bool isLogEnabled() noexcept {
#ifndef NDEBUG
        return true;
#else
        return logEnabled;
#endif
    }

    static void setLogEnabled(bool enabled) noexcept;

    // Release 下开启日志时的输出文件路径（默认 %TEMP%\JarkViewer.log）
    static std::wstring logFilePath();

    static void writeLogLine(std::string_view text);

    template<typename... Args>
    static void log(std::string_view fmt, Args&&... args) {
        if (!jarkUtils::isLogEnabled())
            return;

        auto now = std::chrono::system_clock::now();
        auto time = std::chrono::current_zone()->to_local(now);
        auto str = std::format("[{:%H:%M:%S}] {}", time, std::vformat(fmt, std::make_format_args(args...)));
#ifndef NDEBUG
        std::println("{}", str);
#endif
        jarkUtils::writeLogLine(str);
    }

    template<typename... Args>
    static void log(std::wstring_view fmt, Args&&... args) {
        if (!jarkUtils::isLogEnabled())
            return;

        auto now = std::chrono::system_clock::now();
        auto time = std::chrono::current_zone()->to_local(now);
        auto wstr = std::format(L"[{:%H:%M:%S}] {}", time, std::vformat(fmt, std::make_wformat_args(args...)));
        auto str = jarkUtils::wstringToUtf8(wstr);
#ifndef NDEBUG
        std::println("{}", str);
#endif
        jarkUtils::writeLogLine(str);
    }

    static string bin2Hex(const void* bytes, const size_t len);

    // 同目录临时文件写完并刷盘后才替换目标；失败保留原文件，GetLastError 返回原因。
    static bool writeFileAtomically(const std::wstring& path, std::span<const uint8_t> data,
        bool overwrite = true);

    static cv::Scalar to_cv_scalar(uint32_t color);

    static std::wstring ansiToWstring(string_view str);

    static std::string wstringToAnsi(wstring_view wstr);

    static std::wstring utf8ToWstring(string_view str);

    static std::string wstringToUtf8(wstring_view wstr);

    static std::wstring latin1ToWstring(string_view str);

    static std::string utf8ToAnsi(string_view str);

    static std::string ansiToUtf8(string_view str);

    static std::string convertUnicodeEscapesToUTF8(string_view str);

    static rcFileInfo GetResource(unsigned int idi, const wchar_t* type);

    static string size2Str(const size_t fileSize);

    static string timeStamp2Str(time_t timeStamp);

    static WinSize getWindowSize(HWND hwnd);

    // 设置窗口图标
    static void setWindowIcon(HWND hWnd, WORD wIconId);

    // 禁止窗口调整尺寸
    static void disableWindowResize(HWND hwnd);

    static bool copyToClipboard(wstring_view text);

    static bool limitSizeTo16K(cv::Mat& image);

    // Alpha透明通道混合白色背景
    static void flattenRGBAonWhite(cv::Mat& image);

    // 复制图像数据到剪贴板；filePath 指向磁盘上真实存在的图片时，同时放一份文件本体
    // （CF_HDROP）——只放位图的话动图/实况/视频粘出去会退化成一张静止画面，
    // 聊天软件优先取文件本体，就能把原文件（连同动画）原样带走。
    static void copyImageToClipboard(const cv::Mat& image, wstring_view filePath = {});

    static void ToggleFullScreen(HWND hwnd);
    static bool IsFullScreen();
    // 只在状态不同时切换（幻灯片播放要求“确保全屏”，不能无脑 toggle）
    static void SetFullScreen(HWND hwnd, bool fullScreen);
    // 同进程窗口销毁/交接时清空全屏静态状态，避免新窗口继承已销毁 HWND 的全屏标记。
    static void ResetFullScreenState();
    // 进全屏那一刻的窗口状态（showCmd 区分普通/最大化，rcNormalPosition 是窗口化矩形）。
    // 窗口几何回写用它：退出程序时正处在全屏，那次全屏是临时状态、不该变成下次的窗口尺寸，
    // 该记的是**进全屏之前**用户看到的样子（用户在全屏里也没法挪窗口/改尺寸）。
    // 没进过全屏返回 false。
    static bool GetPreFullScreenPlacement(WINDOWPLACEMENT& placement);

    // 按设置里的排序方式重排图片文件列表（整路径）；
    // currentIndex（可为 -1）指出当前图片，重排后原地更新为它在新顺序中的下标。
    // 名称用 StrCmpLogicalW 自然序升序；修改时间/文件大小按降序（新的、大的在前，
    // 与资源管理器默认的日期列排序一致）。取不到时间/大小的条目排在最后，不丢失。
    static void sortImageFileList(std::vector<std::wstring>& files, uint32_t sortMode, int& currentIndex);

    // 选取文件
    static std::wstring SelectFile(HWND hWnd);
    static std::wstring SelectFile(HWND hWnd, UIStringWideId titleId);
    static std::vector<std::wstring> SelectFiles(HWND hWnd);
    static std::wstring SelectMediaFile(HWND hWnd);
    static std::wstring SelectFolder(HWND hWnd); // 选文件夹（复制/移动目标、外部编辑器场景）

    // 启动/加载分段计时：设 JARKVIEWER_STARTUP_TRACE=<文件路径> 时把各阶段"相对首次调用的
    // 毫秒数"追加写入该文件（没设环境变量时零开销）。用于回答"打开一张图为什么慢"。
    static void startupTraceMark(const char* stage);

    // 图像另存为 选取文件路径
    static std::pair<std::wstring, bool> saveImageDialogW(wstring_view title, HWND owner);

    // 视频另存为：defaultExtension 决定默认扩展名（mp4/mov…）与过滤器；
    // defaultFileName 是预填的文件名（不含路径）。返回空串表示用户取消。
    static std::wstring saveVideoDialogW(wstring_view title, wstring_view defaultFileName,
        wstring_view defaultExtension, HWND owner);

    static bool openUrl(const wchar_t* url);

    static std::vector<std::string> splitString(std::string_view str, std::string_view delim);

    static void stringReplace(std::string& src, std::string_view oldBlock, std::string_view newBlock);

    static std::vector<std::wstring> splitWstring(std::wstring_view str, std::wstring_view delim);

    static void wstringReplace(std::wstring& src, std::wstring_view oldBlock, std::wstring_view newBlock);

    static void activateWindow(HWND hwnd);

    static std::wstring getCurrentAppPath();

    static void openFileLocation(wstring_view filePath);

    static void openFileProperties(wstring_view filePath);

    static bool getSystemDarkMode();

    static inline const char COMPILE_DATE_TIME[32] = {
        __DATE__[7],
        __DATE__[8],
        __DATE__[9],
        __DATE__[10],// YYYY year
        '-',

        // First month letter, Oct Nov Dec = '1' otherwise '0'
        (__DATE__[0] == 'O' || __DATE__[0] == 'N' || __DATE__[0] == 'D') ? '1' : '0',

        // Second month letter Jan, Jun or Jul
        (__DATE__[0] == 'J') ? ((__DATE__[1] == 'a') ? '1'
        : ((__DATE__[2] == 'n') ? '6' : '7'))
        : (__DATE__[0] == 'F') ? '2'// Feb
        : (__DATE__[0] == 'M') ? (__DATE__[2] == 'r') ? '3' : '5'// Mar or May
        : (__DATE__[0] == 'A') ? (__DATE__[1] == 'p') ? '4' : '8'// Apr or Aug
        : (__DATE__[0] == 'S') ? '9'// Sep
        : (__DATE__[0] == 'O') ? '0'// Oct
        : (__DATE__[0] == 'N') ? '1'// Nov
        : (__DATE__[0] == 'D') ? '2'// Dec
        : 'X',

        '-',
        __DATE__[4] == ' ' ? '0' : __DATE__[4],// First day letter, replace space with digit
        __DATE__[5],// Second day letter
        ' ',
        __TIME__[0],
        __TIME__[1],
        __TIME__[2],
        __TIME__[3],
        __TIME__[4],
        __TIME__[5],
        __TIME__[6],
        __TIME__[7],
        '\0',
    };

private:
    static inline bool logEnabled = false;
};

// 日志宏：先用运行期开关判断，避免 Release 下白算格式化参数
#define JARK_LOG(fmt, ...) do { if (jarkUtils::isLogEnabled()) jarkUtils::log(fmt, ##__VA_ARGS__); } while (false)

class FunctionTimeCount {
public:
#ifndef NDEBUG
    string_view funcName;
    std::chrono::system_clock::time_point start_clock;

    FunctionTimeCount(string_view funcName) : funcName(funcName) {
        reset();
    }

    ~FunctionTimeCount() {
        printTimeCount();
    }

    void reset() {
        start_clock = std::chrono::system_clock::now();
    }

    void printTimeCount() {
        JARK_LOG("{}(): {} ms", funcName, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now() - start_clock).count());
    }

    void printTimeCountAndReset() {
        auto now = std::chrono::system_clock::now();
        auto durations = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_clock).count();
        start_clock = now;
        JARK_LOG("{}(): {} ms", funcName, durations);
    }

#else
    FunctionTimeCount(string_view funcName) {}
#endif
};
