#include "UpdateService.h"
#include "jarkUtils.h"

#include <windows.h>
#include <winhttp.h>
#include <winrt/base.h>
#include <winrt/Windows.Data.Json.h>

#include <atomic>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "windowsapp.lib")

namespace jark {
namespace {
using namespace std::chrono_literals;
constexpr size_t kMaxResponse = 1024 * 1024;
constexpr auto kAttemptTimeout = 10s;

struct InternetHandle {
    HINTERNET value = nullptr;
    ~InternetHandle() { if (value) WinHttpCloseHandle(value); }
};

struct AsyncRequest {
    HINTERNET handle = nullptr;
    HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<DWORD> error = 0, bytes = 0;
    bool callbackInstalled = false;
    // READ_COMPLETE 或 HANDLE_CLOSING 之前缓冲区必须仍存在。
    std::array<char, 16384> buffer{};

    ~AsyncRequest() {
        if (handle) {
            WinHttpCloseHandle(handle);
            // 异步 HANDLE_CLOSING 是最后一次通知，之后回调才不会再引用 this。
            if (callbackInstalled) WaitForSingleObject(closed, INFINITE);
        }
        if (completed) CloseHandle(completed);
        if (closed) CloseHandle(closed);
    }

    static void CALLBACK callback(HINTERNET, DWORD_PTR context, DWORD status, void* info, DWORD length) {
        auto* self = reinterpret_cast<AsyncRequest*>(context);
        if (!self) return;
        switch (status) {
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
            self->error = static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError;
            SetEvent(self->completed);
            break;
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            self->bytes = length;
            SetEvent(self->completed);
            break;
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            SetEvent(self->completed);
            break;
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
            SetEvent(self->closed);
            break;
        }
    }

    bool wait(std::stop_token stop, std::chrono::steady_clock::time_point deadline) {
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
            if (WaitForSingleObject(completed, 50) == WAIT_OBJECT_0) return error == 0;
        }
        error = stop.stop_requested() ? ERROR_WINHTTP_OPERATION_CANCELLED : ERROR_WINHTTP_TIMEOUT;
        return false;
    }
};

UpdateReply networkFailure(DWORD code) {
    return { code == ERROR_WINHTTP_TIMEOUT ? UpdateError::Timeout : UpdateError::Network, code };
}

UpdateReply fetchRelease(size_t source, std::stop_token stop) {
    if (stop.stop_requested()) return networkFailure(ERROR_WINHTTP_OPERATION_CANCELLED);
    const auto deadline = std::chrono::steady_clock::now() + kAttemptTimeout;
    InternetHandle session{ WinHttpOpen(L"JarkViewer-Update/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC) };
    if (!session.value) return networkFailure(GetLastError());
    WinHttpSetTimeouts(session.value, 3000, 3000, 3000, 5000);
    std::wstring url(kUpdateEndpoints.at(source));
    if (const auto directory = updateTestDirectory(); !directory.empty()) {
        std::ifstream input(directory / L"update-endpoints.txt");
        std::string line;
        for (size_t index = 0; index <= source; ++index) {
            if (!std::getline(input, line)) return { UpdateError::InvalidResponse };
        }
        // 测试覆盖只能访问 IPv4 回环地址，不能变成任意远端更新服务器配置。
        constexpr std::string_view prefix = "http://127.0.0.1:";
        if (!line.starts_with(prefix)) return { UpdateError::InvalidResponse };
        const auto slash = line.find('/', prefix.size());
        uint32_t port = 0;
        const auto end = slash == std::string::npos ? line.size() : slash;
        const auto parsed = std::from_chars(line.data() + prefix.size(), line.data() + end, port);
        if (parsed.ec != std::errc{} || parsed.ptr != line.data() + end || !port || port > 65535)
            return { UpdateError::InvalidResponse };
        url.assign(line.begin(), line.end());
    }
    URL_COMPONENTS parts{ sizeof(parts) };
    parts.dwHostNameLength = parts.dwUrlPathLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) return networkFailure(GetLastError());
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    InternetHandle connection{ WinHttpConnect(session.value, host.c_str(), parts.nPort, 0) };
    if (!connection.value) return networkFailure(GetLastError());
    AsyncRequest request;
    if (!request.completed || !request.closed) return networkFailure(ERROR_NOT_ENOUGH_MEMORY);
    request.handle = WinHttpOpenRequest(connection.value, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request.handle) return networkFailure(GetLastError());
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&request);
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    DWORD disabled = WINHTTP_DISABLE_COOKIES;
    if (!WinHttpSetOption(request.handle, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
        !WinHttpSetOption(request.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects)) ||
        !WinHttpSetOption(request.handle, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)))
        return networkFailure(GetLastError());
    if (WinHttpSetStatusCallback(request.handle, AsyncRequest::callback,
        WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
        return networkFailure(GetLastError());
    request.callbackInstalled = true;
    constexpr auto headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(request.handle, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA,
        0, 0, context)) return networkFailure(GetLastError());
    if (!request.wait(stop, deadline)) return networkFailure(request.error);
    if (!WinHttpReceiveResponse(request.handle, nullptr)) return networkFailure(GetLastError());
    if (!request.wait(stop, deadline)) return networkFailure(request.error);
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) return networkFailure(GetLastError());
    if (status != 200) return { status == 403 || status == 429 ? UpdateError::RateLimit : UpdateError::Http, status };
    UpdateReply reply;
    for (;;) {
        if (stop.stop_requested()) return networkFailure(ERROR_WINHTTP_OPERATION_CANCELLED);
        if (std::chrono::steady_clock::now() >= deadline) return networkFailure(ERROR_WINHTTP_TIMEOUT);
        if (!WinHttpReadData(request.handle, request.buffer.data(), static_cast<DWORD>(request.buffer.size()), nullptr))
            return networkFailure(GetLastError());
        if (!request.wait(stop, deadline)) return networkFailure(request.error);
        const DWORD count = request.bytes;
        if (!count) break;
        if (reply.body.size() + count > kMaxResponse) return { UpdateError::InvalidResponse };
        reply.body.append(request.buffer.data(), count);
    }
    return reply;
}

std::wstring decodeUtf8(std::string_view text) {
    if (text.empty() || text.size() > kMaxResponse) throw std::invalid_argument("response size");
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!count) throw std::invalid_argument("UTF-8");
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), count);
    return result;
}

bool validDate(std::string_view text) {
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text[19] != 'Z') return false;
    auto number = [&](size_t offset, size_t count) {
        int value = -1;
        const auto [end, error] = std::from_chars(text.data() + offset, text.data() + offset + count, value);
        return error == std::errc{} && end == text.data() + offset + count ? value : -1;
    };
    const int year = number(0, 4), month = number(5, 2), day = number(8, 2);
    return year > 0 && month > 0 && day > 0 &&
        std::chrono::year_month_day(std::chrono::year(year), std::chrono::month(month), std::chrono::day(day)).ok() &&
        number(11, 2) >= 0 && number(11, 2) < 24 && number(14, 2) >= 0 && number(14, 2) < 60 &&
        number(17, 2) >= 0 && number(17, 2) < 60;
}
bool isSafeReleaseTag(std::string_view tag) {
    // 严格限定为单段 URL 路径安全字符，禁止路径穿越（.. / \）、查询/片段、百分号编码与空白/控制字符。
    if (tag.empty() || tag.size() > 32) return false;
    if (tag.find("..") != std::string_view::npos) return false;
    for (const char ch : tag) {
        const bool allowed = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') || ch == '.' || ch == '-' || ch == '_';
        if (!allowed) return false;
    }
    return true;
}

bool isSafeReleaseUrl(std::wstring_view url) {
    if (url == kReleasesUrl) return true;
    constexpr std::wstring_view kTagPrefix = L"https://github.com/jark006/JarkViewer/releases/tag/";
    if (!url.starts_with(kTagPrefix)) return false;
    const auto suffix = url.substr(kTagPrefix.size());
    if (suffix.empty() || suffix.size() > 32) return false;
    std::string asciiTag;
    asciiTag.reserve(suffix.size());
    for (const wchar_t ch : suffix) {
        if (ch < 0x20 || ch > 0x7E) return false;
        asciiTag.push_back(static_cast<char>(ch));
    }
    return isSafeReleaseTag(asciiTag) && parseUpdateVersionCode(asciiTag).has_value();
}
} // namespace

std::filesystem::path updateTestDirectory() {
    try {
        wchar_t directory[MAX_PATH * 4]{}, executable[MAX_PATH * 4]{}, temporary[MAX_PATH * 4]{};
        const auto length = GetEnvironmentVariableW(L"JARKVIEWER_UPDATE_TEST_DIR", directory, static_cast<DWORD>(std::size(directory)));
        if (!length || length >= std::size(directory) || !GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable))) ||
            !GetTempPathW(static_cast<DWORD>(std::size(temporary)), temporary)) return {};
        const auto path = std::filesystem::canonical(directory);
        const auto base = std::filesystem::canonical(temporary);
        if (!std::filesystem::equivalent(path, std::filesystem::path(executable).parent_path()) ||
            std::filesystem::equivalent(path, base)) return {};
        const auto relative = path.lexically_relative(base);
        if (relative.empty() || relative.is_absolute()) return {};
        for (const auto& part : relative) if (part == L"..") return {};
        return path;
    } catch (...) { return {}; }
}

void writeUpdateTestFile(std::wstring_view name, std::string_view text) {
    if (const auto directory = updateTestDirectory(); !directory.empty())
        jarkUtils::writeFileAtomically((directory / name).wstring(),
            { reinterpret_cast<const uint8_t*>(text.data()), text.size() });
}

bool openUpdateReleasePage(std::wstring_view url) {
    if (!isSafeReleaseUrl(url))
        return false;
    if (!updateTestDirectory().empty()) {
        writeUpdateTestFile(L"update-open-url.txt", jarkUtils::wstringToUtf8(url));
        return true;
    }
    return jarkUtils::openUrl(std::wstring(url).c_str());
}

std::optional<int> parseUpdateVersionCode(std::string_view text) {
    if (text.starts_with('v') || text.starts_with('V')) text.remove_prefix(1);
    // 标签允许带版本说明后缀（如 Alpha、-beta）；只取开头连续的 0-9 与 '.' 前缀再解析，
    // 前缀本身仍须是 2–3 段数字（主.次[.修订]）。
    // 次版本和修订各限 0–99，否则 2.1.100 与 2.2.0 会落到同一个编码。
    if (const size_t prefix = text.find_first_not_of("0123456789."); prefix != std::string_view::npos)
        text = text.substr(0, prefix);
    uint32_t parts[3]{};
    size_t count = 0;
    while (true) {
        if (count == std::size(parts)) return {};
        const size_t dot = text.find('.');
        const auto part = text.substr(0, dot);
        if (part.empty()) return {};
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), parts[count]);
        if (error != std::errc{} || end != part.data() + part.size()) return {};
        ++count;
        if (dot == std::string_view::npos) break;
        text.remove_prefix(dot + 1);
    }
    if (count < 2 || parts[1] > 99 || parts[2] > 99) return {};
    const int64_t code = int64_t(parts[0]) * 10000 + int64_t(parts[1]) * 100 + int64_t(parts[2]);
    if (code > (std::numeric_limits<int>::max)()) return {};
    return static_cast<int>(code);
}

UpdateResult parseUpdateRelease(std::string_view json, int currentVersionCode) {
    UpdateResult result;
    result.state = UpdateState::Failed;
    result.error = UpdateError::InvalidResponse;
    if (json.size() > kMaxResponse) return result;
    try {
        const auto object = winrt::Windows::Data::Json::JsonObject::Parse(decodeUtf8(json));
        if (object.GetNamedBoolean(L"draft") || object.GetNamedBoolean(L"prerelease")) return result;
        const auto tag = object.GetNamedString(L"tag_name");
        const std::string tagUtf8 = winrt::to_string(tag);
        if (!isSafeReleaseTag(tagUtf8)) return result;
        const auto remote = parseUpdateVersionCode(tagUtf8);
        if (!remote) return result;
        result.version = tagUtf8;
        const auto date = winrt::to_string(object.GetNamedString(L"published_at"));
        if (!validDate(date)) return result;
        result.publishedDate = date.substr(0, 10);
        // 即使经过代理，也只允许打开本仓库、该数字版本对应的官方发布页。
        const std::wstring canonical = L"https://github.com/jark006/JarkViewer/releases/tag/" + std::wstring(tag);
        if (object.GetNamedString(L"html_url") != canonical) return result;
        result.releaseUrl = canonical;
        result.state = *remote > currentVersionCode ? UpdateState::Available
            : (*remote == currentVersionCode ? UpdateState::Current : UpdateState::Ahead);
        result.error = UpdateError::None;
    } catch (...) { /* 不完整 JSON、类型错误和无效 UTF-8 都不能报告成“已是最新版”。 */ }
    return result;
}

UpdateService::UpdateService(Fetch fetch) : fetch_(fetch ? std::move(fetch) : fetchRelease) {}
UpdateService::~UpdateService() { shutdown(); }
UpdateService& UpdateService::instance() { static UpdateService service; return service; }
UpdateResult UpdateService::result() const { std::lock_guard lock(mutex_); return result_; }
void UpdateService::cancel() { worker_.request_stop(); }
void UpdateService::shutdown() { cancel(); if (worker_.joinable()) worker_.join(); }

bool UpdateService::start(int currentVersionCode) {
    // start/cancel/shutdown 由 UI（或自检控制线程）串行调用；后台只写 result_。
    if (result().state == UpdateState::Checking) return false;
    shutdown();
    { std::lock_guard lock(mutex_); result_ = {}; result_.state = UpdateState::Checking; }
    revision_.fetch_add(1, std::memory_order_release);
    try {
        worker_ = std::jthread([this, currentVersionCode](std::stop_token stop) {
            UpdateResult result;
            result.state = UpdateState::Failed;
            result.error = UpdateError::Network;
            std::string diagnostics;
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
                for (size_t source = 0; source < kUpdateEndpoints.size() && !stop.stop_requested(); ++source) {
                    { std::lock_guard lock(mutex_); result_.source = kUpdateSources[source]; }
                    revision_.fetch_add(1, std::memory_order_release);
                    auto reply = fetch_(source, stop);
                    result = reply.error == UpdateError::None ? parseUpdateRelease(reply.body, currentVersionCode) : UpdateResult{};
                    if (reply.error != UpdateError::None) { result.state = UpdateState::Failed; result.error = reply.error; }
                    result.source = kUpdateSources[source];
                    if (result.state != UpdateState::Failed) break;
                    diagnostics += std::format("{}: {} ({})\n", kUpdateSources[source], static_cast<int>(result.error), reply.code);
                }
            } catch (...) { result.state = UpdateState::Failed; result.error = UpdateError::Network; }
            result.diagnostics = std::move(diagnostics);
            if (stop.stop_requested()) { result = {}; result.state = UpdateState::Cancelled; }
            {
                std::lock_guard lock(mutex_);
                result_ = std::move(result);
            }
            revision_.fetch_add(1, std::memory_order_release);
        });
    } catch (...) {
        {
            std::lock_guard lock(mutex_);
            result_.state = UpdateState::Failed;
            result_.error = UpdateError::Network;
        }
        revision_.fetch_add(1, std::memory_order_release);
        return false;
    }
    return true;
}

std::string runUpdateCheck(int currentVersionCode, int source, bool& ok) {
    UpdateResult result;
    if (source < 0) {
        UpdateService service;
        service.start(currentVersionCode);
        while (service.result().state == UpdateState::Checking) std::this_thread::sleep_for(10ms);
        result = service.result();
    }
    else {
        const auto reply = fetchRelease(static_cast<size_t>(source), {});
        result = parseUpdateRelease(reply.body, currentVersionCode);
        if (reply.error != UpdateError::None) result.error = reply.error;
        result.source = kUpdateSources.at(source);
    }
    ok = result.state == UpdateState::Available || result.state == UpdateState::Current || result.state == UpdateState::Ahead;
    return std::format("{} state={} error={} version={} published={} source={}\n{}", ok ? "ok" : "FAIL",
        static_cast<int>(result.state), static_cast<int>(result.error), result.version, result.publishedDate,
        source < 0 ? result.source : std::string(kUpdateSources.at(source)), result.diagnostics);
}

std::string runUpdateTests() {
    std::string report;
    int passed = 0, failed = 0;
    const auto check = [&](bool ok, std::string_view name) {
        ok ? ++passed : ++failed;
        report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
    };
    const std::string json = R"({"draft":false,"prerelease":false,"tag_name":"v2.1.0","published_at":"2026-12-09T12:00:00Z","html_url":"https://github.com/jark006/JarkViewer/releases/tag/v2.1.0"})";
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
    check(parseUpdateVersionCode("v2.0") == 20000 && parseUpdateVersionCode("2.0.0") == 20000, "历史标签补零");
    check(parseUpdateVersionCode("v1.34") == 13400 && parseUpdateVersionCode("v2.1") == 20100, "两位次版本编码");
    check(parseUpdateVersionCode("2.1.10") > parseUpdateVersionCode("2.1.9"), "数字编码比较");
    check(parseUpdateVersionCode("v2.2Alpha") == 20200 && parseUpdateVersionCode("2.1-beta") == 20100 &&
        parseUpdateVersionCode("V2.1.0 rc1") == 20100, "忽略版本说明后缀");
    for (auto text : { "", "v", "vAlpha", "v2", "2.0.", "2..0", ".2.0", "static_lib",
        "-2.0", "2.0.0.0", "2.0.0.0.1", "4294967296.0", "2. 0", "2.100.0", "2.1.100", "214749.0", "214748.99" })
        check(!parseUpdateVersionCode(text), std::format("拒绝非法标签 {}", text));
    check(parseUpdateRelease(json, 20000).state == UpdateState::Available, "发现新版");
    auto alphaJson = json;
    for (size_t pos = alphaJson.find("v2.1.0"); pos != std::string::npos; pos = alphaJson.find("v2.1.0", pos + 6))
        alphaJson.replace(pos, 6, "v2.2Alpha");
    const auto alpha = parseUpdateRelease(alphaJson, 20200);
    check(alpha.state == UpdateState::Current && alpha.version == "v2.2Alpha", "带后缀标签正常比较");
    check(parseUpdateRelease(json, 20100).state == UpdateState::Current, "相同版本");
    check(parseUpdateRelease(json, 20200).state == UpdateState::Ahead, "本地领先");
    check(parseUpdateRelease("{}", 20000).state == UpdateState::Failed, "缺字段不能误报最新");
    check(parseUpdateRelease("<html>proxy</html>", 20000).state == UpdateState::Failed, "代理网页不能当 JSON");
    check(parseUpdateRelease(std::string(kMaxResponse + 1, ' '), 20000).state == UpdateState::Failed, "响应大小上限");
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
        { "\"draft\":false", "\"draft\":true" }, { "\"prerelease\":false", "\"prerelease\":true" },
        { "\"draft\":false", "\"draft\":\"false\"" }, { "2026-12-09", "2026-02-30" },
        { "https://github.com/", "https://example.com/" }, { "releases/tag/v2.1.0", "releases/tag/v9.0" },
        { "v2.1.0\",\"published", "v2.1-beta\",\"published" }, { "v2.1.0\",\"published", "static_lib\",\"published" } }) {
        auto bad = json; bad.replace(bad.find(from), from.size(), to);
        check(parseUpdateRelease(bad, 20000).state == UpdateState::Failed, std::format("拒绝异常元数据 {}", to));
    }
    // H-06 回归：拒绝路径穿越、反斜杠、编码斜杠、查询/片段、空白与超长 tag_name（即使 html_url 同步伪造）
    for (const std::string& maliciousTag : {
        std::string("v9.9/../../../../attacker/repo/releases/download/v1/payload.exe"),
        std::string("v9.9\\..\\evil"),
        std::string("v9.9%2f..%2fevil"),
        std::string("v9.9?redirect=evil"),
        std::string("v9.9#frag"),
        std::string("v9.9..1"),
        std::string("v9.9 rc1"),
        std::string("v9.9.") + std::string(40, 'a')
    }) {
        std::string escaped;
        for (char ch : maliciousTag) {
            if (ch == '\\') escaped += "\\\\";
            else escaped.push_back(ch);
        }
        const std::string badJson = std::format(
            R"({{"draft":false,"prerelease":false,"tag_name":"{}","published_at":"2026-12-09T12:00:00Z","html_url":"https://github.com/jark006/JarkViewer/releases/tag/{}"}})",
            escaped, escaped);
        const auto badRes = parseUpdateRelease(badJson, 20000);
        check(badRes.state == UpdateState::Failed && badRes.version.empty(),
            std::format("拒绝恶意标签 {}", maliciousTag.substr(0, 20)));
    }
    check(!openUpdateReleasePage(L"https://github.com/jark006/JarkViewer/releases/tag/v9.9/../../evil"),
        "拒绝打开路径穿越发布页");
    auto utf8 = json; utf8.insert(utf8.size() - 1, ",\"body\":\"\xff\"");
    check(parseUpdateRelease(utf8, 20000).state == UpdateState::Failed, "拒绝损坏 UTF-8");
    const auto wait = [](UpdateService& service) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (service.result().state == UpdateState::Checking && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        return service.result();
    };
    for (size_t success = 0; success < 3; ++success) {
        std::vector<size_t> calls;
        UpdateService service([&](size_t source, std::stop_token) {
            calls.push_back(source);
            return source == success ? UpdateReply{ UpdateError::None, 200, json } : networkFailure(ERROR_WINHTTP_CANNOT_CONNECT);
        });
        service.start(20000); const auto result = wait(service); service.shutdown();
        check(result.state == UpdateState::Available && result.source == kUpdateSources[success] &&
            calls == (success == 0 ? std::vector<size_t>{0} : success == 1 ? std::vector<size_t>{0, 1} : std::vector<size_t>{0, 1, 2}),
            std::format("直连/回退顺序 {}", success));
    }
    for (auto error : { UpdateError::Network, UpdateError::Timeout, UpdateError::RateLimit, UpdateError::Http, UpdateError::InvalidResponse }) {
        UpdateService service([&](size_t, std::stop_token) { return UpdateReply{ error, 403 }; });
        service.start(20000); const auto result = wait(service);
        check(result.state == UpdateState::Failed && result.error == error && !result.diagnostics.empty(), "三路失败保留错误");
    }
    {
        UpdateService service([&](size_t source, std::stop_token) {
            return UpdateReply{ UpdateError::None, 200, source == 0 ? "broken" : json };
        });
        service.start(20000); check(wait(service).source == kUpdateSources[1], "损坏响应继续回退");
        service.start(20200); check(wait(service).state == UpdateState::Ahead, "完成后重试使用新请求");
    }
    {
        std::atomic<int> calls = 0;
        UpdateService service([&](size_t, std::stop_token stop) {
            ++calls;
            while (!stop.stop_requested()) std::this_thread::sleep_for(1ms);
            return networkFailure(ERROR_WINHTTP_OPERATION_CANCELLED);
        });
        service.start(20000);
        check(!service.start(20000), "检查中拒绝重复请求");
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        while (!calls && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
        const auto begin = std::chrono::steady_clock::now();
        service.shutdown();
        check(service.result().state == UpdateState::Cancelled && calls == 1 && std::chrono::steady_clock::now() - begin < 1s,
            "退出取消且不再回退");
    }
    report += std::format("Update tests: {} passed, {} failed\n", passed, failed);
    return report;
}
} // namespace jark
