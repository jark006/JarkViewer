#define NOMINMAX 1

#include "BackgroundService.h"
#include "ColorManager.h"
#include "ImageAdjust.h"
#include "ImageDatabase.h"
#include "jarkUtils.h"

#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.UserProfile.h>

#include <fstream>
#include <format>
#include <chrono>

#pragma comment(lib, "windowsapp.lib")

namespace jark {
namespace {

    std::filesystem::path backgroundDirectory() {
        PWSTR local = nullptr;
        winrt::check_hresult(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &local));
        const std::filesystem::path root(local);
        CoTaskMemFree(local);
        return root / L"JarkViewer" / L"Backgrounds";
    }

    std::filesystem::path uniqueImage(const std::filesystem::path& directory, BackgroundTarget target) {
        GUID id;
        winrt::check_hresult(CoCreateGuid(&id));
        wchar_t name[40]{};
        StringFromGUID2(id, name, static_cast<int>(std::size(name)));
        return directory / ((target == BackgroundTarget::Desktop ? L"desktop-" : L"lock-") +
            std::wstring(name) + L".png");
    }

    void pruneBackgrounds(const std::filesystem::path& directory, const std::filesystem::path& current,
        BackgroundTarget target) {
        const std::wstring prefix = target == BackgroundTarget::Desktop ? L"desktop-" : L"lock-";
        std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> old;
        std::error_code error;
        for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
            const auto path = it->path();
            if (path == current || path.extension() != L".png") continue;
            const auto stem = path.stem().wstring();
            if (!stem.starts_with(prefix)) continue;
            GUID id{};
            if (FAILED(CLSIDFromString(stem.c_str() + prefix.size(), &id))) continue;
            const auto time = it->last_write_time(error);
            if (!error) old.emplace_back(time, path);
        }
        std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        // 只在系统成功接管新图后清理本程序生成的同类旧图，保留当前与最近两张。
        for (size_t i = 2; i < old.size(); ++i) {
            error.clear();
            std::filesystem::remove(old[i].second, error);
        }
    }

    long applyBackground(const std::filesystem::path& image, BackgroundTarget target) {
        if (target == BackgroundTarget::Desktop) {
            Microsoft::WRL::ComPtr<IDesktopWallpaper> wallpaper;
            HRESULT error = CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(&wallpaper));
            // nullptr 应用到全部显示器；不更改用户原有的填充/适应/平铺设置。
            return FAILED(error) ? error : wallpaper->SetWallpaper(nullptr, image.c_str());
        }
        const auto file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(image.wstring()).get();
        // x64 原生应用可直接调用，不依赖包身份，也不改策略或系统注册表。
        winrt::Windows::System::UserProfile::LockScreen::SetImageFileAsync(file).get();
        return S_OK;
    }

    BackgroundResult setBackground(const std::wstring& source, int quarterTurns,
        BackgroundTarget target, std::stop_token stop) {
        BackgroundResult result{ target };
        bool initialized = false;
        bool imagePrepared = false;
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized = true;

            // GUI 回归只记录请求，绝不改真实桌面/锁屏。覆盖目录必须位于 TEMP 内。
            wchar_t testDirectory[32768]{};
            const DWORD length = GetEnvironmentVariableW(L"JARKVIEWER_BACKGROUND_TEST_DIRECTORY",
                testDirectory, static_cast<DWORD>(std::size(testDirectory)));
            const bool test = length > 0;
            std::filesystem::path directory;
            if (test) {
                if (length >= std::size(testDirectory))
                    winrt::throw_hresult(E_INVALIDARG);
                directory = std::filesystem::weakly_canonical(testDirectory);
                const auto temporary = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
                const auto relative = directory.lexically_relative(temporary);
                if (relative.empty() || relative == L"." || *relative.begin() == L"..")
                    winrt::throw_hresult(E_INVALIDARG);
            }
            else {
                directory = backgroundDirectory();
            }
            std::filesystem::create_directories(directory);
            result.image = uniqueImage(directory, target);
            if (stop.stop_requested())
                winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_CANCELLED));
            result.error = prepareBackgroundImage(source, quarterTurns, result.image);
            if (FAILED(result.error))
                winrt::throw_hresult(result.error);
            imagePrepared = true;
            if (stop.stop_requested())
                winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_CANCELLED));
            if (test) {
                wchar_t denied[2]{};
                if (GetEnvironmentVariableW(L"JARKVIEWER_BACKGROUND_TEST_DENIED", denied, 2) == 1 && denied[0] == L'1')
                    winrt::throw_hresult(E_ACCESSDENIED);
                const std::string request = std::format("target={}\nsource={}\nrotation={}\nimage={}\n",
                    target == BackgroundTarget::Desktop ? "desktop" : "lock", jarkUtils::wstringToUtf8(source),
                    quarterTurns, jarkUtils::wstringToUtf8(result.image.wstring()));
                const auto report = result.image.wstring() + L".request.txt";
                if (!jarkUtils::writeFileAtomically(report,
                    { reinterpret_cast<const uint8_t*>(request.data()), request.size() }, false))
                    winrt::throw_hresult(HRESULT_FROM_WIN32(GetLastError()));
                result.error = S_OK;
            }
            else {
                result.error = applyBackground(result.image, target);
                if (SUCCEEDED(result.error)) {
                    try { pruneBackgrounds(directory, result.image, target); }
                    catch (const std::exception& error) { JARK_LOG("background cleanup: {}", error.what()); }
                }
            }
            result.succeeded = SUCCEEDED(result.error);
        }
        catch (const winrt::hresult_error& error) {
            result.error = error.code();
        }
        catch (const std::exception& error) {
            JARK_LOG("background failed: {}", error.what());
            result.error = E_FAIL;
        }
        if (!result.succeeded && imagePrepared) {
            std::error_code ignored;
            std::filesystem::remove(result.image, ignored);
        }
        if (initialized)
            winrt::uninit_apartment();
        JARK_LOG("background: target={} succeeded={} error=0x{:08X} image={}",
            target == BackgroundTarget::Desktop ? "desktop" : "lock", result.succeeded,
            static_cast<unsigned long>(result.error), jarkUtils::wstringToUtf8(result.image.wstring()));
        return result;
    }

} // namespace

long prepareBackgroundImage(const std::wstring& source, int quarterTurns,
    const std::filesystem::path& destination) try {
    ImageDatabase decoder(false);
    auto asset = decoder.myLoader(source);
    cv::Mat image = !asset.primaryFrame.empty() ? asset.primaryFrame :
        (asset.frames.empty() ? cv::Mat{} : asset.frames.front());
    if (asset.placeholder != PlaceholderKind::None || image.empty())
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    ImageDatabase::convertMatToCV_8U(image);
    if (asset.iccProfile.empty())
        asset.iccProfile = ImageDatabase::readIccProfile(source);
    ColorManager::applyToMat(image, asset.iccProfile, {}); // 始终输出 sRGB，不能保存显示器 RGB。
    image = toBgrImage(image); // Windows 背景没有透明棋盘，透明像素合成到白底。
    if (image.empty())
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    switch ((quarterTurns % 4 + 4) % 4) {
    case 1: cv::rotate(image, image, cv::ROTATE_90_COUNTERCLOCKWISE); break;
    case 2: cv::rotate(image, image, cv::ROTATE_180); break;
    case 3: cv::rotate(image, image, cv::ROTATE_90_CLOCKWISE); break;
    }
    std::vector<uint8_t> encoded;
    if (!cv::imencode(".png", image, encoded))
        return E_FAIL;
    return jarkUtils::writeFileAtomically(destination.wstring(), encoded, false) ?
        S_OK : HRESULT_FROM_WIN32(GetLastError());
}
catch (const std::exception&) {
    return E_FAIL;
}

bool BackgroundService::start(const std::wstring& source, int quarterTurns, BackgroundTarget target) {
    if (busy())
        return false;
    if (worker_.joinable())
        worker_.join();
    pendingResult_ = true;
    running_ = true;
    try {
        worker_ = std::jthread([this, source, quarterTurns, target](std::stop_token stop) {
            result_ = setBackground(source, quarterTurns, target, stop);
            running_ = false;
        });
    }
    catch (const std::exception&) {
        result_ = { target, false, E_OUTOFMEMORY, {} };
        running_ = false;
    }
    return true;
}

std::optional<BackgroundResult> BackgroundService::takeResult() {
    if (running_ || !pendingResult_)
        return {};
    if (worker_.joinable())
        worker_.join();
    pendingResult_ = false;
    return result_;
}

void BackgroundService::shutdown() {
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    pendingResult_ = false;
}

bool runBackgroundTests(std::ostream& output, const std::filesystem::path& testDirectory) {
    const auto temporary = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path());
    const auto parent = std::filesystem::weakly_canonical(std::filesystem::absolute(testDirectory));
    const auto relative = parent.lexically_relative(temporary);
    if (relative.empty() || relative == L"." || *relative.begin() == L"..") {
        output << "[FAIL] background test directory must be inside TEMP\n";
        return false;
    }
    const auto directory = parent / std::format(L"background-tests-{}-{}", GetCurrentProcessId(), GetTickCount64());
    std::filesystem::create_directories(parent);
    if (!std::filesystem::create_directory(directory)) {
        output << "[FAIL] cannot create isolated background test directory\n";
        return false;
    }
    output << "Background tests: " << jarkUtils::wstringToUtf8(directory.wstring()) << '\n';
    bool all = true;
    const auto check = [&](bool passed, const char* name) {
        output << (passed ? "[ok] " : "[FAIL] ") << name << '\n';
        all &= passed;
    };
    // 只激活系统接口和读取显示器数量，验证 Win32/WinRT 接入，不改系统背景。
    HRESULT desktopApi = E_FAIL, lockApi = E_FAIL;
    std::jthread platform([&] {
        bool initialized = false;
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized = true;
            Microsoft::WRL::ComPtr<IDesktopWallpaper> desktop;
            desktopApi = CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(&desktop));
            UINT count = 0;
            if (SUCCEEDED(desktopApi)) desktopApi = desktop->GetMonitorDevicePathCount(&count);
            try {
                const auto factory = winrt::get_activation_factory<winrt::Windows::System::UserProfile::LockScreen>();
                lockApi = factory ? S_OK : E_NOINTERFACE;
            }
            catch (const winrt::hresult_error& error) { lockApi = error.code(); }
        }
        catch (const winrt::hresult_error& error) { desktopApi = lockApi = error.code(); }
        if (initialized) winrt::uninit_apartment();
    });
    platform.join();
    output << std::format("Windows APIs: desktop=0x{:08X}, lock=0x{:08X}\n",
        static_cast<unsigned long>(desktopApi), static_cast<unsigned long>(lockApi));
    check(SUCCEEDED(desktopApi), "desktop API activation and monitor query (read only)");
    check(SUCCEEDED(lockApi), "lock screen WinRT factory activation (read only)");
    cv::Mat rgba(2, 3, CV_16UC4, cv::Scalar(0, 0, 65535, 32768));
    std::vector<uint8_t> input;
    const auto source = directory / L"透明16位.png";
    check(cv::imencode(".png", rgba, input) && jarkUtils::writeFileAtomically(source.wstring(), input),
        "create isolated 16-bit transparent input");
    const auto imagePath = directory / L"prepared.png";
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
    };
    check(SUCCEEDED(prepareBackgroundImage(source.wstring(), 1, imagePath)), "prepare rotated background");
    const auto image = cv::imdecode(read(imagePath), cv::IMREAD_COLOR);
    check(!image.empty() && image.size() == cv::Size(2, 3) &&
        cv::norm(image, cv::Mat(3, 2, CV_8UC3, cv::Scalar(127, 127, 255)), cv::NORM_INF) <= 1,
        "normalize depth and alpha before rotation and lossless output");
    const auto before = read(imagePath);
    check(FAILED(prepareBackgroundImage(source.wstring(), 0, imagePath)) && read(imagePath) == before,
        "existing output survives no-overwrite failure");
    check(FAILED(prepareBackgroundImage((directory / L"missing.jpg").wstring(), 0, directory / L"missing.png")) &&
        !std::filesystem::exists(directory / L"missing.png"), "missing input cannot export a placeholder");
    const auto unreadable = directory / L"broken.png";
    const std::vector<uint8_t> garbage{ 1, 2, 3, 4 };
    check(jarkUtils::writeFileAtomically(unreadable.wstring(), garbage) &&
        FAILED(prepareBackgroundImage(unreadable.wstring(), 0, directory / L"broken-output.png")) &&
        !std::filesystem::exists(directory / L"broken-output.png"), "corrupt input cannot export a placeholder");
    check(FAILED(prepareBackgroundImage(source.wstring(), 0, directory / L"absent" / L"image.png")),
        "missing destination reports write failure");
    check(read(source) == input, "source bytes remain unchanged");
    std::vector<std::filesystem::path> backgrounds;
    for (int i = 0; i < 5; ++i) {
        const auto path = uniqueImage(directory, BackgroundTarget::Desktop);
        std::filesystem::copy_file(source, path);
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - std::chrono::seconds(10 - i));
        backgrounds.push_back(path);
    }
    const auto lockBackground = uniqueImage(directory, BackgroundTarget::LockScreen);
    const auto userNamed = directory / L"desktop-user.png";
    std::filesystem::copy_file(source, lockBackground);
    std::filesystem::copy_file(source, userNamed);
    pruneBackgrounds(directory, backgrounds.back(), BackgroundTarget::Desktop);
    check(!std::filesystem::exists(backgrounds[0]) && !std::filesystem::exists(backgrounds[1]) &&
        std::filesystem::exists(backgrounds[2]) && std::filesystem::exists(backgrounds[3]) && std::filesystem::exists(backgrounds[4]),
        "background cleanup keeps current image and two newest predecessors");
    check(std::filesystem::exists(lockBackground) && std::filesystem::exists(userNamed) && read(source) == input,
        "background cleanup preserves another target and non-GUID user files");

    // 自检只在调用者提供的临时目录内使用请求记录，不调用系统的设置接口。
    // 保留并恢复原进程变量，不能让失败自检影响同进程的后续检查。
    wchar_t previousDirectory[32768]{};
    const DWORD previousLength = GetEnvironmentVariableW(L"JARKVIEWER_BACKGROUND_TEST_DIRECTORY",
        previousDirectory, static_cast<DWORD>(std::size(previousDirectory)));
    struct RestoreEnvironment {
        const wchar_t* value;
        ~RestoreEnvironment() { SetEnvironmentVariableW(L"JARKVIEWER_BACKGROUND_TEST_DIRECTORY", value); }
    } restore{ previousLength > 0 && previousLength < std::size(previousDirectory) ? previousDirectory : nullptr };
    const auto requests = std::filesystem::absolute(directory / L"requests");
    const bool redirected = SetEnvironmentVariableW(L"JARKVIEWER_BACKGROUND_TEST_DIRECTORY", requests.c_str()) != FALSE;
    check(redirected, "isolate background service requests");
    if (!redirected)
        return false;
    BackgroundService service;
    check(service.start(source.wstring(), 0, BackgroundTarget::Desktop) &&
        !service.start(source.wstring(), 0, BackgroundTarget::LockScreen),
        "service rejects overlapping or unconsumed requests");
    std::optional<BackgroundResult> result;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!result && std::chrono::steady_clock::now() < deadline) {
        result = service.takeResult();
        if (!result) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(result && result->succeeded && result->target == BackgroundTarget::Desktop &&
        std::filesystem::exists(result->image) && std::filesystem::exists(result->image.wstring() + L".request.txt"),
        "worker publishes prepared image and completion exactly once");
    check(!service.takeResult() && !service.busy(), "taking completion releases service for next request");
    check(service.start(source.wstring(), 0, BackgroundTarget::LockScreen), "service can restart for lock screen");
    service.shutdown();
    check(!service.running() && !service.takeResult(), "shutdown stops and joins worker without pending UI result");
    // 不合法测试覆盖必须报错，不能退回真实系统设置。
    SetEnvironmentVariableW(L"JARKVIEWER_BACKGROUND_TEST_DIRECTORY", L"C:\\");
    service.start(source.wstring(), 0, BackgroundTarget::Desktop);
    result.reset();
    while (!result && std::chrono::steady_clock::now() < deadline) {
        result = service.takeResult();
        if (!result) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(result && !result->succeeded && result->error == E_INVALIDARG && result->image.empty(),
        "unsafe test override fails closed without calling Windows setters");
    return all;
}

} // namespace jark
