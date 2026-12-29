#include "PcxDecoder.h"
#include <cstring>
#include <vector>

namespace jark {
// PCX文件头结构
#pragma pack(push, 1)
struct PCXHeader {
    uint8_t manufacturer;      // 固定为0x0A
    uint8_t version;           // 版本号
    uint8_t encoding;          // 编码方式(1=RLE)
    uint8_t bitsPerPixel;      // 每像素位数
    uint16_t xMin, yMin;       // 图像左上角坐标
    uint16_t xMax, yMax;       // 图像右下角坐标
    uint16_t hDpi, vDpi;       // 水平和垂直DPI
    uint8_t colormap[48];      // 16色调色板
    uint8_t reserved;          // 保留字节
    uint8_t numPlanes;         // 颜色平面数
    uint16_t bytesPerLine;     // 每行字节数
    uint16_t paletteInfo;      // 调色板类型
    uint16_t hScreenSize;      // 水平屏幕尺寸
    uint16_t vScreenSize;      // 垂直屏幕尺寸
    uint8_t filler[54];        // 填充到128字节
};
#pragma pack(pop)

// RLE解码函数
static std::vector<uint8_t> decodeRLE(const uint8_t* data, size_t dataSize, size_t expectedSize) {
    std::vector<uint8_t> decoded;
    decoded.reserve(expectedSize);

    size_t pos = 0;
    while (pos < dataSize && decoded.size() < expectedSize) {
        uint8_t byte = data[pos++];

        // 如果高2位为11，表示是RLE编码
        if ((byte & 0xC0) == 0xC0) {
            uint8_t count = byte & 0x3F;  // 重复次数
            if (pos >= dataSize) break;
            uint8_t value = data[pos++];   // 要重复的值

            for (int i = 0; i < count && decoded.size() < expectedSize; i++) {
                decoded.push_back(value);
            }
        }
        else {
            decoded.push_back(byte);
        }
    }

    return decoded;
}

cv::Mat decodePcx(std::span<const uint8_t> buf, size_t maxDecodedBytes, size_t maxPixels) {
    if (buf.size() < sizeof(PCXHeader)) {
        return cv::Mat();
    }

    PCXHeader header;
    std::memcpy(&header, buf.data(), sizeof(PCXHeader));

    // 验证
    if (header.manufacturer != 0x0A || header.encoding > 1) {
        return cv::Mat();
    }

    int width = header.xMax - header.xMin + 1;
    int height = header.yMax - header.yMin + 1;

    if (width <= 0 || height <= 0 || static_cast<size_t>(width) * height > maxPixels) {
        return cv::Mat();
    }

    // 先验证支持的位深/平面数与行跨度，再限制总解码预算，避免 bytesPerLine 越界与超大预分配 OOM
    size_t minBytesPerLine = 0;
    if (header.bitsPerPixel == 8 && (header.numPlanes == 1 || header.numPlanes == 3 || header.numPlanes == 4)) {
        minBytesPerLine = static_cast<size_t>(width);
    }
    else if (header.bitsPerPixel == 1 && header.numPlanes == 1) {
        minBytesPerLine = (static_cast<size_t>(width) + 7u) / 8u;
    }
    else {
        return cv::Mat();
    }

    if (header.bytesPerLine == 0 || static_cast<size_t>(header.bytesPerLine) < minBytesPerLine) {
        return cv::Mat();
    }

    // 解码图像数据
    const uint8_t* imageData = buf.data() + sizeof(PCXHeader);
    size_t imageDataSize = buf.size() - sizeof(PCXHeader);

    // 处理256色调色板(如果存在)：必须基于 imageDataSize 判断，避免 769..896 字节文件造成无符号下溢
    std::vector<cv::Vec3b> palette;
    if (header.bitsPerPixel == 8 && header.numPlanes == 1) {
        if (imageDataSize >= 769 && buf[buf.size() - 769] == 0x0C) {
            imageDataSize -= 769;
            const uint8_t* paletteData = buf.data() + buf.size() - 768;

            for (int i = 0; i < 256; i++) {
                uint8_t r = paletteData[i * 3];
                uint8_t g = paletteData[i * 3 + 1];
                uint8_t b = paletteData[i * 3 + 2];
                palette.push_back(cv::Vec3b(b, g, r));  // OpenCV使用BGR
            }
        }
    }

    // 计算每行总字节数并校验上限与 RLE 理论最大膨胀比（每 2 字节最多展开 63 字节）
    const size_t bytesPerLine = static_cast<size_t>(header.bytesPerLine);
    const size_t bytesPerScanline = bytesPerLine * static_cast<size_t>(header.numPlanes);
    const uint64_t expectedSize64 = static_cast<uint64_t>(bytesPerScanline) * static_cast<uint64_t>(height);
    if (expectedSize64 == 0 || expectedSize64 > maxDecodedBytes ||
        imageDataSize == 0 || (expectedSize64 + 62ULL) / 63ULL > imageDataSize) {
        return cv::Mat();
    }
    const size_t expectedSize = static_cast<size_t>(expectedSize64);

    // RLE解码
    if (header.encoding == 0 && imageDataSize < expectedSize) return {};
    std::vector<uint8_t> decoded = header.encoding == 0
        ? std::vector<uint8_t>(imageData, imageData + expectedSize)
        : decodeRLE(imageData, imageDataSize, expectedSize);

    if (decoded.size() < expectedSize) {
        return cv::Mat();
    }

    cv::Mat result;

    // 根据位深度和平面数处理图像
    if (header.bitsPerPixel == 8 && header.numPlanes == 1) {
        // 256色索引图像
        result = cv::Mat(height, width, CV_8UC3);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerLine;
            for (int x = 0; x < width; x++) {
                uint8_t index = decoded[rowOffset + static_cast<size_t>(x)];
                if (!palette.empty()) {
                    result.at<cv::Vec3b>(y, x) = palette[index];
                }
                else {
                    result.at<cv::Vec3b>(y, x) = cv::Vec3b(index, index, index);
                }
            }
        }
    }
    else if (header.bitsPerPixel == 8 && header.numPlanes == 3) {
        // 24位RGB图像(平面格式)
        result = cv::Mat(height, width, CV_8UC3);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerScanline;
            for (int x = 0; x < width; x++) {
                const size_t ux = static_cast<size_t>(x);
                uint8_t r = decoded[rowOffset + ux];
                uint8_t g = decoded[rowOffset + bytesPerLine + ux];
                uint8_t b = decoded[rowOffset + bytesPerLine * 2u + ux];
                result.at<cv::Vec3b>(y, x) = cv::Vec3b(b, g, r);
            }
        }
    }
    else if (header.bitsPerPixel == 8 && header.numPlanes == 4) {
        // 32位RGBA图像(平面格式)
        result = cv::Mat(height, width, CV_8UC4);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerScanline;
            for (int x = 0; x < width; x++) {
                const size_t ux = static_cast<size_t>(x);
                uint8_t r = decoded[rowOffset + ux];
                uint8_t g = decoded[rowOffset + bytesPerLine + ux];
                uint8_t b = decoded[rowOffset + bytesPerLine * 2u + ux];
                uint8_t a = decoded[rowOffset + bytesPerLine * 3u + ux];
                result.at<cv::Vec4b>(y, x) = cv::Vec4b(b, g, r, a);
            }
        }
    }
    else if (header.bitsPerPixel == 1 && header.numPlanes == 1) {
        // 单色图像
        result = cv::Mat(height, width, CV_8UC1);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerLine;
            for (int x = 0; x < width; x++) {
                const size_t byteIdx = rowOffset + static_cast<size_t>(x / 8);
                int bitIdx = 7 - (x % 8);
                uint8_t pixel = (decoded[byteIdx] >> bitIdx) & 1;
                result.at<uint8_t>(y, x) = pixel ? 255 : 0;
            }
        }
    }

    return result;
}

}
