#include "jarkUtils.h"
#include "HdrImage.h"

#include "lcms2.h"
#include "tinyxml2.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <vector>

namespace jark {
namespace {

namespace tinyxml2 = cv::tinyxml2;

constexpr std::string_view kXmpHeader = "http://ns.adobe.com/xap/1.0/";
constexpr std::string_view kIso21496Header = "urn:iso:std:iso:ts:21496:-1";
constexpr std::string_view kMpfHeader = "MPF";

float srgbToLinearChannel(float c) noexcept {
    c = (std::max)(c, 0.0f);
    return c <= 0.04045f ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

uint16_t readBe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) noexcept {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

uint16_t readU16(const uint8_t* p, bool bigEndian) noexcept {
    return bigEndian ? readBe16(p) : static_cast<uint16_t>(p[0] | (uint16_t(p[1]) << 8));
}

uint32_t readU32(const uint8_t* p, bool bigEndian) noexcept {
    return bigEndian ? readBe32(p)
        : (uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24));
}

bool parseFloatText(const char* text, float& out) noexcept {
    if (!text || !*text)
        return false;
    char* end = nullptr;
    const float value = std::strtof(text, &end);
    if (!end || end == text || !std::isfinite(value))
        return false;
    out = value;
    return true;
}

bool parseBoolText(const char* text, bool& out) noexcept {
    if (!text)
        return false;
    const std::string_view s(text);
    if (s == "True" || s == "true" || s == "1") {
        out = true;
        return true;
    }
    if (s == "False" || s == "false" || s == "0") {
        out = false;
        return true;
    }
    return false;
}

// 从 rdf:Description 读取标量或三通道（rdf:Seq / rdf:li）浮点属性。
bool readHdrgmFloat3(const tinyxml2::XMLElement* desc, const char* name, std::array<float, 3>& out) {
    if (!desc)
        return false;
    if (const char* attr = desc->Attribute(name)) {
        float v = 0.0f;
        if (parseFloatText(attr, v)) {
            out = { v, v, v };
            return true;
        }
    }
    if (const auto* elem = desc->FirstChildElement(name)) {
        if (const char* text = elem->GetText()) {
            float v = 0.0f;
            if (parseFloatText(text, v)) {
                out = { v, v, v };
                return true;
            }
        }
        const auto* seq = elem->FirstChildElement("rdf:Seq");
        if (!seq)
            seq = elem->FirstChildElement("Seq");
        if (seq) {
            std::array<float, 3> vals{};
            int count = 0;
            for (const auto* li = seq->FirstChildElement(); li && count < 3; li = li->NextSiblingElement()) {
                float v = 0.0f;
                if (!parseFloatText(li->GetText(), v))
                    return false;
                vals[count++] = v;
            }
            if (count == 1) {
                out = { vals[0], vals[0], vals[0] };
                return true;
            }
            if (count == 3) {
                out = vals;
                return true;
            }
        }
    }
    return false;
}

bool readHdrgmScalar(const tinyxml2::XMLElement* desc, const char* name, float& out) {
    std::array<float, 3> tmp{};
    if (!readHdrgmFloat3(desc, name, tmp))
        return false;
    out = tmp[0];
    return true;
}

void applyOrientationToMat(int orientation, cv::Mat& img) {
    if (img.empty())
        return;
    switch (orientation) {
    case 2: cv::flip(img, img, 1); break;
    case 3: cv::rotate(img, img, cv::ROTATE_180); break;
    case 4: cv::flip(img, img, 0); break;
    case 5: cv::rotate(img, img, cv::ROTATE_90_CLOCKWISE); cv::flip(img, img, 1); break;
    case 6: cv::rotate(img, img, cv::ROTATE_90_CLOCKWISE); break;
    case 7: cv::rotate(img, img, cv::ROTATE_90_COUNTERCLOCKWISE); cv::flip(img, img, 1); break;
    case 8: cv::rotate(img, img, cv::ROTATE_90_COUNTERCLOCKWISE); break;
    default: break;
    }
}

struct JpegAppSegment {
    uint8_t marker = 0;
    size_t payloadOffset = 0;
    size_t payloadSize = 0;
};

// 遍历单幅 JPEG 的 APP 段直到 SOS，避免扫描压缩熵编码区。
std::vector<JpegAppSegment> scanJpegAppSegments(std::span<const uint8_t> jpeg) {
    std::vector<JpegAppSegment> segments;
    if (jpeg.size() < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8)
        return segments;
    size_t pos = 2;
    while (pos + 2 <= jpeg.size()) {
        while (pos < jpeg.size() && jpeg[pos] == 0xFF)
            ++pos;
        if (pos >= jpeg.size())
            break;
        const uint8_t marker = jpeg[pos++];
        if (marker == 0xDA || marker == 0xD9) // SOS / EOI
            break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
            continue;
        if (pos + 2 > jpeg.size())
            break;
        const uint16_t length = readBe16(jpeg.data() + pos);
        if (length < 2 || pos + length > jpeg.size())
            break;
        if (marker >= 0xE0 && marker <= 0xEF)
            segments.push_back({ marker, pos + 2, static_cast<size_t>(length - 2) });
        pos += length;
    }
    return segments;
}

struct ByteSlice {
    size_t offset = 0;
    size_t size = 0;
};

// 解析 APP2 MPF 段中的次级图像偏移与大小。
std::vector<ByteSlice> parseMpfSecondarySlices(std::span<const uint8_t> fileBuf, const JpegAppSegment& seg) {
    std::vector<ByteSlice> slices;
    if (seg.marker != 0xE2 || seg.payloadSize < 16)
        return slices;
    const uint8_t* payload = fileBuf.data() + seg.payloadOffset;
    if (std::memcmp(payload, kMpfHeader.data(), 3) != 0 || payload[3] != 0)
        return slices;

    const size_t tiffBase = seg.payloadOffset + 4;
    const uint8_t* tiff = fileBuf.data() + tiffBase;
    const size_t tiffLen = seg.payloadSize - 4;
    if (tiffLen < 8)
        return slices;

    bool bigEndian = false;
    if (tiff[0] == 'I' && tiff[1] == 'I')
        bigEndian = false;
    else if (tiff[0] == 'M' && tiff[1] == 'M')
        bigEndian = true;
    else
        return slices;

    if (readU16(tiff + 2, bigEndian) != 42)
        return slices;
    const uint32_t ifdOffset = readU32(tiff + 4, bigEndian);
    if (ifdOffset + 2 > tiffLen)
        return slices;

    const uint16_t entryCount = readU16(tiff + ifdOffset, bigEndian);
    uint32_t numImages = 0;
    uint32_t mpEntryOffset = 0;
    uint32_t mpEntryBytes = 0;

    for (uint16_t i = 0; i < entryCount; ++i) {
        const size_t entryPos = static_cast<size_t>(ifdOffset) + 2 + static_cast<size_t>(i) * 12;
        if (entryPos + 12 > tiffLen)
            break;
        const uint16_t tag = readU16(tiff + entryPos, bigEndian);
        const uint32_t count = readU32(tiff + entryPos + 4, bigEndian);
        const uint32_t valueOrOffset = readU32(tiff + entryPos + 8, bigEndian);
        if (tag == 0xB001) {
            numImages = valueOrOffset;
        }
        else if (tag == 0xB002) {
            mpEntryBytes = count;
            mpEntryOffset = valueOrOffset;
        }
    }

    if (numImages < 2 || mpEntryBytes < numImages * 16 || mpEntryOffset + mpEntryBytes > tiffLen)
        return slices;

    for (uint32_t i = 1; i < numImages; ++i) {
        const size_t pos = static_cast<size_t>(mpEntryOffset) + static_cast<size_t>(i) * 16;
        const uint32_t imgSize = readU32(tiff + pos + 4, bigEndian);
        const uint32_t dataOffset = readU32(tiff + pos + 8, bigEndian);
        if (imgSize < 64 || dataOffset == 0)
            continue;
        const size_t fileOffset = tiffBase + dataOffset;
        if (fileOffset + imgSize > fileBuf.size())
            continue;
        if (fileBuf[fileOffset] == 0xFF && fileBuf[fileOffset + 1] == 0xD8)
            slices.push_back({ fileOffset, imgSize });
    }
    return slices;
}

// 从主图 XMP 的 Container:Directory 查找 GainMap 的 Item:Length。
size_t parsePrimaryXmpGainMapLength(std::string_view xmpXml) {
    if (xmpXml.find("GainMap") == std::string_view::npos)
        return 0;
    tinyxml2::XMLDocument doc;
    if (doc.Parse(xmpXml.data(), xmpXml.size()) != tinyxml2::XML_SUCCESS)
        return 0;

    size_t result = 0;
    const auto walk = [&](auto&& self, const tinyxml2::XMLElement* elem) -> void {
        if (!elem || result > 0)
            return;
        if (const char* sem = elem->Attribute("Item:Semantic")) {
            if (std::string_view(sem) == "GainMap") {
                if (const char* lenStr = elem->Attribute("Item:Length")) {
                    char* end = nullptr;
                    const unsigned long long v = std::strtoull(lenStr, &end, 10);
                    if (end && end != lenStr && v > 0)
                        result = static_cast<size_t>(v);
                }
            }
        }
        for (const auto* child = elem->FirstChildElement(); child; child = child->NextSiblingElement())
            self(self, child);
    };
    walk(walk, doc.RootElement());
    return result;
}

bool validateGainMapMetadata(const GainMapMetadata& m) noexcept {
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(m.gainMapMin[i]) || !std::isfinite(m.gainMapMax[i]) ||
            !std::isfinite(m.gamma[i]) || !std::isfinite(m.offsetSdr[i]) || !std::isfinite(m.offsetHdr[i]))
            return false;
        if (m.gamma[i] <= 0.0f || m.gainMapMax[i] < m.gainMapMin[i])
            return false;
    }
    if (!std::isfinite(m.hdrCapacityMin) || !std::isfinite(m.hdrCapacityMax))
        return false;
    if (m.hdrCapacityMax < m.hdrCapacityMin)
        return false;
    const float maxAbsGain = (std::max)({
        std::abs(m.gainMapMax[0]), std::abs(m.gainMapMax[1]), std::abs(m.gainMapMax[2]),
        std::abs(m.gainMapMin[0]), std::abs(m.gainMapMin[1]), std::abs(m.gainMapMin[2]) });
    return maxAbsGain > 1e-4f;
}

std::array<float, 9> mul3x3(const std::array<float, 9>& a, const std::array<float, 9>& b) noexcept {
    std::array<float, 9> r{};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            r[row * 3 + col] =
                a[row * 3 + 0] * b[0 * 3 + col] +
                a[row * 3 + 1] * b[1 * 3 + col] +
                a[row * 3 + 2] * b[2 * 3 + col];
        }
    }
    return r;
}

} // namespace

float GainMapMetadata::computeWeight(float displayHeadroom) const noexcept {
    const float logHeadroom = std::log2((std::max)(1.0f, displayHeadroom));
    float w = 0.0f;
    if (hdrCapacityMax > hdrCapacityMin)
        w = std::clamp((logHeadroom - hdrCapacityMin) / (hdrCapacityMax - hdrCapacityMin), 0.0f, 1.0f);
    else
        w = (logHeadroom >= hdrCapacityMax) ? 1.0f : 0.0f;
    if (baseRenditionIsHdr)
        w -= 1.0f;
    return w;
}

float GainMapMetadata::maxBoostLinear() const noexcept {
    const float maxLog2 = (std::max)({ gainMapMax[0], gainMapMax[1], gainMapMax[2] });
    return std::exp2((std::max)(0.0f, maxLog2));
}

size_t HdrImageData::memoryBytes() const noexcept {
    size_t total = sizeof(HdrImageData) + description.capacity();
    if (!baseImage.empty())
        total += baseImage.total() * baseImage.elemSize();
    if (!gainMap.empty())
        total += gainMap.total() * gainMap.elemSize();
    return total;
}

bool parseAdobeGainMapXmp(std::string_view xmpXml, GainMapMetadata& out) {
    if (xmpXml.find("hdrgm:") == std::string_view::npos)
        return false;
    tinyxml2::XMLDocument doc;
    if (doc.Parse(xmpXml.data(), xmpXml.size()) != tinyxml2::XML_SUCCESS)
        return false;

    const tinyxml2::XMLElement* foundDesc = nullptr;
    const auto findDesc = [&](auto&& self, const tinyxml2::XMLElement* elem) -> void {
        if (!elem || foundDesc)
            return;
        if (elem->Attribute("hdrgm:GainMapMax") || elem->FirstChildElement("hdrgm:GainMapMax") ||
            elem->Attribute("hdrgm:Version")) {
            if (elem->Attribute("hdrgm:GainMapMax") || elem->FirstChildElement("hdrgm:GainMapMax")) {
                foundDesc = elem;
                return;
            }
        }
        for (const auto* child = elem->FirstChildElement(); child; child = child->NextSiblingElement())
            self(self, child);
    };
    findDesc(findDesc, doc.RootElement());
    if (!foundDesc)
        return false;

    GainMapMetadata meta{};
    if (!readHdrgmFloat3(foundDesc, "hdrgm:GainMapMax", meta.gainMapMax))
        return false;
    readHdrgmFloat3(foundDesc, "hdrgm:GainMapMin", meta.gainMapMin);
    readHdrgmFloat3(foundDesc, "hdrgm:Gamma", meta.gamma);
    readHdrgmFloat3(foundDesc, "hdrgm:OffsetSDR", meta.offsetSdr);
    readHdrgmFloat3(foundDesc, "hdrgm:OffsetHDR", meta.offsetHdr);

    meta.hdrCapacityMin = 0.0f;
    meta.hdrCapacityMax = (std::max)({ meta.gainMapMax[0], meta.gainMapMax[1], meta.gainMapMax[2] });
    readHdrgmScalar(foundDesc, "hdrgm:HDRCapacityMin", meta.hdrCapacityMin);
    readHdrgmScalar(foundDesc, "hdrgm:HDRCapacityMax", meta.hdrCapacityMax);

    if (const char* baseIsHdr = foundDesc->Attribute("hdrgm:BaseRenditionIsHDR"))
        parseBoolText(baseIsHdr, meta.baseRenditionIsHdr);
    else if (const auto* elem = foundDesc->FirstChildElement("hdrgm:BaseRenditionIsHDR"))
        parseBoolText(elem->GetText(), meta.baseRenditionIsHdr);

    if (!validateGainMapMetadata(meta))
        return false;
    out = meta;
    return true;
}

bool parseIso21496GainMap(std::span<const uint8_t> payload, GainMapMetadata& out) {
    if (payload.size() < 21)
        return false;
    const uint8_t* p = payload.data();
    const uint16_t minVersion = readBe16(p);
    if (minVersion != 0)
        return false;
    // p[2..3] = writerVersion
    const uint8_t flags = p[4];
    const bool isMultichannel = (flags & 0x80u) != 0;
    const bool useBaseColorSpace = (flags & 0x40u) != 0;
    const size_t channelCount = isMultichannel ? 3u : 1u;
    const size_t required = 5u + 16u + channelCount * 40u;
    if (payload.size() < required)
        return false;

    auto readUnsignedFrac = [](const uint8_t* ptr, float& val) -> bool {
        const uint32_t num = readBe32(ptr);
        const uint32_t den = readBe32(ptr + 4);
        if (den == 0)
            return false;
        val = static_cast<float>(static_cast<double>(num) / static_cast<double>(den));
        return std::isfinite(val);
    };
    auto readSignedFrac = [](const uint8_t* ptr, float& val) -> bool {
        const int32_t num = static_cast<int32_t>(readBe32(ptr));
        const uint32_t den = readBe32(ptr + 4);
        if (den == 0)
            return false;
        val = static_cast<float>(static_cast<double>(num) / static_cast<double>(den));
        return std::isfinite(val);
    };

    float baseHeadroom = 0.0f;
    float altHeadroom = 0.0f;
    if (!readUnsignedFrac(p + 5, baseHeadroom) || !readUnsignedFrac(p + 13, altHeadroom))
        return false;

    GainMapMetadata meta{};
    meta.useBaseColorSpace = useBaseColorSpace;
    meta.baseRenditionIsHdr = baseHeadroom > altHeadroom;
    meta.hdrCapacityMin = (std::min)(baseHeadroom, altHeadroom);
    meta.hdrCapacityMax = (std::max)(baseHeadroom, altHeadroom);

    const uint8_t* ch = p + 21;
    for (size_t c = 0; c < channelCount; ++c, ch += 40) {
        float gMin = 0.0f, gMax = 0.0f, gam = 1.0f, baseOff = 0.0f, altOff = 0.0f;
        if (!readSignedFrac(ch + 0, gMin) || !readSignedFrac(ch + 8, gMax) ||
            !readUnsignedFrac(ch + 16, gam) || !readSignedFrac(ch + 24, baseOff) ||
            !readSignedFrac(ch + 32, altOff))
            return false;
        meta.gainMapMin[c] = gMin;
        meta.gainMapMax[c] = gMax;
        meta.gamma[c] = gam;
        meta.offsetSdr[c] = meta.baseRenditionIsHdr ? altOff : baseOff;
        meta.offsetHdr[c] = meta.baseRenditionIsHdr ? baseOff : altOff;
    }
    if (!isMultichannel) {
        meta.gainMapMin = { meta.gainMapMin[0], meta.gainMapMin[0], meta.gainMapMin[0] };
        meta.gainMapMax = { meta.gainMapMax[0], meta.gainMapMax[0], meta.gainMapMax[0] };
        meta.gamma = { meta.gamma[0], meta.gamma[0], meta.gamma[0] };
        meta.offsetSdr = { meta.offsetSdr[0], meta.offsetSdr[0], meta.offsetSdr[0] };
        meta.offsetHdr = { meta.offsetHdr[0], meta.offsetHdr[0], meta.offsetHdr[0] };
    }
    if (!validateGainMapMetadata(meta))
        return false;
    out = meta;
    return true;
}

std::array<float, 9> computeIccToRec709Matrix(std::span<const uint8_t> iccProfile) {
    constexpr std::array<float, 9> kIdentity{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    if (iccProfile.empty())
        return kIdentity;

    cmsHPROFILE profile = cmsOpenProfileFromMem(iccProfile.data(), static_cast<cmsUInt32Number>(iccProfile.size()));
    if (!profile)
        return kIdentity;

    std::array<float, 9> result = kIdentity;
    if (cmsGetColorSpace(profile) == cmsSigRgbData) {
        const auto* rXyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(profile, cmsSigRedColorantTag));
        const auto* gXyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(profile, cmsSigGreenColorantTag));
        const auto* bXyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(profile, cmsSigBlueColorantTag));
        if (rXyz && gXyz && bXyz) {
            // ICC 原色标签为 D50 适应 XYZ；通过 Bradford D50->D65 与 XYZ_D65->Rec.709 转入线性 scRGB。
            const std::array<float, 9> rgbToXyzD50{
                static_cast<float>(rXyz->X), static_cast<float>(gXyz->X), static_cast<float>(bXyz->X),
                static_cast<float>(rXyz->Y), static_cast<float>(gXyz->Y), static_cast<float>(bXyz->Y),
                static_cast<float>(rXyz->Z), static_cast<float>(gXyz->Z), static_cast<float>(bXyz->Z),
            };
            constexpr std::array<float, 9> kBradfordD50ToD65{
                 0.9555766f, -0.0230393f,  0.0631636f,
                -0.0282895f,  1.0099416f,  0.0210077f,
                 0.0122982f, -0.0204830f,  1.3299098f,
            };
            constexpr std::array<float, 9> kXyzD65ToRec709{
                 3.2404542f, -1.5371385f, -0.4985314f,
                -0.9692660f,  1.8760108f,  0.0415560f,
                 0.0556434f, -0.2040259f,  1.0572252f,
            };
            const auto candidate = mul3x3(kXyzD65ToRec709, mul3x3(kBradfordD50ToD65, rgbToXyzD50));
            bool valid = true;
            for (float v : candidate) {
                if (!std::isfinite(v) || std::abs(v) > 8.0f)
                    valid = false;
            }
            // 白点 (1, 1, 1) 应映射至约 (1, 1, 1)，否则退回单位阵避免损坏 ICC 引起严重偏色。
            if (valid) {
                const float wr = candidate[0] + candidate[1] + candidate[2];
                const float wg = candidate[3] + candidate[4] + candidate[5];
                const float wb = candidate[6] + candidate[7] + candidate[8];
                if (std::abs(wr - 1.0f) < 0.05f && std::abs(wg - 1.0f) < 0.05f && std::abs(wb - 1.0f) < 0.05f)
                    result = candidate;
            }
        }
    }
    cmsCloseProfile(profile);
    return result;
}

std::shared_ptr<HdrImageData> tryExtractJpegUltraHdr(
    std::span<const uint8_t> fileBuf,
    const cv::Mat& orientedBaseImage,
    int exifOrientation,
    std::span<const uint8_t> embeddedIcc) {
    if (fileBuf.size() < 128 || orientedBaseImage.empty() || orientedBaseImage.depth() != CV_8U)
        return nullptr;

    const auto primarySegments = scanJpegAppSegments(fileBuf);
    std::vector<ByteSlice> candidates;
    size_t xmpGainMapLength = 0;

    for (const auto& seg : primarySegments) {
        const uint8_t* payload = fileBuf.data() + seg.payloadOffset;
        if (seg.marker == 0xE2 && seg.payloadSize >= 16 &&
            std::memcmp(payload, kMpfHeader.data(), 3) == 0 && payload[3] == 0) {
            auto slices = parseMpfSecondarySlices(fileBuf, seg);
            candidates.insert(candidates.end(), slices.begin(), slices.end());
        }
        else if (seg.marker == 0xE1 && seg.payloadSize > kXmpHeader.size() + 1 &&
            std::memcmp(payload, kXmpHeader.data(), kXmpHeader.size()) == 0 &&
            payload[kXmpHeader.size()] == 0) {
            const std::string_view xmp(
                reinterpret_cast<const char*>(payload + kXmpHeader.size() + 1),
                seg.payloadSize - kXmpHeader.size() - 1);
            if (xmpGainMapLength == 0)
                xmpGainMapLength = parsePrimaryXmpGainMapLength(xmp);
        }
    }

    if (candidates.empty() && xmpGainMapLength >= 64 && xmpGainMapLength < fileBuf.size()) {
        const size_t offset = fileBuf.size() - xmpGainMapLength;
        if (fileBuf[offset] == 0xFF && fileBuf[offset + 1] == 0xD8)
            candidates.push_back({ offset, xmpGainMapLength });
    }

    for (const auto& slice : candidates) {
        const std::span<const uint8_t> gmBytes = fileBuf.subspan(slice.offset, slice.size);
        const auto gmSegments = scanJpegAppSegments(gmBytes);
        GainMapMetadata metadata{};
        bool hasMetadata = false;

        // 优先解析 ISO 21496-1 二进制元数据；缺失时回退 Adobe hdrgm XMP。
        for (const auto& seg : gmSegments) {
            const uint8_t* payload = gmBytes.data() + seg.payloadOffset;
            if (seg.marker == 0xE2 && seg.payloadSize > kIso21496Header.size() + 1 &&
                std::memcmp(payload, kIso21496Header.data(), kIso21496Header.size()) == 0 &&
                payload[kIso21496Header.size()] == 0) {
                const auto isoPayload = gmBytes.subspan(
                    seg.payloadOffset + kIso21496Header.size() + 1,
                    seg.payloadSize - kIso21496Header.size() - 1);
                if (parseIso21496GainMap(isoPayload, metadata)) {
                    hasMetadata = true;
                    break;
                }
            }
        }
        if (!hasMetadata) {
            for (const auto& seg : gmSegments) {
                const uint8_t* payload = gmBytes.data() + seg.payloadOffset;
                if (seg.marker == 0xE1 && seg.payloadSize > kXmpHeader.size() + 1 &&
                    std::memcmp(payload, kXmpHeader.data(), kXmpHeader.size()) == 0 &&
                    payload[kXmpHeader.size()] == 0) {
                    const std::string_view xmp(
                        reinterpret_cast<const char*>(payload + kXmpHeader.size() + 1),
                        seg.payloadSize - kXmpHeader.size() - 1);
                    if (parseAdobeGainMapXmp(xmp, metadata)) {
                        hasMetadata = true;
                        break;
                    }
                }
            }
        }
        if (!hasMetadata)
            continue;

        cv::Mat gainMap;
        try {
            gainMap = cv::imdecode(
                cv::Mat(1, static_cast<int>(gmBytes.size()), CV_8UC1, const_cast<uint8_t*>(gmBytes.data())),
                cv::IMREAD_UNCHANGED);
        }
        catch (const cv::Exception&) {
            continue;
        }
        if (gainMap.empty() || gainMap.depth() != CV_8U)
            continue;
        if (gainMap.channels() == 4)
            cv::cvtColor(gainMap, gainMap, cv::COLOR_BGRA2BGR);
        else if (gainMap.channels() != 1 && gainMap.channels() != 3)
            continue;

        applyOrientationToMat(exifOrientation, gainMap);

        auto hdr = std::make_shared<HdrImageData>();
        hdr->kind = HdrKind::GainMap;
        hdr->baseImage = orientedBaseImage;
        hdr->gainMap = std::move(gainMap);
        hdr->gainMapMetadata = metadata;
        hdr->baseToRec709 = computeIccToRec709Matrix(embeddedIcc);
        hdr->description = std::format("Ultra HDR (Gain Map, {:.2f}x)", metadata.maxBoostLinear());
        JARK_LOG("HDR 解码：{} gainMap={}x{} ({}ch) maxBoost={:.2f}x",
            hdr->description, hdr->gainMap.cols, hdr->gainMap.rows, hdr->gainMap.channels(), metadata.maxBoostLinear());
        return hdr;
    }

    return nullptr;
}

std::shared_ptr<HdrImageData> tryBuildLinearHdr(const cv::Mat& floatImg) {
    if (floatImg.empty() || floatImg.depth() != CV_32F || (floatImg.channels() != 3 && floatImg.channels() != 4))
        return nullptr;

    float maxVal = 0.0f;
    const int channels = floatImg.channels();
    for (int y = 0; y < floatImg.rows; ++y) {
        const float* row = floatImg.ptr<float>(y);
        for (int x = 0; x < floatImg.cols; ++x) {
            const int base = x * channels;
            for (int c = 0; c < 3; ++c) {
                const float v = row[base + c];
                if (std::isfinite(v) && v > maxVal)
                    maxVal = v;
            }
        }
    }
    if (maxVal <= 1.05f)
        return nullptr;

    auto hdr = std::make_shared<HdrImageData>();
    hdr->kind = HdrKind::LinearFloat;
    hdr->baseImage = floatImg;
    hdr->description = std::format("HDR (Linear Float, max {:.2f}x)", maxVal);
    return hdr;
}

std::array<float, 3> evaluateGainMapScRgb(
    const std::array<float, 3>& baseSrgb,
    const std::array<float, 3>& gainSample,
    const GainMapMetadata& meta,
    const std::array<float, 9>& baseToRec709,
    float displayHeadroom,
    float sdrWhiteScale) noexcept {
    const float weight = meta.computeWeight(displayHeadroom);
    std::array<float, 3> hdrBaseLin{};
    for (int c = 0; c < 3; ++c) {
        const float baseLin = srgbToLinearChannel(std::clamp(baseSrgb[c], 0.0f, 1.0f));
        const float g = std::clamp(gainSample[c], 0.0f, 1.0f);
        const float gPow = std::pow(g, 1.0f / meta.gamma[c]);
        const float logBoost = meta.gainMapMin[c] * (1.0f - gPow) + meta.gainMapMax[c] * gPow;
        hdrBaseLin[c] = (baseLin + meta.offsetSdr[c]) * std::exp2(logBoost * weight) - meta.offsetHdr[c];
    }
    std::array<float, 3> out{};
    for (int row = 0; row < 3; ++row) {
        const float rec709 =
            baseToRec709[row * 3 + 0] * hdrBaseLin[0] +
            baseToRec709[row * 3 + 1] * hdrBaseLin[1] +
            baseToRec709[row * 3 + 2] * hdrBaseLin[2];
        out[row] = rec709 * sdrWhiteScale;
    }
    return out;
}

} // namespace jark
