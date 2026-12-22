#pragma once

#include "jarkUtils.h"

#include <atomic>
#include <memory>

class ColorManager {
public:
    void setWindow(HWND hwnd);
    void applyToImageAsset(ImageAsset& imageAsset);

    // 显示拓扑或色彩配置变化（WM_DISPLAYCHANGE）时失效缓存，下一次解码重新查询显示器 ICC。
    static void invalidateMonitorIccCache();

    // 直接作用于 Mat 的入口，返回是否真的执行了变换（恒等会跳过）。
    // 供自检直接调用：--probe --color-test
    static bool applyToMat(cv::Mat& mat, const std::vector<uint8_t>& sourceIcc, const std::vector<uint8_t>& monitorIcc);

    static std::vector<uint8_t> readEmbeddedIccProfile(std::wstring_view path, std::span<const uint8_t> buf);

    // 内嵌 ICC 的简介名（"Adobe RGB (1998)"、"Display P3" 这类），取不到返回空
    static std::string profileDescription(const std::vector<uint8_t>& icc);

private:
    std::atomic<HWND> hwnd{ nullptr };

    static std::vector<uint8_t> readMonitorIccProfileForDevice(const std::wstring& deviceName);
    std::shared_ptr<const std::vector<uint8_t>> readMonitorIccProfileCached() const;
};
