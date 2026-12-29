#define NOMINMAX 1 // 同一 TU 内混用 windows.h/OpenCV/exiv2 时避免 min/max 宏破坏模板解析

#include "InfoScreen.h"

#include "ImageDatabase.h"
#include "Localization.h"
#include "Resource.h"
#include "TextRenderer.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <unordered_set>
#include <vector>

extern std::wstring_view appVersion;

namespace jark {
namespace {

// 窄表新增文案（追加在表尾，见 stringRes.cpp）
constexpr UIStringId kStrErrorUnsupported = UIStringId::UnsupportedFormat;
constexpr UIStringId kStrErrorDecode = UIStringId::ImageDecodingFailed;
constexpr UIStringId kStrErrorMissing = UIStringId::FileCannotBeOpened;
constexpr UIStringId kStrReasonUnsupported = UIStringId::ThisIsNotA;
constexpr UIStringId kStrReasonDecode = UIStringId::TheFileIsCorrupted;
constexpr UIStringId kStrReasonMissing = UIStringId::TheFileDoesNot;
constexpr UIStringId kStrFormatsTitle = UIStringId::SupportedImageFormats;
constexpr UIStringId kStrFormatsCommon = UIStringId::Common;
constexpr UIStringId kStrFormatsVideo = UIStringId::Video;
constexpr UIStringId kStrOpenImage = UIStringId::OpenImage;
constexpr UIStringId kStrMediaDecodeFailed = UIStringId::MediaDecodingFailed;
constexpr UIStringId kStrMediaDecodeReason = UIStringId::TheFileMayBe;

// 警示色：只用于失败页的徽章与标题点缀（主题里没有红色）
constexpr uint32_t kErrorAccentDeep = 0xFFE06E5E;
constexpr uint32_t kErrorAccentLight = 0xFFC42B1C; // 与窗口关闭按钮的悬停红一致

uint32_t mixColor(uint32_t from, uint32_t to, float t) {
    const auto channel = [&](int shift) {
        const auto a = static_cast<int>((from >> shift) & 0xFF);
        const auto b = static_cast<int>((to >> shift) & 0xFF);
        return static_cast<uint32_t>(std::lround(a * (1.0f - t) + b * t)) & 0xFF;
    };
    return 0xFF000000u | (channel(16) << 16) | (channel(8) << 8) | channel(0);
}

cv::Scalar bgra(uint32_t argb) {
    return { static_cast<double>(argb & 0xFF), static_cast<double>((argb >> 8) & 0xFF),
        static_cast<double>((argb >> 16) & 0xFF), static_cast<double>((argb >> 24) & 0xFF) };
}

// 注意：形状颜色一律经 bgra() 转成 4 通道 Scalar——直接把 0xAARRGGBB 当整数传给
// cv::rectangle/circle 只会填到第一个通道（alpha 变 0，画出来是透明的）。
void fillRoundedRect(cv::Mat& image, cv::Rect rect, int radius, uint32_t color) {
    const cv::Scalar scalar = bgra(color);
    const int r = std::clamp(radius, 0, (std::min)(rect.width, rect.height) / 2);
    if (r <= 0) {
        cv::rectangle(image, rect, scalar, cv::FILLED);
        return;
    }
    cv::rectangle(image, { rect.x + r, rect.y }, { rect.x + rect.width - r, rect.y + rect.height }, scalar, cv::FILLED);
    cv::rectangle(image, { rect.x, rect.y + r }, { rect.x + rect.width, rect.y + rect.height - r }, scalar, cv::FILLED);
    for (const auto corner : { cv::Point{ rect.x + r, rect.y + r }, cv::Point{ rect.x + rect.width - 1 - r, rect.y + r },
             cv::Point{ rect.x + r, rect.y + rect.height - 1 - r }, cv::Point{ rect.x + rect.width - 1 - r, rect.y + rect.height - 1 - r } })
        cv::circle(image, corner, r, scalar, cv::FILLED, cv::LINE_AA);
}

// 把带透明通道的小图（应用图标）合成到画布上
void blendImage(cv::Mat& target, const cv::Mat& source, int x, int y) {
    if (source.empty() || source.type() != CV_8UC4)
        return;
    for (int row = 0; row < source.rows; ++row) {
        const int targetY = y + row;
        if (targetY < 0 || targetY >= target.rows)
            continue;
        const auto* sourceRow = source.ptr<uint8_t>(row);
        auto* targetRow = target.ptr<uint8_t>(targetY);
        for (int column = 0; column < source.cols; ++column) {
            const int targetX = x + column;
            if (targetX < 0 || targetX >= target.cols)
                continue;
            const int alpha = sourceRow[column * 4 + 3];
            if (alpha == 0)
                continue;
            auto* pixel = targetRow + static_cast<size_t>(targetX) * 4;
            if (alpha == 255)
                std::copy_n(sourceRow + column * 4, 4, pixel);
            else
                for (int c = 0; c < 3; ++c)
                    pixel[c] = static_cast<uint8_t>((sourceRow[column * 4 + c] * alpha + pixel[c] * (255 - alpha) + 127) / 255);
        }
    }
}

cv::Mat loadAppIcon(int pixelSize) {
    static const cv::Mat original = [] {
        const auto resource = jarkUtils::GetResource(IDB_PNG_ABOUT_ICON, L"PNG");
        if (!resource.size || !resource.ptr) return cv::Mat{};
        const cv::Mat encoded(1, static_cast<int>(resource.size), CV_8UC1, const_cast<uint8_t*>(resource.ptr));
        cv::Mat icon = cv::imdecode(encoded, cv::IMREAD_UNCHANGED);
        if (!icon.empty() && icon.type() != CV_8UC4)
            cv::cvtColor(icon, icon, icon.channels() == 3 ? cv::COLOR_BGR2BGRA : cv::COLOR_GRAY2BGRA);
        return icon;
    }();
    if (original.empty() || original.cols == pixelSize) return original;
    cv::Mat icon;
    cv::resize(original, icon, { pixelSize, pixelSize }, 0, 0, cv::INTER_AREA);
    return icon;
}

// 在 UTF-8 码点边界二分，避免长路径逐字重测整行。
std::string elideText(TextRenderer& text, const std::string& value, int maxWidth, bool left) {
    if (maxWidth <= 0 || text.measure(value.c_str()).width <= maxWidth) return value;
    std::vector<size_t> offsets{ 0 };
    for (size_t i = 1; i < value.size(); ++i)
        if ((static_cast<uint8_t>(value[i]) & 0xC0) != 0x80) offsets.push_back(i);
    offsets.push_back(value.size());
    const size_t count = offsets.size() - 1;
    size_t low = 0, high = count;
    const auto shown = [&](size_t kept) {
        return left ? "…" + value.substr(offsets[count - kept]) : value.substr(0, offsets[kept]) + "…";
    };
    while (low < high) {
        const size_t middle = low + (high - low + 1) / 2;
        if (text.measure(shown(middle).c_str()).width <= maxWidth) low = middle;
        else high = middle - 1;
    }
    return shown(low);
}
std::string elideRight(TextRenderer& text, std::string value, int maxWidth) {
    return elideText(text, value, maxWidth, false);
}
std::string elideLeft(TextRenderer& text, std::string value, int maxWidth) {
    return elideText(text, value, maxWidth, true);
}

// 占位界面专用的文字绘制实例（字体数据与其它实例共享，见 TextRenderer）
TextRenderer& screenText() {
    static TextRenderer renderer;
    renderer.setLineGap(0.22f);
    return renderer;
}

// 按当前主题取色，并以逻辑像素为单位推进布局
struct ScreenContext {
    cv::Mat canvas;
    TextRenderer* text = nullptr;
    float scale = 1.0f;
    uint32_t bg = 0, fg = 0, muted = 0, tag = 0, accent = 0;
    int centerX = 0;
    int y = 0;

    int px(float logical) const { return static_cast<int>(std::lround(logical * scale)); }
    int width() const { return canvas.cols; }
    int height() const { return canvas.rows; }

    void gap(float logical) { y += px(logical); }

    // 居中一行（超出宽度先省略）；返回实际占用高度
    int centerLine(const std::string& value, float fontLogical, uint32_t color, float maxWidthLogical) {
        if (value.empty())
            return 0;
        text->setSize(px(fontLogical));
        const int maxWidth = px(maxWidthLogical);
        const std::string shown = elideRight(*text, value, maxWidth);
        const cv::Size measured = text->measure(shown.c_str());
        text->putAlignCenter(canvas, { 0, y, width(), measured.height }, shown.c_str(), color);
        y += measured.height;
        return measured.height;
    }
};

ScreenContext makeContext(PlaceholderKind kind, cv::Size size, float scale) {
    const bool dark = GlobalVar::isCurrentUIDarkMode;
    const auto& theme = GlobalVar::currentTheme;

    ScreenContext context;
    context.scale = scale;
    context.bg = theme.BG;
    context.fg = theme.FG;
    context.muted = mixColor(theme.FG, theme.BG, 0.45f);
    context.tag = theme.BG_TAG;
    context.accent = dark ? kErrorAccentDeep : kErrorAccentLight;
    context.canvas = cv::Mat(size, CV_8UC4, bgra(theme.BG));
    context.text = &screenText();
    context.centerX = size.width / 2;
    return context;
}

// 渲染与点击区共用同一尺寸/DPI 钳制，避免极小窗下点击区与绘制错位。
void normalizeScreenParams(cv::Size& size, float& scale) noexcept {
    size.width = (std::max)(size.width, 32);
    size.height = (std::max)(size.height, 32);
    scale = std::isfinite(scale) ? std::clamp(scale, 0.5f, 4.0f) : 1.0f;
}

// 主页布局度量：renderHome 与 homeButtonRect 共用同一套数字，保证按钮绘制与命中一致
int logicalPx(float logical, float scale) {
    return static_cast<int>(std::lround(logical * scale));
}

struct HomeMetrics {
    int iconSize = 0;
    int titleHeight = 0;
    int versionHeight = 0;
    int buttonWidth = 0;
    int buttonHeight = 0;
    int contentTop = 0;
};

HomeMetrics homeMetrics(cv::Size size, float scale) {
    TextRenderer& text = screenText();
    HomeMetrics metrics;
    metrics.iconSize = logicalPx(84, scale);
    text.setSize(logicalPx(38, scale));
    metrics.titleHeight = text.lineHeight();
    text.setSize(logicalPx(16, scale));
    metrics.versionHeight = text.lineHeight();
    metrics.buttonWidth = logicalPx(220, scale);
    metrics.buttonHeight = logicalPx(54, scale);

    const int total = metrics.iconSize + logicalPx(16, scale) + metrics.titleHeight + logicalPx(2, scale) +
        metrics.versionHeight + logicalPx(34, scale) + metrics.buttonHeight;
    metrics.contentTop = (std::max)(logicalPx(20, scale), (size.height - total) / 2);
    return metrics;
}

// 主页：图标 + 名称/版本 + 「打开图片」按钮（按钮状态由 interaction 决定：0 普通 / 1 悬停 / 2 按下）
cv::Mat renderHome(cv::Size size, float scale, int interaction) {
    auto context = makeContext(PlaceholderKind::Home, size, scale);
    const auto metrics = homeMetrics(size, scale);
    const bool dark = GlobalVar::isCurrentUIDarkMode;

    int y = metrics.contentTop;
    if (const cv::Mat icon = loadAppIcon(metrics.iconSize); !icon.empty()) {
        blendImage(context.canvas, icon, context.centerX - icon.cols / 2, y);
        y += metrics.iconSize;
    }

    y += logicalPx(16, scale);
    context.text->setSize(logicalPx(38, scale));
    context.text->putAlignCenter(context.canvas, { 0, y, context.width(), metrics.titleHeight }, "JarkViewer", context.fg);
    y += metrics.titleHeight + logicalPx(2, scale);
    context.text->setSize(logicalPx(16, scale));
    const std::string version = jarkUtils::wstringToUtf8(appVersion);
    context.text->putAlignCenter(context.canvas, { 0, y, context.width(), metrics.versionHeight },
        version.c_str(), context.muted);
    y += metrics.versionHeight + logicalPx(34, scale);

    // 主按钮：底色用主题选中色，悬停/按下时向文字色靠拢；文字取与之反差的一侧
    const cv::Rect button = homeButtonRect(size, scale);
    uint32_t fill = GlobalVar::currentTheme.CHECK;
    if (interaction == 1)
        fill = mixColor(fill, context.fg, 0.18f);
    else if (interaction >= 2)
        fill = mixColor(fill, context.fg, 0.32f);
    fillRoundedRect(context.canvas, button, logicalPx(12, scale), fill);
    context.text->setSize(logicalPx(22, scale));
    context.text->putAlignCenter(context.canvas, button, getUIString(kStrOpenImage),
        dark ? 0xFFF6F8FE : 0xFF1A1B1F);
    return context.canvas;
}

// 音频画面的布局度量：renderAudio（画底板与文字）与 audioSpectrumRect（播放器往上画条）
// 共用同一套数字，保证条正好落在底板里
constexpr float kAudioPanelWidth = 360.0f;
constexpr float kAudioPanelHeight = 130.0f;
constexpr int kAudioPanelPadding = 12; // 条与底板内边距（逻辑像素）

struct AudioMetrics {
    cv::Rect panel{};
    cv::Rect cover{};
    int contentTop = 0;
    int textGap = 0;
};

AudioMetrics audioMetrics(cv::Size size, float scale) {
    TextRenderer& text = screenText();
    const auto lineHeightOf = [&](float fontLogical) {
        text.setSize(logicalPx(fontLogical, scale));
        return text.lineHeight();
    };

    AudioMetrics metrics;
    const int margin = logicalPx(16, scale);
    const int available = (std::max)(1, size.height - logicalPx(50, scale) - margin * 2);
    metrics.textGap = logicalPx(16, scale);
    const int textHeight = metrics.textGap + lineHeightOf(22) + logicalPx(6, scale) + lineHeightOf(14);
    const int visualHeight = (std::max)(1, available - textHeight);
    const int panelWidth = (std::max)(1, (std::min)(logicalPx(kAudioPanelWidth, scale), size.width - margin * 2));
    const int coverGap = logicalPx(16, scale);
    const int panelHeight = (std::max)(logicalPx(28, scale),
        (std::min)(logicalPx(kAudioPanelHeight, scale), visualHeight / 3));
    const int diameter = (std::max)(1, (std::min)({ logicalPx(240, scale), panelWidth,
        visualHeight - panelHeight - coverGap }));
    const int total = textHeight + panelHeight + diameter + coverGap;
    metrics.contentTop = (std::max)(margin, margin + (available - total) / 2);
    metrics.cover = { size.width / 2 - diameter / 2, metrics.contentTop, diameter, diameter };
    metrics.panel = { size.width / 2 - panelWidth / 2,
        metrics.contentTop + diameter + coverGap, panelWidth, panelHeight };
    return metrics;
}

// 播放器里的纯音频文件：频谱底板 + 文件名 + 路径。
// 音频文件没有画面可画，窗口又不能空着（否则只剩标题栏和鼠标悬停才出现的条带）。
//
// 底板是**静的**（带指纹的缓存位图），跟着声音跳的条由 `VideoPlayerApp` 按节拍经 ImGui
// 叠加 `AudioSpectrumAnalyzer` 的电平——画面一半静态一半逐帧，重画整幅
// InfoScreen（含文字排版）没有必要。
cv::Mat renderAudio(const std::wstring& detail, cv::Size size, float scale) {
    auto context = makeContext(PlaceholderKind::Audio, size, scale);
    const auto metrics = audioMetrics(size, scale);

    const std::string path = jarkUtils::wstringToUtf8(detail);
    const std::string fileName = path.empty() ? std::string()
        : jarkUtils::wstringToUtf8(std::filesystem::path(detail).filename().wstring());

    // 底板：圆角矩形 + 主题的标签底色（比背景亮一档，条压在上面看得清）
    fillRoundedRect(context.canvas, metrics.panel, context.px(14), context.tag);

    context.y = metrics.panel.y + metrics.panel.height;
    const float widthLogical = static_cast<float>(size.width) / scale;
    context.y += metrics.textGap;
    if (!fileName.empty())
        context.centerLine(fileName, 22, context.fg, widthLogical - 160.0f);
    context.gap(6);
    if (!path.empty()) {
        context.text->setSize(context.px(14));
        const std::string shown = elideLeft(*context.text, path, context.px(widthLogical - 160.0f));
        const cv::Size measured = context.text->measure(shown.c_str());
        context.text->putAlignCenter(context.canvas, { 0, context.y, context.width(), measured.height },
            shown.c_str(), context.muted);
    }
    return context.canvas;
}

// 排除失败页：警示徽章 + 标题/原因 + 文件名与路径 + 当前支持的格式清单
cv::Mat renderError(PlaceholderKind kind, const std::wstring& detail, cv::Size size, float scale, bool mediaError) {
    auto context = makeContext(kind, size, scale);
    const float widthLogical = static_cast<float>(size.width) / scale;
    const bool dark = GlobalVar::isCurrentUIDarkMode;

    const std::string path = jarkUtils::wstringToUtf8(detail);
    const std::string fileName = path.empty() ? std::string()
        : jarkUtils::wstringToUtf8(std::filesystem::path(detail).filename().wstring());

    std::string title = getUIString(kind == PlaceholderKind::UnsupportedFormat ? kStrErrorUnsupported :
        (kind == PlaceholderKind::FileMissing ? kStrErrorMissing : kStrErrorDecode));
    std::string reason = getUIString(kind == PlaceholderKind::UnsupportedFormat ? kStrReasonUnsupported :
        (kind == PlaceholderKind::FileMissing ? kStrReasonMissing : kStrReasonDecode));
    if (mediaError && kind == PlaceholderKind::DecodeFailed) {
        title = getUIString(kStrMediaDecodeFailed);
        reason = getUIString(kStrMediaDecodeReason);
    }
    if (kind == PlaceholderKind::UnsupportedFormat && !detail.empty()) {
        auto extension = jarkUtils::wstringToUtf8(std::filesystem::path(detail).extension().wstring());
        if (!extension.empty() && extension.size() <= 16)
            reason += std::format(" (*{})", extension);
    }

    std::string common, video, raw;
    if (!mediaError) {
        const auto join = [](const std::unordered_set<std::wstring_view>& set) {
            std::vector<std::wstring> sorted(set.begin(), set.end());
            std::sort(sorted.begin(), sorted.end());
            std::string joined;
            for (const auto& item : sorted) {
                joined += jarkUtils::wstringToUtf8(item);
                joined += ' ';
            }
            if (!joined.empty())
                joined.pop_back();
            return joined;
        };
        common = std::format("{}：{}", getUIString(kStrFormatsCommon), join(ImageDatabase::supportExt));
        raw = std::format("RAW：{}", join(ImageDatabase::supportRaw));
        video = std::format("{}：{}", getUIString(kStrFormatsVideo), join(ImageDatabase::videoExt));
    }

    // 格式清单按与 putAlignLeft 相同的真实折行逻辑计算行数，避免粗估偏小裁切末尾格式名；
    // 窗口缩窄至 <=140 逻辑像素时下限夹取到 1，避免极窄宽度异常。
    context.text->setSize(context.px(15));
    const int blockWidth = (std::max)(1, context.px((std::min)(860.0f, widthLogical - 140.0f)));
    const int blockLineHeight = context.text->lineHeight();
    struct FormatBlock {
        const std::string* text;
        int lines = 1;
        int height = 0;
    };
    std::vector<FormatBlock> blocks;
    for (const std::string* block : { &common, &raw, &video }) {
        if (block->empty())
            continue;
        const int lineCount = context.text->wrappedLineCount(block->c_str(), blockWidth);
        FormatBlock item{ block, lineCount };
        item.height = item.lines * blockLineHeight;
        blocks.push_back(item);
    }

    const auto lineHeightOf = [&](float fontLogical) {
        context.text->setSize(context.px(fontLogical));
        return context.text->lineHeight();
    };
    int total = context.px(86) + context.px(16) + lineHeightOf(30) + context.px(12) + lineHeightOf(19) +
        context.px(10) + lineHeightOf(22) + context.px(4) + lineHeightOf(14);
    if (!mediaError)
        total += context.px(24) + context.px(1) + context.px(20) + lineHeightOf(15) + context.px(10) + context.px(8);
    for (const auto& block : blocks)
        total += block.height + context.px(8);
    context.y = (std::max)(context.px(20), (context.height() - total) / 2);

    // 警示徽章：圆形描边 + 感叹号
    {
        const int radius = context.px(43);
        const int thickness = (std::max)(2, context.px(3.0f));
        const cv::Point center{ context.centerX, context.y + radius };
        cv::circle(context.canvas, center, radius, bgra(context.accent), thickness, cv::LINE_AA);
        const int barWidth = context.px(9);
        const int barHeight = context.px(30);
        fillRoundedRect(context.canvas, { center.x - barWidth / 2, center.y - context.px(17), barWidth, barHeight },
            barWidth / 2, context.accent);
        cv::circle(context.canvas, { center.x, center.y + context.px(23) }, context.px(5), bgra(context.accent), cv::FILLED, cv::LINE_AA);
        context.y += radius * 2;
    }
    context.gap(16);
    context.centerLine(title, 30, context.fg, widthLogical - 160.0f);
    context.gap(12);
    context.centerLine(reason, 19, context.muted, widthLogical - 160.0f);
    context.gap(10);
    if (!fileName.empty())
        context.centerLine(fileName, 22, context.fg, widthLogical - 160.0f);
    if (!path.empty()) {
        context.text->setSize(context.px(14));
        const std::string shown = elideLeft(*context.text, path, context.px(widthLogical - 160.0f));
        const cv::Size measured = context.text->measure(shown.c_str());
        context.text->putAlignCenter(context.canvas, { 0, context.y, context.width(), measured.height }, shown.c_str(), context.muted);
        context.y += measured.height;
    }
    if (mediaError)
        return context.canvas; // 播放器错误页无需看图格式清单。
    context.gap(24);

    // 分隔线
    {
        const int thickness = (std::max)(1, context.px(1.0f));
        cv::line(context.canvas, { context.centerX - context.px(280), context.y },
            { context.centerX + context.px(280), context.y }, bgra(context.tag), thickness, cv::LINE_AA);
        context.y += thickness;
    }
    context.gap(20);
    context.centerLine(getUIString(kStrFormatsTitle), 15, context.muted, widthLogical - 100.0f);
    context.gap(10);

    // 支持的格式清单：直接读扩展名集合，永远与解码能力一致
    {
        context.text->setSize(context.px(15));
        const int blockX = context.centerX - blockWidth / 2;
        for (const auto& block : blocks) {
            context.text->putAlignLeft(context.canvas,
                { blockX, context.y, blockWidth, block.height }, block.text->c_str(), context.muted);
            context.y += block.height;
            context.gap(8);
        }
    }
    return context.canvas;
}

} // namespace

uint64_t infoScreenStamp(cv::Size size, float scale, int interaction) {
    uint64_t hash = 14695981039346656037ull;
    const auto mix = [&hash](uint64_t value) { hash = (hash ^ value) * 1099511628211ull; };
    mix(static_cast<uint32_t>(size.width));
    mix(static_cast<uint32_t>(size.height));
    mix(static_cast<uint32_t>(std::lround(scale * 100.0f)));
    mix(GlobalVar::settingParameter.UI_LANG);
    mix(GlobalVar::isCurrentUIDarkMode ? 1u : 2u);
    mix(static_cast<uint32_t>(interaction)); // 主页"打开图片"按钮的悬停/按下状态
    return hash;
}

cv::Rect homeButtonRect(cv::Size size, float scale) {
    normalizeScreenParams(size, scale);
    const auto metrics = homeMetrics(size, scale);
    const int y = metrics.contentTop + metrics.iconSize + logicalPx(16, scale) + metrics.titleHeight +
        logicalPx(2, scale) + metrics.versionHeight + logicalPx(34, scale);
    return { size.width / 2 - metrics.buttonWidth / 2, y, metrics.buttonWidth, metrics.buttonHeight };
}

cv::Rect audioSpectrumRect(cv::Size size, float scale) {
    normalizeScreenParams(size, scale);
    const auto metrics = audioMetrics(size, scale);
    const int pad = (std::min)({ logicalPx(kAudioPanelPadding, scale),
        (std::max)(0, (metrics.panel.width - 1) / 2), (std::max)(0, (metrics.panel.height - 1) / 2) });
    return { metrics.panel.x + pad, metrics.panel.y + pad,
        (std::max)(1, metrics.panel.width - pad * 2), (std::max)(1, metrics.panel.height - pad * 2) };
}

cv::Rect audioCoverRect(cv::Size size, float scale) {
    normalizeScreenParams(size, scale);
    return audioMetrics(size, scale).cover;
}

cv::Mat renderInfoScreen(PlaceholderKind kind, const std::wstring& detail, cv::Size size, float scale,
    int interaction, bool mediaError) {
    if (kind == PlaceholderKind::None)
        return {};

    normalizeScreenParams(size, scale);

    if (kind == PlaceholderKind::Home)
        return renderHome(size, scale, interaction);
    if (kind == PlaceholderKind::Audio)
        return renderAudio(detail, size, scale);
    return renderError(kind, detail, size, scale, mediaError);
}

const char* placeholderName(PlaceholderKind kind) {
    switch (kind) {
    case PlaceholderKind::Home: return "home";
    case PlaceholderKind::UnsupportedFormat: return "unsupported";
    case PlaceholderKind::DecodeFailed: return "decode-failed";
    case PlaceholderKind::FileMissing: return "missing";
    case PlaceholderKind::Audio: return "audio";
    default: return "";
    }
}

} // namespace jark
