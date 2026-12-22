#include "UiHost.h"

#include "jarkUtils.h"
#include "Localization.h"
#include "imgui_internal.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <filesystem>
#include <format>

#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

// 后端头文件里这行声明被 #if 0 包着（避免它去包含 windows.h），需要自己前置声明
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace jark::ui {
namespace {

    uint32_t accentColor() {
        // 与主题里的选中色保持一致
        return GlobalVar::currentTheme.CHECK;
    }

    void colorFromHex(ImVec4& target, uint32_t argb, float alphaOverride = -1.0f) {
        target.x = ((argb >> 16) & 0xFF) / 255.0f;
        target.y = ((argb >> 8) & 0xFF) / 255.0f;
        target.z = (argb & 0xFF) / 255.0f;
        target.w = alphaOverride >= 0.0f ? alphaOverride : ((argb >> 24) & 0xFF) / 255.0f;
    }

    ImVec4 hex(uint32_t argb, float alphaOverride = -1.0f) {
        ImVec4 value;
        colorFromHex(value, argb, alphaOverride);
        return value;
    }

    ImVec4 mix(const ImVec4& a, const ImVec4& b, float t) {
        return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t };
    }

    // 与 imgui_impl_win32 保持一致：仅在 PMv2 窗口按显示器 DPI 计算非客户区，PMv1 沿用系统 DPI。
    void adjustWindowRectForHwnd(HWND hwnd, RECT& rect, DWORD style, DWORD exStyle) {
        if (hwnd) {
            const DPI_AWARENESS_CONTEXT context = ::GetWindowDpiAwarenessContext(hwnd);
            if (context && ::AreDpiAwarenessContextsEqual(context, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
                const UINT dpi = ::GetDpiForWindow(hwnd);
                if (dpi != 0 && ::AdjustWindowRectExForDpi(&rect, style, FALSE, exStyle, dpi))
                    return;
            }
        }
        ::AdjustWindowRectEx(&rect, style, FALSE, exStyle);
    }

} // namespace

UiHost& UiHost::instance() {
    static UiHost host;
    return host;
}

std::string UiHost::systemFontPath(const wchar_t* fileName) {
    wchar_t buffer[MAX_PATH] = {};
    const UINT length = ::GetWindowsDirectoryW(buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
        return {};

    std::filesystem::path path(buffer);
    path /= L"Fonts";
    path /= fileName;
    // 在宽路径上以非抛出 error_code 检查存在性，避免把 UTF-8 std::string 按 ANSI 传给 filesystem::exists。
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec)
        return {};
    return jarkUtils::wstringToUtf8(path.wstring());
}

bool UiHost::init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* swapChain) {
    if (!hwnd || !device || !context || !swapChain)
        return false;

    // 每次建窗口都会走到这里（`D3D11App::Initialize`），同一个进程里换窗口时（看图窗口 ↔
    // 视频播放器窗口）旧窗口与旧设备都已经没了：**必须整个重建** ImGui 上下文与两套后端，
    // 否则界面依旧被画到已释放的交换链上——表现是"浮层/条带看不见，但鼠标还能操作"
    // （输入走的是自己的消息处理，不经过 ImGui）。
    // 不能靠比较 hwnd/设备指针判断"是不是同一个窗口"：它们都可能被系统回收复用。
    shutdown(); // 幂等，没初始化过就是空操作


    hwnd_ = hwnd;
    device_ = device;
    context_ = context;
    swapChain_ = swapChain;

    // 窗口的输入法上下文先摘下来存着：默认不挂 IME（中文输入法会吃掉 p/c 这类单键快捷键），
    // 等 ImGui 里有文本框获得焦点再挂回去（ImGui 会把组字/候选窗口摆到文本光标处）。
    // 注意别用 ImmDisableIME()——它是线程级且没有反向接口，之后再也接不回输入法。
    imeContext_ = ::ImmAssociateContext(hwnd_, nullptr);
    imeAttached_ = false;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    io.IniFilename = nullptr;   // 界面布局不落盘（窗口位置由各窗口自己管）
    io.ConfigViewportsNoAutoMerge = false;
    io.ConfigViewportsNoTaskBarIcon = false;
    // 只允许从右下角那个抓手改窗口尺寸：关掉后四边边框不再能拖，也不再有左下角抓手
    // （ImGui 原本是「边框 + 两个下角」都能拖，边框在缩放后的窗口上很容易误触）
    io.ConfigWindowsResizeFromEdges = false;

    const bool win32Initialized = ImGui_ImplWin32_Init(hwnd);
    const bool dx11Initialized = win32Initialized && ImGui_ImplDX11_Init(device, context);
    if (!win32Initialized || !dx11Initialized) {
        if (win32Initialized)
            ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        if (imeContext_ && ::IsWindow(hwnd_))
            ::ImmAssociateContext(hwnd_, imeContext_);
        hwnd_ = nullptr;
        device_ = nullptr;
        context_ = nullptr;
        swapChain_ = nullptr;
        imeContext_ = nullptr;
        imeAttached_ = false;
        return false;
    }

    // 双缓冲翻转模型保留已提交的画面。客户区尺寸变化时，旧帧按原像素大小显示到新帧就绪。
    DXGI_SWAP_CHAIN_DESC1 viewportSwapChain{};
    viewportSwapChain.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    viewportSwapChain.SampleDesc.Count = 1;
    viewportSwapChain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    viewportSwapChain.BufferCount = 2;
    viewportSwapChain.Scaling = DXGI_SCALING_NONE;
    viewportSwapChain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    viewportSwapChain.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    ImGui_ImplDX11_SetViewportSwapChainDesc(viewportSwapChain);

    auto& platform = ImGui::GetPlatformIO();
    platformCreateWindow_ = platform.Platform_CreateWindow;
    platform.Platform_CreateWindow = createModalPlatformWindow;

    initialized_ = true;
    ++contextGeneration_;
    updateLocalization();

    const UINT dpi = ::GetDpiForWindow(hwnd);
    refreshScale(dpi >= 48 ? static_cast<float>(dpi) / 96.0f : 1.0f, true);

    JARK_LOG("ImGui {} 初始化完成，缩放 {:.2f}", ImGui::GetVersion(), scale_);
    return true;
}

void UiHost::shutdown() {
    DialogService::instance().reset();
    if (!initialized_)
        return;

    releaseTextures();
    ++contextGeneration_;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    for (auto& [id, window] : modalWindows_) {
        if (window.disabledByNestedModal && window.hwnd && ::IsWindow(window.hwnd))
            ::EnableWindow(window.hwnd, TRUE);
    }
    modalWindows_.clear();
    platformCreateWindow_ = nullptr;
    if (ownerDisabled_ && ::IsWindow(hwnd_))
        ::EnableWindow(hwnd_, TRUE);
    ownerDisabled_ = false;

    // 若窗口仍存在且 IME 尚处于摘除状态，关闭宿主前归还给原窗口，避免跨窗口交接状态失步。
    if (!imeAttached_ && imeContext_ && hwnd_ && ::IsWindow(hwnd_))
        ::ImmAssociateContext(hwnd_, imeContext_);

    // 指针一并清掉：换窗口重建时它们是旧窗口/旧设备上的，留着只会让人误以为还绑着谁
    hwnd_ = nullptr;
    device_ = nullptr;
    context_ = nullptr;
    swapChain_ = nullptr;
    imeContext_ = nullptr;
    imeAttached_ = false;
    initialized_ = false;
    inFrame_ = false;
    language_ = -1;
    pendingUiFrames_ = 0;
    nextCaretRefresh_ = {};
}

void UiHost::updateLocalization() {
    const int language = static_cast<int>(jark::currentLanguage());
    if (language_ == language)
        return;
    language_ = language;
    // ImGui 保存文案指针；资源目录为静态字符串，切换语言和重建上下文后重新注册。
    const ImGuiLocEntry entries[] = {
        { ImGuiLocKey_TableSizeOne, getUIString(UIStringId::ImGuiTableSizeOne) },
        { ImGuiLocKey_TableSizeAllFit, getUIString(UIStringId::ImGuiTableSizeAllFit) },
        { ImGuiLocKey_TableSizeAllDefault, getUIString(UIStringId::ImGuiTableSizeAllDefault) },
        { ImGuiLocKey_TableReset, getUIString(UIStringId::ImGuiTableReset) },
        { ImGuiLocKey_TableResetOrder, getUIString(UIStringId::ImGuiTableResetOrder) },
        { ImGuiLocKey_TableResetVisibility, getUIString(UIStringId::ImGuiTableResetVisibility) },
        { ImGuiLocKey_WindowingMainMenuBar, getUIString(UIStringId::ImGuiMainMenuBar) },
        { ImGuiLocKey_WindowingPopup, getUIString(UIStringId::ImGuiPopup) },
        { ImGuiLocKey_WindowingUntitled, getUIString(UIStringId::ImGuiUntitled) },
        { ImGuiLocKey_OpenLink_s, getUIString(UIStringId::ImGuiOpenLink) },
        { ImGuiLocKey_CopyLink, getUIString(UIStringId::ImGuiCopyLink) },
        { ImGuiLocKey_DockingHideTabBar, getUIString(UIStringId::ImGuiHideTabBar) },
        { ImGuiLocKey_DockingHoldShiftToDock, getUIString(UIStringId::ImGuiHoldShiftToDock) },
        { ImGuiLocKey_DockingDragToUndockOrMoveNode, getUIString(UIStringId::ImGuiDragToUndock) },
    };
    ImGui::LocalizeRegisterEntries(entries, static_cast<int>(std::size(entries)));
}

void UiHost::refreshScale(float scale, bool forceReload) {
    const float clamped = scale > 0.05f ? scale : 1.0f;
    const bool scaleChanged = std::abs(clamped - scale_) > 0.001f;
    if (!scaleChanged && !forceReload)
        return;

    scale_ = clamped;
    dark_ = GlobalVar::isCurrentUIDarkMode;

    reloadFonts();
    applyTheme();
}

void UiHost::reloadFonts() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

    // 基准字号 16（96DPI 下的逻辑字号），高 DPI 下按比例放大
    const float size = 16.0f * scale_;

    ImFontConfig baseConfig;
    baseConfig.OversampleH = 2;
    baseConfig.OversampleV = 1;

    ImFont* font = nullptr;

    // 拉丁字形用 Segoe UI，缺字形时回退到下面合并进来的字体
    const std::string latin = systemFontPath(L"segoeui.ttf");
    if (!latin.empty())
        font = io.Fonts->AddFontFromFileTTF(latin.c_str(), size, &baseConfig);

    if (!font) {
        // 没有 Segoe UI 时的兜底：其它常见系统字体
        for (const wchar_t* fallback : { L"segoeui.ttf", L"Deng.ttf", L"simhei.ttf" }) {
            const std::string path = systemFontPath(fallback);
            if (!path.empty()) {
                font = io.Fonts->AddFontFromFileTTF(path.c_str(), size, &baseConfig);
                if (font)
                    break;
            }
        }
    }

    if (!font) {
        io.Fonts->AddFontDefault();
        io.FontDefault = io.Fonts->Fonts[0];
        return;
    }

    // 中文（微软雅黑，含简繁与日文汉字）
    ImFontConfig cjkConfig;
    cjkConfig.MergeMode = true;
    cjkConfig.OversampleH = 2;
    cjkConfig.OversampleV = 1;
    cjkConfig.PixelSnapH = true;
    const std::string cjk = systemFontPath(L"msyh.ttc");
    if (!cjk.empty())
        io.Fonts->AddFontFromFileTTF(cjk.c_str(), size, &cjkConfig);

    // 韩文回退
    const std::string korean = systemFontPath(L"malgun.ttf");
    if (!korean.empty())
        io.Fonts->AddFontFromFileTTF(korean.c_str(), size, &cjkConfig);

    // 播放列表/信息面板可以出现任意语言的文件名；上述字体没有泰文字形。
    // 合并系统泰文字体，不随界面语言切换。保持分数字宽，避免组合元音被额外取整。
    ImFontConfig thaiConfig = baseConfig;
    thaiConfig.MergeMode = true;
    for (const wchar_t* thaiFont : { L"LeelawUI.ttf", L"leelawad.ttf", L"tahoma.ttf" }) {
        const std::string path = systemFontPath(thaiFont);
        if (!path.empty() &&
            io.Fonts->AddFontFromFileTTF(path.c_str(), size, &thaiConfig))
            break;
    }

    // 印地语使用天城文字体；不依赖用户安装可选的东亚字体包。
    ImFontConfig devanagariConfig = baseConfig;
    devanagariConfig.MergeMode = true;
    for (const wchar_t* devanagariFont : { L"Nirmala.ttc", L"Nirmala.ttf", L"mangal.ttf" }) {
        const std::string path = systemFontPath(devanagariFont);
        if (!path.empty() &&
            io.Fonts->AddFontFromFileTTF(path.c_str(), size, &devanagariConfig))
            break;
    }

    // 图标（占位用的符号字体）
    ImFontConfig iconConfig;
    iconConfig.MergeMode = true;
    iconConfig.OversampleH = 1;
    iconConfig.OversampleV = 1;
    iconConfig.PixelSnapH = true;
    for (const wchar_t* iconFont : { L"SegoeIcons.ttf", L"segmdl2.ttf" }) {
        const std::string path = systemFontPath(iconFont);
        if (!path.empty()) {
            io.Fonts->AddFontFromFileTTF(path.c_str(), size, &iconConfig);
            break;
        }
    }

    io.FontDefault = font;
}

void UiHost::applyTheme() {
    ImGuiStyle& style = ImGui::GetStyle();

    const bool dark = dark_;
    if (dark)
        ImGui::StyleColorsDark();
    else
        ImGui::StyleColorsLight();

    // 几何尺寸（逻辑像素，最后统一乘缩放）
    style.WindowRounding = 8.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.GrabRounding = 6.0f;
    style.TabRounding = 6.0f;
    style.ScrollbarRounding = 8.0f;

    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    // 浅色控件是白底，必须有轮廓，否则未选中的复选框/单选框会融进近白的窗口背景。
    style.FrameBorderSize = dark ? 0.0f : 1.0f;
    style.PopupBorderSize = 1.0f;

    style.WindowPadding = { 14.0f, 12.0f };
    style.FramePadding = { 10.0f, 6.0f };
    style.CellPadding = { 8.0f, 5.0f };
    style.ItemSpacing = { 10.0f, 8.0f };
    style.ItemInnerSpacing = { 8.0f, 6.0f };
    style.IndentSpacing = 20.0f;
    style.ScrollbarSize = 14.0f;
    style.GrabMinSize = 12.0f;

    style.WindowTitleAlign = { 0.0f, 0.5f };
    style.WindowMenuButtonPosition = ImGuiDir_None;
    style.SeparatorTextBorderSize = 1.0f;
    style.SeparatorTextPadding = { 0.0f, 6.0f };

    ImVec4* colors = style.Colors;
    const uint32_t accent = accentColor();

    if (dark) {
        const ImVec4 bg = hex(0xFF1E1F24);
        const ImVec4 bgDeep = hex(0xFF17181C);
        const ImVec4 bgLight = hex(0xFF2A2C33);

        colors[ImGuiCol_WindowBg] = bg;
        colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_PopupBg] = mix(bg, bgDeep, 0.4f);
        colors[ImGuiCol_MenuBarBg] = bgDeep;

        colors[ImGuiCol_Border] = hex(0xFF3A3D45);
        colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);

        colors[ImGuiCol_FrameBg] = bgLight;
        colors[ImGuiCol_FrameBgHovered] = mix(bgLight, hex(accent), 0.25f);
        colors[ImGuiCol_FrameBgActive] = mix(bgLight, hex(accent), 0.45f);

        colors[ImGuiCol_TitleBg] = bgDeep;
        colors[ImGuiCol_TitleBgActive] = bgDeep;
        colors[ImGuiCol_TitleBgCollapsed] = bgDeep;

        colors[ImGuiCol_Button] = bgLight;
        colors[ImGuiCol_ButtonHovered] = mix(bgLight, hex(accent), 0.40f);
        colors[ImGuiCol_ButtonActive] = mix(bgLight, hex(accent), 0.65f);

        colors[ImGuiCol_Header] = mix(bgLight, hex(accent), 0.35f);
        colors[ImGuiCol_HeaderHovered] = mix(bgLight, hex(accent), 0.50f);
        colors[ImGuiCol_HeaderActive] = mix(bgLight, hex(accent), 0.70f);

        colors[ImGuiCol_Tab] = bgDeep;
        colors[ImGuiCol_TabHovered] = mix(bgDeep, hex(accent), 0.45f);
        colors[ImGuiCol_TabSelected] = mix(bgDeep, hex(accent), 0.30f);
        colors[ImGuiCol_TabDimmed] = bgDeep;
        colors[ImGuiCol_TabDimmedSelected] = mix(bgDeep, hex(accent), 0.15f);

        colors[ImGuiCol_Text] = hex(0xFFE6E7EA);
        colors[ImGuiCol_TextDisabled] = hex(0xFF8A8D96);
        colors[ImGuiCol_TextLink] = hex(0xFF4B95E8);
        colors[ImGuiCol_Separator] = hex(0xFF3A3D45);

        colors[ImGuiCol_SliderGrab] = hex(accent);
        colors[ImGuiCol_SliderGrabActive] = mix(hex(accent), ImVec4(1, 1, 1, 1), 0.2f);
        colors[ImGuiCol_CheckMark] = hex(accent);

        colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_ScrollbarGrab] = hex(0xFF44474F);
        colors[ImGuiCol_ScrollbarGrabHovered] = hex(0xFF55595F);
        colors[ImGuiCol_ScrollbarGrabActive] = hex(0xFF6A6E76);

        colors[ImGuiCol_TableHeaderBg] = bgDeep;
        colors[ImGuiCol_TableBorderStrong] = hex(0xFF3A3D45);
        colors[ImGuiCol_TableBorderLight] = hex(0xFF2C2F35);
        colors[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.02f);

        colors[ImGuiCol_NavCursor] = hex(accent);
        colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
    }
    else {
        const ImVec4 bg = hex(0xFFF6F7F9);
        const ImVec4 bgDeep = hex(0xFFEDEFF3);
        const ImVec4 bgLight = hex(0xFFFFFFFF);

        colors[ImGuiCol_WindowBg] = bg;
        colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_PopupBg] = bgLight;
        colors[ImGuiCol_MenuBarBg] = bgDeep;

        colors[ImGuiCol_Border] = hex(0xFF7F8998);
        colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);

        colors[ImGuiCol_FrameBg] = bgLight;
        colors[ImGuiCol_FrameBgHovered] = mix(bgLight, hex(accent), 0.15f);
        colors[ImGuiCol_FrameBgActive] = mix(bgLight, hex(accent), 0.25f);

        colors[ImGuiCol_TitleBg] = bgDeep;
        colors[ImGuiCol_TitleBgActive] = bgDeep;
        colors[ImGuiCol_TitleBgCollapsed] = bgDeep;

        colors[ImGuiCol_Button] = bgDeep;
        colors[ImGuiCol_ButtonHovered] = mix(bgDeep, hex(accent), 0.30f);
        colors[ImGuiCol_ButtonActive] = mix(bgDeep, hex(accent), 0.55f);

        colors[ImGuiCol_Header] = mix(bgDeep, hex(accent), 0.30f);
        colors[ImGuiCol_HeaderHovered] = mix(bgDeep, hex(accent), 0.45f);
        colors[ImGuiCol_HeaderActive] = mix(bgDeep, hex(accent), 0.65f);

        const ImVec4 tabIdle = hex(0xFFE3E7EE);
        colors[ImGuiCol_Tab] = tabIdle;
        colors[ImGuiCol_TabHovered] = mix(tabIdle, hex(accent), 0.62f);
        colors[ImGuiCol_TabSelected] = mix(tabIdle, hex(accent), 0.45f);
        colors[ImGuiCol_TabSelectedOverline] = hex(accent);
        colors[ImGuiCol_TabDimmed] = tabIdle;
        colors[ImGuiCol_TabDimmedSelected] = mix(tabIdle, hex(accent), 0.35f);
        colors[ImGuiCol_TabDimmedSelectedOverline] = mix(tabIdle, hex(accent), 0.60f);

        colors[ImGuiCol_Text] = hex(0xFF1F2126);
        colors[ImGuiCol_TextDisabled] = hex(0xFF868A93);
        colors[ImGuiCol_TextLink] = hex(0xFF0969DA);
        colors[ImGuiCol_Separator] = hex(0xFFD3D7DE);

        colors[ImGuiCol_SliderGrab] = hex(accent);
        colors[ImGuiCol_SliderGrabActive] = mix(hex(accent), ImVec4(0, 0, 0, 1), 0.15f);
        colors[ImGuiCol_CheckMark] = hex(accent);

        colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_ScrollbarGrab] = hex(0xFFC4C8D0);
        colors[ImGuiCol_ScrollbarGrabHovered] = hex(0xFFB0B5BF);
        colors[ImGuiCol_ScrollbarGrabActive] = hex(0xFF9AA0AB);

        colors[ImGuiCol_TableHeaderBg] = bgDeep;
        colors[ImGuiCol_TableBorderStrong] = hex(0xFFD3D7DE);
        colors[ImGuiCol_TableBorderLight] = hex(0xFFE4E7EC);
        colors[ImGuiCol_TableRowBgAlt] = ImVec4(0, 0, 0, 0.02f);

        colors[ImGuiCol_NavCursor] = hex(accent);
        colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.2f, 0.2f, 0.2f, 0.35f);
    }

    applyStyleSizes();
}

void UiHost::applyStyleSizes() {
    ImGui::GetStyle().ScaleAllSizes(scale_);
}

ImVec2 jark::ui::fitWindowSizeToMonitorWorkArea(const ImVec2& desired) {
    const HWND owner = UiHost::instance().dialogOwner();
    MONITORINFO monitor{ sizeof(monitor) };
    if (!::GetMonitorInfoW(::MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor))
        return desired;
    RECT frame{};
    adjustWindowRectForHwnd(owner, frame, WS_OVERLAPPEDWINDOW, WS_EX_APPWINDOW);
    const float margin = 8.0f * UiHost::instance().scale();
    const float limitX = (std::max)(64.0f, monitor.rcWork.right - monitor.rcWork.left - (frame.right - frame.left) - margin);
    const float limitY = (std::max)(64.0f, monitor.rcWork.bottom - monitor.rcWork.top - (frame.bottom - frame.top) - margin);
    return { (std::min)(desired.x, limitX), (std::min)(desired.y, limitY) };
}

void UiHost::requestUiFrames(int frames) {
    static const bool skipUi = ::getenv("JARKVIEWER_NO_UI") != nullptr;
    if (skipUi || !initialized_ || frames <= 0)
        return;
    if (frames > pendingUiFrames_)
        pendingUiFrames_ = frames;
}

bool UiHost::wantsContinuousUiFrames() const {
    if (!initialized_ || ImGui::GetCurrentContext() == nullptr)
        return false;
    // 鼠标按住控件拖动（滑块、滚动条、画布标注等）期间保持连续出帧。
    return ImGui::IsAnyMouseDown();
}

bool UiHost::pollPeriodicUiRefresh() {
    if (!initialized_ || ImGui::GetCurrentContext() == nullptr)
        return false;
    // 文本框聚焦时按低频刷新光标闪烁，无需在静止页面上以显示刷新率持续空刷。
    if (ImGui::GetIO().WantTextInput) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextCaretRefresh_) {
            nextCaretRefresh_ = now + std::chrono::milliseconds(250);
            requestUiFrames(1);
            return true;
        }
    }
    return false;
}

bool UiHost::isRedrawMessage(UINT msg) {
    switch (msg) {
    case WM_MOUSEMOVE:
    case WM_NCMOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_NCMOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_CAPTURECHANGED:
    case WM_CONTEXTMENU:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_UNICHAR:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_CHAR:
    case WM_IME_NOTIFY:
    case WM_INPUTLANGCHANGE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ACTIVATE:
    case WM_ACTIVATEAPP:
    case WM_NCACTIVATE:
    case WM_SHOWWINDOW:
    case WM_MOVE:
    case WM_SIZE:
    case WM_SIZING:
    case WM_MOVING:
    case WM_ENTERSIZEMOVE:
    case WM_EXITSIZEMOVE:
    case WM_PAINT:
    case WM_CLOSE:
    case WM_SYSCOMMAND:
    case WM_DPICHANGED:
    case WM_DPICHANGED_AFTERPARENT:
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
        return true;
    default:
        return false;
    }
}

bool UiHost::beginModalWindow(const char* title, bool* open, ImVec2 minimumSize,
    ImGuiWindowFlags flags, bool platformResizable, bool topModal) {
    ImGuiWindowClass windowClass;
    windowClass.ParentViewportId = ImGui::GetMainViewport()->ID;
    windowClass.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
    windowClass.ViewportFlagsOverrideClear = ImGuiViewportFlags_NoDecoration;
    ImGui::SetNextWindowClass(&windowClass);
    ImGui::SetNextWindowSizeConstraints(fitWindowSizeToMonitorWorkArea(minimumSize), { FLT_MAX, FLT_MAX });
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    const bool draw = ImGui::Begin(title, open, flags | ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking);
    if (ImGui::IsWindowAppearing()) {
        requestUiFrames();
        MONITORINFO monitor{ sizeof(monitor) };
        if (::GetMonitorInfoW(::MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor)) {
            const ImVec2 size = ImGui::GetWindowSize();
            const ImVec2 position = ImGui::GetWindowPos();
            RECT frame{};
            adjustWindowRectForHwnd(hwnd_, frame, WS_OVERLAPPEDWINDOW, WS_EX_APPWINDOW);
            const ImVec2 clamped{
                std::clamp(position.x, static_cast<float>(monitor.rcWork.left - frame.left),
                    (std::max)(static_cast<float>(monitor.rcWork.left - frame.left), monitor.rcWork.right - size.x - frame.right)),
                std::clamp(position.y, static_cast<float>(monitor.rcWork.top - frame.top),
                    (std::max)(static_cast<float>(monitor.rcWork.top - frame.top), monitor.rcWork.bottom - size.y - frame.bottom)) };
            ImGui::SetWindowPos(clamped);
            ImGui::GetWindowViewport()->Pos = clamped;
        }
    }
    auto& window = modalWindows_[ImGui::GetWindowViewport()->ID];
    window.minimumSize = minimumSize;
    window.autoResize = (flags & ImGuiWindowFlags_AlwaysAutoResize) != 0;
    window.platformResizable = platformResizable;
    window.topModal = topModal;
    window.frame = *open ? ImGui::GetFrameCount() : -1;
    if (window.hwnd && (!window.platformResizable || window.autoResize)) {
        LONG_PTR style = ::GetWindowLongPtrW(window.hwnd, GWL_STYLE);
        const LONG_PTR fixedStyle = style & ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
        if (fixedStyle != style) {
            ::SetWindowLongPtrW(window.hwnd, GWL_STYLE, fixedStyle);
            ::SetWindowPos(window.hwnd, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }
    if (*open && !ownerDisabled_ && ::IsWindowEnabled(hwnd_)) {
        if (::GetCapture() == hwnd_) {
            // 禁用主窗口会取消 Win32 捕获，松开时主窗口可能收不到消息。
            // 先结束 ImGui 中的旧按键手势，子窗口的首次点击才能形成新的按下事件。
            ImGuiIO& io = ImGui::GetIO();
            for (int button = 0; button < ImGuiMouseButton_COUNT; ++button)
                io.AddMouseButtonEvent(button, false);
        }
        // EnableWindow 同步取消主画布手势；不能仅靠 WantCapture*，移开鼠标也必须保持模态。
        ownerDisabled_ = true;
        ::EnableWindow(hwnd_, FALSE);
    }
    return draw;
}

void UiHost::endModalWindow(bool visible) {
    if (!visible) {
        modalWindows_[ImGui::GetWindowViewport()->ID].frame = -1;
        // 关闭后安排稳定帧，确保 ImGui 在后续帧中完整销毁隐藏的平台窗口与视口。
        requestUiFrames();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

HWND UiHost::dialogOwner() const {
    const HWND foreground = ::GetForegroundWindow();
    for (const auto& [id, window] : modalWindows_) {
        if (window.hwnd == foreground)
            return foreground;
    }
    for (const auto& [id, window] : modalWindows_) {
        if (window.hwnd && window.frame >= 0 && ::IsWindowVisible(window.hwnd))
            return window.hwnd;
    }
    return hwnd_;
}

void UiHost::createModalPlatformWindow(ImGuiViewport* viewport) {
    auto& host = instance();
    host.platformCreateWindow_(viewport);
    const auto found = host.modalWindows_.find(viewport->ID);
    if (found == host.modalWindows_.end())
        return; // 下拉菜单、提示框等短命视口保留后端的默认行为。
    auto& window = found->second;
    window.hwnd = static_cast<HWND>(viewport->PlatformHandle);
    window.previousProc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(window.hwnd, GWLP_WNDPROC,
        reinterpret_cast<LONG_PTR>(modalWindowProc)));
    if (window.autoResize || !window.platformResizable) {
        const LONG style = ::GetWindowLongW(window.hwnd, GWL_STYLE);
        ::SetWindowLongW(window.hwnd, GWL_STYLE, style & ~(WS_THICKFRAME | WS_MAXIMIZEBOX));
        ::SetWindowPos(window.hwnd, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    for (const WPARAM size : { ICON_SMALL, ICON_BIG }) {
        LRESULT icon = ::SendMessageW(host.hwnd_, WM_GETICON, size, 0);
        if (!icon)
            icon = ::GetClassLongPtrW(host.hwnd_, size == ICON_SMALL ? GCLP_HICONSM : GCLP_HICON);
        ::SendMessageW(window.hwnd, WM_SETICON, size, icon);
    }
    const BOOL dark = host.dark_;
    ::DwmSetWindowAttribute(window.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    window.appliedDark = host.dark_;
    window.erasedDark.reset();
    window.sizing = false;
}

LRESULT CALLBACK UiHost::modalWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto& host = instance();
    auto found = std::find_if(host.modalWindows_.begin(), host.modalWindows_.end(),
        [hwnd](const auto& item) { return item.second.hwnd == hwnd; });
    if (found == host.modalWindows_.end() || !found->second.previousProc)
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    if (msg == WM_SIZING)
        found->second.sizing = true;
    else if (msg == WM_EXITSIZEMOVE)
        found->second.sizing = false;
    if (isRedrawMessage(msg))
        host.requestUiFrames();
    if (msg == WM_ERASEBKGND) {
        // 首次显示/主题切换后仅预填一次重定向背景，以及在边框缩放期间更新背景色，
        // 避免缩小时交换链下方短暂露出未初始化的黑白色块；静止与普通交互期间不再做 GDI 擦除，
        // 防止在部分 Win10 驱动下与 DXGI 翻转模型争抢合成表面而闪烁。
        const bool needsThemePrime = !found->second.erasedDark.has_value() || *found->second.erasedDark != host.dark_;
        if (!found->second.sizing && !needsThemePrime)
            return 1;
        if (!ImGui::GetCurrentContext())
            return 0;
        const ImVec4& background = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
        const COLORREF color = RGB(std::lround(background.x * 255.0f),
            std::lround(background.y * 255.0f), std::lround(background.z * 255.0f));
        RECT client{};
        ::GetClientRect(hwnd, &client);
        const HDC dc = reinterpret_cast<HDC>(wParam);
        const COLORREF previous = ::SetDCBrushColor(dc, color);
        const int painted = ::FillRect(dc, &client, static_cast<HBRUSH>(::GetStockObject(DC_BRUSH)));
        ::SetDCBrushColor(dc, previous);
        if (painted)
            found->second.erasedDark = host.dark_;
        return painted;
    }
    if (msg == WM_PAINT) {
        ::ValidateRect(hwnd, nullptr);
        ::PostMessageW(host.hwnd_, WM_PAINT, 0, 0);
        return 0;
    }
    const WNDPROC previous = found->second.previousProc;
    const ImVec2 minimum = found->second.minimumSize;
    const LRESULT result = ::CallWindowProcW(previous, hwnd, msg, wParam, lParam);
    switch (msg) {
    case WM_GETMINMAXINFO: {
        RECT frame{ 0, 0, static_cast<LONG>(std::ceil(minimum.x)), static_cast<LONG>(std::ceil(minimum.y)) };
        adjustWindowRectForHwnd(hwnd, frame, ::GetWindowLongW(hwnd, GWL_STYLE),
            ::GetWindowLongW(hwnd, GWL_EXSTYLE));
        auto* limits = reinterpret_cast<MINMAXINFO*>(lParam);
        MONITORINFO monitor{ sizeof(monitor) };
        if (::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) {
            limits->ptMinTrackSize.x = (std::max)(limits->ptMinTrackSize.x,
                (std::min)(frame.right - frame.left, monitor.rcWork.right - monitor.rcWork.left));
            limits->ptMinTrackSize.y = (std::max)(limits->ptMinTrackSize.y,
                (std::min)(frame.bottom - frame.top, monitor.rcWork.bottom - monitor.rcWork.top));
        }
        break;
    }
    case WM_ENTERSIZEMOVE:
    case WM_EXITSIZEMOVE:
        // 子窗口与主窗口共用 UI 线程；原生拖动的嵌套消息循环复用同一个高精度出帧泵。
        ::SendMessageW(host.hwnd_, msg, 0, 0);
        break;
    case WM_MOVE:
    case WM_SIZE:
        ::PostMessageW(host.hwnd_, WM_PAINT, 0, 0);
        break;
    case WM_NCDESTROY: {
        // CallWindowProcW 期间 modalWindows_ 可能重入增删/扩容，必须按 hwnd 重新查找，不可复用旧迭代器。
        const auto after = std::find_if(host.modalWindows_.begin(), host.modalWindows_.end(),
            [hwnd](const auto& item) { return item.second.hwnd == hwnd; });
        if (after != host.modalWindows_.end()) {
            after->second.hwnd = nullptr;
            after->second.previousProc = nullptr;
            after->second.sizing = false;
            after->second.disabledByNestedModal = false;
            after->second.appliedDark.reset();
            after->second.erasedDark.reset();
        }
        break;
    }
    }
    return result;
}

void UiHost::updateModalWindows() {
    bool visible = false;
    bool anyTopModalActive = false;
    bool restoreFocus = false;
    HWND restoreToolWindow = nullptr;
    const int currentFrame = ImGui::GetFrameCount();
    const HWND foreground = ::GetForegroundWindow();

    for (const auto& [id, window] : modalWindows_) {
        if (window.frame == currentFrame && window.topModal)
            anyTopModalActive = true;
    }

    for (auto& [id, window] : modalWindows_) {
        const bool active = window.frame == currentFrame;
        visible |= active;
        if (!window.hwnd)
            continue;
        // 仅在主题实际变化时更新 DWM 标题栏属性，避免每帧触发非客户区/DWM 重合成导致部分 Win10 驱动闪烁。
        if (!window.appliedDark.has_value() || *window.appliedDark != dark_) {
            const BOOL dark = dark_;
            ::DwmSetWindowAttribute(window.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
            window.appliedDark = dark_;
        }
        if (active && !::IsWindowVisible(window.hwnd)) {
            // DialogService may immediately replace one queued prompt with another
            // on the same ImGui viewport; a viewport hidden while the prior prompt
            // closed is not necessarily shown again by the backend on reuse.
            ::ShowWindow(window.hwnd, SW_SHOWNOACTIVATE);
            if (foreground == hwnd_ || foreground == window.hwnd || window.topModal)
                ::SetForegroundWindow(window.hwnd);
        }
        if (!active && ::IsWindowVisible(window.hwnd)) {
            restoreFocus |= foreground == window.hwnd;
            // ImGui 销毁平台窗口可能晚一帧，先隐藏，避免 owner 恢复时仍留下可点击的旧窗口。
            ::ShowWindow(window.hwnd, SW_HIDE);
        }
        // 嵌套确认弹窗激活时同步禁用下层独立工具视口（如编辑器），防止确认期间误编辑或关闭底层工具窗。
        if (!window.topModal) {
            if (anyTopModalActive && active) {
                if (!window.disabledByNestedModal && ::IsWindowEnabled(window.hwnd)) {
                    ::EnableWindow(window.hwnd, FALSE);
                    window.disabledByNestedModal = true;
                }
            }
            else if (window.disabledByNestedModal) {
                ::EnableWindow(window.hwnd, TRUE);
                window.disabledByNestedModal = false;
                if (active)
                    restoreToolWindow = window.hwnd;
            }
        }
    }
    if (restoreToolWindow && restoreFocus)
        ::SetForegroundWindow(restoreToolWindow);
    if (!visible && ownerDisabled_) {
        ownerDisabled_ = false;
        ::EnableWindow(hwnd_, TRUE);
        if (restoreFocus || foreground == hwnd_)
            ::SetForegroundWindow(hwnd_);
    }
}

float jark::ui::drawWrappedText(ImDrawList* drawList, ImVec2 origin, float left, float top, float right,
    float clipTop, float clipBottom, const std::string& text, ImU32 color, bool draw) {
    const float lineHeight = ImGui::GetTextLineHeight();
    const float wrapWidth = right - left;
    if (wrapWidth <= 8.0f)
        return 0.0f;

    // 客户区坐标 → 前景绘制列表的坐标
    const auto at = [&](float x, float y) { return ImVec2(origin.x + x, origin.y + y); };

    float y = top;
    size_t index = 0;
    std::string line;

    const auto flushLine = [&](const std::string& value) {
        if (value.empty())
            return;
        if (draw && y + lineHeight >= clipTop && y <= clipBottom)
            drawList->AddText(at(left, y), color, value.c_str());
        y += lineHeight;
    };

    while (index < text.size()) {
        const size_t charStart = index;
        const unsigned char byte = static_cast<unsigned char>(text[index]);

        size_t charLength = 1;
        if ((byte & 0xE0) == 0xC0) charLength = 2;
        else if ((byte & 0xF0) == 0xE0) charLength = 3;
        else if ((byte & 0xF8) == 0xF0) charLength = 4;
        charLength = (std::min)(charLength, text.size() - index);

        const std::string character = text.substr(charStart, charLength);
        const int codePoint = charLength == 1 ? byte : -1;

        if (codePoint == '\n') {
            flushLine(line);
            line.clear();
            index += charLength;
            continue;
        }

        line += character;

        if (ImGui::CalcTextSize(line.c_str()).x > wrapWidth) {
            // 超宽：退掉最后一个字符，输出当前行，把它挪到下一行
            line.resize(line.size() - character.size());
            flushLine(line);
            line = character;
        }

        index += charLength;
    }

    flushLine(line);
    return y - top;
}

void UiHost::newFrame() {
    if (!initialized_)
        return;

    if (pendingUiFrames_ > 0)
        --pendingUiFrames_;

    const UINT dpi = ::GetDpiForWindow(hwnd_);
    refreshScale(dpi >= 48 ? static_cast<float>(dpi) / 96.0f : 1.0f, false);

    // 主题切换（设置窗口改深浅色后立即生效）
    if (dark_ != GlobalVar::isCurrentUIDarkMode) {
        dark_ = GlobalVar::isCurrentUIDarkMode;
        applyTheme();
        requestUiFrames();
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    updateLocalization();
    ImGui::NewFrame();
    inFrame_ = true;

    // io.WantTextInput 在 ImGui::NewFrame() 里刷新，所以放在它后面
    updateImeAssociation(ImGui::GetIO().WantTextInput);
}

// 输入法跟着"有没有文本框在编辑"走：编辑时才把 IME 挂回窗口，其余时间窗口没有 IME，
// 单键快捷键（J/K/P/E…）不会被输入法吃掉。组字与候选窗口的位置由 ImGui 的
// Platform_SetImeDataFn 默认实现设置（它按文本框光标位置摆），这里只管挂/摘。
void UiHost::updateImeAssociation(bool wantTextInput) {
    if (!hwnd_ || wantTextInput == imeAttached_)
        return;

    imeAttached_ = wantTextInput;
    if (wantTextInput) {
        ::ImmAssociateContext(hwnd_, imeContext_);
        JARK_LOG("输入法：挂回窗口（有文本框在编辑）");
    }
    else {
        if (HIMC context = ::ImmAssociateContext(hwnd_, nullptr))
            imeContext_ = context; // 记下窗口的上下文，下次编辑时再挂回去
        JARK_LOG("输入法：从窗口摘下（不干扰快捷键）");
    }
}

void UiHost::renderDrawData() {
    if (!initialized_)
        return;

    ImGui::Render();

    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    ImGuiIO& io = ImGui::GetIO();
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        ImGui::UpdatePlatformWindows();
        updateModalWindows();
        ImGui::RenderPlatformWindowsDefault();
    }

    // 所有视口的 ImDrawData 已提交完毕，此时才安全释放本帧内退出的窗口纹理 SRV，避免帧内悬空指针。
    inFrame_ = false;
    flushRetiredTextures();
}

bool UiHost::mouseCaptured(bool windowVisible) const {
    return initialized_ && windowVisible && ImGui::GetIO().WantCaptureMouse;
}

bool UiHost::keyboardCaptured(bool windowVisible) const {
    return initialized_ && windowVisible && ImGui::GetIO().WantCaptureKeyboard;
}

bool UiHost::processMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!instance().initialized_)
        return false;

    // 让 ImGui 记录输入状态；是否消费由调用方按 WantCapture* 决定。
    // 后端返回非 0 = 它已经处理完（WM_IME_COMPOSITION 带 GCS_RESULTSTR、WM_SETCURSOR 等），
    // 调用方要直接返回，别让消息再落到 DefWindowProc（否则中文上屏会重复一遍）
    return ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam) != 0;
}

ImTextureID UiHost::textureFromImage(const cv::Mat& image, int slot) {
    if (!device_ || !context_ || image.empty())
        return 0;

    cv::Mat bgra;
    if (image.type() == CV_8UC4)
        bgra = image;
    else if (image.type() == CV_8UC3)
        cv::cvtColor(image, bgra, cv::COLOR_BGR2BGRA);
    else if (image.type() == CV_8UC1)
        cv::cvtColor(image, bgra, cv::COLOR_GRAY2BGRA);
    else
        return 0;

    if (bgra.step != static_cast<size_t>(bgra.cols) * 4) {
        cv::Mat packed;
        bgra.copyTo(packed);
        bgra = packed;
    }

    TextureEntry& entry = textures_[slot];
    if (!entry.texture || entry.width != bgra.cols || entry.height != bgra.rows) {
        if (entry.view || entry.texture) {
            if (inFrame_) {
                retiredTextures_.push_back(entry);
            }
            else {
                if (entry.view) entry.view->Release();
                if (entry.texture) entry.texture->Release();
            }
            entry = {};
        }

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = static_cast<UINT>(bgra.cols);
        desc.Height = static_cast<UINT>(bgra.rows);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &entry.texture))) {
            JARK_LOG("创建纹理失败 {}x{}", bgra.cols, bgra.rows);
            return 0;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
        viewDesc.Format = desc.Format;
        viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipLevels = 1;

        if (FAILED(device_->CreateShaderResourceView(entry.texture, &viewDesc, &entry.view))) {
            entry.texture->Release();
            entry.texture = nullptr;
            return 0;
        }

        entry.width = bgra.cols;
        entry.height = bgra.rows;
    }

    context_->UpdateSubresource(entry.texture, 0, nullptr, bgra.data,
        static_cast<UINT>(bgra.step), 0);

    return reinterpret_cast<ImTextureID>(entry.view);
}

void UiHost::flushRetiredTextures() {
    for (auto& entry : retiredTextures_) {
        if (entry.view) {
            entry.view->Release();
            entry.view = nullptr;
        }
        if (entry.texture) {
            entry.texture->Release();
            entry.texture = nullptr;
        }
    }
    retiredTextures_.clear();
}

void UiHost::releaseTexture(int slot) {
    const auto it = textures_.find(slot);
    if (it == textures_.end())
        return;
    TextureEntry entry = it->second;
    textures_.erase(it);
    if (inFrame_) {
        // 本帧 ImDrawList 可能已经记录了该 SRV 指针，延迟至 renderDrawData() 提交结束后再释放。
        retiredTextures_.push_back(entry);
        return;
    }
    if (entry.view)
        entry.view->Release();
    if (entry.texture)
        entry.texture->Release();
}

void UiHost::releaseTextures() {
    inFrame_ = false;
    flushRetiredTextures();
    for (auto& [slot, entry] : textures_) {
        (void)slot;
        if (entry.view) {
            entry.view->Release();
            entry.view = nullptr;
        }
        if (entry.texture) {
            entry.texture->Release();
            entry.texture = nullptr;
        }
    }
    textures_.clear();
}

} // namespace jark::ui
