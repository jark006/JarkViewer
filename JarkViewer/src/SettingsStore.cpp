#include "SettingsStore.h"

#include "MappedFileReader.h"
#include "jarkUtils.h"
#include "tinyxml2.h"

#include <bit>
#include <charconv>
#include <limits>
#include <type_traits>

namespace jark {
namespace {

namespace tinyxml2 = cv::tinyxml2;

constexpr int kSettingsVersion = 1;
constexpr char kSettingsRoot[] = "JarkViewerSettings";
constexpr std::string_view kLegacyHeader = "JarkViewerSetting";
constexpr size_t kLegacySize = 4096;
constexpr size_t kMaxSettingsSize = 1024 * 1024;

enum class SettingsFile { Missing, Legacy, Xml, Invalid };

template <typename T>
void readInteger(const char* value, T& target) {
    if (!value)
        return;
    const std::string_view text(value);
    T parsed{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec == std::errc{} && result.ptr == text.data() + text.size())
        target = parsed;
}

bool validXmlBytes(std::string_view bytes) {
    // 仓库内的 TinyXML2 递归解析节点，先限制标签数量，防止损坏配置耗尽栈。
    return bytes.size() <= kMaxSettingsSize && std::ranges::count(bytes, '<') <= 1024 &&
        std::ranges::none_of(bytes, [](unsigned char ch) {
            return ch < 32 && ch != '\t' && ch != '\r' && ch != '\n';
        }) &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
            static_cast<int>(bytes.size()), nullptr, 0) != 0;
}

SettingsFile readSettingsFile(const std::wstring& path, tinyxml2::XMLDocument& doc, std::string& bytes) {
    UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? SettingsFile::Missing : SettingsFile::Invalid;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 ||
        static_cast<uint64_t>(size.QuadPart) > kMaxSettingsSize)
        return SettingsFile::Invalid;

    const auto length = static_cast<DWORD>(size.QuadPart);
    bytes.resize(length);
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), length, &read, nullptr) || read != length)
        return SettingsFile::Invalid;
    if (bytes.size() == kLegacySize && bytes.starts_with(kLegacyHeader))
        return SettingsFile::Legacy;
    if (!validXmlBytes(bytes) || doc.Parse(bytes.data(), bytes.size()) != tinyxml2::XML_SUCCESS)
        return SettingsFile::Invalid;

    const auto* root = doc.RootElement();
    int version = 0;
    if (root)
        readInteger(root->Attribute("version"), version);
    return root && std::string_view(root->Name()) == kSettingsRoot &&
        !root->NextSiblingElement() && version == kSettingsVersion
        ? SettingsFile::Xml : SettingsFile::Invalid;
}

// 新增持久字段在这里登记一次，XML 的读写使用同一个字段名。
void visitPreferences(const auto& visit) {
    visit("printerBrightness", &SettingParameter::printerBrightness);
    visit("printerContrast", &SettingParameter::printerContrast);
    visit("printercolorMode", &SettingParameter::printercolorMode);
    visit("printerInvertColors", &SettingParameter::printerInvertColors);
    visit("printerBalancedBrightness", &SettingParameter::printerBalancedBrightness);
    visit("isOneToOnePreferred", &SettingParameter::isOneToOnePreferred);
    visit("showNavigator", &SettingParameter::showNavigator);
    visit("isAllowRotateAnimation", &SettingParameter::isAllowRotateAnimation);
    visit("isAllowZoomAnimation", &SettingParameter::isAllowZoomAnimation);
    visit("enableColorManagement", &SettingParameter::enableColorManagement);
    visit("enableHdrDisplay", &SettingParameter::enableHdrDisplay);
    visit("isNoteBeforeDelete", &SettingParameter::isNoteBeforeDelete);
    visit("switchImageAnimationMode", &SettingParameter::switchImageAnimationMode);
    visit("pptOrder", &SettingParameter::pptOrder);
    visit("pptTimeout", &SettingParameter::pptTimeout);
    visit("UI_Mode", &SettingParameter::UI_Mode);
    visit("UI_LANG", &SettingParameter::UI_LANG);
    visit("livePhotoAutoPlaySound", &SettingParameter::livePhotoAutoPlaySound);
    visit("copyTargetDir", &SettingParameter::copyTargetDir);
    visit("externalEditor", &SettingParameter::externalEditor);
    visit("sortMode", &SettingParameter::sortMode);
    visit("stopAtListEnd", &SettingParameter::stopAtListEnd);
    visit("blackFullscreenBackground", &SettingParameter::blackFullscreenBackground);
    visit("enableZoomSmoothing", &SettingParameter::enableZoomSmoothing);
    visit("allowVideoHardwareDecode", &SettingParameter::allowVideoHardwareDecode);
    visit("reverseWasdPan", &SettingParameter::reverseWasdPan);
    visit("playerVolumePercent", &SettingParameter::playerVolumePercent);
    visit("extCheckedListStr", &SettingParameter::extCheckedListStr);
}

void readValue(const char* value, bool& target) {
    if (!value)
        return;
    const std::string_view text(value);
    if (text == "true" || text == "1")
        target = true;
    else if (text == "false" || text == "0")
        target = false;
}

void readValue(const char* value, uint32_t& target) {
    readInteger(value, target);
}

void readValue(const char* value, std::string& target) {
    if (value)
        target = value;
}

void readValue(const char* value, std::wstring& target) {
    if (value)
        target = jarkUtils::utf8ToWstring(value);
}

tinyxml2::XMLElement& ensureChild(tinyxml2::XMLElement& parent, const char* name) {
    if (auto* element = parent.FirstChildElement(name))
        return *element;
    auto* element = parent.GetDocument()->NewElement(name);
    parent.InsertEndChild(element);
    return *element;
}

void readXml(const tinyxml2::XMLElement& root, SettingParameter& settings) {
    if (const auto* window = root.FirstChildElement("window")) {
        readInteger(window->Attribute("left"), settings.rect.left);
        readInteger(window->Attribute("top"), settings.rect.top);
        readInteger(window->Attribute("right"), settings.rect.right);
        readInteger(window->Attribute("bottom"), settings.rect.bottom);
        readInteger(window->Attribute("showCmd"), settings.showCmd);
        readValue(window->Attribute("monitorDevice"), settings.monitorDevice);
    }
    visitPreferences([&](const char* name, auto member) {
        if (const auto* element = root.FirstChildElement(name))
            readValue(element->Attribute("value"), settings.*member);
    });
}

uint32_t legacyUint(std::string_view bytes, size_t offset) {
    uint32_t value = 0;
    for (size_t i = 0; i < sizeof(value); ++i)
        value |= uint32_t(static_cast<uint8_t>(bytes[offset + i])) << (8 * i);
    return value;
}

std::wstring legacyWideString(std::string_view bytes, size_t offset, size_t count) {
    std::wstring value;
    for (size_t i = 0; i < count; ++i) {
        const auto character = wchar_t(static_cast<uint8_t>(bytes[offset]) |
            (uint16_t(static_cast<uint8_t>(bytes[offset + 1])) << 8));
        if (!character)
            break;
        value += character;
        offset += 2;
    }
    return value;
}

void importLegacy(std::string_view bytes, SettingParameter& settings) {
    // 仅导入正式发布的 v2.0 布局。保留值按原始小端偏移读取，避免依赖当前 C++ 布局。
    const auto integer = [&](size_t offset) { return legacyUint(bytes, offset); };
    const auto coordinate = [&](size_t offset) { return std::bit_cast<int32_t>(integer(offset)); };
    const auto flag = [&](size_t offset, bool& target, bool inverted = false) {
        if (bytes[offset] == 0 || bytes[offset] == 1)
            target = (bytes[offset] != 0) != inverted;
    };
    settings.rect = { coordinate(32), coordinate(36), coordinate(40), coordinate(44) };
    settings.showCmd = integer(48);
    settings.printerBrightness = integer(52);
    settings.printerContrast = integer(56);
    settings.printercolorMode = integer(60);
    flag(64, settings.printerInvertColors);
    flag(65, settings.printerBalancedBrightness);
    flag(66, settings.isOneToOnePreferred);
    flag(67, settings.showNavigator, true);
    flag(68, settings.isAllowRotateAnimation);
    flag(69, settings.isAllowZoomAnimation);
    flag(70, settings.enableColorManagement);
    flag(71, settings.isNoteBeforeDelete);
    settings.switchImageAnimationMode = integer(72);
    settings.pptOrder = integer(76);
    settings.pptTimeout = integer(80);
    settings.UI_Mode = integer(84);
    settings.UI_LANG = integer(88);
    settings.monitorDevice = legacyWideString(bytes, 96, 32);
    flag(160, settings.livePhotoAutoPlaySound);
    settings.copyTargetDir = legacyWideString(bytes, 162, 260);
    settings.externalEditor = legacyWideString(bytes, 682, 260);
    settings.sortMode = integer(1204);
    flag(1208, settings.stopAtListEnd);
    flag(1209, settings.blackFullscreenBackground);
    flag(1210, settings.enableZoomSmoothing, true);
    flag(1211, settings.allowVideoHardwareDecode, true);
    settings.reverseWasdPan = integer(1212);
    auto extensions = bytes.substr(3296, 799);
    extensions = extensions.substr(0, extensions.find('\0'));
    if (std::ranges::all_of(extensions, [](char ch) {
        return ch == ',' || (ch >= '0' && ch <= '9') ||
            (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    })) {
        settings.extCheckedListStr = extensions;
    }
}

void validateSettings(SettingParameter& settings) {
    auto& rect = settings.rect;
    constexpr LONG limit = (std::numeric_limits<LONG>::max)();
    if (rect.right <= rect.left && rect.left <= limit - 800)
        rect.right = rect.left + 800;
    if (rect.bottom <= rect.top && rect.top <= limit - 600)
        rect.bottom = rect.top + 600;
    if (rect.right <= rect.left || rect.bottom <= rect.top ||
        int64_t(rect.right) - rect.left > limit || int64_t(rect.bottom) - rect.top > limit ||
        !MonitorFromRect(&rect, MONITOR_DEFAULTTONULL))
        rect = {};

    if (settings.showCmd != SW_NORMAL && settings.showCmd != SW_MAXIMIZE)
        settings.showCmd = SW_MAXIMIZE;
    if (settings.printerBrightness > 200) settings.printerBrightness = 100;
    if (settings.printerContrast > 200) settings.printerContrast = 100;
    if (settings.printercolorMode > 3) settings.printercolorMode = 1;
    if (settings.switchImageAnimationMode > 2) settings.switchImageAnimationMode = 0;
    if (settings.pptOrder > 2) settings.pptOrder = 0;
    if (settings.pptTimeout < 1) settings.pptTimeout = 2;
    else if (settings.pptTimeout > 300) settings.pptTimeout = 5;
    if (settings.UI_Mode > 2) settings.UI_Mode = 0;
    if (settings.UI_LANG >= kLanguageCount)
        settings.UI_LANG = static_cast<uint32_t>(kSimplifiedChineseIndex);
    if (settings.sortMode > 2) settings.sortMode = 0;
    if (settings.reverseWasdPan > 1) settings.reverseWasdPan = 0;
    if (settings.playerVolumePercent > 100) settings.playerVolumePercent = 50;
}

}

SettingParameter loadSettings(const std::wstring& path) {
    SettingParameter settings;
    tinyxml2::XMLDocument doc;
    std::string bytes;
    switch (readSettingsFile(path, doc, bytes)) {
    case SettingsFile::Xml:
        readXml(*doc.RootElement(), settings);
        break;
    case SettingsFile::Legacy:
        importLegacy(bytes, settings);
        break;
    case SettingsFile::Missing:
        break;
    case SettingsFile::Invalid:
        JARK_LOG("无法读取设置文件: {}", jarkUtils::wstringToUtf8(path));
        break;
    }
    validateSettings(settings);
    return settings;
}

bool saveSettings(const std::wstring& path, const SettingParameter& settings) {
    tinyxml2::XMLDocument doc;
    std::string bytes;
    const auto existing = readSettingsFile(path, doc, bytes);
    // 已识别的 2.0 文件在保存时原子替换为 XML。损坏或版本未知的文件原样保留。
    if (existing == SettingsFile::Invalid)
        return false;
    auto* root = doc.RootElement();
    if (!root) {
        doc.InsertEndChild(doc.NewDeclaration());
        root = doc.NewElement(kSettingsRoot);
        root->SetAttribute("version", kSettingsVersion);
        doc.InsertEndChild(root);
    }

    auto& window = ensureChild(*root, "window");
    window.SetAttribute("left", static_cast<int>(settings.rect.left));
    window.SetAttribute("top", static_cast<int>(settings.rect.top));
    window.SetAttribute("right", static_cast<int>(settings.rect.right));
    window.SetAttribute("bottom", static_cast<int>(settings.rect.bottom));
    window.SetAttribute("showCmd", settings.showCmd);
    window.SetAttribute("monitorDevice", jarkUtils::wstringToUtf8(settings.monitorDevice).c_str());
    visitPreferences([&](const char* name, auto member) {
        auto& element = ensureChild(*root, name);
        const auto& value = settings.*member;
        using Value = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, std::wstring>)
            element.SetAttribute("value", jarkUtils::wstringToUtf8(value).c_str());
        else if constexpr (std::is_same_v<Value, std::string>)
            element.SetAttribute("value", value.c_str());
        else if constexpr (std::is_same_v<Value, bool>)
            element.SetAttribute("value", value ? "true" : "false");
        else
            element.SetAttribute("value", value);
    });

    tinyxml2::XMLPrinter output;
    doc.Print(&output);
    const auto length = static_cast<size_t>(output.CStrSize() - 1);
    return validXmlBytes({ output.CStr(), length }) && jarkUtils::writeFileAtomically(path,
        { reinterpret_cast<const uint8_t*>(output.CStr()), length }, existing != SettingsFile::Missing);
}

}
