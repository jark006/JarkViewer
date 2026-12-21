#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace jark {

enum class UpdateState { Idle, Checking, Available, Current, Ahead, Failed, Cancelled };
enum class UpdateError { None, Network, Timeout, RateLimit, Http, InvalidResponse };

struct UpdateResult {
    UpdateState state = UpdateState::Idle;
    UpdateError error = UpdateError::None;
    std::string version, publishedDate, source, diagnostics;
    std::wstring releaseUrl;
};

struct UpdateReply {
    UpdateError error = UpdateError::None;
    uint32_t code = 0;
    std::string body;
};

// 固定来源，不接受远端提供的下一跳地址；代理只转发公开的 Release 元数据。
inline constexpr std::array<std::wstring_view, 3> kUpdateEndpoints = {
    L"https://api.github.com/repos/jark006/JarkViewer/releases/latest",
    L"https://gh-proxy.com/https://api.github.com/repos/jark006/JarkViewer/releases/latest",
    L"https://gh-proxy.org/https://api.github.com/repos/jark006/JarkViewer/releases/latest"
};
inline constexpr std::array<std::string_view, 3> kUpdateSources = { "GitHub", "gh-proxy.com", "gh-proxy.org" };
inline constexpr std::wstring_view kReleasesUrl = L"https://github.com/jark006/JarkViewer/releases/latest";

// 将正式版标签解析为与 appVersionCode 相同的编码（主*10000 + 次*100 + 修订）。
std::optional<int> parseUpdateVersionCode(std::string_view text);
UpdateResult parseUpdateRelease(std::string_view json, int currentVersionCode);

class UpdateService {
public:
    // 注入传输供自检固定失败次序；正常运行使用 WinHTTP。
    using Fetch = std::function<UpdateReply(size_t, std::stop_token)>;
    explicit UpdateService(Fetch fetch = {});
    ~UpdateService();
    static UpdateService& instance();
    bool start(int currentVersionCode);
    void cancel(); // 非阻塞；工作线程完成请求取消后发布 Cancelled。
    void shutdown(); // 在进程外层回收，不跟随查看器/播放器 HWND 销毁。
    UpdateResult result() const;
    uint64_t revision() const { return revision_.load(std::memory_order_acquire); }

private:
    Fetch fetch_;
    mutable std::mutex mutex_;
    UpdateResult result_;
    std::atomic<uint64_t> revision_{ 0 };
    std::jthread worker_;
};

std::string runUpdateTests();
std::string runUpdateCheck(int currentVersionCode, int source, bool& ok);

// GUI/HTTP 回归只在 TEMP 的独立 exe 副本旁启用，正常安装路径忽略测试覆盖。
std::filesystem::path updateTestDirectory();
void writeUpdateTestFile(std::wstring_view name, std::string_view text);
bool openUpdateReleasePage(std::wstring_view url);

} // namespace jark
