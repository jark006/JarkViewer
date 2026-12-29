#include "jarkUtils.h"
#include "Localization.h"
#include "exifParse.h"
#include "AiPrompt.h"


namespace {

    bool isUserCommentTag(const std::string& tagName) {
        return tagName.find("UserComment") != std::string::npos || tagName.ends_with("0x9286");
    }

    // 粗略判断一段 UTF-16 解出来的文本"像不像话"：可打印 ASCII 加分；控制字符、
    // 以及"低字节为 0"的高位字符（典型的字节序判反——ASCII 文本会被解成 0xXX00 形状的汉字）扣分
    int64_t textPlausibility(std::span<const uint8_t> bytes, bool bigEndian) {
        int64_t score = 0;
        for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
            const wchar_t c = static_cast<wchar_t>(bigEndian ? (bytes[i] << 8) | bytes[i + 1] : bytes[i] | (bytes[i + 1] << 8));
            if (c == L'\t' || c == L'\r' || c == L'\n')
                ++score;
            else if (c < 0x20 || (c >= 0x7F && c < 0xA0))
                score -= 6;
            else if (c < 0x7F)
                score += 2;
            else if (c <= 0xFFFF && (c & 0xFF) == 0)
                score -= 4;
            else
                ++score;
        }
        return score;
    }

    std::wstring decodeUtf16(std::span<const uint8_t> bytes, bool bigEndian) {
        std::wstring text;
        text.reserve(bytes.size() / 2);
        for (size_t i = 0; i + 1 < bytes.size(); i += 2) {
            const uint16_t unit = bigEndian
                ? static_cast<uint16_t>((bytes[i] << 8) | bytes[i + 1])
                : static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8));
            text.push_back(static_cast<wchar_t>(unit));
        }
        return text;
    }

    // 正文看起来是不是 UTF-16：偶数长度，且某一奇偶位置大量出现 0x00
    bool looksLikeUtf16(std::span<const uint8_t> body) {
        if (body.size() < 4 || (body.size() % 2) != 0)
            return false;

        size_t evenZeros = 0;
        size_t oddZeros = 0;
        for (size_t i = 0; i + 1 < body.size(); i += 2) {
            if (body[i] == 0) ++evenZeros;
            if (body[i + 1] == 0) ++oddZeros;
        }
        const size_t pairs = body.size() / 2;
        return (evenZeros * 10 >= pairs * 3) != (oddZeros * 10 >= pairs * 3);
    }

    // UTF-16 转 UTF-8。UserComment 的 UNICODE 正文**不强制带 BOM**：写入器有的大端、
    // 有的小端（实测 Exiv2 回吐的多为小端），只按固定端序解会把 ASCII 提示词整段解成汉字
    // （"hyperdetailed" 会变成"栀礀瀀攀爀"）。先认 BOM；没有 BOM 就在字节视图上比较两种端序、
    // 按"哪种更像话"定，难分伯仲时用文件自己的字节序（preferredBigEndian）。
    std::string utf16ToUtf8(std::span<const uint8_t> bytes, bool preferredBigEndian) {
        if (bytes.size() < 2)
            return {};

        bool bigEndian = preferredBigEndian;
        if (bytes[0] == 0xFF && bytes[1] == 0xFE) {
            bigEndian = false;
            bytes = bytes.subspan(2);
        }
        else if (bytes[0] == 0xFE && bytes[1] == 0xFF) {
            bigEndian = true;
            bytes = bytes.subspan(2);
        }
        else {
            const int64_t bigScore = textPlausibility(bytes, true);
            const int64_t littleScore = textPlausibility(bytes, false);
            if (std::abs(bigScore - littleScore) >= 8)
                bigEndian = bigScore > littleScore;
        }

        return jarkUtils::wstringToUtf8(decodeUtf16(bytes, bigEndian));
    }

    // 解析 Exif UserComment：8 字节字符集前缀 + 正文（ASCII / UNICODE / JIS）
    // 注：Exiv2 回吐的字节序不一定与文件 TIFF 头一致（实测 'II' 文件也可能拿到小端），
    // 所以正文的端序交给 utf16ToUtf8 自己判断，这里只把文件字节序当兜底偏好。
    std::string decodeUserCommentValue(const Exiv2::Value& value, Exiv2::ByteOrder byteOrder) {
        constexpr size_t kMaxCommentBytes = 16ULL << 20;
        auto clonedValue = value.clone();
        const size_t size = clonedValue ? clonedValue->size() : 0;
        if (size == 0 || size > kMaxCommentBytes)
            return {};

        std::vector<uint8_t> buffer(size);
        clonedValue->copy(buffer.data(), byteOrder);

        // 有的写入器用 8 个 0 表示"未指定字符集"，或在正文前后补 0 对齐，
        // 统一去掉首尾的 0 字符（Exif 的 UNDEFINED 正文里 0 不承载信息）
        const auto trimNuls = [](std::string text) {
            const size_t begin = text.find_first_not_of('\0');
            if (begin == std::string::npos)
                return std::string();
            return text.substr(begin, text.find_last_not_of('\0') - begin + 1);
        };

        std::span<const uint8_t> body(buffer);
        const bool preferBigEndian = byteOrder != Exiv2::ByteOrder::littleEndian;

        if (body.size() >= 8 && std::memcmp(body.data(), "UNICODE\0", 8) == 0)
            return trimNuls(utf16ToUtf8(body.subspan(8), preferBigEndian));

        if (body.size() >= 8 && (std::memcmp(body.data(), "ASCII\0\0\0", 8) == 0 ||
            std::memcmp(body.data(), "JIS\0\0\0\0\0", 8) == 0)) {
            body = body.subspan(8);
        }

        std::string text(reinterpret_cast<const char*>(body.data()), body.size());
        // 没有字符集前缀时正文也可能是 UTF-16（个别写入器不写前缀）：只有按单字节
        // 读出来确实坏掉（中段出现 0x00）才改按 UTF-16 解，正常 ASCII/UTF-8 不受影响
        if (text.find('\0') != std::string::npos && looksLikeUtf16(body))
            return trimNuls(utf16ToUtf8(body, preferBigEndian));

        return trimNuls(std::move(text));
    }

} // namespace

std::string ExifParse::getSimpleInfo(wstring_view path, int width, int height, const uint8_t* buf, size_t fileSize) {
    return (path.ends_with(L".ico") || width == 0 || height == 0) ?
        std::format("{}: {}\n{}: {}\n",
            getUIString(UIStringId::Path), jarkUtils::wstringToUtf8(path), getUIString(UIStringId::ImageFileSize), jarkUtils::size2Str(fileSize)) :
        std::format("{}: {}\n{}: {}\n{}: {}x{}",
            getUIString(UIStringId::Path), jarkUtils::wstringToUtf8(path), getUIString(UIStringId::ImageFileSize), jarkUtils::size2Str(fileSize), getUIString(UIStringId::Resolution), width, height);
}

std::string ExifParse::handleMathDiv(std::string_view str) {
    if (str.empty())
        return "";

    // 处理可能的前导负号，并确定数字部分的起始位置
    bool negative = false;
    size_t pos = 0;
    if (str[0] == '-') {
        negative = true;
        pos = 1;
        if (str.size() == 1)   // 单独的“-”无效
            return "";
    }

    // 遍历字符：只允许数字和恰好一个'/'，'/'前后都必须有数字
    size_t slashPos = std::string_view::npos;
    for (size_t i = pos; i < str.size(); ++i) {
        char c = str[i];
        if (c >= '0' && c <= '9') {
            continue;
        }
        else if (c == '/') {
            if (slashPos == std::string_view::npos) {
                slashPos = i;
            }
            else {            // 出现第二个'/'，非法
                return "";
            }
        }
        else {                // 非法字符
            return "";
        }
    }

    // 必须恰好有一个'/'，且分子和分母均非空
    if (slashPos == std::string_view::npos ||
        slashPos == pos || slashPos == str.size() - 1) {
        return "";
    }

    // 解析分子和分母
    try {
        long long numerator = std::stoll(std::string(str.substr(pos, slashPos - pos)));
        long long denominator = std::stoll(std::string(str.substr(slashPos + 1)));

        if (denominator == 0)
            return "";

        double value = static_cast<double>(numerator) / denominator;
        if (negative)
            value = -value;      // 仅应用一次负号

        std::string result = std::format("{:.2f}", value);
        if (result.size() >= 3 && result.compare(result.size() - 3, 3, ".00") == 0) {
            result.erase(result.size() - 3);
        }
        return result;
    }
    catch (const std::exception&) {
        return "";
    }
}

// 从 JPEG 字节流反推编码质量：找 DQT 段的 8 位亮度量化表，与 IJG 标准表逐项比对。
// 质量与量化表一一对应（质量 <50 时表按 5000/Q 放大、>50 时按 (200-2Q) 缩小），
// 反推值是近似（有些编码器会微调表），界面按"约 N"展示。
int ExifParse::jpegQualityFromBytes(std::span<const uint8_t> buf) {
    // IJG 标准亮度量化表（自然行序，对应质量 50）
    static constexpr uint8_t standardLuminance[64] = {
        16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
        14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
        18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
        49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99
    };
    // JPEG DQT 段以 Zigzag 顺序存放 64 项量化值，需映射到自然行序下标。
    static constexpr uint8_t kZigzagToNatural[64] = {
         0,  1,  8, 16,  9,  2,  3, 10,
        17, 24, 32, 25, 18, 11,  4,  5,
        12, 19, 26, 33, 40, 48, 41, 34,
        27, 20, 13,  6,  7, 14, 21, 28,
        35, 42, 49, 56, 57, 50, 43, 36,
        29, 22, 15, 23, 30, 37, 44, 51,
        58, 59, 52, 45, 38, 31, 39, 46,
        53, 60, 61, 54, 47, 55, 62, 63
    };

    if (buf.size() < 4 || buf[0] != 0xFF || buf[1] != 0xD8)
        return 0;

    size_t pos = 2;
    while (pos + 4 <= buf.size()) {
        if (buf[pos] != 0xFF) {
            ++pos; // 段间的填充字节
            continue;
        }

        const uint8_t marker = buf[pos + 1];
        if (marker == 0xFF) {
            ++pos;
            continue;
        }
        if (marker == 0x00 || marker == 0x01 || marker == 0xD8 ||
            (marker >= 0xD0 && marker <= 0xD7)) { // 无长度字段的标记
            pos += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) // 压缩数据开始/图像结束，之后没有新段
            break;

        const size_t length = (size_t(buf[pos + 2]) << 8) | buf[pos + 3];
        if (length < 2 || pos + 2 + length > buf.size())
            break;

        if (marker == 0xDB) { // DQT：一个或多个量化表
            size_t p = pos + 4;
            const size_t end = pos + 2 + length;
            while (p < end) {
                const uint8_t tableInfo = buf[p++];
                const size_t tableBytes = (tableInfo >> 4 ? size_t{ 2 } : size_t{ 1 }) * 64;
                if (p + tableBytes > end)
                    break;
                if ((tableInfo & 0x0F) == 0 && (tableInfo >> 4) == 0) { // 8 位亮度表
                    double sum = 0.0;
                    for (int i = 0; i < 64; ++i)
                        sum += static_cast<double>(buf[p + i]) / standardLuminance[kZigzagToNatural[i]];
                    const double scale = sum / 64.0;
                    if (scale <= 0.0)
                        return 0;
                    const int quality = scale <= 1.0
                        ? static_cast<int>(std::lround(100.0 - scale * 50.0))
                        : static_cast<int>(std::lround(50.0 / scale));
                    return (std::clamp)(quality, 1, 100);
                }
                p += tableBytes;
            }
        }

        pos = pos + 2 + length;
    }
    return 0;
}

namespace {

    // 解析 Exiv2 输出的分数文本（当前版本是空格分隔的"10 600"，也兼容"10/600"与纯数字）
    bool parseExifFraction(std::string_view text, double& value) {
        while (!text.empty() && text.front() == ' ')
            text.remove_prefix(1);
        while (!text.empty() && text.back() == ' ')
            text.remove_suffix(1);
        if (text.empty())
            return false;

        const size_t separator = text.find_first_of(" /");
        try {
            if (separator == std::string_view::npos) {
                value = std::stod(std::string(text));
                return std::isfinite(value);
            }
            const double numerator = std::stod(std::string(text.substr(0, separator)));
            const double denominator = std::stod(std::string(text.substr(separator + 1)));
            if (!std::isfinite(numerator) || !std::isfinite(denominator) || denominator == 0.0)
                return false;
            value = numerator / denominator;
            return std::isfinite(value);
        }
        catch (const std::exception&) {
            return false;
        }
    }

    // 按 UTF-8 码点边界安全截断至 <= maxBytes，避免劈裂多字节中文字符。
    std::string truncateUtf8(std::string_view text, size_t maxBytes) {
        if (text.size() <= maxBytes)
            return std::string(text);
        size_t end = maxBytes;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u)
            --end;
        if (end < text.size()) {
            const unsigned char lead = static_cast<unsigned char>(text[end]);
            size_t seqLen = 1;
            if ((lead & 0xE0u) == 0xC0u) seqLen = 2;
            else if ((lead & 0xF0u) == 0xE0u) seqLen = 3;
            else if ((lead & 0xF8u) == 0xF0u) seqLen = 4;
            if (end + seqLen <= maxBytes)
                end += seqLen;
        }
        return std::string(text.substr(0, end));
    }

    // 定点格式化并去掉尾随的 0 与小数点（2.80 -> 2.8、8.0 -> 8）
    std::string trimFixed(double value, int precision) {
        std::string text = std::format("{:.{}f}", value, precision);
        while (text.size() > 1 && text.back() == '0')
            text.pop_back();
        if (!text.empty() && text.back() == '.')
            text.pop_back();
        return text;
    }

    // 摄影习惯的数值写法：曝光时间 1/60 s、光圈 f/2.8、焦距 89.9 mm、曝光补偿 +1/3 EV、
    // ISO 400、方向翻词。按标签号判定（不依赖它落在哪个 IFD），只翻认得的标签；
    // 认不得的返回空串、退回通用显示——厂商私有标签照规范翻会翻出错的词，
    // 而错的词比一个数字更误导人。
    std::string formatExifValue(uint16_t tagId, std::string_view value) {
        switch (tagId) {
        case 0x829A: { // ExposureTime 曝光时间
            double seconds = 0.0;
            if (!parseExifFraction(value, seconds) || seconds <= 1e-9 || seconds > 1e9)
                return {};
            // 相机存进 EXIF 的分数五花八门（尼康把 1/60 秒存成 10/600），
            // 照搬分母会差十倍，按值重算分母；一秒以上写小数
            if (seconds >= 1.0)
                return std::format("{} s", trimFixed(seconds, 1));
            const double inv = 1.0 / seconds;
            if (!std::isfinite(inv) || inv > 1e9)
                return {};
            return std::format("1/{} s", std::llround(inv));
        }
        case 0x829D: { // FNumber 光圈值
            double fNumber = 0.0;
            if (!parseExifFraction(value, fNumber) || fNumber <= 0.0 || fNumber > 1e6)
                return {};
            return std::format("f/{}", trimFixed(fNumber, 1));
        }
        case 0x920A: { // FocalLength 焦距
            double focalLength = 0.0;
            if (!parseExifFraction(value, focalLength) || focalLength <= 0.0 || focalLength > 1e6)
                return {};
            return std::format("{} mm", trimFixed(focalLength, 1));
        }
        case 0x8827:   // ISOSpeedRatings（旧名）
        case 0x8833: { // ISOSpeed
            double iso = 0.0;
            if (!parseExifFraction(value, iso) || iso <= 0.0 || iso > 1e9)
                return {};
            return std::format("ISO {}", std::llround(iso));
        }
        case 0x9204: { // ExposureBiasValue 曝光补偿：保留三分之一档这类常用步进
            double exposureBias = 0.0;
            if (!parseExifFraction(value, exposureBias) || std::abs(exposureBias) > 1e6)
                return {};
            const long long thirds = std::llround(exposureBias * 3.0);
            if (thirds == 0)
                return "0 EV";
            if (thirds % 3 == 0)
                return std::format("{:+d} EV", thirds / 3);
            return std::format("{:+d}/3 EV", thirds);
        }
        case 0x0112: { // Orientation 方向
            double orientation = 0.0;
            if (!parseExifFraction(value, orientation) || orientation < 1.0 || orientation > 8.0)
                return {};
            switch (std::llround(orientation)) {
            case 1: return getUIString(UIStringId::Normal); // 正常
            case 3: return getUIString(UIStringId::Rotate180); // 旋转180°
            case 6: return getUIString(UIStringId::Rotate90Clockwise); // 顺时针旋转90°
            case 8: return getUIString(UIStringId::Rotate90Counterclockwise); // 逆时针旋转90°
            default: return {};              // 镜像等少见值保持数字
            }
        }
        case 0xA001: { // ColorSpace 色彩空间（sRGB / Adobe RGB 是专名，不翻译）
            if (value == "1")
                return "sRGB";
            if (value == "2")
                return "Adobe RGB";
            return {};
        }
        default:
            return {};
        }
    }

}

std::string ExifParse::exifDataToString(wstring_view path, const Exiv2::ExifData& exifData, Exiv2::ByteOrder byteOrder) {
    if (exifData.empty()) {
        JARK_LOG("No EXIF data {}", jarkUtils::wstringToUtf8(path));
        return "";
    }

    std::ostringstream oss;
    std::ostringstream ossEnd;

    for (const auto& tag : exifData) {
        const std::string& tagName = tag.key();
        bool toEnd = true;
        std::string translatedTagName;

        const std::string group = tag.groupName();
        if (group.starts_with("SubImage") || group == "Thumbnail") {
            const std::string field = tag.tagName();
            const std::string imageTag = "Exif.Image." + field;
            const char* fieldLabel = exifTagsMap.contains(imageTag) ?
                getUIString(exifTagsMap.at(imageTag)) : field.c_str();
            // 分组与已知字段都随界面语言切换；未知字段保留标准键名。
            if (group.starts_with("SubImage"))
                translatedTagName = std::format("{}{}.{}", getUIString(UIStringId::EXIFSubImage),
                    std::string_view(group).substr(std::string_view("SubImage").size()), fieldLabel);
            else
                translatedTagName = std::format("{}.{}", getUIString(UIStringId::EXIFThumbnail), fieldLabel);
        }
        else {
            toEnd = false;
            translatedTagName = exifTagsMap.contains(tagName) ? getUIString(exifTagsMap.at(tagName)) : tagName;
        }

        std::string tagValue;
        const bool isUserComment = isUserCommentTag(tagName);
        const bool isUnicodeXp = !isUserComment && exifTagsUnicodeStr.contains(tagName);
        if (isUserComment) { // 先识别 UserComment，避免对多 MB 提示词多跑一次 tag.toString() + istringstream
            tagValue = decodeUserCommentValue(tag.value(), byteOrder);
            if (const auto promptText = jark::formatAiPromptText(tagValue); !promptText.empty())
                tagValue = promptText;
        }
        else if (isUnicodeXp) {
            auto tagValueClone = tag.value().clone();
            constexpr size_t kMaxXpTagBytes = 16ULL << 20;
            if (!tagValueClone || tagValueClone->size() == 0 || tagValueClone->size() > kMaxXpTagBytes) {
                tagValue.clear();
            }
            else {
                const size_t byteSize = tagValueClone->size();
                const size_t wcharCount = byteSize / 2;
                vector<WCHAR> buf(wcharCount + 1, 0);
                tagValueClone->copy(reinterpret_cast<uint8_t*>(buf.data()), Exiv2::ByteOrder::littleEndian);
                // XP* 标签按 UTF-16LE 以 L'\0' 结尾；用 wcsnlen 裁剪尾 NUL，避免在元数据文本中嵌入 '\0' 截断后续 EXIF/XMP/AI 提示词。
                const size_t len = wcsnlen(buf.data(), wcharCount);
                tagValue = jarkUtils::wstringToUtf8(wstring_view(buf.data(), len));
            }
        }
        else if (tag.typeId() == Exiv2::TypeId::undefined || tagName == "Exif.Image.XMLPacket") {
            const size_t rawSize = tag.size();
            constexpr size_t kMaxInlineUndefinedBytes = 4096;
            if (rawSize > kMaxInlineUndefinedBytes) {
                // 超大 MakerNote / XMLPacket 避免全量 toString() + istringstream 造成数 MB 临时内存尖峰；
                // 仅在安全上限内取头字节预览或直接输出字节数。
                if (rawSize <= (16ULL << 20)) {
                    std::vector<uint8_t> raw(rawSize);
                    tag.copy(raw.data(), byteOrder);
                    const size_t previewLen = (std::min<size_t>)(raw.size(), 100);
                    std::string asciiPrefix;
                    for (size_t i = 0; i < previewLen && raw[i] >= ' ' && raw[i] <= 126; ++i)
                        asciiPrefix.push_back(static_cast<char>(raw[i]));
                    if (tagName == "Exif.Photo.MakerNote" && asciiPrefix.starts_with("Apple iOS"))
                        tagValue = "Apple IOS";
                    else
                        tagValue = asciiPrefix.empty()
                            ? formatUIString(UIStringId::MetadataValueLength, rawSize)
                            : asciiPrefix + formatUIString(UIStringId::MetadataValueLength, rawSize);
                }
                else {
                    tagValue = formatUIString(UIStringId::MetadataValueLength, rawSize);
                }
            }
            else {
                auto tmp = tag.toString();
                std::istringstream iss(tmp);
                std::string result;
                int number = 0;
                while (result.size() < 128 && (iss >> number)) {
                    if (number < ' ' || number > 127)
                        break;
                    result += static_cast<char>(number);
                }
                tagValue = result.empty() ? tmp : result + " [" + tmp + "]";
            }
        }
        else {
            tagValue = tag.toString();
        }

        if (!isUserComment && !isUnicodeXp) {
            if (tagName == "Exif.GPSInfo.GPSLatitudeRef" || tagName == "Exif.GPSInfo.GPSLongitudeRef") {
                if (tagValue.length() > 0) {
                    switch (tagValue[0])
                    {
                    case 'N':tagValue = getUIString(UIStringId::NorthLatitude); break;
                    case 'S':tagValue = getUIString(UIStringId::SouthLatitude); break;
                    case 'E':tagValue = getUIString(UIStringId::EastLongitude); break;
                    case 'W':tagValue = getUIString(UIStringId::WestLongitude); break;
                    }
                }
            }

            if (tagName == "Exif.Photo.MakerNote") {
                if (tagValue.length() > 0 && tagValue.starts_with("Apple iOS")) {
                    tagValue = "Apple IOS";
                }
            }

            if (tagName == "Exif.GPSInfo.GPSLatitude" || tagName == "Exif.GPSInfo.GPSLongitude") {
                auto firstSpaceIdx = tagValue.find_first_of(' ');
                auto secondSpaceIdx = tagValue.find_last_of(' ');
                if (firstSpaceIdx != string::npos && secondSpaceIdx != string::npos && firstSpaceIdx < secondSpaceIdx) {
                    auto n1 = handleMathDiv(tagValue.substr(0, firstSpaceIdx));
                    auto n2 = handleMathDiv(tagValue.substr(firstSpaceIdx + 1, secondSpaceIdx - firstSpaceIdx - 1));
                    auto n3 = handleMathDiv(tagValue.substr(secondSpaceIdx + 1));
                    tagValue = std::format("{}°{}' {}'' ({})", n1, n2, n3, tagValue);
                }
            }
            else if (tagName == "Exif.GPSInfo.GPSTimeStamp") {
                auto firstSpaceIdx = tagValue.find_first_of(' ');
                auto secondSpaceIdx = tagValue.find_last_of(' ');
                if (firstSpaceIdx != string::npos && secondSpaceIdx != string::npos && firstSpaceIdx < secondSpaceIdx) {
                    auto n1 = handleMathDiv(tagValue.substr(0, firstSpaceIdx));
                    auto n2 = handleMathDiv(tagValue.substr(firstSpaceIdx + 1, secondSpaceIdx - firstSpaceIdx - 1));
                    auto n3 = handleMathDiv(tagValue.substr(secondSpaceIdx + 1));
                    tagValue = std::format("{}:{}:{} ({})", n1, n2, n3, tagValue);
                }
            }
            else if (const std::string formatted = formatExifValue(tag.tag(), tagValue); !formatted.empty()) {
                // 摄影习惯的数值写法（1/60 s / f/2.8 / 89.9 mm / +1/3 EV / ISO 400 / 方向翻词）
                tagValue = formatted;
            }
            else if (2 < tagValue.length() && tagValue.length() < 100) {
                auto res = handleMathDiv(tagValue);
                if (!res.empty())
                    tagValue = std::format("{} ({})", res, tagValue);
            }
        }

        string tmp;
        if (isUserComment)
            tmp = "\n" + translatedTagName + ": " + tagValue; // 可能是一整段提示词，不截断
        else
            tmp = "\n" + translatedTagName + ": " + (tagValue.length() < 100 ? tagValue :
                truncateUtf8(tagValue, 100) + formatUIString(UIStringId::MetadataValueLength, tagValue.length()));

        if (toEnd)ossEnd << tmp;
        else oss << tmp;
    }

    return oss.str() + ossEnd.str();
}

std::string ExifParse::xmpDataToString(wstring_view path, const Exiv2::XmpData& xmpData) {
    if (xmpData.empty()) {
        return "";
    }

    string xmpStr = std::format("\n\n{}:", getUIString(UIStringId::XMPData));
    for (const auto& tag : xmpData) {
        constexpr size_t kMaxMetadataText = 16u << 20;
        constexpr size_t kMaxMetadataValue = 1u << 20;
        if (tag.size() > kMaxMetadataValue || tag.count() > kMaxMetadataValue / 32)
            continue;
        const auto line = "\n" + tag.key() + ": " + tag.value().toString();
        if (line.size() > kMaxMetadataText - xmpStr.size())
            break;
        xmpStr += line;
    }
    return xmpStr;
}

std::string ExifParse::iptcDataToString(wstring_view path, const Exiv2::IptcData& IptcData) {
    if (IptcData.empty()) {
        return "";
    }

    string itpcStr = std::format("\n\n{}:", getUIString(UIStringId::IPTCData));
    for (const auto& tag : IptcData) {
        constexpr size_t kMaxMetadataText = 16u << 20;
        constexpr size_t kMaxMetadataValue = 1u << 20;
        if (tag.size() > kMaxMetadataValue || tag.count() > kMaxMetadataValue / 32)
            continue;
        const auto line = "\n" + tag.key() + ": " + tag.value().toString();
        if (line.size() > kMaxMetadataText - itpcStr.size())
            break;
        itpcStr += line;
    }
    return itpcStr;
}

std::string ExifParse::getExif(wstring_view path, const uint8_t* buf, size_t fileSize) {
    return getExifDetail(path, buf, fileSize).text;
}

ExifParse::Detail ExifParse::getExifDetail(wstring_view path, const uint8_t* buf, size_t fileSize) {
    static std::mutex mtx;

    std::unique_lock<std::mutex> lock(mtx);

    Detail detail;

    try {
        auto image = Exiv2::ImageFactory::open(buf, fileSize);
        image->readMetadata();

        auto exifStr = exifDataToString(path, image->exifData(), image->byteOrder());
        auto xmpStr = xmpDataToString(path, image->xmpData());
        auto iptcStr = iptcDataToString(path, image->iptcData());

        // 方向：直接取结构化字段，不再到文本里搜“方向:”标签再读一个字符
        for (const auto& tag : image->exifData()) {
            if (tag.key() != "Exif.Image.Orientation")
                continue;

            try {
                const int64_t value = tag.toInt64();
                if (value >= 1 && value <= 8)
                    detail.orientation = static_cast<int>(value);
            }
            catch (const std::exception&) {
                detail.orientation = 1; // 非整数值（个别写入器会写字符串），保持默认
            }
            break;
        }

        image.reset(); // Exiv2 对象的销毁也留在同一把锁内。
        lock.unlock();

        // AI 生图提示词：主要来自 PNG 文本块（tEXt/zTXt/iTXt）。
        // JPEG/WebP 的提示词存放在 Exif UserComment 里，已在 exifDataToString() 中
        // 就地按提示词格式渲染，无需在这里再补一次（否则会重复显示）。
        string prompt;
        for (const auto& section : jark::extractAiPrompts(std::span<const uint8_t>(buf, fileSize)))
            prompt += section.text;

        if ((exifStr.length() + xmpStr.length() + iptcStr.length() + prompt.length()) > 0)
            detail.text = std::format("\n\n{}\n{}{}{}{}", getUIString(UIStringId::PressCToCopy), exifStr, xmpStr, iptcStr, prompt);
    }
    catch ([[maybe_unused]] const Exiv2::Error& e) {
        JARK_LOG("Caught Exiv2 exception {}\n{}", jarkUtils::wstringToUtf8(path), e.what());
    }
    catch (const std::exception& e) {
        JARK_LOG("EXIF parse failed: {} {}", jarkUtils::wstringToUtf8(path), e.what());
    }

    return detail;
}

