#pragma once

#include <cstdint>
#include <span>

namespace JarkThumbnail {
enum class Format {
    Unknown = 0,
    Cur,
    Ani,
    Icns,
    Jxl,
    Avif,
    Heif,
    Wp2,
    Psd,
    Svg,
    Gzip,
    PaintZip,
    Xcf,
    Aseprite,
    Ktx,
    Vtf,
    Metafile,
    Dds,
    RawTiff,
    Tga,
    Hdr,
    Pic,
    Jp2,
    Exr,
    Pcx,
    Pnm,
    Ras,
    Sr,
    Qoi,
    Pfm,
    Lep,
    Blp,
    Jxr,
    Livp,
};

Format sniffFormat(std::span<const uint8_t> data) noexcept;
}
