#include "DialogService.h"

#include "UiHost.h"
#include "jarkUtils.h"
#include "stringRes.h"

#include <imgui.h>

#include <algorithm>

namespace jark::ui {

std::string dialogText(UIStringWideId id) {
    return jarkUtils::wstringToUtf8(getUIStringW(id).str());
}

namespace {

ImVec4 severityColor(DialogSeverity severity) {
    switch (severity) {
    case DialogSeverity::Warning:
        return { 0.95f, 0.65f, 0.16f, 1.0f };
    case DialogSeverity::Error:
        return { 0.95f, 0.28f, 0.30f, 1.0f };
    case DialogSeverity::Question:
        return ImGui::GetStyle().Colors[ImGuiCol_CheckMark];
    case DialogSeverity::Information:
    default:
        return ImGui::GetStyle().Colors[ImGuiCol_CheckMark];
    }
}

const char* severityGlyph(DialogSeverity severity) {
    switch (severity) {
    case DialogSeverity::Warning:
        return "!";
    case DialogSeverity::Error:
        return "×";
    case DialogSeverity::Question:
        return "?";
    case DialogSeverity::Information:
    default:
        return "i";
    }
}

UINT nativeFlags(const DialogRequest& request) {
    UINT flags = MB_APPLMODAL;
    switch (request.severity) {
    case DialogSeverity::Warning:
        flags |= MB_ICONWARNING;
        break;
    case DialogSeverity::Error:
        flags |= MB_ICONERROR;
        break;
    case DialogSeverity::Question:
        flags |= MB_ICONQUESTION;
        break;
    case DialogSeverity::Information:
    default:
        flags |= MB_ICONINFORMATION;
        break;
    }

    const bool yes = DialogService::hasButton(request, DialogButton::Yes);
    const bool no = DialogService::hasButton(request, DialogButton::No);
    const bool cancel = DialogService::hasButton(request, DialogButton::Cancel);
    if (yes && no && cancel)
        flags |= MB_YESNOCANCEL;
    else if (yes && no)
        flags |= MB_YESNO;
    else if (cancel && DialogService::hasButton(request, DialogButton::Ok))
        flags |= MB_OKCANCEL;
    else
        flags |= MB_OK;

    if (request.defaultButton == DialogButton::Yes || request.defaultButton == DialogButton::Ok)
        flags |= MB_DEFBUTTON1;
    else if (request.defaultButton == DialogButton::No)
        flags |= MB_DEFBUTTON2;
    else if (request.defaultButton == DialogButton::Cancel)
        flags |= (yes && no) ? MB_DEFBUTTON3 : MB_DEFBUTTON2;
    return flags;
}

DialogResult nativeResult(int result, const DialogRequest& request) {
    switch (result) {
    case IDYES:
        return DialogResult::Yes;
    case IDNO:
        return DialogResult::No;
    case IDCANCEL:
        return DialogResult::Cancel;
    case IDOK:
    default:
        if (DialogService::hasButton(request, DialogButton::Ok))
            return DialogResult::Ok;
        if (DialogService::hasButton(request, DialogButton::Yes))
            return DialogResult::Yes;
        return DialogResult::Cancel;
    }
}

} // namespace

DialogService& DialogService::instance() {
    static DialogService service;
    return service;
}

void DialogService::show(DialogRequest request) {
    if (request.title.empty())
        request.title = getUIString(UIStringId::Jarkviewer);
    if (request.buttons.empty())
        request.buttons.push_back(DialogButton::Ok);

    if (!UiHost::instance().ready() || ImGui::GetCurrentContext() == nullptr) {
        nativeFallback(request);
        return;
    }
    request.owner = IsWindow(callbackOwner_) ? callbackOwner_ : UiHost::instance().dialogOwner();
    pending_.push_back(std::move(request));
    UiHost::instance().setUiVisible(true);
    UiHost::instance().requestUiFrames();
}

void DialogService::information(std::string title, std::string message, std::string details) {
    show({ std::move(title), std::move(message), std::move(details), DialogSeverity::Information,
        { DialogButton::Ok }, DialogButton::Ok, true, {} });
}

void DialogService::warning(std::string title, std::string message, std::string details) {
    show({ std::move(title), std::move(message), std::move(details), DialogSeverity::Warning,
        { DialogButton::Ok }, DialogButton::Ok, true, {} });
}

void DialogService::error(std::string title, std::string message, std::string details) {
    show({ std::move(title), std::move(message), std::move(details), DialogSeverity::Error,
        { DialogButton::Ok }, DialogButton::Ok, true, {} });
}

void DialogService::notice(UIStringWideId message, DialogSeverity severity, UIStringWideId title) {
    show({ dialogText(title), dialogText(message), {}, severity, { DialogButton::Ok }, DialogButton::Ok, true, {} });
}

void DialogService::noticeNative(UIStringWideId message, DialogSeverity severity, UIStringWideId title) {
    DialogRequest request{ dialogText(title), dialogText(message), {}, severity,
        { DialogButton::Ok }, DialogButton::Ok, true, {} };
    if (request.title.empty())
        request.title = getUIString(UIStringId::Jarkviewer);
    nativeFallback(request);
}

void DialogService::question(std::string title, std::string message, std::vector<DialogButton> buttons,
    DialogButton defaultButton, std::function<void(DialogResult)> callback, std::string details) {
    show({ std::move(title), std::move(message), std::move(details), DialogSeverity::Question,
        std::move(buttons), defaultButton, true, std::move(callback) });
}

const char* DialogService::buttonLabel(DialogButton button) {
    switch (button) {
    case DialogButton::Yes:
        return getUIString(UIStringId::DialogYes);
    case DialogButton::No:
        return getUIString(UIStringId::DialogNo);
    case DialogButton::Cancel:
        return getUIString(UIStringId::Cancel);
    case DialogButton::Ok:
    default:
        return getUIString(UIStringId::OK);
    }
}

DialogResult DialogService::resultFor(DialogButton button) {
    switch (button) {
    case DialogButton::Yes:
        return DialogResult::Yes;
    case DialogButton::No:
        return DialogResult::No;
    case DialogButton::Cancel:
        return DialogResult::Cancel;
    case DialogButton::Ok:
    default:
        return DialogResult::Ok;
    }
}

bool DialogService::hasButton(const DialogRequest& request, DialogButton button) {
    return std::find(request.buttons.begin(), request.buttons.end(), button) != request.buttons.end();
}

void DialogService::nativeFallback(DialogRequest& request) {
    std::wstring message = jarkUtils::utf8ToWstring(request.message);
    if (!request.details.empty()) {
        message += L"\n\n";
        message += jarkUtils::utf8ToWstring(request.details);
    }
    const std::wstring title = jarkUtils::utf8ToWstring(request.title);
    const HWND owner = UiHost::instance().dialogOwner();
    const int result = MessageBoxW(owner, message.c_str(), title.c_str(), nativeFlags(request));
    if (request.callback)
        request.callback(nativeResult(result, request));
}

void DialogService::completeActive() {
    if (!active_ || !active_->result.has_value())
        return;
    const DialogResult result = *active_->result;
    const HWND owner = active_->request.owner;
    auto callback = std::move(active_->request.callback);
    active_.reset();
    // endModalWindow has closed the ImGui scope before this runs, so the callback
    // can safely update application state without re-entering an ImGui builder.
    if (callback) {
        callbackOwner_ = owner;
        callback(result);
        callbackOwner_ = nullptr;
    }
}

void DialogService::draw() {
    if (!active_ && !pending_.empty()) {
        active_.emplace(ActiveDialog{ std::move(pending_.front()) });
        pending_.erase(pending_.begin());
        focusRequested_ = true;
    }
    if (!active_)
        return;

    auto& request = active_->request;
    const float scale = UiHost::instance().scale();
    const std::string title = request.title + "###jarkDialog";
    const ImGuiStyle& style = ImGui::GetStyle();
    const float maximumWidth = fitWindowSizeToMonitorWorkArea({ 560.0f * scale, 0.0f }).x;
    const float buttonWidth = 90.0f * scale;
    const float buttonRowWidth = buttonWidth * request.buttons.size() +
        style.ItemSpacing.x * (request.buttons.size() - 1);
    const float actionWidth = buttonRowWidth + style.WindowPadding.x * 2.0f;
    const float minimumWidth = (std::min)(maximumWidth, (std::max)(320.0f * scale, actionWidth));
    const float textWidth = ImGui::CalcTextSize(request.message.c_str()).x;
    const float desiredWidth = (std::max)(minimumWidth,
        (std::min)(maximumWidth, textWidth + style.WindowPadding.x * 2.0f));
    // The severity glyph shares the message row, so account for its width when
    // predicting wraps. Otherwise a final line can fall just below the child area.
    const float glyphWidth = ImGui::CalcTextSize(severityGlyph(request.severity)).x + style.ItemSpacing.x;
    const float textWrapWidth = (std::max)(80.0f * scale,
        desiredWidth - style.WindowPadding.x * 2.0f - glyphWidth);
    const ImVec2 wrappedMessage = ImGui::CalcTextSize(request.message.c_str(), nullptr, false, textWrapWidth);
    const float maximumHeight = fitWindowSizeToMonitorWorkArea({ desiredWidth, 640.0f * scale }).y;
    const float fixedHeight = ImGui::GetFrameHeight() + style.WindowPadding.y * 2.0f +
        style.ItemSpacing.y + 8.0f * scale;
    const float bodyLimit = (std::max)(ImGui::GetTextLineHeight(),
        (std::min)(420.0f * scale, maximumHeight - fixedHeight));
    const float bodyHeight = std::clamp(wrappedMessage.y, ImGui::GetTextLineHeight(), bodyLimit);
    const float actionHeight = ImGui::GetFrameHeight();
    const float windowHeight = bodyHeight + actionHeight +
        style.WindowPadding.y * 2.0f + style.ItemSpacing.y + 8.0f * scale;
    const ImVec2 windowSize = fitWindowSizeToMonitorWorkArea({ desiredWidth, windowHeight });
    ImGui::SetNextWindowSize(windowSize, ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, { 0.5f, 0.5f });
    if (focusRequested_)
        ImGui::SetNextWindowFocus();

    bool open = true;
    auto& host = UiHost::instance();
    const bool drawWindow = host.beginModalWindow(title.c_str(), &open,
        windowSize, ImGuiWindowFlags_None, false, true);
    if (drawWindow) {
        ImGui::BeginGroup();
        ImGui::PushStyleColor(ImGuiCol_Text, severityColor(request.severity));
        ImGui::TextUnformatted(severityGlyph(request.severity));
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::BeginChild("dialogBody", { -1.0f, bodyHeight });
        ImGui::PushTextWrapPos(0);
        ImGui::TextWrapped("%s", request.message.c_str());
        if (!request.details.empty() && ImGui::TreeNodeEx(
                getUIString(UIStringId::DialogDetails), ImGuiTreeNodeFlags_SpanAvailWidth)) {
            ImGui::TextWrapped("%s", request.details.c_str());
            if (ImGui::Button(getUIString(UIStringId::DialogCopy))) {
                ImGui::SetClipboardText((request.title + "\n\n" + request.message + "\n\n" + request.details).c_str());
            }
            ImGui::TreePop();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        ImGui::EndGroup();
        ImGui::EndGroup();

        ImGui::Spacing();
        const float totalWidth = buttonRowWidth;
        ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(),
            ImGui::GetWindowWidth() - totalWidth - ImGui::GetStyle().WindowPadding.x));
        for (size_t index = 0; index < request.buttons.size(); ++index) {
            const DialogButton button = request.buttons[index];
            ImGui::PushID(static_cast<int>(index));
            if (button == request.defaultButton && ImGui::IsWindowAppearing())
                ImGui::SetKeyboardFocusHere();
            if (ImGui::Button(buttonLabel(button), { buttonWidth, 0 })) {
                active_->result = resultFor(button);
                active_->closeRequested = true;
            }
            ImGui::PopID();
            if (index + 1 < request.buttons.size())
                ImGui::SameLine();
        }
        focusRequested_ = false;

        if (request.allowEscape && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            active_->result = hasButton(request, DialogButton::Cancel)
                ? DialogResult::Cancel
                : (request.buttons.size() == 1 ? resultFor(request.buttons.front()) : DialogResult::Cancel);
            active_->closeRequested = true;
        }
    }

    if (!open) {
        active_->result = hasButton(request, DialogButton::Cancel)
            ? DialogResult::Cancel
            : (request.buttons.size() == 1 ? resultFor(request.buttons.front()) : DialogResult::Cancel);
        active_->closeRequested = true;
    }
    host.endModalWindow(!active_->closeRequested);
    if (active_->closeRequested)
        completeActive();
}

void DialogService::reset() {
    pending_.clear();
    active_.reset();
    focusRequested_ = false;
    callbackOwner_ = nullptr;
}

} // namespace jark::ui
