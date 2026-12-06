#pragma once

#include <string>

struct SettingParameter;

namespace jark {

SettingParameter loadSettings(const std::wstring& path);
bool saveSettings(const std::wstring& path, const SettingParameter& settings);

}
