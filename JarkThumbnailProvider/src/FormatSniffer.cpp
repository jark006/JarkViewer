#include "FormatSniffer.h"
#include "../../JarkViewer/include/FormatSniffer.h"
#include "IconContainers.h"

namespace JarkThumbnail {
Format sniffFormat(std::span<const uint8_t> data) noexcept {
    // 仅映射路由；BMFF、SVG、PCX 与复合容器的识别统一复用查看器实现。
    const auto format = jark::sniffFileFormat(data);
    if (format == jark::FileFormat::Ico || format == jark::FileFormat::Cur) {
        if (data.size() < 22) return Format::Unknown;
        const size_t count = data[4] | (size_t(data[5]) << 8);
        const size_t end = 6 + count * 16;
        const size_t length = jark::icons::le32(data, 14), offset = jark::icons::le32(data, 18);
        if (!count || offset < end || offset > data.size() || !length || length > data.size() - offset)
            return Format::Unknown;
    }
    switch (format) {
    case jark::FileFormat::Ico: return Format::WindowsIcon;
    case jark::FileFormat::Cur: return Format::WindowsIcon;
    case jark::FileFormat::Ani: return Format::WindowsIcon;
    case jark::FileFormat::Tiff: return Format::RawTiff;
    case jark::FileFormat::Icns: return Format::Icns;
    case jark::FileFormat::Jxl: return Format::Jxl;
    case jark::FileFormat::Avif: return Format::Avif;
    case jark::FileFormat::Heif: return Format::Heif;
    case jark::FileFormat::Wp2: return Format::Wp2;
    case jark::FileFormat::Psd: return Format::Psd;
    case jark::FileFormat::Svg: return Format::Svg;
    case jark::FileFormat::Gzip: return Format::Gzip;
    case jark::FileFormat::PaintZip: return Format::PaintZip;
    case jark::FileFormat::Xcf: return Format::Xcf;
    case jark::FileFormat::Aseprite: return Format::Aseprite;
    case jark::FileFormat::Ktx: return Format::Ktx;
    case jark::FileFormat::Vtf: return Format::Vtf;
    case jark::FileFormat::Metafile: return Format::Metafile;
    case jark::FileFormat::Dds: return Format::Dds;
    case jark::FileFormat::Tga: return Format::Tga;
    case jark::FileFormat::Hdr: return Format::Hdr;
    case jark::FileFormat::Pic: return Format::Pic;
    case jark::FileFormat::Jp2: return Format::Jp2;
    case jark::FileFormat::Exr: return Format::Exr;
    case jark::FileFormat::Pcx: return Format::Pcx;
    case jark::FileFormat::Pnm: return Format::Pnm;
    case jark::FileFormat::Ras: return Format::Ras;
    case jark::FileFormat::Qoi: return Format::Qoi;
    case jark::FileFormat::Pfm: return Format::Pfm;
    case jark::FileFormat::Lep: return Format::Lep;
    case jark::FileFormat::Blp: return Format::Blp;
    case jark::FileFormat::Jxr: return Format::Jxr;
    case jark::FileFormat::Livp: return Format::Livp;
    default:
        // PAM 是 DLL 原有的 PNM 路由，仍保留其内容识别。
        if (data.size() >= 3 && data[0] == 'P' && data[1] == '7') return Format::Pnm;
        return Format::Unknown;
    }
}
}
