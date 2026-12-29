#include "AdditionalImageFormats.h"
#include "ImageBinaryReader.h"
#include "LayerCompositor.h"

#include <memory>
#include <map>
#include <string>

namespace jark::formats {
using namespace detail;
namespace {

// 按 aseprite/docs/ase-file-specs.md 实现；保存原始索引像素，关联 cel 使用当前帧调色板。
struct RawCel {
    uint32_t width = 0, height = 0, type = 0, tileBits = 0;
    uint32_t idMask = 0, xMask = 0, yMask = 0, dMask = 0;
    std::vector<uint8_t> pixels;
};
struct Cel {
    int32_t x = 0, y = 0, z = 0;
    double opacity = 1;
    std::shared_ptr<RawCel> raw;
};
struct SpriteLayer {
    uint16_t flags = 0, type = 0, level = 0, blend = 0;
    uint32_t tileset = 0;
    double opacity = 1;
    size_t parent = SIZE_MAX;
    std::vector<size_t> children;
};
struct Tileset {
    uint32_t flags = 0, count = 0, width = 0, height = 0;
    std::vector<uint8_t> pixels;
};

void skipString(Reader& r) { r.skip(r.u16()); }

struct Sprite {
    std::span<const uint8_t> data;
    uint32_t width = 0, height = 0, depth = 0, flags = 0, transparent = 0;
    size_t work = 0;
    size_t chunkCount = 0;
    uint64_t paletteGeneration = 0;
    double gamma = 0;
    std::vector<uint8_t> profile;
    std::vector<SpriteLayer> layers;
    std::vector<size_t> stack, roots;
    std::map<uint32_t, Tileset> tilesets;
    std::vector<std::map<size_t, Cel>> frames;
    std::array<std::array<uint8_t, 4>, 256> palette{};
    std::array<bool, 256> paletteValid{};
    struct CelCacheKey {
        const RawCel* raw = nullptr;
        int32_t x = 0, y = 0;
        bool background = false;
        uint32_t tileset = 0;
        uint64_t paletteGen = 0;
        auto operator<=>(const CelCacheKey&) const = default;
    };
    std::map<CelCacheKey, std::shared_ptr<const Bitmap>> celCache;
    size_t celCacheBytes = 0;

    void charge(size_t bytes) { require(bytes <= (256u << 20) && work <= (512u << 20) - bytes); work += bytes; }

    void layer(Reader& r, size_t frame) {
        require(frame == 0 && layers.size() < 8192);
        SpriteLayer layer; layer.flags = r.u16(); layer.type = r.u16(); layer.level = r.u16(); r.skip(4);
        layer.blend = r.u16(); layer.opacity = r.u8() / 255.0; r.skip(3); skipString(r);
        require(layer.type <= 2 && layer.level <= 64 && layer.blend <= 18);
        if (!(flags & 1) || (layer.type == 1 && !(flags & 2))) layer.opacity = 1;
        if (layer.type == 2) layer.tileset = r.u32();
        if (flags & 4) r.skip(16);
        size_t index = layers.size();
        if (layer.level == 0) roots.push_back(index);
        else {
            require(stack.size() >= layer.level && layers[stack[layer.level - 1]].type == 1);
            layer.parent = stack[layer.level - 1]; layers[layer.parent].children.push_back(index);
        }
        stack.resize(layer.level + 1); stack[layer.level] = index; layers.push_back(std::move(layer));
    }

    void colors(Reader& r, uint16_t type) {
        ++paletteGeneration;
        if (type == 0x2019) {
            uint32_t count = r.u32(), first = r.u32(), last = r.u32(); r.skip(8);
            const uint32_t maxPaletteEntries = depth == 8 ? 256u : 65536u;
            require(count && count <= maxPaletteEntries && first <= last && last < count);
            for (uint32_t i = first; i <= last; ++i) {
                uint16_t entryFlags = r.u16(); auto color = r.take(4);
                if (i < 256) {
                    std::copy(color.begin(), color.end(), palette[i].begin());
                    paletteValid[i] = true;
                }
                if (entryFlags & 1) skipString(r);
            }
        }
        else {
            uint32_t packets = r.u16(), index = 0;
            for (uint32_t packet = 0; packet < packets; ++packet) {
                index += r.u8(); uint32_t count = r.u8(); if (!count) count = 256;
                require(index + count <= 256);
                for (uint32_t i = 0; i < count; ++i) {
                    for (int c = 0; c < 3; ++c) { unsigned value = r.u8(); if (type == 0x11) { require(value <= 63); value = (value * 255 + 31) / 63; } palette[index][c] = uint8_t(value); }
                    palette[index][3] = 255; paletteValid[index++] = true;
                }
            }
        }
    }

    void cel(Reader& r, size_t frame, std::map<size_t, Cel>& cels) {
        size_t index = r.u16(); require(index < layers.size() && layers[index].type != 1 && !cels.contains(index));
        Cel cel; cel.x = r.i16(); cel.y = r.i16(); cel.opacity = r.u8() / 255.0;
        uint16_t type = r.u16(); cel.z = r.i16(); r.skip(5); require(type <= 3);
        if (type == 1) {
            size_t linked = r.u16(); require(linked < frame);
            auto found = frames[linked].find(index); require(found != frames[linked].end()); cel.raw = found->second.raw;
        }
        else {
            cel.raw = std::make_shared<RawCel>(); auto& raw = *cel.raw;
            raw.width = r.u16(); raw.height = r.u16(); raw.type = type;
            size_t count = pixelBytes(raw.width, raw.height, depth / 8);
            if (type == 3) {
                require(layers[index].type == 2);
                raw.tileBits = r.u16(); require(raw.tileBits == 8 || raw.tileBits == 16 || raw.tileBits == 32);
                raw.idMask = r.u32(); raw.xMask = r.u32(); raw.yMask = r.u32(); raw.dMask = r.u32(); r.skip(10);
                require(raw.idMask && !(raw.idMask & (raw.xMask | raw.yMask | raw.dMask)));
                count = pixelBytes(raw.width, raw.height, raw.tileBits / 8);
            }
            else require(layers[index].type == 0);
            charge(count); raw.pixels.resize(count);
            auto pixels = r.take(r.remaining());
            if (type == 0) { require(pixels.size() == count); std::copy(pixels.begin(), pixels.end(), raw.pixels.begin()); }
            else require(inflateExact(pixels, raw.pixels));
        }
        cels.emplace(index, std::move(cel));
    }

    void tileset(Reader& r, size_t frame) {
        require(frame == 0 && tilesets.size() < 4096);
        const uint32_t tilesetId = r.u32();
        Tileset set; set.flags = r.u32(); set.count = r.u32(); set.width = r.u16(); set.height = r.u16(); r.skip(16); skipString(r);
        require(set.count && set.count <= 65536 && set.width && set.height);
        if (set.flags & 1) r.skip(8);
        if (set.flags & 2) {
            require(uint64_t(set.height) * set.count <= 65536);
            size_t count = pixelBytes(set.width, set.height * set.count, depth / 8); charge(count); set.pixels.resize(count);
            auto source = r.take(r.u32()); require(inflateExact(source, set.pixels));
        }
        require(!tilesets.contains(tilesetId));
        tilesets.emplace(tilesetId, std::move(set));
    }

    void colorProfile(Reader& r, size_t frame) {
        require(frame == 0); uint16_t type = r.u16(), profileFlags = r.u16(); uint32_t fixedGamma = r.u32(); r.skip(8);
        require(type <= 2);
        if (type == 2) { require(!(profileFlags & 1)); auto value = r.take(r.u32()); require(value.size() <= (4u << 20)); profile.assign(value.begin(), value.end()); }
        else if (profileFlags & 1) { require(fixedGamma && fixedGamma <= 10 * 65536); gamma = fixedGamma / 65536.0; }
    }

    std::array<uint8_t, 256> gammaLut{};
    void prepareGamma() {
        for (size_t i = 0; i < gammaLut.size(); ++i)
            gammaLut[i] = byte(nonlinear(std::pow(i / 255.0, gamma)));
    }

    void pixel(uint8_t* out, const uint8_t* in, bool background) const {
        if (depth == 32) { for (int c = 0; c < 3; ++c) out[2 - c] = in[c]; out[3] = in[3]; }
        else if (depth == 16) { out[0] = out[1] = out[2] = in[0]; out[3] = in[1]; }
        else {
            uint8_t index = in[0]; require(paletteValid[index]);
            for (int c = 0; c < 3; ++c) out[2 - c] = palette[index][c];
            out[3] = index == transparent && !background ? 0 : palette[index][3];
        }
        if (gamma) for (int c = 0; c < 3; ++c) out[c] = gammaLut[out[c]];
    }

    // 按画布 [0..width, 0..height] 交集裁剪栅格化，并计费 + 缓存链接帧位图，防止瓦片图/链接帧/平级组放大 DoS。
    std::shared_ptr<const Bitmap> renderCelClipped(const Cel& cel, const SpriteLayer& layer, int32_t& outX, int32_t& outY) {
        const RawCel& raw = *cel.raw;
        const bool background = (layer.flags & 8) != 0;
        uint64_t fullW = raw.width, fullH = raw.height;
        const Tileset* setPtr = nullptr;
        if (raw.type == 3) {
            auto foundTileset = tilesets.find(layer.tileset);
            require(foundTileset != tilesets.end());
            setPtr = &foundTileset->second;
            require(!setPtr->pixels.empty());
            fullW = uint64_t(raw.width) * setPtr->width;
            fullH = uint64_t(raw.height) * setPtr->height;
            require(fullW <= 65536 && fullH <= 65536);
        }

        const int64_t dstLeft = (std::max<int64_t>)(0, cel.x);
        const int64_t dstTop = (std::max<int64_t>)(0, cel.y);
        const int64_t dstRight = (std::min<int64_t>)(width, int64_t(cel.x) + static_cast<int64_t>(fullW));
        const int64_t dstBottom = (std::min<int64_t>)(height, int64_t(cel.y) + static_cast<int64_t>(fullH));
        if (dstRight <= dstLeft || dstBottom <= dstTop)
            return nullptr;

        outX = static_cast<int32_t>(dstLeft);
        outY = static_cast<int32_t>(dstTop);
        const uint32_t clipW = static_cast<uint32_t>(dstRight - dstLeft);
        const uint32_t clipH = static_cast<uint32_t>(dstBottom - dstTop);
        const uint32_t srcOffX = static_cast<uint32_t>(dstLeft - cel.x);
        const uint32_t srcOffY = static_cast<uint32_t>(dstTop - cel.y);

        const CelCacheKey cacheKey{ &raw, cel.x, cel.y, background, layer.tileset, depth == 8 ? paletteGeneration : 0 };
        if (auto cached = celCache.find(cacheKey); cached != celCache.end()) {
            return cached->second;
        }

        const size_t rasterBytes = pixelBytes(clipW, clipH, 4);
        charge(rasterBytes);
        auto result = std::make_shared<Bitmap>(canvas(clipW, clipH));
        if (raw.type != 3) {
            for (uint32_t y = 0; y < clipH; ++y) {
                for (uint32_t x = 0; x < clipW; ++x) {
                    const size_t srcIdx = size_t(srcOffY + y) * raw.width + size_t(srcOffX + x);
                    const size_t dstIdx = size_t(y) * clipW + x;
                    pixel(result->bgra.data() + dstIdx * 4, raw.pixels.data() + srcIdx * depth / 8, background);
                }
            }
        }
        else {
            const auto& set = *setPtr;
            const uint32_t tileStartX = srcOffX / set.width;
            const uint32_t tileEndX = (srcOffX + clipW - 1) / set.width;
            const uint32_t tileStartY = srcOffY / set.height;
            const uint32_t tileEndY = (srcOffY + clipH - 1) / set.height;
            const size_t tileStrideBytes = raw.tileBits / 8;
            for (uint32_t y = tileStartY; y <= tileEndY; ++y) {
                for (uint32_t x = tileStartX; x <= tileEndX; ++x) {
                    const size_t entryOff = (size_t(y) * raw.width + x) * tileStrideBytes;
                    Reader indices(std::span<const uint8_t>(raw.pixels.data() + entryOff, tileStrideBytes));
                    uint32_t tile = raw.tileBits == 8 ? indices.u8() : raw.tileBits == 16 ? indices.u16() : indices.u32();
                    uint32_t id = tile & raw.idMask;
                    const uint32_t emptyTileSentinel = raw.tileBits == 8 ? 0xFFu : (raw.tileBits == 16 ? 0xFFFFu : UINT32_MAX);
                    if ((set.flags & 4) ? id == 0 : tile == emptyTileSentinel) continue;
                    require(id < set.count);
                    bool diagonal = (tile & raw.dMask) != 0;
                    if (diagonal) require(set.width == set.height);
                    const uint32_t txStart = (x == tileStartX) ? (srcOffX - x * set.width) : 0;
                    const uint32_t txEnd = (x == tileEndX) ? (srcOffX + clipW - x * set.width) : set.width;
                    const uint32_t tyStart = (y == tileStartY) ? (srcOffY - y * set.height) : 0;
                    const uint32_t tyEnd = (y == tileEndY) ? (srcOffY + clipH - y * set.height) : set.height;
                    for (uint32_t ty = tyStart; ty < tyEnd; ++ty) {
                        for (uint32_t tx = txStart; tx < txEnd; ++tx) {
                            uint32_t sx = tx, sy = ty;
                            if (diagonal) std::swap(sx, sy);
                            if (tile & raw.xMask) sx = set.width - sx - 1;
                            if (tile & raw.yMask) sy = set.height - sy - 1;
                            auto in = set.pixels.data() + ((size_t(id) * set.height + sy) * set.width + sx) * depth / 8;
                            const uint32_t dx = x * set.width + tx - srcOffX;
                            const uint32_t dy = y * set.height + ty - srcOffY;
                            auto out = result->bgra.data() + (size_t(dy) * clipW + dx) * 4;
                            pixel(out, in, background);
                        }
                    }
                }
            }
        }

        if (rasterBytes <= (64u << 20) && celCacheBytes <= (64u << 20) - rasterBytes) {
            celCache.emplace(cacheKey, result);
            celCacheBytes += rasterBytes;
        }
        return result;
    }

    void render(Bitmap& target, const std::vector<size_t>& indices, const std::map<size_t, Cel>& cels, size_t level = 0) {
        require(level <= 64 && uint64_t(target.bgra.size()) * (level + 2) <= (512ull << 20));
        auto ordered = indices;
        std::stable_sort(ordered.begin(), ordered.end(), [&](size_t a, size_t b) {
            auto ca = cels.find(a), cb = cels.find(b);
            return int64_t(a) + (ca == cels.end() ? 0 : ca->second.z) < int64_t(b) + (cb == cels.end() ? 0 : cb->second.z);
        });
        for (size_t index : ordered) {
            const auto& layer = layers[index]; if (!(layer.flags & 1) || (layer.flags & 64) || layer.opacity == 0) continue;
            Blend mode = Blend(layer.blend);
            if (layer.type == 1) {
                if (layer.children.empty()) continue;
                if (!(flags & 2)) render(target, layer.children, cels, level + 1);
                else {
                    const size_t groupBytes = pixelBytes(width, height, 4);
                    charge(groupBytes);
                    auto group = canvas(width, height);
                    render(group, layer.children, cels, level + 1);
                    charge(groupBytes);
                    composite(target, group, 0, 0, layer.opacity, mode);
                }
            }
            else {
                auto found = cels.find(index); if (found == cels.end()) continue;
                const auto& cel = found->second;
                int32_t dstX = 0, dstY = 0;
                auto image = renderCelClipped(cel, layer, dstX, dstY);
                if (!image) continue;
                charge(pixelBytes(image->width, image->height, 4));
                composite(target, *image, dstX, dstY, layer.opacity * cel.opacity, mode);
            }
        }
    }

    bool visible(size_t index) const {
        for (size_t depth = 0; index != SIZE_MAX; ++depth) {
            require(depth <= 64); const auto& layer = layers[index];
            if (!(layer.flags & 1) || (layer.flags & 64) || layer.opacity == 0) return false;
            index = layer.parent;
        }
        return true;
    }

    Animation decode(bool firstOnly) {
        Reader r(data); require(r.u32() == data.size() && r.u16() == 0xa5e0); uint32_t count = r.u16();
        width = r.u16(); height = r.u16(); depth = r.u16(); flags = r.u32(); uint32_t speed = r.u16();
        require(count && count <= 8192 && (depth == 8 || depth == 16 || depth == 32));
        size_t bytes = pixelBytes(width, height); require(firstOnly || bytes * count <= (512ull << 20));
        r.skip(8); transparent = r.u8(); r.seek(128);
        Animation out;
        for (uint32_t frame = 0; frame < count; ++frame) {
            size_t start = r.pos, size = r.u32(); require(size >= 16 && size - 4 <= r.remaining());
            require(r.u16() == 0xf1fa); uint32_t chunks = r.u16(), duration = r.u16(); r.skip(2);
            uint32_t newChunks = r.u32(); if (newChunks) chunks = newChunks;
            require(chunks <= 65536 && chunkCount <= 1000000 - chunks); chunkCount += chunks;
            Reader frameData(r.take(size - 16));
            std::vector<std::pair<uint16_t, std::span<const uint8_t>>> values;
            bool newPalette = false;
            for (uint32_t i = 0; i < chunks; ++i) {
                size_t chunkSize = frameData.u32(); require(chunkSize >= 6); uint16_t type = frameData.u16();
                auto bytes = frameData.take(chunkSize - 6); values.emplace_back(type, bytes); if (type == 0x2019) newPalette = true;
            }
            require(frameData.remaining() == 0 && r.pos == start + size);
            std::map<size_t, Cel> cels; size_t lastCel = SIZE_MAX;
            for (auto [type, value] : values) {
                Reader payload(value);
                switch (type) {
                case 0x2004: layer(payload, frame); break;
                case 0x2005: { Reader peek(value); lastCel = peek.u16(); cel(payload, frame, cels); break; }
                case 0x2006: {
                    if (payload.u32() & 1) {
                        require(lastCel != SIZE_MAX); const auto& cel = cels.at(lastCel);
                        require(payload.i32() == int64_t(cel.x) * 65536 && payload.i32() == int64_t(cel.y) * 65536 &&
                            payload.u32() == uint64_t(cel.raw->width) * 65536 && payload.u32() == uint64_t(cel.raw->height) * 65536);
                    }
                    break;
                }
                case 0x2007: colorProfile(payload, frame); break;
                case 0x2019: colors(payload, type); break;
                case 4: case 0x11: if (!newPalette) colors(payload, type); break;
                case 0x2023: tileset(payload, frame); break;
                default: break; // 标签、切片、用户数据是编辑元数据，不改变合成像素。
                }
            }
            require(!layers.empty());
            if (frame == 0 && gamma) prepareGamma();
            // 每帧都校验可见 tilemap 的资源，缩略图不能因首帧成功而吞掉缺失外部资源。
            for (auto [index, cel] : cels) if (layers[index].type == 2 && visible(index)) {
                auto foundTileset = tilesets.find(layers[index].tileset);
                require(foundTileset != tilesets.end() && !foundTileset->second.pixels.empty());
            }
            if (!firstOnly || frame == 0) {
                auto image = canvas(width, height); render(image, roots, cels); image.iccProfile = profile;
                out.frames.push_back(std::move(image)); out.durations.push_back(int(duration ? duration : speed ? speed : 100));
            }
            frames.push_back(std::move(cels));
        }
        require(r.remaining() == 0);
        require(normalizeGrayProfiles(out.frames));
        return out;
    }
};
}

bool decodeAseprite(std::span<const uint8_t> data, Animation& out, bool firstFrameOnly) {
    out = {};
    try { require(sniff(data) == Kind::Aseprite); out = Sprite{ data }.decode(firstFrameOnly); return true; }
    catch (const InvalidImage&) { return false; }
}
}
