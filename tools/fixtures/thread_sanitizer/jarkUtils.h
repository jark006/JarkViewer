#pragma once

// Linux TSan 的平台适配：缓存本体保持原样，仅替换 Win32 资源模型和日志出口。
// 不验证 HWND、D3D11、FFmpeg 或 OpenCV 库内部的线程行为。
#include <algorithm>
#include <cstdint>
#include <string>
#include <opencv2/core.hpp>

#define JARK_LOG(...) ((void)0)
enum class ImageFormat { None, Still, Animated };
enum class PlaceholderKind { None, DecodeFailed };
struct ImageAsset {
    cv::Mat primaryFrame;
    ImageFormat format = ImageFormat::Still;
    PlaceholderKind placeholder = PlaceholderKind::None;
    std::wstring placeholderDetail;
    uint64_t placeholderStamp = 0;
    size_t memoryBytes() const { return sizeof(*this) + primaryFrame.total() * primaryFrame.elemSize(); }
};

// 与 Win32 LANGID 位布局相同；固定系统语言，真实语言快照实现仍参与 TSan 编译。
inline uint16_t GetUserDefaultUILanguage() { return 0x0804; }
#define PRIMARYLANGID(value) ((value) & 0x3ff)
#define SUBLANGID(value) ((value) >> 10)
#define LANG_CHINESE 0x04
#define LANG_JAPANESE 0x11
#define LANG_KOREAN 0x12
#define LANG_RUSSIAN 0x19
#define LANG_FRENCH 0x0c
#define LANG_GERMAN 0x07
#define LANG_SPANISH 0x0a
#define LANG_PORTUGUESE 0x16
#define LANG_HINDI 0x39
#define SUBLANG_CHINESE_TRADITIONAL 0x01
#define SUBLANG_CHINESE_HONGKONG 0x03
#define SUBLANG_CHINESE_MACAU 0x05
using LANGID = uint16_t;
