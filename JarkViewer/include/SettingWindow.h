#pragma once

// 设置窗口（ImGui 版）：常规 / 文件关联 / 帮助 / 关于 四个标签页。
//
// 与旧实现相比：
//   - 界面由 ImGui 绘制（深浅两套主题、DPI 缩放、控件观感统一由 UiHost 管）；
//   - 帮助页与关于页不再贴资源图，改为文字排版与可点击链接；
//   - 不再是独立窗口线程，由主窗口的 DrawUi() 每帧驱动。

#include "FileAssociationManager.h"
#include "ImageDatabase.h"
#include "Localization.h"
#include "UiHost.h"
#include "ThumbnailService.h"
#include "UpdateService.h"
#include "jarkUtils.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <set>
#include <string>
#include <vector>

extern std::wstring_view appVersion;
extern int appVersionCode;
extern std::wstring_view RepositoryLink;
extern std::wstring_view BaiduLink;
extern std::wstring_view LanzouLink;

class SettingWindow {
public:
    static SettingWindow& instance() {
        static SettingWindow window;
        return window;
    }

    void open(int tabIndex = 0) {
        visible_ = true;
        activeTab_ = std::clamp(tabIndex, 0, 3);
        focusRequestedTab_ = activeTab_;
        focusRequested_ = true;
        lastColorManagement_ = GlobalVar::settingParameter.enableColorManagement;
        lastUiMode_ = GlobalVar::settingParameter.UI_Mode;
        lastSortMode_ = GlobalVar::settingParameter.sortMode;
        lastLanguage_ = GlobalVar::settingParameter.UI_LANG;
        syncAsyncSnapshot();
        jark::ui::UiHost::instance().requestUiFrames();
    }

    void close() {
        visible_ = false;
        finishAssociateTab();
        jark::ui::UiHost::instance().requestUiFrames();
    }

    bool visible() const { return visible_; }

    bool pollAsyncChange() {
        if (!visible_)
            return false;
        const uint64_t updateRevision = jark::UpdateService::instance().revision();
        const auto stats = jark::ThumbnailService::instance().stats();
        const bool changed = updateRevision != lastPolledUpdateRevision_ ||
            stats.entries != lastPolledThumbEntries_ ||
            stats.bytes != lastPolledThumbBytes_ ||
            stats.diskAvailable != lastPolledThumbDiskAvailable_ ||
            stats.clearState != lastPolledThumbClearState_ ||
            stats.clearVersion != lastPolledThumbClearVersion_;
        if (changed) {
            lastPolledUpdateRevision_ = updateRevision;
            lastPolledThumbEntries_ = stats.entries;
            lastPolledThumbBytes_ = stats.bytes;
            lastPolledThumbDiskAvailable_ = stats.diskAvailable;
            lastPolledThumbClearState_ = stats.clearState;
            lastPolledThumbClearVersion_ = stats.clearVersion;
        }
        return changed;
    }

    void draw() {
        if (!visible_)
            return;

        const float scale = jark::ui::UiHost::instance().scale();
        const std::string title = jarkUtils::wstringToUtf8(getUIStringW(UIStringWideId::Settings2).c_str()) + "###settings";

        ImGui::SetNextWindowSize(
            jark::ui::fitWindowSizeToMonitorWorkArea({ 680.0f * scale, 680.0f * scale }), ImGuiCond_FirstUseEver);
        if (focusRequested_) {
            const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
            ImGui::SetNextWindowPos(center, ImGuiCond_Always, { 0.5f, 0.5f });
            ImGui::SetNextWindowFocus();
            focusRequested_ = false;
        }

        bool open = true;
        auto& host = jark::ui::UiHost::instance();
        // 外层窗口禁止滚动，固定顶部标签栏，各标签页正文在独立子区域内滚动。
        if (!host.beginModalWindow(title.c_str(), &open, { 640.0f * scale, 580.0f * scale },
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            if (!open)
                close();
            host.endModalWindow(visible_);
            return;
        }

        if (ImGui::BeginTabBar("settingsTabs", ImGuiTabBarFlags_None)) {
            const char* tabNames[] = { getUIString(UIStringId::General), getUIString(UIStringId::Association), getUIString(UIStringId::Help), getUIString(UIStringId::About) };
            std::string testTabs;
            for (int tab = 0; tab < 4; ++tab) {
                ImGuiTabItemFlags flags = (focusRequestedTab_ == tab) ? ImGuiTabItemFlags_SetSelected : 0;
                const bool selected = ImGui::BeginTabItem(tabNames[tab], nullptr, flags);
                if (!jark::updateTestDirectory().empty()) {
                    const auto first = ImGui::GetItemRectMin(), last = ImGui::GetItemRectMax();
                    testTabs += std::format("{}={} {} {} {}\n", tab, first.x, first.y, last.x, last.y);
                }
                if (selected) {
                    activeTab_ = tab;
                    if (focusRequestedTab_ == tab)
                        focusRequestedTab_ = -1; // 请求已被满足

                    switch (tab) {
                    case 1: drawAssociatePage(); break;
                    case 2: drawHelpPage(); break;
                    case 3: drawAboutPage(); break;
                    default: drawGeneralPage(); break;
                    }
                    ImGui::EndTabItem();
                }
            }
            if (!testTabs.empty() && testTabs != updateTestTabs_) {
                updateTestTabs_ = testTabs;
                jark::writeUpdateTestFile(L"settings-tabs.txt", testTabs);
            }
            ImGui::EndTabBar();
        }

        // ESC 关闭（界面获得键盘焦点时）
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape))
            close();

        if (!open)
            close();
        host.endModalWindow(visible_);
    }

private:
    SettingWindow() = default;

    // —— 每帧状态检查（主题/语言/ICC 变化后的副作用）——

    void applySideEffects() {
        auto& parameter = GlobalVar::settingParameter;
        bool changed = false;

        if (parameter.UI_LANG != lastLanguage_) {
            lastLanguage_ = parameter.UI_LANG;
            // EXIF 文本在解码时生成，切换语言后复用现有异步重载路径更新当前图和缓存。
            GlobalVar::isNeedReloadImageCache = true;
            changed = true;
        }

        if (parameter.sortMode != lastSortMode_) {
            lastSortMode_ = parameter.sortMode;
            GlobalVar::isNeedSortFileList = true; // 主窗口下一帧重排文件列表（当前图片跟着走）
            changed = true;
        }

        if (parameter.enableColorManagement != lastColorManagement_) {
            lastColorManagement_ = parameter.enableColorManagement;
            GlobalVar::isNeedReloadImageCache = true;
            changed = true;
        }

        if (parameter.UI_Mode != lastUiMode_) {
            lastUiMode_ = parameter.UI_Mode;
            GlobalVar::isCurrentUIDarkMode = parameter.UI_Mode == 0 ?
                GlobalVar::isSystemDarkMode : (parameter.UI_Mode == 2);
            GlobalVar::currentTheme = GlobalVar::isCurrentUIDarkMode ? deepTheme : lightTheme;
            GlobalVar::isNeedUpdateTheme = true;
            changed = true;
        }

        if (changed)
            jark::ui::UiHost::instance().requestUiFrames();
    }

    void syncAsyncSnapshot() {
        lastPolledUpdateRevision_ = jark::UpdateService::instance().revision();
        const auto stats = jark::ThumbnailService::instance().stats();
        lastPolledThumbEntries_ = stats.entries;
        lastPolledThumbBytes_ = stats.bytes;
        lastPolledThumbDiskAvailable_ = stats.diskAvailable;
        lastPolledThumbClearState_ = stats.clearState;
        lastPolledThumbClearVersion_ = stats.clearVersion;
    }

    // —— 常规 ——

    void drawGeneralPage() {
        auto& parameter = GlobalVar::settingParameter;
        const float scale = jark::ui::UiHost::instance().scale();

        if (ImGui::BeginChild("generalContent", { 0, 0 }, ImGuiChildFlags_None)) {
            // 勾选项排成 2 列（偶数下标在左列）。ImGui 没有等宽列：第二列起点取第一列
            // （偶数下标项）中最长文本的宽度，再补上勾选框本身（框宽 + 框与文本间距）和一个列间距。
            bool reverseWasdPan = parameter.reverseWasdPan != 0;
            struct CheckItem {
                const char* label;
                bool* value;
            };
            const CheckItem checkItems[] = {
                { getUIString(UIStringId::RotateAnimation), &parameter.isAllowRotateAnimation },
                { getUIString(UIStringId::ZoomAnimation), &parameter.isAllowZoomAnimation },
                { getUIString(UIStringId::ConfirmBeforeDelete), &parameter.isNoteBeforeDelete },
                { getUIString(UIStringId::ICCColorManagement), &parameter.enableColorManagement },
                { getUIString(UIStringId::PreferOneToOneDisplay), &parameter.isOneToOnePreferred },
                { getUIString(kStrShowNavigator), &parameter.showNavigator },
                { getUIString(UIStringId::PlayLivePhotoSound), &parameter.livePhotoAutoPlaySound }, // 实况自动播放声音（默认静音）
                { getUIString(kStrStopAtLast), &parameter.stopAtListEnd },          // 到最后一张停住
                { getUIString(kStrBlackFullscreen), &parameter.blackFullscreenBackground }, // 全屏纯黑背景
                { getUIString(kStrSmoothZoom), &parameter.enableZoomSmoothing },
                { getUIString(kStrVideoHardwareDecode), &parameter.allowVideoHardwareDecode }, // 视频硬解（默认开）
                { getUIString(kStrReverseWasdPan), &reverseWasdPan },
                { getUIString(UIStringId::HDRDisplay), &parameter.enableHdrDisplay },
            };
            float secondColumn = 0.0f;
            for (int index = 0; index < IM_ARRAYSIZE(checkItems); index += 2)
                secondColumn = (std::max)(secondColumn, ImGui::CalcTextSize(checkItems[index].label).x);
            secondColumn += ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
                2.0f * ImGui::GetStyle().ItemSpacing.x;

            for (int index = 0; index < IM_ARRAYSIZE(checkItems); ++index) {
                if (index % 2)
                    ImGui::SameLine(secondColumn);
                ImGui::Checkbox(checkItems[index].label, checkItems[index].value);
            }
            parameter.reverseWasdPan = reverseWasdPan ? 1u : 0u;

            ImGui::Spacing();
            drawRadioRow(UIStringId::SwitchAnimationLabel, { getUIString(UIStringId::Off), getUIString(UIStringId::Vertical), getUIString(UIStringId::Horizontal) }, &parameter.switchImageAnimationMode, 0);

            ImGui::Spacing();
            drawRadioRow(kStrSortMode, { getUIString(kStrSortName), getUIString(kStrSortTime),
                getUIString(kStrSortSize) }, &parameter.sortMode, 0);

            ImGui::Spacing();
            drawRadioRow(UIStringId::SlideshowOrder, { getUIString(UIStringId::Forward), getUIString(UIStringId::Backward), getUIString(UIStringId::Random) }, &parameter.pptOrder, 0);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(160.0f * scale);
            int timeout = static_cast<int>(parameter.pptTimeout);
            if (ImGui::SliderInt(std::string("##ppt").c_str(), &timeout, 1, 60, "%d s")) {
                parameter.pptTimeout = static_cast<uint32_t>(std::clamp(timeout, 1, 300));
            }

            ImGui::Spacing();
            drawRadioRow(UIStringId::Theme, { getUIString(UIStringId::System), getUIString(UIStringId::Light), getUIString(UIStringId::Dark) }, &parameter.UI_Mode, 0);

            ImGui::Spacing();
            drawRadioRow(UIStringId::Language,
                { std::string(jark::languageDisplayName(jark::Language::SimplifiedChinese)),
                  std::string(jark::languageDisplayName(jark::Language::TraditionalChinese)),
                  std::string(jark::languageDisplayName(jark::Language::English)),
                  std::string(jark::languageDisplayName(jark::Language::Japanese)),
                  std::string(jark::languageDisplayName(jark::Language::Korean)),
                  std::string(jark::languageDisplayName(jark::Language::Russian)),
                  std::string(jark::languageDisplayName(jark::Language::French)),
                  std::string(jark::languageDisplayName(jark::Language::German)),
                  std::string(jark::languageDisplayName(jark::Language::Spanish)),
                  std::string(jark::languageDisplayName(jark::Language::Portuguese)),
                  std::string(jark::languageDisplayName(jark::Language::Hindi)) },
                &parameter.UI_LANG, 0);
            jark::setCurrentLanguage(jark::languageFromSetting(static_cast<int>(parameter.UI_LANG)));

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(jarkUtils::wstringToUtf8(
                getUIStringW(UIStringWideId::CopyToTargetFolder).str()).c_str());
            ImGui::SameLine();
            if (ImGui::Button(jarkUtils::wstringToUtf8(
                getUIStringW(UIStringWideId::ChooseTargetFolder).str()).c_str())) {
                const std::wstring chosen = jarkUtils::SelectFolder(jark::ui::UiHost::instance().dialogOwner());
                if (!chosen.empty())
                    parameter.copyTargetDir = chosen;
            }
            if (!parameter.copyTargetDir.empty())
                ImGui::TextDisabled("%s", jarkUtils::wstringToUtf8(parameter.copyTargetDir).c_str());

            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(jarkUtils::wstringToUtf8(
                getUIStringW(UIStringWideId::OpenWithExternalEditor).str()).c_str());
            ImGui::SameLine();
            if (ImGui::Button(jarkUtils::wstringToUtf8(
                getUIStringW(UIStringWideId::ChooseExternalEditor).str()).c_str())) {
                const std::wstring chosen = jarkUtils::SelectFile(jark::ui::UiHost::instance().dialogOwner(), UIStringWideId::ChooseExternalEditor);
                if (!chosen.empty())
                    parameter.externalEditor = chosen;
            }
            if (!parameter.externalEditor.empty())
                ImGui::TextDisabled("%s", jarkUtils::wstringToUtf8(parameter.externalEditor).c_str());

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            auto& thumbnails = jark::ThumbnailService::instance();
            const auto stats = thumbnails.stats();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%s: %zu / 1000, %.1f MiB", getUIString(kStrThumbnailCache),
                stats.entries, stats.bytes / (1024.0 * 1024.0));
            ImGui::SameLine();
            ImGui::BeginDisabled(stats.clearState == jark::ClearState::Pending);
            if (ImGui::Button(getUIString(kStrClearCache)))
                thumbnails.clear();
            ImGui::EndDisabled();
            if (stats.clearState == jark::ClearState::Pending)
                ImGui::TextDisabled("%s", getUIString(kStrClearingCache));
            else if (stats.clearState == jark::ClearState::Done)
                ImGui::TextDisabled("%s", getUIString(kStrCacheCleared));
            else if (stats.clearState == jark::ClearState::Failed)
                ImGui::TextWrapped("%s", getUIString(kStrClearCacheFailed));
            else if (!stats.diskAvailable)
                ImGui::TextWrapped("%s", getUIString(kStrMemoryCacheOnly));
        }
        ImGui::EndChild();

        applySideEffects();
    }

    // 一行「标签 + 单选项」
    void drawRadioRow(UIStringId labelId, const std::vector<std::string>& options, uint32_t* value, float indent) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(getUIString(labelId));
        ImGui::SameLine();

        if (indent > 0.0f)
            ImGui::Indent(indent);

        for (size_t index = 0; index < options.size(); ++index) {
            // 语言增多或翻译较长时按可用宽度换行，保证末尾选项仍能点击。
            const float optionWidth = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
                ImGui::CalcTextSize(options[index].c_str()).x;
            const float rightEdge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
            if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + optionWidth <= rightEdge)
                ImGui::SameLine();

            const std::string id = std::string(options[index]) + "##" + std::to_string(static_cast<uint32_t>(labelId)) + "_" + std::to_string(index);
            if (ImGui::RadioButton(id.c_str(), *value == index))
                *value = static_cast<uint32_t>(index);
        }
    }

    // —— 文件关联 ——

    void drawAssociatePage() {
        ensureExtensionList();

        const float scale = jark::ui::UiHost::instance().scale();

        // 底部（说明文字按实际折行高度 + 按钮行）精确留白，否则整页会多出一条窗口滚动条
        const float textHeight = ImGui::CalcTextSize(getUIString(UIStringId::PortableAssociationInstructions), nullptr, false,
            ImGui::GetContentRegionAvail().x).y;
        const float footerHeight = textHeight + ImGui::GetStyle().ItemSpacing.y +
            ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y;

        if (ImGui::BeginChild("extList", { 0, -footerHeight }, ImGuiChildFlags_Borders)) {
            const int columns = 8;
            if (ImGui::BeginTable("extTable", columns, ImGuiTableFlags_SizingStretchSame)) {
                for (size_t index = 0; index < allSupportExt_.size(); ++index) {
                    ImGui::TableNextColumn();
                    bool checked = checkedExt_.contains(allSupportExt_[index]);
                    if (ImGui::Checkbox(allSupportExt_[index].c_str(), &checked)) {
                        if (checked)
                            checkedExt_.insert(allSupportExt_[index]);
                        else
                            checkedExt_.erase(allSupportExt_[index]);
                    }
                }
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();

        ImGui::TextWrapped("%s", getUIString(UIStringId::PortableAssociationInstructions));

        const float buttonWidth = 140.0f * scale;
        if (ImGui::Button(getUIString(UIStringId::SelectCommon), { buttonWidth, 0 }))
            restoreDefaultExtensions();
        ImGui::SameLine();
        if (ImGui::Button(getUIString(UIStringId::SelectAll), { buttonWidth, 0 })) {
            checkedExt_.insert(allSupportExt_.begin(), allSupportExt_.end());
        }
        ImGui::SameLine();
        if (ImGui::Button(getUIString(UIStringId::ClearAll), { buttonWidth, 0 }))
            checkedExt_.clear();
        ImGui::SameLine();
        if (ImGui::Button(getUIString(UIStringId::Apply), { buttonWidth, 0 }))
            applyFileAssociations();
    }

    void ensureExtensionList() {
        if (!allSupportExt_.empty())
            return;

        std::set<std::wstring> allSupportExtW;
        allSupportExtW.insert(ImageDatabase::supportExt.begin(), ImageDatabase::supportExt.end());
        allSupportExtW.insert(ImageDatabase::supportRaw.begin(), ImageDatabase::supportRaw.end());
        for (const auto& ext : allSupportExtW)
            allSupportExt_.emplace_back(jarkUtils::wstringToUtf8(ext));

        checkedExt_.clear();
        for (const auto& ext : jarkUtils::splitString(GlobalVar::settingParameter.extCheckedListStr, ",")) {
            if (!ext.empty())
                checkedExt_.insert(ext);
        }
    }

    void restoreDefaultExtensions() {
        GlobalVar::settingParameter.extCheckedListStr = SettingParameter::defaultExtList;

        checkedExt_.clear();
        for (const auto& ext : jarkUtils::splitString(GlobalVar::settingParameter.extCheckedListStr, ",")) {
            if (!ext.empty())
                checkedExt_.insert(ext);
        }
    }

    void applyFileAssociations() {
        std::vector<std::wstring> checkedExtW;
        std::vector<std::wstring> unCheckedExtW;
        checkedExtW.reserve(checkedExt_.size());

        for (const auto& ext : checkedExt_)
            checkedExtW.emplace_back(jarkUtils::utf8ToWstring(ext));

        for (const auto& ext : allSupportExt_) {
            if (!checkedExt_.contains(ext))
                unCheckedExtW.emplace_back(jarkUtils::utf8ToWstring(ext));
        }

        FileAssociationManager manager;
        const auto result = manager.ManageFileAssociations(checkedExtW, unCheckedExtW);

        if (!result.associationSucceeded)
            jark::ui::DialogService::instance().notice(UIStringWideId::AssociationFailed, jark::ui::DialogSeverity::Error);
        else if (result.thumbnailOperationFailed)
            jark::ui::DialogService::instance().notice(UIStringWideId::AssociationCompletedButThumbnail, jark::ui::DialogSeverity::Warning);
        else
            jark::ui::DialogService::instance().notice(UIStringWideId::AssociationSuccessful);
    }

    void finishAssociateTab() {
        if (allSupportExt_.empty())
            return;

        std::string checkedList;
        for (const auto& ext : checkedExt_) {
            checkedList += ext;
            checkedList += ',';
        }
        if (!checkedList.empty() && checkedList.back() == ',')
            checkedList.pop_back();

        GlobalVar::settingParameter.extCheckedListStr = std::move(checkedList);
    }

    // —— 帮助 ——

    void drawHelpPage() {
        const float scale = jark::ui::UiHost::instance().scale();
        ImGui::Spacing();
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
        ImGui::TextUnformatted(getUIString(kStrHelpTitle));
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", getUIString(kStrHelpIntro));
        ImGui::PopStyleColor();
        ImGui::Spacing();

        const UIStringId categories[] = { kStrHelpBrowse, kStrHelpTools, kStrHelpPlayback };
        const float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * 2) / 3;
        bool categoryChanged = false;
        for (int index = 0; index < IM_ARRAYSIZE(categories); ++index) {
            if (index)
                ImGui::SameLine();
            const bool selected = helpCategory_ == index;
            if (selected)
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
            if (ImGui::Button(getUIString(categories[index]), { width, 36.0f * scale })) {
                categoryChanged = helpCategory_ != index;
                helpCategory_ = index;
            }
            if (selected)
                ImGui::PopStyleColor();
        }
        ImGui::Spacing();

        // 分类导航固定在上方，正文独立滚动；换分类回到页首，长翻译只纵向换行。
        if (ImGui::BeginChild("helpContent", { 0, 0 }, ImGuiChildFlags_None,
            ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
            if (categoryChanged)
                ImGui::SetScrollY(0);
            if (helpCategory_ == 0) {
                drawHelpSection("helpMouse", kStrHelpMouse, kStrHelpMouseRows);
                drawHelpSection("helpKeyboard", kStrHelpKeyboard, kStrHelpBrowseRows);
                ImGui::TextWrapped("%s", getUIString(kStrHelpBrowseTip));
            }
            else if (helpCategory_ == 1) {
                drawHelpSection("helpTools", kStrHelpTools, kStrHelpToolRows);
                ImGui::TextWrapped("%s", getUIString(kStrHelpToolsTip));
            }
            else {
                ImGui::TextWrapped("%s", getUIString(kStrHelpPlaybackTip));
                ImGui::Spacing();
                drawHelpSection("helpAnimation", kStrHelpAnimation, kStrHelpAnimationRows);
                drawHelpSection("helpPlayer", kStrHelpPlayer, kStrHelpPlayerRows);
            }
        }
        ImGui::EndChild();
    }

    static void drawHelpKeys(std::string_view keys) {
        const float scale = jark::ui::UiHost::instance().scale();
        const float available = ImGui::GetContentRegionAvail().x;
        float usedWidth = 0.0f;
        bool first = true;
        for (const auto key : splitViews(keys, "|")) {
            const float textWidth = (std::max)(1.0f, available - 16.0f * scale);
            const auto textSize = ImGui::CalcTextSize(key.data(), key.data() + key.size(), false, textWidth);
            const ImVec2 size{ (std::min)(available, textSize.x + 16.0f * scale), textSize.y + 8.0f * scale };
            if (!first && usedWidth + 6.0f * scale + size.x <= available) {
                ImGui::SameLine(0, 6.0f * scale);
                usedWidth += 6.0f * scale;
            }
            else {
                usedWidth = 0.0f;
            }
            const auto pos = ImGui::GetCursorScreenPos();
            auto* drawList = ImGui::GetWindowDrawList();
            const ImVec2 end{ pos.x + size.x, pos.y + size.y };
            drawList->AddRectFilled(pos, end, ImGui::GetColorU32(ImGuiCol_FrameBg), 4.0f * scale);
            drawList->AddRect(pos, end, ImGui::GetColorU32(ImGuiCol_Separator), 4.0f * scale);
            drawList->AddText(nullptr, ImGui::GetFontSize(), { pos.x + 8.0f * scale, pos.y + 4.0f * scale },
                ImGui::GetColorU32(ImGuiCol_Text), key.data(), key.data() + key.size(), textWidth);
            ImGui::Dummy(size);
            usedWidth += size.x;
            first = false;
        }
    }

    static void drawHelpSection(const char* id, UIStringId title, UIStringId body) {
        const float scale = jark::ui::UiHost::instance().scale();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 14.0f * scale, 12.0f * scale });
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, { 6.0f * scale, 7.0f * scale });
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_PopupBg));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::GetStyleColorVec4(ImGuiCol_Separator));
        if (ImGui::BeginChild(id, { 0, 0 }, ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY |
            ImGuiChildFlags_AlwaysAutoResize, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImGui::SeparatorText(getUIString(title));
            if (ImGui::BeginTable("shortcuts", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH)) {
                ImGui::TableSetupColumn("action", ImGuiTableColumnFlags_WidthStretch, 0.46f);
                ImGui::TableSetupColumn("keys", ImGuiTableColumnFlags_WidthStretch, 0.54f);
                for (const auto line : splitViews(getUIString(body), "\n")) {
                    const size_t separator = line.find('\t');
                    if (separator == std::string_view::npos)
                        continue;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextWrapped("%.*s", static_cast<int>(separator), line.data());
                    ImGui::TableNextColumn();
                    drawHelpKeys(line.substr(separator + 1));
                }
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
        ImGui::Spacing();
    }

    // 按分隔符切片（返回视图，不复制字符串）
    static std::vector<std::string_view> splitViews(std::string_view text, std::string_view separator) {
        std::vector<std::string_view> parts;
        size_t start = 0;
        while (true) {
            const size_t position = text.find(separator, start);
            if (position == std::string_view::npos) {
                parts.push_back(text.substr(start));
                break;
            }
            parts.push_back(text.substr(start, position - start));
            start = position + separator.size();
        }
        return parts;
    }

    // —— 关于 ——

    void drawAboutPage() {
        const float scale = jark::ui::UiHost::instance().scale();
        if (ImGui::BeginChild("aboutContent", { 0, 0 }, ImGuiChildFlags_None)) {
            ImGui::Spacing();

            // 软件图标：从老版本关于页的贴图里抠出来的（透明底，深浅主题通用）
            const auto drawRepoLink = [&]() {
                const std::string repoUrl = jarkUtils::wstringToUtf8(RepositoryLink);
                ImGui::TextDisabled("GitHub");
                ImGui::SameLine(0.0f, 6.0f * scale);
                const ImVec2 linkPos = ImGui::GetCursorScreenPos();
                const ImVec2 linkSize = ImGui::CalcTextSize(repoUrl.c_str());
                const bool clicked = ImGui::InvisibleButton("##repoLink", linkSize);
                const bool hovered = ImGui::IsItemHovered();
                const bool active = ImGui::IsItemActive();
                if (hovered)
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                ImVec4 linkColor = ImGui::GetStyleColorVec4(ImGuiCol_TextLink);
                if (active || hovered) {
                    float h = 0.0f, s = 0.0f, v = 0.0f;
                    ImGui::ColorConvertRGBtoHSV(linkColor.x, linkColor.y, linkColor.z, h, s, v);
                    v = (std::min)(1.0f, v + (active ? 0.25f : 0.15f));
                    ImGui::ColorConvertHSVtoRGB(h, s, v, linkColor.x, linkColor.y, linkColor.z);
                }
                ImGui::GetWindowDrawList()->AddText(linkPos, ImGui::GetColorU32(linkColor), repoUrl.c_str());
                if (clicked)
                    jarkUtils::openUrl(RepositoryLink.data());
                ImGui::SetItemTooltip(getUIString(UIStringId::ImGuiOpenLink), repoUrl.c_str());
                if (ImGui::BeginPopupContextItem()) {
                    if (ImGui::MenuItem(getUIString(UIStringId::ImGuiCopyLink)))
                        ImGui::SetClipboardText(repoUrl.c_str());
                    ImGui::EndPopup();
                }
            };
            if (const ImTextureID icon = aboutIconTexture()) {
                const float iconSize = 96.0f * scale;
                ImGui::Image(icon, { iconSize, iconSize });

                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10.0f * scale);

                // 标题字号放大：PushFont 要传“未乘全局缩放”的字号，放大会被算两次
                ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.5f);
                ImGui::TextUnformatted("JarkViewer");
                const float afterTitleY = ImGui::GetCursorPosY();   // 局部坐标（已在下一行）
                ImGui::PopFont();

                // 版本号贴着大标题的底边（同行时 ImGui 按行顶对齐，字号不同会显得悬空）
                ImGui::SameLine(0.0f, 10.0f * scale);
                ImGui::SetCursorPosY(afterTitleY - ImGui::GetStyle().ItemSpacing.y - ImGui::GetFontSize());
                ImGui::TextDisabled("%s", jarkUtils::wstringToUtf8(appVersion).c_str());
                ImGui::TextDisabled("%s %s UTC+8", getUIString(UIStringId::BuildTime), std::string(jarkUtils::COMPILE_DATE_TIME).c_str());
                drawRepoLink();
                ImGui::EndGroup();
            }
            else {
                ImGui::TextUnformatted("JarkViewer");
                ImGui::SameLine();
                ImGui::TextDisabled("%s", jarkUtils::wstringToUtf8(appVersion).c_str());
                ImGui::TextDisabled("%s %s UTC+8", getUIString(UIStringId::BuildTime), std::string(jarkUtils::COMPILE_DATE_TIME).c_str());
                drawRepoLink();
            }

            // 软件简介（正文色，超宽自动换行）
            ImGui::TextWrapped("%s", getUIString(kStrAboutIntro));

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            drawUpdateSection();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            const float buttonWidth = 200.0f * scale;

            // 网盘分发单独一组（百度网盘与蓝奏云的提取码均为 6666）
            ImGui::TextDisabled("%s", getUIString(kStrNetdiskHint));
            if (ImGui::Button(getUIString(UIStringId::BaiduNetdisk), { buttonWidth, 0 }))
                jarkUtils::openUrl(BaiduLink.data());
            ImGui::SameLine();
            if (ImGui::Button(getUIString(UIStringId::LanzouCloud), { buttonWidth, 0 }))
                jarkUtils::openUrl(LanzouLink.data());

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            // 开源许可与三方组件
            ImGui::TextDisabled("%s: GPL-3.0", getUIString(kStrAboutLicense));
            ImGui::TextDisabled("%s", getUIString(kStrAboutComponents));
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", std::string(kAboutComponents).c_str());
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
    }

    void drawUpdateSection() {
        auto& service = jark::UpdateService::instance();
        const auto result = service.result();
        const bool checking = result.state == jark::UpdateState::Checking;
        ImGui::BeginDisabled(checking);
        if (ImGui::Button(getUIString(UIStringId::CheckForUpdates))) {
            updateBrowserFailed_ = false;
            service.start(appVersionCode);
        }
        const auto checkMin = ImGui::GetItemRectMin(), checkMax = ImGui::GetItemRectMax();
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (checking) {
            if (ImGui::Button(getUIString(UIStringId::CancelCheck))) service.cancel();
        }
        else if (ImGui::Button(getUIString(result.state == jark::UpdateState::Available
            ? UIStringId::GoToDownload : UIStringId::OpenReleasesPage))) {
            const auto url = result.releaseUrl.empty() ? std::wstring(jark::kReleasesUrl) : result.releaseUrl;
            updateBrowserFailed_ = !jark::openUpdateReleasePage(url);
        }
        const auto actionMin = ImGui::GetItemRectMin(), actionMax = ImGui::GetItemRectMax();

        std::optional<UIStringId> statusId;
        switch (result.state) {
        case jark::UpdateState::Checking: statusId = UIStringId::CheckingForUpdates; break;
        case jark::UpdateState::Available: statusId = UIStringId::NewVersionAvailable; break;
        case jark::UpdateState::Current: statusId = UIStringId::LatestStableReleaseInstalled; break;
        case jark::UpdateState::Ahead: statusId = UIStringId::YourVersionIsNewer; break;
        case jark::UpdateState::Failed: statusId = UIStringId::UpdateCheckFailedRetry; break;
        case jark::UpdateState::Cancelled: statusId = UIStringId::UpdateCheckCancelled; break;
        default: break;
        }
        if (statusId)
            ImGui::TextWrapped("%s", getUIString(*statusId));

        if (const auto errorId = updateErrorStringId(result.error)) {
            ImGui::TextWrapped("%s", getUIString(*errorId));
            if (!result.diagnostics.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", result.diagnostics.c_str());
        }
        if (!result.version.empty() && result.error == jark::UpdateError::None) {
            ImGui::TextWrapped("%s: %s", getUIString(UIStringId::LatestStableReleaseLabel), result.version.c_str());
            ImGui::TextWrapped("%s: %s (UTC)", getUIString(UIStringId::Published), result.publishedDate.c_str());
        }
        if (!result.source.empty()) ImGui::TextWrapped("%s: %s", getUIString(UIStringId::ConnectionSource), result.source.c_str());
        if (updateBrowserFailed_) ImGui::TextWrapped("%s", getUIString(UIStringId::BrowserOpenFailed));
        ImGui::TextWrapped("%s", getUIString(UIStringId::ConnectsOnlyWhenClicked));
        // 固定场景回归读取真实屏幕控件坐标，避免随语言、字体与 DPI 猜点击位置。
        if (!jark::updateTestDirectory().empty()) {
            const auto text = std::format(
                "state={}\nerror={}\nsource={}\nversion={}\ncheck={} {} {} {}\naction={} {} {} {}\n",
                static_cast<int>(result.state), static_cast<int>(result.error), result.source, result.version,
                checkMin.x, checkMin.y, checkMax.x, checkMax.y, actionMin.x, actionMin.y, actionMax.x, actionMax.y);
            if (text != updateTestState_) {
                updateTestState_ = text;
                jark::writeUpdateTestFile(L"update-ui.txt", text);
            }
        }
    }

    static std::optional<UIStringId> updateErrorStringId(jark::UpdateError error) {
        switch (error) {
        case jark::UpdateError::Network: return UIStringId::NetworkConnectionFailed;
        case jark::UpdateError::Timeout: return UIStringId::ConnectionTimedOut;
        case jark::UpdateError::RateLimit: return UIStringId::ServiceDeniedOrRateLimited;
        case jark::UpdateError::Http: return UIStringId::TheServerReturnedAn;
        case jark::UpdateError::InvalidResponse: return UIStringId::InvalidUpdateInformation;
        case jark::UpdateError::None:
        default:
            return std::nullopt;
        }
    }

    // 跨看图/播放器窗口交接时 D3D11 设备会重建，按 UiHost 上下文代际自动失效旧 SRV 指针。
    void invalidateTextures() {
        aboutIcon_ = 0;
        aboutIconTried_ = false;
        aboutIconGeneration_ = 0;
    }

    // 关于页的图标纹理：第一次用到时才解码上传
    ImTextureID aboutIconTexture() {
        auto& uiHost = jark::ui::UiHost::instance();
        if (!uiHost.ready()) {
            invalidateTextures();
            return 0;
        }
        const uint64_t generation = uiHost.contextGeneration();
        if (aboutIconGeneration_ != generation) {
            invalidateTextures();
            aboutIconGeneration_ = generation;
        }
        if (!aboutIconTried_) {
            aboutIconTried_ = true;
            const auto resource = jarkUtils::GetResource(IDB_PNG_ABOUT_ICON, L"PNG");
            if (resource.size && resource.ptr) {
                const cv::Mat pngData(1, static_cast<int>(resource.size), CV_8UC1,
                    static_cast<uint8_t*>(resource.ptr));
                const cv::Mat image = cv::imdecode(pngData, cv::IMREAD_UNCHANGED);
                if (!image.empty())
                    aboutIcon_ = uiHost.textureFromImage(image, 4); // 槽 4：关于页图标
            }
        }
        return aboutIcon_;
    }

    static constexpr UIStringId kStrShowNavigator = UIStringId::ShowNavigator;
    static constexpr UIStringId kStrThumbnailCache = UIStringId::ThumbnailCache;
    static constexpr UIStringId kStrClearCache = UIStringId::ClearCache;
    static constexpr UIStringId kStrClearingCache = UIStringId::Clearing;
    static constexpr UIStringId kStrCacheCleared = UIStringId::ThumbnailCacheCleared;
    static constexpr UIStringId kStrClearCacheFailed = UIStringId::CouldNotClearCache;
    static constexpr UIStringId kStrMemoryCacheOnly = UIStringId::CacheFolderIsNot;
    static constexpr UIStringId kStrSortMode = UIStringId::SortBy;
    static constexpr UIStringId kStrSortName = UIStringId::Name;
    static constexpr UIStringId kStrSortTime = UIStringId::DateModified;
    static constexpr UIStringId kStrSortSize = UIStringId::SortByFileSize;
    static constexpr UIStringId kStrStopAtLast = UIStringId::StopAtLastImage;
    static constexpr UIStringId kStrBlackFullscreen = UIStringId::BlackBackgroundInFullscreen;
    static constexpr UIStringId kStrSmoothZoom = UIStringId::SmoothEnlargedImages; // 放大时平滑插值
    static constexpr UIStringId kStrVideoHardwareDecode = UIStringId::HardwareVideoDecoding; // 视频硬件解码
    static constexpr UIStringId kStrReverseWasdPan = UIStringId::ReverseWASDPanning;
    static constexpr UIStringId kStrNetdiskHint = UIStringId::NetdiskDistributionExtractionCode;
    static constexpr UIStringId kStrAboutIntro = UIStringId::ALightweightNativeImage;
    static constexpr UIStringId kStrAboutLicense = UIStringId::License;
    static constexpr UIStringId kStrAboutComponents = UIStringId::OpenSourceComponents;

    // 关于页的三方开源组件清单（库名不翻译）
    static constexpr std::string_view kAboutComponents =
        "OpenCV · FFmpeg · libjxl · libheif · libavif · LibRaw · Exiv2 · LunaSVG · "
        "psd_sdk · Dear ImGui · stb · QOI · libwebp2 · DirectXTex · minizip · Lepton";

    // 帮助页文案；每行用 TAB 分隔「操作 / 按键」，| 分隔可替代的输入方式。
    static constexpr UIStringId kStrHelpTitle = UIStringId::ShortcutsAndControls;
    static constexpr UIStringId kStrHelpIntro = UIStringId::FindMouseControlsAnd;
    static constexpr UIStringId kStrHelpBrowse = UIStringId::BrowseImages;
    static constexpr UIStringId kStrHelpTools = UIStringId::FilesTools;
    static constexpr UIStringId kStrHelpPlayback = UIStringId::Playback;
    static constexpr UIStringId kStrHelpMouse = UIStringId::MouseControls;
    static constexpr UIStringId kStrHelpKeyboard = UIStringId::KeyboardShortcuts;
    static constexpr UIStringId kStrHelpAnimation = UIStringId::AnimationsLivePhotos;
    static constexpr UIStringId kStrHelpPlayer = UIStringId::VideoAudioPlayer;
    static constexpr UIStringId kStrHelpMouseRows = UIStringId::ZoomAroundThePointer;
    static constexpr UIStringId kStrHelpBrowseRows = UIStringId::PreviousNextImagePgup;
    static constexpr UIStringId kStrHelpToolRows = UIStringId::OpenAFileCtrl;
    static constexpr UIStringId kStrHelpAnimationRows = UIStringId::PauseResumeAnimationK;
    static constexpr UIStringId kStrHelpPlayerRows = UIStringId::PlayPauseSpaceClick;
    static constexpr UIStringId kStrHelpBrowseTip = UIStringId::HoverAtTheBottom;
    static constexpr UIStringId kStrHelpToolsTip = UIStringId::InPrintPreviewHover;
    static constexpr UIStringId kStrHelpPlaybackTip = UIStringId::AnimationsAndLivePhotos;

    bool visible_ = false;
    bool focusRequested_ = false;
    int activeTab_ = 0;
    int focusRequestedTab_ = -1;
    int helpCategory_ = 0;

    bool lastColorManagement_ = false;
    uint32_t lastUiMode_ = 0;
    uint32_t lastSortMode_ = 0;
    uint32_t lastLanguage_ = 0;

    std::vector<std::string> allSupportExt_;
    std::set<std::string> checkedExt_;

    ImTextureID aboutIcon_ = 0;
    bool aboutIconTried_ = false;
    uint64_t aboutIconGeneration_ = 0;
    bool updateBrowserFailed_ = false;
    std::string updateTestState_, updateTestTabs_;
    uint64_t lastPolledUpdateRevision_ = 0;
    size_t lastPolledThumbEntries_ = 0;
    uint64_t lastPolledThumbBytes_ = 0;
    bool lastPolledThumbDiskAvailable_ = true;
    jark::ClearState lastPolledThumbClearState_ = jark::ClearState::Idle;
    uint64_t lastPolledThumbClearVersion_ = 0;
};
