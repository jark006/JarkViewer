#include "D3D11App.h"

#include "ColorManager.h"
#include "HdrImage.h"
#include "SettingsStore.h"
#include "UiHost.h"

#include <algorithm>
#include <d3d10.h>
#include <d3d11sdklayers.h>
#include <dxgi1_6.h>
#include <cmath>
#include <cstdlib>
#include <optional>

namespace {

constexpr UINT kModalFrameMessage = WM_APP + 0x31;

std::optional<std::string> readEnvironmentVariable(const char* name) {
    char* value = nullptr;
    size_t valueSize = 0;
    const errno_t result = ::_dupenv_s(&value, &valueSize, name);
    if (result != 0 || value == nullptr) {
        std::free(value);
        return std::nullopt;
    }
    std::string resultValue(value);
    std::free(value);
    return resultValue;
}

}

D3D11App::D3D11App() {
    loadSettings();

    GlobalVar::isSystemDarkMode = jarkUtils::getSystemDarkMode();
    GlobalVar::isCurrentUIDarkMode = GlobalVar::settingParameter.UI_Mode == 0 ? GlobalVar::isSystemDarkMode : (GlobalVar::settingParameter.UI_Mode == 2);
    GlobalVar::currentTheme = GlobalVar::isCurrentUIDarkMode ? deepTheme : lightTheme;
}

D3D11App::~D3D11App() {
    stopModalFramePump();
    this->DiscardDeviceResources();
}

template<class Interface>
void D3D11App::SafeRelease(Interface*& pInterfaceToRelease) {
    if (pInterfaceToRelease == nullptr)
        return;

    pInterfaceToRelease->Release();
    pInterfaceToRelease = nullptr;
}

void D3D11App::loadSettings() {
    const auto directory = std::filesystem::path(jarkUtils::getCurrentAppPath()).parent_path();
    GlobalVar::settingPath = (directory / L"JarkViewer.db").native();
    GlobalVar::settingParameter = jark::loadSettings(GlobalVar::settingPath);

    // 命令行 `--lang` 是**临时**覆盖，必须放在读盘之后：上面那次整体赋值会把窗口创建之前
    // 设好的分量冲掉（曾经就是这样，命令行参数在界面上完全不起作用）。同时记下文件里的原值，
    // 退出写盘时写回它，临时语言不落盘。
    if (GlobalVar::pendingLanguageOverride.has_value()) {
        GlobalVar::persistedLanguage = GlobalVar::settingParameter.UI_LANG;
        GlobalVar::settingParameter.UI_LANG = *GlobalVar::pendingLanguageOverride;
    }
    jark::setCurrentLanguage(jark::languageFromSetting(static_cast<int>(GlobalVar::settingParameter.UI_LANG)));

    // 计算恢复位置：优先放回上次使用的显示器（有记录且那块屏还接着），记录的位置
    // 不在这块屏上（换过屏、最大化时存的空矩形）就放到它的工作区中央；没有记录或
    // 屏幕已断开时按主屏兜底。副屏坐标允许为负，不能按主屏尺寸去夹。
    auto& setting = GlobalVar::settingParameter;
    if (setting.rect.right <= setting.rect.left || setting.rect.bottom <= setting.rect.top)
        setting.rect = { 0, 0, 800, 600 }; // 尺寸先保证非零（最大化时 rect 是空的）

    HMONITOR targetMonitor = nullptr;
    if (!setting.monitorDevice.empty()) {
        struct MonitorSearch {
            const wchar_t* name;
            HMONITOR monitor;
        };
        MonitorSearch search{ setting.monitorDevice.c_str(), nullptr };
        ::EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto* found = reinterpret_cast<MonitorSearch*>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(MONITORINFOEXW); // cbSize 在基类 MONITORINFO 里，不能走指定初始化器
            if (::GetMonitorInfoW(monitor, &info) && wcscmp(info.szDevice, found->name) == 0) {
                found->monitor = monitor;
                return FALSE;
            }
            return TRUE;
            }, reinterpret_cast<LPARAM>(&search));
        targetMonitor = search.monitor;
    }

    if (targetMonitor) {
        MONITORINFO info{ .cbSize = sizeof(MONITORINFO) };
        if (::GetMonitorInfoW(targetMonitor, &info)) {
            RECT overlap{};
            if (!::IntersectRect(&overlap, &setting.rect, &info.rcWork)) {
                const int workWidth = info.rcWork.right - info.rcWork.left;
                const int workHeight = info.rcWork.bottom - info.rcWork.top;
                const int width = (std::min)(static_cast<int>(setting.rect.right - setting.rect.left), workWidth);
                const int height = (std::min)(static_cast<int>(setting.rect.bottom - setting.rect.top), workHeight);
                setting.rect = {
                    info.rcWork.left + (workWidth - width) / 2,
                    info.rcWork.top + (workHeight - height) / 2,
                    info.rcWork.left + (workWidth + width) / 2,
                    info.rcWork.top + (workHeight + height) / 2 };
            }
        }
    }
    else if (setting.showCmd == SW_NORMAL) {
        HMONITOR fallbackMonitor = ::MonitorFromRect(&setting.rect, MONITOR_DEFAULTTONEAREST);
        if (!fallbackMonitor)
            fallbackMonitor = ::MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info{ .cbSize = sizeof(MONITORINFO) };
        if (fallbackMonitor && ::GetMonitorInfoW(fallbackMonitor, &info)) {
            const int workWidth = info.rcWork.right - info.rcWork.left;
            const int workHeight = info.rcWork.bottom - info.rcWork.top;
            RECT overlap{};
            const bool hasOverlap = ::IntersectRect(&overlap, &setting.rect, &info.rcWork) != FALSE &&
                (overlap.right - overlap.left) >= 64 && (overlap.bottom - overlap.top) >= 64;
            const int curWidth = setting.rect.right - setting.rect.left;
            const int curHeight = setting.rect.bottom - setting.rect.top;
            if (!hasOverlap || curWidth > workWidth || curHeight > workHeight) {
                const int width = std::clamp(curWidth, (std::min)(400, workWidth), workWidth);
                const int height = std::clamp(curHeight, (std::min)(300, workHeight), workHeight);
                setting.rect = {
                    info.rcWork.left + (workWidth - width) / 2,
                    info.rcWork.top + (workHeight - height) / 2,
                    info.rcWork.left + (workWidth + width) / 2,
                    info.rcWork.top + (workHeight + height) / 2 };
            }
        }
    }
}

void D3D11App::saveSettings() const {
    // 窗口几何是**两种模式共用**的一份记忆：看图窗口与播放器是同一个进程里二选一的顶层
    // 窗口，谁退出谁写（`Initialize` 里两边也读同一份 rect/showCmd）。于是"上次看电影
    // 调出来的窗口大小"会原样继承给下次看图，反过来也一样。**别再按模式分开记**：
    // 分开记就等于每次换模式都跳回默认尺寸。
    //
    // 唯一的例外是"退出时正处在全屏"（播放器的 F/F11/双击画面、看图的幻灯片）：
    // 那时窗口被临时改成了无边框满屏，把它当成几何记忆存下来，下次启动会变成一个
    // 满屏带标题栏的怪窗口；而**跳过不写**又会丢掉用户进全屏之前的调整（实测：调好
    // 尺寸 → F11 → 退出 → 下次开的是启动时那个尺寸）。所以用 jarkUtils 在**进全屏那一刻**
    // 记下的窗口状态——用户在全屏里挪不动窗口，那份就是"用户最后看到的窗口化样子"。
    WINDOWPLACEMENT wp{ .length = sizeof(WINDOWPLACEMENT) };
    const bool fromPreFullScreen = jarkUtils::IsFullScreen() &&
        jarkUtils::GetPreFullScreenPlacement(wp);
    if (!fromPreFullScreen)
        (void)GetWindowPlacement(m_hWnd, &wp);

    if (wp.showCmd == SW_NORMAL) {
        GlobalVar::settingParameter.showCmd = SW_NORMAL;
        GlobalVar::settingParameter.rect = wp.rcNormalPosition;
    }
    else {
        GlobalVar::settingParameter.showCmd = SW_MAXIMIZE;
        GlobalVar::settingParameter.rect = {};
    }

    // 记住窗口所在显示器（最大化也记）：下次启动优先回到这块屏。
    // 全屏时窗口铺满的正是它所在的那块屏，MonitorFromWindow 给的还是同一块
    if (HMONITOR monitor = ::MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(MONITORINFOEXW);
        if (::GetMonitorInfoW(monitor, &info))
            GlobalVar::settingParameter.monitorDevice = info.szDevice;
    }

    // 命令行 `--lang` 只临时换语言：写盘时换回设置文件里的原值，别把它记成用户的设置
    auto settings = GlobalVar::settingParameter;
    if (GlobalVar::persistedLanguage.has_value())
        settings.UI_LANG = *GlobalVar::persistedLanguage;
    if (!jark::saveSettings(GlobalVar::settingPath, settings))
        JARK_LOG("无法保存设置文件: {}", jarkUtils::wstringToUtf8(GlobalVar::settingPath));
}

HRESULT D3D11App::Initialize(HINSTANCE hInstance) {
    HRESULT hr = E_FAIL;
    WNDCLASSEX wcex = { sizeof(WNDCLASSEX) };
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = D3D11App::WndProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = sizeof(void*);
    wcex.hInstance = hInstance;
    wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcex.hbrBackground = nullptr;
    wcex.lpszMenuName = nullptr;
    wcex.lpszClassName = L"D3D11WndClass";
    wcex.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCE(IDI_JARKVIEWER));
    RegisterClassExW(&wcex);

    // loadSettings() 已把 rect 归一为目标显示器上的合法矩形（含最大化时的占位尺寸）
    RECT window_rect = GlobalVar::settingParameter.rect;
    DWORD window_style = WS_OVERLAPPEDWINDOW;
    m_hWnd = CreateWindowExW(0, L"D3D11WndClass", m_wndCaption.c_str(), window_style,
        window_rect.left, window_rect.top, window_rect.right - window_rect.left, window_rect.bottom - window_rect.top,
        0, 0, hInstance, this);
    hr = m_hWnd ? S_OK : E_FAIL;

    if (SUCCEEDED(hr)) {
        refreshUiScale();
        OnWindowCreated(); // 窗口句柄已就绪：让业务层先把耗时工作派出去，与下面建资源并行
        hr = CreateDeviceResources();
        if (FAILED(hr)) {
            DestroyWindow(m_hWnd);
            m_hWnd = nullptr;
            return hr;
        }
        OnDeviceCreated();

        jark::ui::UiHost::instance().init(m_hWnd, m_pD3DDevice, m_pD3DDeviceContext, m_pSwapChain);

        BOOL themeMode = GlobalVar::isCurrentUIDarkMode;
        DwmSetWindowAttribute(m_hWnd, 20, &themeMode, sizeof(BOOL));
        DragAcceptFiles(m_hWnd, TRUE);
        ShowWindow(m_hWnd, GlobalVar::settingParameter.showCmd == SW_NORMAL ? SW_NORMAL : SW_MAXIMIZE);
        UpdateWindow(m_hWnd);
    }
    return hr;
}

HRESULT D3D11App::CreateDeviceResources() {
    HRESULT hr = S_OK;

    // 创建 D3D11 设备
    UINT creationFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    // Release 原生回归也需要验证 GPU 交付；进程级覆盖不写设置，缺少调试层时明确失败。
    const auto debugOverride = readEnvironmentVariable("JARKVIEWER_D3D_DEBUG");
    const bool validationRequested = debugOverride && *debugOverride == "1";
    if (validationRequested)
        creationFlags |= D3D11_CREATE_DEVICE_DEBUG;
#ifdef _DEBUG
    creationFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1
    };
    const auto driverOverride = readEnvironmentVariable("JARKVIEWER_D3D_DRIVER");
    const std::string_view requestedDriver = driverOverride ? *driverOverride : std::string_view{};
    const bool forcedWarp = requestedDriver == "warp";
    const bool simulateHardwareFailure = requestedDriver == "hardware-unavailable";
    bool softwareDevice = forcedWarp;
    const auto createDevice = [&](D3D_DRIVER_TYPE driver) {
        SafeRelease(m_pD3DDeviceContext);
        SafeRelease(m_pD3DDevice);
        HRESULT result = D3D11CreateDevice(nullptr, driver, nullptr, creationFlags,
            featureLevels, ARRAYSIZE(featureLevels), D3D11_SDK_VERSION,
            &m_pD3DDevice, &m_featureLevel, &m_pD3DDeviceContext);
        // 老运行时不认识 11_1，不能把参数拒绝误判成整台机器无法渲染。
        if (result == E_INVALIDARG)
            result = D3D11CreateDevice(nullptr, driver, nullptr, creationFlags,
                featureLevels + 1, ARRAYSIZE(featureLevels) - 1, D3D11_SDK_VERSION,
                &m_pD3DDevice, &m_featureLevel, &m_pD3DDeviceContext);
        return result;
    };
    hr = simulateHardwareFailure ? DXGI_ERROR_UNSUPPORTED
        : createDevice(forcedWarp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE);
    if (FAILED(hr) && !forcedWarp) {
        JARK_LOG("硬件 D3D11 不可用 hr=0x{:08X}，尝试 WARP 软件渲染{}",
            static_cast<uint32_t>(hr), simulateHardwareFailure ? "（模拟硬件设备不可用）" : "");
        softwareDevice = true;
        hr = createDevice(D3D_DRIVER_TYPE_WARP);
    }
    if (FAILED(hr)) {
        JARK_LOG("D3D11 设备创建失败 hr=0x{:08X}", static_cast<uint32_t>(hr));
        return hr;
    }

    if (validationRequested) {
        ID3D11InfoQueue* diagnostics = nullptr;
        hr = m_pD3DDevice->QueryInterface(IID_PPV_ARGS(&diagnostics));
        if (FAILED(hr)) {
            JARK_LOG("D3D11 debug layer unavailable hr=0x{:08X}", static_cast<uint32_t>(hr));
            return hr;
        }
        // cdb 捕获这些断点并保存所有线程栈；警告仍保留在调试输出，不能当作数据竞态检测。
        diagnostics->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_CORRUPTION, TRUE);
        diagnostics->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_ERROR, TRUE);
        diagnostics->Release();
        JARK_LOG("D3D11 debug layer enabled: break on corruption/error");
    }

    if (SUCCEEDED(hr)) {
        // FFmpeg 解码线程与 UI 共享 immediate context；驱动调用必须按设备串行。
        ID3D10Multithread* multithread = nullptr;
        if (SUCCEEDED(m_pD3DDeviceContext->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(&multithread)))) {
            multithread->SetMultithreadProtected(TRUE);
            multithread->Release();
        }
    }

    // 获取 DXGI 工厂（通过设备链：Device → DXGIDevice → Adapter → Factory）
    IDXGIDevice* pDxgiDevice = nullptr;
    IDXGIAdapter* pDxgiAdapter = nullptr;
    IDXGIFactory* pDxgiFactory = nullptr;

    if (SUCCEEDED(hr))
        hr = m_pD3DDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&pDxgiDevice);
    if (SUCCEEDED(hr))
        hr = pDxgiDevice->GetAdapter(&pDxgiAdapter);
    if (SUCCEEDED(hr))
        hr = pDxgiAdapter->GetParent(__uuidof(IDXGIFactory), (void**)&pDxgiFactory);

    if (SUCCEEDED(hr)) {
        IDXGIAdapter1* adapter1 = nullptr;
        DXGI_ADAPTER_DESC1 description{};
        if (SUCCEEDED(pDxgiAdapter->QueryInterface(IID_PPV_ARGS(&adapter1)))) {
            if (SUCCEEDED(adapter1->GetDesc1(&description)))
                softwareDevice = softwareDevice || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
            SafeRelease(adapter1);
        }
        JARK_LOG("D3D11 渲染设备：{} feature_level=0x{:04X}",
            softwareDevice ? "WARP software" : "hardware", static_cast<uint32_t>(m_featureLevel));
        // WARP 的全帧 mip/Lanczos 着色器在 CPU 上开销大，软件设备优先用面积平均/可视块。
        // 0/1 临时覆盖分别强制 shader/CPU，供同机对照；不写回用户设置。
        const auto cpuCanvasOverride = readEnvironmentVariable("JARKVIEWER_CPU_CANVAS");
        const std::string_view canvasMode = cpuCanvasOverride ? *cpuCanvasOverride : std::string_view{};
        const bool cpuCanvas = canvasMode == "1" || (softwareDevice && canvasMode != "0");
        if (!cpuCanvas) {
            auto renderer = std::make_unique<jark::GpuCanvasRenderer>();
            if (renderer->initialize(m_pD3DDevice, m_pD3DDeviceContext))
                m_gpuCanvas = std::move(renderer);
        }
        JARK_LOG("D3D11 画布路径：{}", m_gpuCanvas ? "shader" : "CPU canvas");
    }

    // 创建交换链（Win7 兼容：使用 IDXGIFactory::CreateSwapChain + DXGI_SWAP_EFFECT_DISCARD）
    if (SUCCEEDED(hr)) {
        RECT rect = { 0 };
        GetClientRect(m_hWnd, &rect);

        DXGI_SWAP_CHAIN_DESC swapChainDesc = {};
        swapChainDesc.BufferDesc.Width = rect.right - rect.left;
        swapChainDesc.BufferDesc.Height = rect.bottom - rect.top;
        swapChainDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        swapChainDesc.BufferDesc.RefreshRate.Numerator = 0;
        swapChainDesc.BufferDesc.RefreshRate.Denominator = 0;
        swapChainDesc.SampleDesc.Count = 1;
        swapChainDesc.SampleDesc.Quality = 0;
        swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        // 翻转模型（FLIP_DISCARD）：与 DWM 组合更稳，避免旧 DISCARD 模型下
        // 某些驱动/多显示器场景出现“Present 成功但窗口空白”。
        swapChainDesc.BufferCount = 2;
        swapChainDesc.OutputWindow = m_hWnd;
        swapChainDesc.Windowed = TRUE;
        swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swapChainDesc.Flags = 0;

        hr = pDxgiFactory->CreateSwapChain(m_pD3DDevice, &swapChainDesc, &m_pSwapChain);
    }

    SafeRelease(pDxgiDevice);
    SafeRelease(pDxgiAdapter);
    SafeRelease(pDxgiFactory);

    if (SUCCEEDED(hr))
        CreateWindowSizeDependentResources();

    return hr;
}

void D3D11App::createUiSdrOverlayTarget(UINT width, UINT height) {
    releaseUiSdrOverlayTarget();
    if (!m_pD3DDevice || width == 0 || height == 0)
        return;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_pD3DDevice->CreateTexture2D(&desc, nullptr, &m_pUiSdrTexture))) {
        releaseUiSdrOverlayTarget();
        return;
    }
    if (FAILED(m_pD3DDevice->CreateRenderTargetView(m_pUiSdrTexture, nullptr, &m_pUiSdrRTV)) ||
        FAILED(m_pD3DDevice->CreateShaderResourceView(m_pUiSdrTexture, nullptr, &m_pUiSdrSRV))) {
        releaseUiSdrOverlayTarget();
    }
}

void D3D11App::releaseUiSdrOverlayTarget() {
    SafeRelease(m_pUiSdrSRV);
    SafeRelease(m_pUiSdrRTV);
    SafeRelease(m_pUiSdrTexture);
}

bool D3D11App::ensureSwapChainHdrMode(bool enableHdr) {
    const bool wantHdr = enableHdr && isHdrDisplayAvailable();
    if (!m_pSwapChain || !m_pD3DDevice || !m_pD3DDeviceContext)
        return false;
    if (wantHdr == m_hdrSwapChainActive) {
        if (m_gpuCanvas)
            m_gpuCanvas->setHdrDisplay({ m_hdrSwapChainActive, m_displayHdr.headroom(), m_displayHdr.sdrWhiteScale() });
        return m_hdrSwapChainActive;
    }

    IDXGISwapChain3* swapChain3 = nullptr;
    if (FAILED(m_pSwapChain->QueryInterface(IID_PPV_ARGS(&swapChain3))) || !swapChain3)
        return false;

    RECT rect{};
    GetClientRect(m_hWnd, &rect);
    const UINT width = static_cast<UINT>((std::max)(1L, rect.right - rect.left));
    const UINT height = static_cast<UINT>((std::max)(1L, rect.bottom - rect.top));

    SafeRelease(m_pStagingTexture);
    SafeRelease(m_pBackBufferRTV);
    releaseUiSdrOverlayTarget();
    m_pD3DDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
    m_pD3DDeviceContext->Flush();

    const DXGI_FORMAT targetFormat = wantHdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    const DXGI_COLOR_SPACE_TYPE targetColorSpace = wantHdr
        ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

    // CheckColorSpaceSupport 依赖当前后缓冲格式；必须先 ResizeBuffers 切到 FP16 再检测并设置 scRGB 色彩空间。
    HRESULT hr = m_pSwapChain->ResizeBuffers(0, width, height, targetFormat, 0);
    if (SUCCEEDED(hr) && wantHdr) {
        UINT support = 0;
        hr = swapChain3->CheckColorSpaceSupport(targetColorSpace, &support);
        if (SUCCEEDED(hr) && (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0)
            hr = DXGI_ERROR_UNSUPPORTED;
    }
    if (SUCCEEDED(hr))
        hr = swapChain3->SetColorSpace1(targetColorSpace);

    if (SUCCEEDED(hr)) {
        m_hdrSwapChainActive = wantHdr;
        JARK_LOG("HDR 交换链切换：{} (max={:.0f} nits, sdrWhite={:.0f} nits, headroom={:.2f}x)",
            m_hdrSwapChainActive ? "R16G16B16A16_FLOAT scRGB" : "B8G8R8A8_UNORM SDR",
            m_displayHdr.maxLuminance, m_displayHdr.sdrWhiteLevel, m_displayHdr.headroom());
    }
    else {
        JARK_LOG("HDR 交换链切换失败 hr=0x{:08X}，回退 SDR", static_cast<uint32_t>(hr));
        m_hdrSwapChainActive = false;
        m_pSwapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    swapChain3->Release();

    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
        m_pD3DDevice->CreateRenderTargetView(pBackBuffer, nullptr, &m_pBackBufferRTV);
        pBackBuffer->Release();
    }
    if (m_hdrSwapChainActive)
        createUiSdrOverlayTarget(width, height);
    m_stagingWidth = width;
    m_stagingHeight = height;
    if (m_gpuCanvas)
        m_gpuCanvas->setHdrDisplay({ m_hdrSwapChainActive, m_displayHdr.headroom(), m_displayHdr.sdrWhiteScale() });
    m_presentRequested = true;
    return m_hdrSwapChainActive;
}

void D3D11App::CreateWindowSizeDependentResources() {
    if (!m_pD3DDevice || !m_pSwapChain)
        return;

    // 释放旧暂存纹理与后缓冲视图
    SafeRelease(m_pStagingTexture);
    SafeRelease(m_pBackBufferRTV);
    releaseUiSdrOverlayTarget();
    m_pD3DDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
    m_pD3DDeviceContext->Flush();

    RECT rect = { 0 };
    GetClientRect(m_hWnd, &rect);
    UINT width = rect.right - rect.left;
    UINT height = rect.bottom - rect.top;
    if (width == 0 || height == 0)
        return;

    // 重设交换链缓冲区
    const DXGI_FORMAT bufferFormat = m_hdrSwapChainActive ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    HRESULT hr = m_pSwapChain->ResizeBuffers(
        0, // 保持创建时的缓冲区数量
        width,
        height,
        bufferFormat,
        0);
    if (FAILED(hr) && m_hdrSwapChainActive) {
        m_hdrSwapChainActive = false;
        hr = m_pSwapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    }
    if (FAILED(hr)) {
        JARK_LOG("ResizeBuffers 失败 hr=0x{:08X}", static_cast<uint32_t>(hr));
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            recoverLostDevice();
        return;
    }

    if (m_hdrSwapChainActive) {
        IDXGISwapChain3* swapChain3 = nullptr;
        if (SUCCEEDED(m_pSwapChain->QueryInterface(IID_PPV_ARGS(&swapChain3))) && swapChain3) {
            swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
            swapChain3->Release();
        }
        createUiSdrOverlayTarget(width, height);
    }

    // 后缓冲渲染目标：ImGui 的绘制命令需要一个绑定的 RTV
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
        m_pD3DDevice->CreateRenderTargetView(pBackBuffer, nullptr, &m_pBackBufferRTV);
        pBackBuffer->Release();
    }

    m_stagingWidth = width;
    m_stagingHeight = height;
    m_presentRequested = true; // 后缓冲刚重建，需要重新呈现
}

void D3D11App::PresentCanvas(const uint8_t* data, int width, int height, int stride) {
    m_comparisonCanvasActive = false;
    if (m_hdrSwapChainActive)
        ensureSwapChainHdrMode(false);
    m_gpuCanvasActive = false;
    CancelCanvasTransition();
    if (!m_pSwapChain || !m_pD3DDeviceContext || !data || width <= 0 || height <= 0 || stride < width * 4)
        return;

    // 尺寸不匹配时重建
    if ((UINT)width != m_stagingWidth || (UINT)height != m_stagingHeight)
        CreateWindowSizeDependentResources();
    if ((UINT)width != m_stagingWidth || (UINT)height != m_stagingHeight)
        return;

    // 正常 GPU 路径不分配整窗 staging；仅在离屏动画/兼容路径真正上传时创建。
    if (!m_pStagingTexture) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = width;
        description.Height = height;
        description.MipLevels = description.ArraySize = 1;
        description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_STAGING;
        description.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_pD3DDevice->CreateTexture2D(&description, nullptr, &m_pStagingTexture)))
            return;
    }

    // Map 暂存纹理，写入 CPU 画布数据
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    HRESULT hr = m_pD3DDeviceContext->Map(m_pStagingTexture, 0, D3D11_MAP_WRITE, 0, &mapped);
    if (SUCCEEDED(hr)) {
        const size_t rowBytes = static_cast<size_t>(width) * 4;
        if (static_cast<size_t>(mapped.RowPitch) == rowBytes && static_cast<size_t>(stride) == rowBytes) {
            memcpy(mapped.pData, data, rowBytes * static_cast<size_t>(height));
        } else {
            const uint8_t* src = data;
            uint8_t* dst = static_cast<uint8_t*>(mapped.pData);
            for (int y = 0; y < height; y++) {
                memcpy(dst, src, rowBytes);
                src += static_cast<size_t>(stride);
                dst += mapped.RowPitch;
            }
        }
        m_pD3DDeviceContext->Unmap(m_pStagingTexture, 0);
    }
}

bool D3D11App::PresentImage(const cv::Mat& source, const jark::ViewState& view, uint64_t sourceToken) {
    m_comparisonCanvasActive = false;
    if (!m_gpuCanvas)
        return false;
    try {
        if (!m_gpuCanvas->setImage(source, view, sourceToken))
            return false;
    }
    catch (const cv::Exception& error) {
        JARK_LOG("GPU 源图准备失败：{}", error.what());
        return false;
    }
    catch (const std::bad_alloc&) {
        JARK_LOG("GPU 源图准备内存不足");
        return false;
    }
    m_gpuCanvasActive = true;
    return true;
}

bool D3D11App::PresentHdrImage(const jark::HdrImageData& hdr, const cv::Mat& source,
    const jark::ViewState& view, uint64_t sourceToken) {
    m_comparisonCanvasActive = false;
    if (!m_gpuCanvas)
        return false;
    try {
        if (!m_gpuCanvas->setHdrImage(hdr, source, view, sourceToken))
            return false;
    }
    catch (const cv::Exception& error) {
        JARK_LOG("GPU HDR 源图准备失败：{}", error.what());
        return false;
    }
    catch (const std::bad_alloc&) {
        JARK_LOG("GPU HDR 源图准备内存不足");
        return false;
    }
    m_gpuCanvasActive = true;
    return true;
}

bool D3D11App::PresentGpuVideoFrame(const jark::GpuVideoFrame& frame, const jark::ViewState& view) {
    m_comparisonCanvasActive = false;
    if (m_hdrSwapChainActive)
        ensureSwapChainHdrMode(false);
    if (!m_gpuCanvas || !m_gpuCanvas->setVideoFrame(frame, view))
        return false;
    m_gpuCanvasActive = true;
    return true;
}

bool D3D11App::PresentComparison(std::span<const ComparisonCanvasItem> items) {
    m_comparisonCanvasActive = false;
    if (items.size() < 2 || items.size() > m_compareCanvases.size() || !m_pD3DDevice || !m_pD3DDeviceContext)
        return false;
    try {
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& item = items[i];
            if (!item.source || item.source->empty() || item.viewport.empty())
                return false;
            if (!m_compareCanvases[i]) {
                auto renderer = std::make_unique<jark::GpuCanvasRenderer>();
                if (!renderer->initialize(m_pD3DDevice, m_pD3DDeviceContext))
                    return false;
                m_compareCanvases[i] = std::move(renderer);
            }
            auto& renderer = *m_compareCanvases[i];
            renderer.setHdrDisplay({ m_hdrSwapChainActive, m_displayHdr.headroom(), m_displayHdr.sdrWhiteScale() });
            const bool ready = item.hdr && item.hdr->isValid()
                ? renderer.setHdrImage(*item.hdr, *item.source, item.view, item.sourceToken)
                : renderer.setImage(*item.source, item.view, item.sourceToken);
            if (!ready)
                return false;
            m_comparisonViewports[i] = item.viewport;
        }
    }
    catch (const cv::Exception& error) {
        JARK_LOG("多图对比 GPU 资源准备失败：{}", error.what());
        return false;
    }
    catch (const std::bad_alloc&) {
        JARK_LOG("多图对比 GPU 资源准备内存不足");
        return false;
    }
    for (size_t i = items.size(); i < m_compareCanvases.size(); ++i) {
        if (m_compareCanvases[i])
            m_compareCanvases[i]->clear();
    }
    m_comparisonCanvasCount = items.size();
    m_comparisonCanvasActive = true;
    m_gpuCanvasActive = false;
    CancelCanvasTransition();
    return true;
}

bool D3D11App::BeginCanvasTransition(int direction, bool vertical) {
    return m_gpuCanvasActive && m_gpuCanvas &&
        m_gpuCanvas->beginTransition({ winWidth, winHeight }, direction, vertical);
}

bool D3D11App::BeginCanvasRotation(int direction) {
    return m_gpuCanvasActive && m_gpuCanvas &&
        m_gpuCanvas->beginRotation({ winWidth, winHeight }, direction);
}

void D3D11App::CancelCanvasTransition() {
    if (m_gpuCanvas)
        m_gpuCanvas->cancelTransition();
}

void D3D11App::refreshDisplayTiming() {
    const HMONITOR monitor = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST);
    if (monitor == m_timingMonitor && !m_displayTimingDirty)
        return;
    m_timingMonitor = monitor;
    m_displayTimingDirty = false;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    const bool hasMonitor = monitor && GetMonitorInfoW(monitor, &info);
    jark::FramePacer::Interval interval{};
    const auto rateOverride = readEnvironmentVariable("JARKVIEWER_TEST_REFRESH_RATE");
    if (rateOverride && !rateOverride->empty()) {
        char* end = nullptr;
        const double rate = std::strtod(rateOverride->c_str(), &end);
        const double nanoseconds = 1e9 / rate;
        if (end && !*end && std::isfinite(rate) && rate > 0 &&
            nanoseconds >= 1 && nanoseconds < static_cast<double>(INT64_MAX))
            interval = jark::FramePacer::Interval(static_cast<int64_t>(std::llround(nanoseconds)));
    }
    float sdrWhiteNitsFromConfig = 0.0f;
    if (hasMonitor) {
        // 源GDI设备名与窗口所在显示器对应；使用有理数频率，保留59.94/119.88等精度，并同步读取 SDR 白点亮度。
        for (int attempt = 0; attempt != 3; ++attempt) {
            UINT32 pathCount = 0, modeCount = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
                break;
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
            const LONG result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                &modeCount, modes.data(), nullptr);
            if (result == ERROR_INSUFFICIENT_BUFFER)
                continue;
            if (result != ERROR_SUCCESS)
                break;
            for (UINT32 index = 0; index < pathCount; ++index) {
                const auto& path = paths[index];
                DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                source.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                    path.sourceInfo.adapterId, path.sourceInfo.id };
                if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
                    wcscmp(source.viewGdiDeviceName, info.szDevice) != 0)
                    continue;
                DISPLAYCONFIG_SDR_WHITE_LEVEL sdrWhite{};
                sdrWhite.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(sdrWhite),
                    path.targetInfo.adapterId, path.targetInfo.id };
                if (DisplayConfigGetDeviceInfo(&sdrWhite.header) == ERROR_SUCCESS && sdrWhite.SDRWhiteLevel > 0)
                    sdrWhiteNitsFromConfig = (static_cast<float>(sdrWhite.SDRWhiteLevel) / 1000.0f) * 80.0f;
                if (interval == jark::FramePacer::Interval::zero()) {
                    auto rate = path.targetInfo.refreshRate;
                    const UINT32 mode = path.targetInfo.modeInfoIdx;
                    if (mode < modeCount && modes[mode].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
                        const auto signal = modes[mode].targetMode.targetVideoSignalInfo.vSyncFreq;
                        if (signal.Numerator && signal.Denominator)
                            rate = signal;
                    }
                    const auto candidate = jark::FramePacer::fromRefreshRate(rate.Numerator, rate.Denominator);
                    // 镜像输出共享源设备时按最高刷新率尽力，避免拖累其中的高刷屏。
                    if (candidate.count() && (!interval.count() || candidate < interval))
                        interval = candidate;
                }
            }
            break;
        }
        if (!interval.count()) {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (EnumDisplaySettingsExW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0) && mode.dmDisplayFrequency > 1)
                interval = jark::FramePacer::fromRefreshRate(mode.dmDisplayFrequency, 1);
        }
    }
    if (!interval.count()) {
        DWM_TIMING_INFO timing{};
        timing.cbSize = sizeof(timing);
        if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)))
            interval = jark::FramePacer::fromRefreshRate(timing.rateRefresh.uiNumerator, timing.rateRefresh.uiDenominator);
    }
    const bool changed = m_framePacer.setInterval(interval, jark::FramePacer::Clock::now());
    if (changed)
        markPresentRequested();
    refreshDisplayHdrInfo(monitor, sdrWhiteNitsFromConfig);
    JARK_LOG("显示节拍：{} rate={:.4f}Hz interval={:.6f}ms{}",
        hasMonitor ? jarkUtils::wstringToUtf8(info.szDevice) : "unknown",
        interval.count() ? 1e9 / interval.count() : 0.0, interval.count() / 1e6,
        rateOverride && !rateOverride->empty() ? "（测试覆盖）" : "");
}

void D3D11App::refreshDisplayHdrInfo(HMONITOR monitor, float sdrWhiteNitsFromConfig) {
    DisplayHdrInfo next{};
    next.sdrWhiteLevel = sdrWhiteNitsFromConfig > 0.0f ? std::clamp(sdrWhiteNitsFromConfig, 80.0f, 480.0f) : 200.0f;

    const auto hdrOverride = readEnvironmentVariable("JARKVIEWER_TEST_HDR_DISPLAY");
    if (hdrOverride && !hdrOverride->empty()) {
        int enabled = 0;
        float maxNits = 400.0f;
        float sdrNits = next.sdrWhiteLevel;
        const int parsed = ::sscanf_s(hdrOverride->c_str(), "%d,%f,%f", &enabled, &maxNits, &sdrNits);
        if (parsed >= 1) {
            next.hdrEnabled = enabled != 0;
            next.maxLuminance = (std::max)(80.0f, maxNits);
            next.sdrWhiteLevel = std::clamp(sdrNits, 80.0f, 480.0f);
        }
    }
    else if (monitor && m_pD3DDevice) {
        IDXGIDevice* dxgiDevice = nullptr;
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(m_pD3DDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) && dxgiDevice) {
            if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && adapter) {
                for (UINT i = 0;; ++i) {
                    IDXGIOutput* output = nullptr;
                    if (adapter->EnumOutputs(i, &output) == DXGI_ERROR_NOT_FOUND || !output)
                        break;
                    DXGI_OUTPUT_DESC desc{};
                    if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                        IDXGIOutput6* output6 = nullptr;
                        if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output6))) && output6) {
                            DXGI_OUTPUT_DESC1 desc1{};
                            if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                                next.hdrEnabled = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                                next.maxLuminance = desc1.MaxLuminance > 80.0f ? desc1.MaxLuminance : 400.0f;
                            }
                            output6->Release();
                        }
                        output->Release();
                        break;
                    }
                    output->Release();
                }
                adapter->Release();
            }
            dxgiDevice->Release();
        }
    }

    const bool hdrChanged = next.hdrEnabled != m_displayHdr.hdrEnabled ||
        std::abs(next.maxLuminance - m_displayHdr.maxLuminance) > 1.0f ||
        std::abs(next.sdrWhiteLevel - m_displayHdr.sdrWhiteLevel) > 1.0f;
    m_displayHdr = next;
    if (hdrChanged) {
        JARK_LOG("显示器 HDR 状态：enabled={} max={:.0f} nits sdrWhite={:.0f} nits headroom={:.2f}x",
            m_displayHdr.hdrEnabled ? "true" : "false",
            m_displayHdr.maxLuminance, m_displayHdr.sdrWhiteLevel, m_displayHdr.headroom());
        if (!m_displayHdr.hdrEnabled && m_hdrSwapChainActive)
            ensureSwapChainHdrMode(false);
        else if (m_gpuCanvas)
            m_gpuCanvas->setHdrDisplay({ m_hdrSwapChainActive, m_displayHdr.headroom(), m_displayHdr.sdrWhiteScale() });
        markPresentRequested();
    }
}

// 后缓冲 = 最近一次上传的画布；所有调用者共享显示节拍，尺寸消息也不能绕过它。
void D3D11App::PresentFrame() {
    if (!m_pSwapChain || !m_pD3DDeviceContext)
        return;
    refreshDisplayTiming();
    const auto started = jark::FramePacer::Clock::now();
    if (!m_framePacer.due(started)) {
        markPresentRequested();
        return;
    }

    if (m_comparisonCanvasActive) {
        if (m_pBackBufferRTV) {
            const uint32_t color = GlobalVar::currentTheme.BG;
            const float clear[4]{ ((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f,
                (color & 255) / 255.0f, 1.0f };
            m_pD3DDeviceContext->ClearRenderTargetView(m_pBackBufferRTV, clear);
            for (size_t i = 0; i < m_comparisonCanvasCount; ++i) {
                if (m_compareCanvases[i]) {
                    const auto& item = m_comparisonViewports[i];
                    m_compareCanvases[i]->drawViewport(m_pBackBufferRTV,
                        { item.width, item.height }, { item.x, item.y });
                }
            }
        }
    }
    else if (m_gpuCanvasActive && m_gpuCanvas && m_pBackBufferRTV) {
        m_gpuCanvas->draw(m_pBackBufferRTV, { static_cast<int>(m_stagingWidth), static_cast<int>(m_stagingHeight) });
    }
    else if (m_pStagingTexture) {
        ID3D11Texture2D* pBackBuffer = nullptr;
        if (SUCCEEDED(m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&pBackBuffer))) {
            m_pD3DDeviceContext->CopyResource(pBackBuffer, m_pStagingTexture);
            pBackBuffer->Release();
        }
    }

    auto& ui = jark::ui::UiHost::instance();
    if (ui.ready()) {
        static const bool skipUi = readEnvironmentVariable("JARKVIEWER_NO_UI").has_value();
        if (!skipUi) {
            if (m_hdrSwapChainActive && m_pUiSdrRTV && m_pUiSdrSRV && m_gpuCanvas) {
                const float clearTransparent[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
                m_pD3DDeviceContext->ClearRenderTargetView(m_pUiSdrRTV, clearTransparent);
                m_pD3DDeviceContext->OMSetRenderTargets(1, &m_pUiSdrRTV, nullptr);
                ui.newFrame();
                DrawUi();
                ui.renderDrawData();
                if (m_pBackBufferRTV)
                    m_gpuCanvas->compositeSdrOverlay(m_pBackBufferRTV, m_pUiSdrSRV,
                        { static_cast<int>(m_stagingWidth), static_cast<int>(m_stagingHeight) },
                        m_displayHdr.sdrWhiteScale());
            }
            else {
                if (m_pBackBufferRTV)
                    m_pD3DDeviceContext->OMSetRenderTargets(1, &m_pBackBufferRTV, nullptr);
                ui.newFrame();
                DrawUi();
                ui.renderDrawData();
            }
        }
    }

    const HRESULT presentResult = m_pSwapChain->Present(0, 0);
    m_framePresented = true;
    m_framePacer.advance(started, jark::FramePacer::Clock::now());
    if (FAILED(presentResult)) {
        JARK_LOG("Present 失败 hr=0x{:08X} 设备原因=0x{:08X}", static_cast<uint32_t>(presentResult),
            static_cast<uint32_t>(m_pD3DDevice ? m_pD3DDevice->GetDeviceRemovedReason() : 0));
        if (presentResult == DXGI_ERROR_DEVICE_REMOVED || presentResult == DXGI_ERROR_DEVICE_RESET)
            recoverLostDevice();
    }
}

bool D3D11App::recoverLostDevice() {
    if (m_recoveringDevice || m_destroying || !m_hWnd || !IsWindow(m_hWnd))
        return false;
    m_recoveringDevice = true;
    JARK_LOG("检测到 D3D11 设备丢失（TDR），尝试重建设备资源");
    jark::ui::UiHost::instance().shutdown();
    DiscardDeviceResources();
    const HRESULT hr = CreateDeviceResources();
    if (SUCCEEDED(hr)) {
        jark::ui::UiHost::instance().init(m_hWnd, m_pD3DDevice, m_pD3DDeviceContext, m_pSwapChain);
        OnDeviceRecovered();
        m_presentRequested = true;
        jark::ui::UiHost::instance().requestUiFrames();
        JARK_LOG("D3D11 设备资源重建成功");
    }
    else {
        JARK_LOG("D3D11 设备资源重建失败 hr=0x{:08X}", static_cast<uint32_t>(hr));
    }
    m_recoveringDevice = false;
    return SUCCEEDED(hr);
}

void D3D11App::PresentUiOnly() {
    PresentFrame();
}

void D3D11App::DiscardDeviceResources() {
    for (auto& renderer : m_compareCanvases)
        renderer.reset();
    m_comparisonCanvasActive = false;
    m_comparisonCanvasCount = 0;
    m_gpuCanvas.reset();
    releaseUiSdrOverlayTarget();
    m_hdrSwapChainActive = false;
    SafeRelease(m_pStagingTexture);
    SafeRelease(m_pBackBufferRTV);
    SafeRelease(m_pSwapChain);
    SafeRelease(m_pD3DDevice);
    SafeRelease(m_pD3DDeviceContext);
}

void D3D11App::drawFrameIfDue() {
    if (!m_fRunning || m_destroying)
        return;
    refreshDisplayTiming();
    const auto started = jark::FramePacer::Clock::now();
    if (!m_framePacer.due(started))
        return;
    m_framePresented = false;
    DrawScene();
    if (!m_framePresented && frameWaitMilliseconds() == 0)
        m_framePacer.advance(started, jark::FramePacer::Clock::now());
}

void CALLBACK D3D11App::modalFrameReady(PTP_CALLBACK_INSTANCE, PVOID context, PTP_WAIT, TP_WAIT_RESULT) {
    auto* app = static_cast<D3D11App*>(context);
    // Windows 的移窗/改尺寸模态循环不会返回 Run；回调只唤醒那个循环中的 UI 线程。
    // stopModalFramePump 等待回调退出之后才销毁 HWND/对象，避免投递到已释放窗口。
    PostMessageW(app->m_hWnd, kModalFrameMessage, 0, 0);
}

void D3D11App::startModalFramePump() {
    if (m_inSizeMove || m_destroying)
        return;
    m_inSizeMove = true;
    m_modalFrameTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!m_modalFrameTimer)
        m_modalFrameTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    if (m_modalFrameTimer)
        m_modalFrameWait = CreateThreadpoolWait(modalFrameReady, this, nullptr);
    if (!m_modalFrameTimer || !m_modalFrameWait) {
        JARK_LOG("模态窗口刷新计时器创建失败 error={}", GetLastError());
        stopModalFramePump();
        m_inSizeMove = true; // 仍允许 WM_SIZE 直接推进绘制。
        return;
    }
    armModalFrameTimer();
}

void D3D11App::armModalFrameTimer() {
    if (!m_inSizeMove || !m_modalFrameTimer || !m_modalFrameWait || m_destroying)
        return;
    // 单次等待由 UI 线程按同一个显示期限重新预约，不用最短 10ms 的 WM_TIMER。
    // 待呈现内容立即补帧；暂停且尺寸不变时仍保留空闲轮询，避免持续空转。
    const auto delay = m_framePacer.wait(jark::FramePacer::Clock::now(),
        (m_presentRequested || jark::ui::UiHost::instance().hasPendingUiFrames()) ? 0 : frameWaitMilliseconds());
    LARGE_INTEGER due{};
    due.QuadPart = -(std::max)(int64_t{ 1 }, (delay.count() + 99) / 100);
    SetThreadpoolWait(m_modalFrameWait, m_modalFrameTimer, nullptr);
    if (!SetWaitableTimer(m_modalFrameTimer, &due, 0, nullptr, nullptr, FALSE))
        JARK_LOG("模态窗口刷新计时器预约失败 error={}", GetLastError());
}

void D3D11App::stopModalFramePump() {
    m_inSizeMove = false;
    if (m_modalFrameWait) {
        SetThreadpoolWait(m_modalFrameWait, nullptr, nullptr);
        if (m_modalFrameTimer)
            CancelWaitableTimer(m_modalFrameTimer);
        WaitForThreadpoolWaitCallbacks(m_modalFrameWait, TRUE);
        CloseThreadpoolWait(m_modalFrameWait);
        m_modalFrameWait = nullptr;
    }
    if (m_modalFrameTimer) {
        CloseHandle(m_modalFrameTimer);
        m_modalFrameTimer = nullptr;
    }
}

void D3D11App::Run() {
    // 高精度可等待计时器不改变整个进程/系统的睡眠粒度，60fps 不受 Sleep 的约15.6ms量化拖慢。
    HANDLE frameTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!frameTimer)
        frameTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    while (m_fRunning) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                m_fRunning = FALSE;
                break;
            }
            if (msg.hwnd != m_hWnd && jark::ui::UiHost::isRedrawMessage(msg.message))
                jark::ui::UiHost::instance().requestUiFrames();
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!m_fRunning)
            break;
        drawFrameIfDue();
        // 等待消息而不是 PeekMessage 空转；解码/动画仍按业务提供的有限超时推进。
        if (m_fRunning) {
            const DWORD waitMs = (m_presentRequested || jark::ui::UiHost::instance().hasPendingUiFrames())
                ? 0 : frameWaitMilliseconds();
            const auto delay = IsIconic(m_hWnd) ? jark::FramePacer::Interval(std::chrono::milliseconds(100))
                : m_framePacer.wait(jark::FramePacer::Clock::now(), waitMs);
            if (delay <= jark::FramePacer::Interval::zero())
                continue;
            LARGE_INTEGER due{};
            due.QuadPart = -(std::max)(int64_t{ 1 }, (delay.count() + 99) / 100);
            if (frameTimer && SetWaitableTimer(frameTimer, &due, 0, nullptr, nullptr, FALSE))
                MsgWaitForMultipleObjectsEx(1, &frameTimer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            else
                MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>((delay.count() + 999999) / 1000000), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    }
    if (frameTimer)
        CloseHandle(frameTimer);
}

void D3D11App::OnDestroy() {
    if (m_destroying)
        return; // DestroyWindow 会同步送回一条 WM_DESTROY：别再存一次设置（那时窗口正在拆）

    m_destroying = true;
    m_trackingMouseLeave = false;
    stopModalFramePump();
    saveSettings();
    jarkUtils::ResetFullScreenState();
    m_fRunning = FALSE;

    // ImGui 必须在**窗口还活着**的时候拆掉：后端 Shutdown 会把窗口过程换回去，
    // 此时句柄若已经被系统回收给了下一个窗口（同一个进程里换窗口时很常见），
    // 就会把新窗口的窗口过程改坏、它再也收不到任何消息。
    jark::ui::UiHost::instance().shutdown();

    // 窗口必须真的销毁：进程内看图/播放器交接后还会创建下一种窗口，不能留下仍指向
    // 已析构对象的 HWND。DestroyWindow 在 WM_DESTROY 期间会直接失败返回，不会无限重入。
    if (IsWindow(m_hWnd))
        DestroyWindow(m_hWnd);
}


LRESULT D3D11App::WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    // ImGui 先记录输入状态（键盘/鼠标/IME/DPI 都由它维护）；它声明"已处理"的消息直接返回，
    // 不要再落到下面的 DefWindowProc —— WM_IME_COMPOSITION 被处理两遍的话，
    // 输入法上屏的中文会重复一遍（输入"安装"落进编辑框变成"安装安装"）
    auto* inputApp = reinterpret_cast<D3D11App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    static const UINT taskbarButtonCreated = RegisterWindowMessageW(L"TaskbarButtonCreated");
    if (taskbarButtonCreated != 0 && message == taskbarButtonCreated && inputApp) {
        inputApp->OnTaskbarButtonCreated();
        return 0;
    }
    // 必须先于 ImGui 后端处理，避免它在每次 WM_SETCURSOR 时把隐藏的光标重新设为箭头。
    if (message == WM_SETCURSOR && inputApp && LOWORD(lParam) == HTCLIENT && inputApp->shouldHideCursor()) {
        SetCursor(nullptr);
        return TRUE;
    }
    const bool mouseRelease = message == WM_LBUTTONUP || message == WM_RBUTTONUP ||
        message == WM_MBUTTONUP || message == WM_XBUTTONUP;
    // backend 的 ReleaseCapture 会同步重入 WM_CAPTURECHANGED，这不是取消本次正常抬起。
    if (inputApp && mouseRelease)
        inputApp->m_processingMouseRelease = true;
    const bool handled = jark::ui::UiHost::processMessage(hwnd, message, wParam, lParam);
    if (inputApp && mouseRelease)
        inputApp->m_processingMouseRelease = false;
    if (handled)
        return S_OK;

    switch (message) {
    case WM_CREATE: {
        LPCREATESTRUCT pcs = (LPCREATESTRUCT)lParam;
        D3D11App* pApp = (D3D11App*)pcs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)pApp);
        return TRUE;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        const D3D11App* pApp = (const D3D11App*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        const float scale = pApp ? pApp->uiScale() : 1.0f;
        mmi->ptMinTrackSize.x = (LONG)std::lround(400 * scale);
        mmi->ptMinTrackSize.y = (LONG)std::lround(300 * scale);
        return S_OK;
    }
    case WM_CONTEXTMENU: {
        if (!inputApp)
            return S_OK;
        if (inputApp->hasVisibleWindows())
            return S_OK;
        if (!inputApp->showsContextMenu())
            return S_OK;

        if (lParam == -1) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            int x = (rc.right - rc.left) / 2;
            int y = (rc.bottom - rc.top) / 2;
            inputApp->openContextMenu(x, y);
        }
        else {
            POINT point{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &point);
            inputApp->openContextMenu(point.x, point.y);
        }
        return S_OK;
    }
    }

    D3D11App* pApp = reinterpret_cast<D3D11App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!pApp)
        return DefWindowProcW(hwnd, message, wParam, lParam);

    if (mouseRelease && pApp->OnMouseRelease(message, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), wParam))
        return S_OK;
    if (message == WM_KILLFOCUS || message == WM_CANCELMODE ||
        (message == WM_CAPTURECHANGED && !pApp->m_processingMouseRelease && reinterpret_cast<HWND>(lParam) != hwnd)) {
        pApp->OnPointerCancel();
    }

    // 独立模态工具窗显示期间阻止全部主窗口输入；窗口关闭后立即恢复，不依赖残留的 WantCapture*。
    const bool windowVisible = pApp->hasVisibleWindows();
    if (windowVisible && jark::ui::UiHost::isRedrawMessage(message))
        jark::ui::UiHost::instance().requestUiFrames();
    const bool uiWantsMouse = windowVisible;
    const bool uiWantsKeyboard = windowVisible;

    switch (message)
    {
    case WM_ENTERSIZEMOVE:
        pApp->startModalFramePump();
        return 0;

    case WM_EXITSIZEMOVE:
        pApp->stopModalFramePump();
        pApp->markPresentRequested();
        jark::ui::UiHost::instance().requestUiFrames();
        pApp->drawFrameIfDue();
        return 0;

    case kModalFrameMessage:
        if (pApp->m_inSizeMove) {
            pApp->drawFrameIfDue();
            pApp->armModalFrameTimer();
        }
        return 0;

    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_XBUTTONDOWN:
        if (uiWantsMouse)
            return S_OK;
        pApp->OnMouseDown(message, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), wParam);
        return S_OK;

    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
    case WM_XBUTTONUP:
        if (uiWantsMouse)
            return S_OK;
        pApp->OnMouseUp(message, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), wParam);
        return S_OK;

    case WM_MOUSEMOVE:
        if (!pApp->m_trackingMouseLeave) {
            TRACKMOUSEEVENT tme{ sizeof(TRACKMOUSEEVENT), TME_LEAVE, hwnd, 0 };
            if (TrackMouseEvent(&tme))
                pApp->m_trackingMouseLeave = true;
        }
        if (uiWantsMouse)
            return S_OK;
        pApp->OnMouseMove(message, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return S_OK;

    case WM_MOUSELEAVE:
        pApp->m_trackingMouseLeave = false;
        pApp->OnMouseLeave();
        break;

    case WM_MOUSEWHEEL:
        if (uiWantsMouse)
            return S_OK;
        pApp->OnMouseWheel(GET_KEYSTATE_WPARAM(wParam), GET_WHEEL_DELTA_WPARAM(wParam), GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return S_OK;

    case WM_KEYDOWN:
        if (uiWantsKeyboard)
            return S_OK;
        // 一次按住 ESC 只执行一次动作，避免退出全屏后被自动重复消息连带退出程序。
        if (wParam == VK_ESCAPE && (lParam & (static_cast<LPARAM>(1) << 30)))
            return S_OK;
        pApp->OnKeyDown(wParam);
        return S_OK;

    case WM_KEYUP:
        if (uiWantsKeyboard)
            return S_OK;
        pApp->OnKeyUp(wParam);
        return S_OK;

    case WM_DROPFILES:
        if (windowVisible) {
            DragFinish(reinterpret_cast<HDROP>(wParam));
            return S_OK;
        }
        pApp->OnDropFiles(wParam);
        break;

    case WM_COMMAND:
        if (windowVisible)
            return S_OK;
        pApp->OnContextMenuCommand(wParam);
        break;

    case WM_SIZE:
        pApp->refreshUiScale(); // 跨显示器拖动时 WM_SIZE 先到，保证 OnResize 里画的是新缩放
        pApp->OnResize(LOWORD(lParam), HIWORD(lParam));
        if (pApp->m_inSizeMove) {
            pApp->drawFrameIfDue();
            pApp->armModalFrameTimer();
        }
        break;

    case WM_PAINT:
        // 系统要求重绘（刚显示/被遮挡后恢复）：重新呈现一帧后交给 DefWindowProc 校验区域
        ValidateRect(hwnd, nullptr);
        pApp->markPresentRequested();
        if (pApp->m_inSizeMove) {
            pApp->drawFrameIfDue();
            pApp->armModalFrameTimer();
        }
        return 0;

    case WM_DPICHANGED:
    case WM_DPICHANGED_AFTERPARENT:
        pApp->m_displayTimingDirty = true;
        pApp->refreshUiScale();
        pApp->OnDpiChanged();
        pApp->markPresentRequested();
        jark::ui::UiHost::instance().requestUiFrames();
        break;

    case WM_DISPLAYCHANGE:
        ColorManager::invalidateMonitorIccCache();
        pApp->m_displayTimingDirty = true;
        pApp->markPresentRequested();
        jark::ui::UiHost::instance().requestUiFrames();
        break;

    case WM_SETTINGCHANGE: {
        const bool nextSystemDark = jarkUtils::getSystemDarkMode();
        const bool nextUiDark = GlobalVar::settingParameter.UI_Mode == 0 ? nextSystemDark : (GlobalVar::settingParameter.UI_Mode == 2);
        if (nextSystemDark != GlobalVar::isSystemDarkMode || nextUiDark != GlobalVar::isCurrentUIDarkMode) {
            GlobalVar::isSystemDarkMode = nextSystemDark;
            GlobalVar::isCurrentUIDarkMode = nextUiDark;
            GlobalVar::isNeedUpdateTheme = true;
            pApp->markPresentRequested();
            jark::ui::UiHost::instance().requestUiFrames();
        }
        break;
    }

    case WM_CLOSE:
        if (pApp->OnRequestClose())
            DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
    {
        pApp->OnRequestExitOtherWindows();
        pApp->OnDestroy();
        PostQuitMessage(0);
        return S_OK;
    }
    break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}


void D3D11App::openContextMenu(int x, int y) {
    m_contextMenuPosition = { x, y };
    ClientToScreen(m_hWnd, &m_contextMenuPosition);
    m_contextMenuPending = true;
    m_contextMenuOpen = true;
    markPresentRequested();
    jark::ui::UiHost::instance().requestUiFrames();
}

void D3D11App::drawContextMenu() {
    if (m_contextMenuPending) {
        ImGui::SetNextWindowPos({ static_cast<float>(m_contextMenuPosition.x), static_cast<float>(m_contextMenuPosition.y) },
            ImGuiCond_Always);
        ImGui::OpenPopup("###jarkContextMenu");
        m_contextMenuPending = false;
    }
    if (!m_contextMenuOpen)
        return;
    auto item = [this](UIStringWideId label, ContextMenu command, bool enabled = true) {
        std::string text = jarkUtils::wstringToUtf8(getUIStringW(label).str());
        const size_t accelerator = text.rfind("(&");
        if (accelerator != std::string::npos && accelerator + 4 == text.size() && accelerator > 0 && text[accelerator - 1] == ' ')
            text.erase(accelerator - 1);
        if (ImGui::MenuItem(text.c_str(), nullptr, false, enabled)) {
            m_contextMenuOpen = false;
            jark::ui::UiHost::instance().requestUiFrames();
            PostMessageW(m_hWnd, WM_COMMAND, MAKEWPARAM(static_cast<int>(command), 0), 0);
        }
    };
    if (!ImGui::BeginPopup("###jarkContextMenu")) {
        if (!ImGui::IsPopupOpen("###jarkContextMenu")) {
            m_contextMenuOpen = false;
            jark::ui::UiHost::instance().requestUiFrames();
        }
        return;
    }
    if (m_comparisonModeForMenu) {
        item(UIStringWideId::ReplaceCompareImage, ContextMenu::replaceCompareImage);
        item(UIStringWideId::AddCompareImages, ContextMenu::addCompareImages, m_comparisonCanvasCount < 4);
        item(UIStringWideId::RemoveCompareImage, ContextMenu::removeCompareImage, m_comparisonCanvasCount > 2);
        item(UIStringWideId::ExitCompareMode, ContextMenu::exitCompareMode);
        ImGui::EndPopup();
        return;
    }
    item(UIStringWideId::OpenNewImage, ContextMenu::openNewImage);
    ImGui::Separator();
    if (ImGui::BeginMenu(getUIString(UIStringId::Copy))) {
        item(UIStringWideId::CopyEXIFInfo, ContextMenu::copyImageInfo);
        item(UIStringWideId::CopyFilePath, ContextMenu::copyImagePath);
        item(UIStringWideId::CopyImageData, ContextMenu::copyImageData);
        ImGui::EndMenu();
    }
    item(UIStringWideId::ExportVideo, ContextMenu::exportVideo, hasExportableVideo());
    if (ImGui::BeginMenu(jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::SetAsBackground).str()).c_str(), canSetBackground())) {
        item(UIStringWideId::DesktopWallpaper, ContextMenu::setDesktopBackground, canSetBackground());
        item(UIStringWideId::LockScreenBackground, ContextMenu::setLockScreenBackground, canSetBackground());
        ImGui::EndMenu();
    }
    ImGui::Separator();
    item(UIStringWideId::ShowEXIFInfo, ContextMenu::toggleExifDisplay);
    item(UIStringWideId::OpenFileLocation, ContextMenu::openContainerFloder);
    item(UIStringWideId::Rename, ContextMenu::renameImage);
    item(UIStringWideId::CopyToTargetFolder, ContextMenu::copyToTarget);
    item(UIStringWideId::MoveToTargetFolder, ContextMenu::moveToTarget);
    item(UIStringWideId::OpenWithExternalEditor, ContextMenu::openWithEditor);
    item(UIStringWideId::MoveToRecycleBin, ContextMenu::deleteImage);
    item(UIStringWideId::FileProperties, ContextMenu::openFileProperties);
    item(UIStringWideId::Print1, ContextMenu::printImage);
    item(UIStringWideId::EditAndAnnotate, ContextMenu::editImage);
    item(UIStringWideId::Slideshow, ContextMenu::slideshow);
    item(UIStringWideId::BatchProcess, ContextMenu::batchProcess);
    item(UIStringWideId::CompareImages, ContextMenu::compareImages);
    ImGui::Separator();
    item(UIStringWideId::Fullscreen, ContextMenu::toggleFullScreen);
    item(UIStringWideId::Settings1, ContextMenu::openSetting);
    item(UIStringWideId::Help, ContextMenu::openHelp);
    item(UIStringWideId::About, ContextMenu::aboutSoftware);
    ImGui::Separator();
    item(UIStringWideId::Exit, ContextMenu::exitSoftware);
    ImGui::EndPopup();
}
