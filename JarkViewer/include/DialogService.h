#pragma once

#include "stringRes.h"

// 应用内对话框统一由 ImGui 绘制。业务代码只提交一个拥有文案和回调的请求，
// 不直接触碰 MessageBox，也不在 UI 线程里启动嵌套消息循环。

#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <windows.h>

namespace jark::ui {

enum class DialogSeverity {
    Information,
    Warning,
    Error,
    Question,
};

enum class DialogButton {
    Ok,
    Yes,
    No,
    Cancel,
};

enum class DialogResult {
    Ok,
    Yes,
    No,
    Cancel,
};

struct DialogRequest {
    std::string title;
    std::string message;
    std::string details;
    DialogSeverity severity = DialogSeverity::Information;
    std::vector<DialogButton> buttons{ DialogButton::Ok };
    DialogButton defaultButton = DialogButton::Ok;
    bool allowEscape = true;
    std::function<void(DialogResult)> callback;
    HWND owner = nullptr;
};

class DialogService {
public:
    static DialogService& instance();

    // 请求在下一帧绘制；确认回调在 ImGui 窗口结束后执行，不会重入业务界面构建。
    void show(DialogRequest request);

    void information(std::string title, std::string message, std::string details = {});
    void warning(std::string title, std::string message, std::string details = {});
    void error(std::string title, std::string message, std::string details = {});
    void question(std::string title, std::string message, std::vector<DialogButton> buttons,
        DialogButton defaultButton, std::function<void(DialogResult)> callback,
        std::string details = {});
    void notice(UIStringWideId message, DialogSeverity severity = DialogSeverity::Information,
        UIStringWideId title = UIStringWideId::Jarkviewer);
    // 窗口/D3D 初始化失败等无 ImGui 消息循环场景的原生弹窗兜底。
    void noticeNative(UIStringWideId message, DialogSeverity severity = DialogSeverity::Information,
        UIStringWideId title = UIStringWideId::Jarkviewer);

    // 每帧由 DrawUi 最后调用，保证弹窗位于其它业务窗口之上。
    void draw();

    // WndProc 和帧调度使用同一个状态，避免 ImGui WantCapture* 在弹窗关闭后残留。
    bool blocksInput() const noexcept { return active_.has_value() || !pending_.empty(); }
    bool visible() const noexcept { return blocksInput(); }

    static bool hasButton(const DialogRequest& request, DialogButton button);

    // UiHost 销毁 ImGui 上下文时清空旧窗口请求，防止窗口交接后回调访问旧对象。
    void reset();

private:
    DialogService() = default;
    DialogService(const DialogService&) = delete;
    DialogService& operator=(const DialogService&) = delete;

    struct ActiveDialog {
        DialogRequest request;
        bool closeRequested = false;
        std::optional<DialogResult> result;
    };

    static const char* buttonLabel(DialogButton button);
    static DialogResult resultFor(DialogButton button);
    static void nativeFallback(DialogRequest& request);
    void completeActive();

    std::vector<DialogRequest> pending_;
    std::optional<ActiveDialog> active_;
    bool focusRequested_ = false;
    HWND callbackOwner_ = nullptr;
};

} // namespace jark::ui

namespace jark::ui {
std::string dialogText(UIStringWideId id);
}
