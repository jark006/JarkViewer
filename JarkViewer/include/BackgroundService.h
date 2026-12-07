#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <thread>

namespace jark {

enum class BackgroundTarget { Desktop, LockScreen };

struct BackgroundResult {
    BackgroundTarget target = BackgroundTarget::Desktop;
    bool succeeded = false;
    long error = 0;
    std::filesystem::path image;
};

// 后台独立解码，不引用查看器资源、HWND 或 D3D；退出/窗口交接前停止并回收。
class BackgroundService {
public:
    ~BackgroundService() { shutdown(); }
    bool start(const std::wstring& source, int quarterTurns, BackgroundTarget target);
    bool running() const { return running_.load(); }
    bool busy() const { return running_.load() || pendingResult_; }
    std::optional<BackgroundResult> takeResult();
    void shutdown();

private:
    std::jthread worker_;
    std::atomic<bool> running_{ false };
    bool pendingResult_ = false; // 仅 UI 线程修改；结果通过 running_ 发布。
    BackgroundResult result_;
};

// 旋转沿用查看器：1 逆时针 / 3 顺时针。生成完整静态图，不取显示器 ICC、视图裁剪或渐进缩略图。
long prepareBackgroundImage(const std::wstring& source, int quarterTurns,
    const std::filesystem::path& destination);
bool runBackgroundTests(std::ostream& output, const std::filesystem::path& directory);

} // namespace jark
