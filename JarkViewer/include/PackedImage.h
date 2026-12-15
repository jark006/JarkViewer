#pragma once

#include <opencv2/core.hpp>

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace jark {

// 独立分块保存 8 位 BGR 像素，查看时只还原用到的部分。
class PackedImage {
public:
    static constexpr size_t maxDecodedTileCacheBytes() noexcept { return size_t(64) << 20; }

    static std::shared_ptr<PackedImage> compress(const cv::Mat& image);

    cv::Size size() const noexcept { return size_; }
    size_t storageBytes() const noexcept { return storageBytes_; }
    cv::Mat decodeRegion(const cv::Rect& region) const;
    cv::Mat decodeAll() const;

private:
    static constexpr int kTileWidth = 256;
    static constexpr int kTileHeight = 256;
    static constexpr int kTilesPerChunk = 16;

    struct Tile {
        uint32_t offset = 0;
        uint32_t length = 0;
    };
    struct Chunk {
        std::unique_ptr<uint8_t[]> bytes;
        size_t length = 0;
    };
    struct DecodedTile {
        std::shared_ptr<const std::vector<uint8_t>> pixels;
        std::list<int>::iterator position;
    };

    cv::Mat decode(const cv::Rect& region, bool cacheTiles) const;
    std::shared_ptr<const std::vector<uint8_t>> decodedTile(int index, size_t bytes) const;
    const uint8_t* tileData(int index) const noexcept;

    cv::Size size_;
    int tilesPerRow_ = 0;
    std::vector<Tile> tiles_;
    std::vector<Chunk> chunks_;
    size_t storageBytes_ = 0;
    mutable std::mutex decodedMutex_;
    mutable std::list<int> decodedOrder_;
    mutable std::unordered_map<int, DecodedTile> decodedTiles_;
    mutable size_t decodedBytes_ = 0;
};

}
