#pragma once

#include "jarkUtils.h"
#include "GpuCanvasRenderer.h"
#include "FramePacer.h"

#include <array>
#include <span>


class D3D11App {
public:
    D3D11App();
    virtual ~D3D11App();

    virtual HRESULT Initialize(HINSTANCE hInstance);
    virtual void DrawScene() = 0;

    void Run();
    static LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam);
    virtual void OnMouseDown(WPARAM btnState, int x, int y, WPARAM wParam) = 0;
    virtual void OnMouseUp(WPARAM btnState, int x, int y, WPARAM wParam) = 0;
    // 不受 ImGui 捕获状态影响的手势收尾，仅消费自己拥有的抬起。
    virtual bool OnMouseRelease(WPARAM button, int x, int y, WPARAM state) { return false; }
    virtual void OnPointerCancel() {}
    virtual void OnMouseMove(WPARAM btnState, int x, int y) = 0;
    virtual void OnMouseLeave() = 0;
    virtual void OnMouseWheel(UINT nFlags, short zDelta, int x, int y) = 0;
    virtual void OnKeyDown(WPARAM keyValue) = 0;
    virtual void OnKeyUp(WPARAM keyValue) = 0;
    virtual void OnDropFiles(WPARAM wParam) = 0;
    virtual void OnContextMenuCommand(WPARAM wParam) = 0;

    // 右键菜单「导出视频」是否可点：当前资源里得有内嵌/侧车视频（实况照片、视频文件）。
    // 菜单是静态构建的，靠它按当前状态置灰——不可点时也就不用弹"没有视频"的提示框。
    virtual bool hasExportableVideo() const { return false; }
    virtual bool canSetBackground() const { return false; }

    virtual void OnResize(UINT width, UINT height) = 0;
    virtual void OnDpiChanged() { (void)0; } // 默认只需刷新缩放；子类可顺带重建按 DPI 缩放的资源
    virtual void OnRequestExitOtherWindows() = 0;
    // WM_CLOSE can be vetoed by a derived window that needs to finish a user decision first.
    virtual bool OnRequestClose() { return true; }
    virtual void OnDestroy();

    // 窗口句柄刚创建、D3D 设备尚未创建时回调：子类可把耗时工作（首图解码）
    // 先派发出去，与随后的设备/交换链创建并行（建 D3D 设备要几十毫秒）。
    virtual void OnWindowCreated() {}
    // Shell 为窗口建立任务栏按钮后回调；Explorer 重启后会再次通知。
    virtual void OnTaskbarButtonCreated() {}
    // 同设备硬解必须等 UI 的设备就绪，避免另建解码设备造成回读再上传。
    virtual void OnDeviceCreated() {}
    // D3D11 设备丢失（TDR）重建成功后回调，子类可刷新依赖设备或画布的状态。
    virtual void OnDeviceRecovered() {}

    // 0 表示按当前屏幕节拍推进；非0仅为空闲业务轮询时间，输入仍立即唤醒。
    virtual DWORD frameWaitMilliseconds() const { return 0; }

    // 界面（ImGui）：每帧在 PresentFrame() 里被调用，子类在这里提交窗口与控件
    virtual void DrawUi() {}

    // 是否有界面窗口在显示（设置/批量/打印/编辑）。ImGui 只在有窗口时才独占鼠标键盘：
    // 窗口关掉后 ImGui 自己的 WantCapture* 不会跟着复位，只看它会永久吞掉主窗口的输入。
    virtual bool hasVisibleWindows() const { return false; }

    // 是否弹基类的看图右键菜单（WM_CONTEXTMENU，含菜单键 / Shift+F10）。
    // 子类有自己的右键菜单时返回 false，并在自己的输入/绘制路径中处理。
    virtual bool showsContextMenu() const { return true; }

    // 子窗口可在客户区 WM_SETCURSOR 时暂时隐藏系统光标。
    virtual bool shouldHideCursor() const { return false; }

protected:
    HRESULT CreateDeviceResources();
    void CreateWindowSizeDependentResources();
    void DiscardDeviceResources();
    bool recoverLostDevice();

    // CPU 画布数据上传到暂存纹理
    void PresentCanvas(const uint8_t* data, int width, int height, int stride);
    bool PresentImage(const cv::Mat& source, const jark::ViewState& view, uint64_t sourceToken = 0);
    bool PresentHdrImage(const jark::HdrImageData& hdr, const cv::Mat& source, const jark::ViewState& view, uint64_t sourceToken);
    bool PresentGpuVideoFrame(const jark::GpuVideoFrame& frame, const jark::ViewState& view);
    struct ComparisonCanvasItem {
        const cv::Mat* source = nullptr;
        const jark::HdrImageData* hdr = nullptr;
        jark::ViewState view{};
        cv::Rect viewport{};
        uint64_t sourceToken = 0;
    };
    bool PresentComparison(std::span<const ComparisonCanvasItem> items);
    void SetComparisonModeActive(bool active) {
        m_comparisonModeForMenu = active;
        if (active) {
            // The comparison renderers will upload these sources into their own textures.
            // Release the ordinary canvas copy so a large current image is not duplicated.
            if (m_gpuCanvas)
                m_gpuCanvas->clear();
            m_gpuCanvasActive = false;
            return;
        }
        m_comparisonCanvasActive = false;
        m_comparisonCanvasCount = 0;
        for (auto& renderer : m_compareCanvases) {
            if (renderer)
                renderer->clear();
        }
    }
    bool isHdrDisplayAvailable() const noexcept { return m_displayHdr.hdrEnabled && m_gpuCanvas != nullptr; }
    bool ensureSwapChainHdrMode(bool enableHdr);
    bool BeginCanvasTransition(int direction, bool vertical);
    bool BeginCanvasRotation(int direction);
    void CancelCanvasTransition();

    // 把最近上传的画布贴到后缓冲，叠加 ImGui 界面后 Present（每帧一次）
    void PresentFrame();
    // 画布内容没有变化时只重画界面
    void PresentUiOnly();
    void openContextMenu(int x, int y);
    void drawContextMenu();
    bool contextMenuVisible() const noexcept { return m_contextMenuOpen || m_contextMenuPending; }

    // 交换链重建/收到 WM_PAINT 后需要重新呈现一次（否则空闲时会停在空白后缓冲上）。
    // const：绘制路径里的"这一帧先不画，下一帧再补一次"也需要它（如延迟重采样）
    void markPresentRequested() const { m_presentRequested = true; }

    bool consumePresentRequest() {
        const bool requested = m_presentRequested;
        m_presentRequested = false;
        return requested;
    }

    template<class Interface>
    void SafeRelease(Interface*& pInterfaceToRelease);

    void loadSettings();
    void saveSettings() const;
    void refreshDisplayTiming();
    void refreshDisplayHdrInfo(HMONITOR monitor, float sdrWhiteNitsFromConfig);
    void createUiSdrOverlayTarget(UINT width, UINT height);
    void releaseUiSdrOverlayTarget();
    void drawFrameIfDue();
    void startModalFramePump();
    void armModalFrameTimer();
    void stopModalFramePump();
    static void CALLBACK modalFrameReady(PTP_CALLBACK_INSTANCE, PVOID context, PTP_WAIT, TP_WAIT_RESULT);

    // 主窗口是 PerMonitorHighDPIAware，拿到的就是物理像素：叠加 UI（悬停按钮、
    // EXIF 面板）的尺寸与命中区域都要按所在显示器的 DPI 换算，否则高 DPI 下按钮只有一半大。
    void refreshUiScale() {
        UINT dpi = m_hWnd ? GetDpiForWindow(m_hWnd) : 0;
        if (dpi == 0)
            dpi = 96;
        m_uiScale = static_cast<float>(dpi) / 96.0f;
    }

    float uiScale() const { return m_uiScale; }
    int dp(int logical) const { return static_cast<int>(std::lround(logical * m_uiScale)); }

protected:
    HINSTANCE m_hAppInst = nullptr;
    HWND m_hWnd = nullptr;
    std::wstring m_wndCaption = L"D3D11App";
    BOOL m_fRunning = TRUE;

    // D3D11 设备
    ID3D11Device* m_pD3DDevice = nullptr;
    ID3D11DeviceContext* m_pD3DDeviceContext = nullptr;
    // DXGI 交换链 (Win7 兼容)
    IDXGISwapChain* m_pSwapChain = nullptr;
    // CPU 可写暂存纹理，用于 CPU→GPU 数据传输
    ID3D11Texture2D* m_pStagingTexture = nullptr;
    // 暂存纹理尺寸
    UINT m_stagingWidth = 0;
    UINT m_stagingHeight = 0;
    struct DisplayHdrInfo {
        bool hdrEnabled = false;
        float maxLuminance = 80.0f;
        float sdrWhiteLevel = 80.0f;
        float sdrWhiteScale() const noexcept { return (std::max)(1.0f, sdrWhiteLevel / 80.0f); }
        float headroom() const noexcept { return (std::max)(1.0f, maxLuminance / (std::max)(80.0f, sdrWhiteLevel)); }
    };

    // 后缓冲渲染目标（ImGui 需要绑定 RTV 才能绘制）
    ID3D11RenderTargetView* m_pBackBufferRTV = nullptr;
    // HDR 模式下用于承接 ImGui 的离屏 sRGB 浮层纹理，再按 SDR 白点亮度叠加到 scRGB 后缓冲。
    ID3D11Texture2D* m_pUiSdrTexture = nullptr;
    ID3D11RenderTargetView* m_pUiSdrRTV = nullptr;
    ID3D11ShaderResourceView* m_pUiSdrSRV = nullptr;
    std::unique_ptr<jark::GpuCanvasRenderer> m_gpuCanvas;
    std::array<std::unique_ptr<jark::GpuCanvasRenderer>, 4> m_compareCanvases;
    std::array<cv::Rect, 4> m_comparisonViewports{};
    bool m_comparisonCanvasActive = false;
    bool m_comparisonModeForMenu = false;
    size_t m_comparisonCanvasCount = 0;
    DisplayHdrInfo m_displayHdr;
    bool m_hdrSwapChainActive = false;
    bool m_gpuCanvasActive = false;
    bool m_framePresented = false;
    jark::FramePacer m_framePacer;
    HMONITOR m_timingMonitor = nullptr;
    bool m_displayTimingDirty = true;
    mutable bool m_presentRequested = true;
    bool m_processingMouseRelease = false; // 区分 backend 正常释放捕获与异常失捕获
    bool m_destroying = false;             // OnDestroy 只生效一次（DestroyWindow 会同步重入 WM_DESTROY）
    bool m_inSizeMove = false;
    HANDLE m_modalFrameTimer = nullptr;
    PTP_WAIT m_modalFrameWait = nullptr;   // 回调只投递消息；D3D/ImGui 始终由 UI 线程调用
    // 所创设备特性等级
    D3D_FEATURE_LEVEL m_featureLevel;

    int winWidth = 800;
    int winHeight = 600;
    float m_uiScale = 1.0f;
    bool hasInitWinSize = false;
    cv::Mat mainCanvas;
    bool m_contextMenuPending = false;
    bool m_contextMenuOpen = false;
    POINT m_contextMenuPosition{};
    bool m_trackingMouseLeave = false; // 每窗口独立跟踪 WM_MOUSELEAVE，避免跨窗口交接残留旧 HWND
    bool m_recoveringDevice = false;   // 防止 TDR 设备重建期间重入
};
