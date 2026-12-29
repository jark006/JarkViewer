#include "PackedImage.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>

#pragma comment(lib, "snappy.lib")

// 与工程现有 snappy.lib 的公开 C 接口一致。
extern "C" int snappy_compress(const char* input, size_t inputLength, char* output, size_t* outputLength);
extern "C" int snappy_uncompress(const char* input, size_t inputLength, char* output, size_t* outputLength);
extern "C" size_t snappy_max_compressed_length(size_t sourceLength);

namespace jark {
namespace {
    constexpr int kChannels = 3;
    constexpr int kSnappyOk = 0;
    constexpr double kMaxPackedRatio = 0.72;
}

std::shared_ptr<PackedImage> PackedImage::compress(const cv::Mat& image) {
    if (image.empty() || image.type() != CV_8UC3)
        return {};

    const int columns = (image.cols - 1) / kTileWidth + 1;
    const int rows = (image.rows - 1) / kTileHeight + 1;
    if (rows > (std::numeric_limits<int>::max)() / columns)
        return {};
    const int tileCount = columns * rows;
    constexpr size_t maxTileBytes = kTileWidth * kTileHeight * kChannels;
    const auto packTile = [&](int index, std::vector<char>& raw, std::vector<char>& encoded, size_t& rawBytes) {
        const int x = index % columns * kTileWidth;
        const int y = index / columns * kTileHeight;
        const int height = (std::min)(kTileHeight, image.rows - y);
        const size_t stride = (std::min)(kTileWidth, image.cols - x) * kChannels;
        rawBytes = stride * height;
        for (int row = 0; row < height; ++row)
            std::memcpy(raw.data() + row * stride, image.ptr(y + row) + size_t(x) * kChannels, stride);

        size_t encodedBytes = encoded.size();
        if (snappy_compress(raw.data(), rawBytes, encoded.data(), &encodedBytes) != kSnappyOk)
            return rawBytes;
        return (std::min)(rawBytes, encodedBytes);
    };

    // 抽样拒绝收益不足的图，避免让它们多一次全幅扫描。
    const size_t encodedCapacity = snappy_max_compressed_length(maxTileBytes);
    {
        const int sampleCount = (std::min)(64, tileCount);
        std::vector<char> raw(maxTileBytes), encoded(encodedCapacity);
        size_t sampledBytes = 0;
        size_t estimatedPackedBytes = 0;
        for (int i = 0; i < sampleCount; ++i) {
            const int index = static_cast<int>((static_cast<int64_t>(i) * tileCount) / sampleCount);
            size_t rawBytes = 0;
            estimatedPackedBytes += packTile(index, raw, encoded, rawBytes);
            sampledBytes += rawBytes;
        }
        if (estimatedPackedBytes >= sampledBytes * kMaxPackedRatio)
            return {};
    }

    auto result = std::make_shared<PackedImage>();
    result->size_ = image.size();
    result->tilesPerRow_ = columns;
    result->tiles_.resize(tileCount);
    const int chunkCount = (tileCount - 1) / kTilesPerChunk + 1;
    result->chunks_.resize(chunkCount);
    cv::parallel_for_(cv::Range(0, chunkCount), [&](const cv::Range& range) {
        std::vector<char> raw(maxTileBytes);
        const auto scratch = std::make_unique_for_overwrite<uint8_t[]>(maxTileBytes * kTilesPerChunk + encodedCapacity);
        for (int chunkIndex = range.start; chunkIndex < range.end; ++chunkIndex) {
            const int firstTile = chunkIndex * kTilesPerChunk;
            const int count = (std::min)(kTilesPerChunk, tileCount - firstTile);
            uint32_t offset = 0;
            for (int index = firstTile; index < firstTile + count; ++index) {
                const int x = index % columns * kTileWidth;
                const int y = index / columns * kTileHeight;
                const int height = (std::min)(kTileHeight, image.rows - y);
                const size_t stride = (std::min)(kTileWidth, image.cols - x) * kChannels;
                const size_t rawBytes = stride * height;
                for (int row = 0; row < height; ++row)
                    std::memcpy(raw.data() + row * stride, image.ptr(y + row) + size_t(x) * kChannels, stride);
                size_t encodedBytes = encodedCapacity;
                const int status = snappy_compress(raw.data(), rawBytes,
                    reinterpret_cast<char*>(scratch.get() + offset), &encodedBytes);
                const auto length = static_cast<uint32_t>(status == kSnappyOk && encodedBytes < rawBytes ? encodedBytes : rawBytes);
                if (length == rawBytes) std::memcpy(scratch.get() + offset, raw.data(), rawBytes);
                result->tiles_[index] = { offset, length };
                offset += length;
            }
            // 每组一次分配，避免巨图为数万块小缓冲竞争进程堆。
            auto data = std::make_unique_for_overwrite<uint8_t[]>(offset);
            std::memcpy(data.get(), scratch.get(), offset);
            result->chunks_[chunkIndex] = { std::move(data), offset };
        }
    });

    size_t bytes = sizeof(PackedImage) + result->tiles_.capacity() * sizeof(Tile) +
        result->chunks_.capacity() * sizeof(Chunk);
    for (const auto& chunk : result->chunks_)
        bytes += chunk.length;
    if (bytes >= image.total() * kChannels * kMaxPackedRatio)
        return {};
    result->storageBytes_ = bytes;
    return result;
}

const uint8_t* PackedImage::tileData(int index) const noexcept {
    return chunks_[index / kTilesPerChunk].bytes.get() + tiles_[index].offset;
}

std::shared_ptr<const std::vector<uint8_t>> PackedImage::decodedTile(int index, size_t bytes) const {
    {
        std::lock_guard lock(decodedMutex_);
        const auto found = decodedTiles_.find(index);
        if (found != decodedTiles_.end()) {
            decodedOrder_.splice(decodedOrder_.end(), decodedOrder_, found->second.position);
            return found->second.pixels;
        }
    }

    auto pixels = std::make_shared<std::vector<uint8_t>>(bytes);
    size_t length = bytes;
    if (snappy_uncompress(reinterpret_cast<const char*>(tileData(index)), tiles_[index].length,
            reinterpret_cast<char*>(pixels->data()), &length) != kSnappyOk || length != bytes)
        return {};

    // 解压和复制都在锁外。并发请求同一块时，只保留一份缓存。
    std::lock_guard lock(decodedMutex_);
    const auto found = decodedTiles_.find(index);
    if (found != decodedTiles_.end()) {
        decodedOrder_.splice(decodedOrder_.end(), decodedOrder_, found->second.position);
        return found->second.pixels;
    }
    const auto position = decodedOrder_.insert(decodedOrder_.end(), index);
    try {
        decodedTiles_.emplace(index, DecodedTile{ pixels, position });
    }
    catch (...) {
        decodedOrder_.erase(position);
        throw;
    }
    decodedBytes_ += pixels->capacity();
    while (decodedBytes_ > maxDecodedTileCacheBytes()) {
        const auto oldest = decodedTiles_.find(decodedOrder_.front());
        decodedBytes_ -= oldest->second.pixels->capacity();
        decodedTiles_.erase(oldest);
        decodedOrder_.pop_front();
    }
    return pixels;
}

cv::Mat PackedImage::decode(const cv::Rect& region, bool cacheTiles) const {
    if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0 ||
        static_cast<int64_t>(region.x) + region.width > size_.width ||
        static_cast<int64_t>(region.y) + region.height > size_.height)
        return {};

    cv::Mat output(region.height, region.width, CV_8UC3);
    const int firstTileY = region.y / kTileHeight;
    const int lastTileY = (region.y + region.height - 1) / kTileHeight;
    const int firstTileX = region.x / kTileWidth;
    const int lastTileX = (region.x + region.width - 1) / kTileWidth;

    std::atomic<bool> valid{ true };
    cv::parallel_for_(cv::Range(firstTileY, lastTileY + 1), [&](const cv::Range& range) {
        std::vector<uint8_t> scratch;
        for (int tileY = range.start; tileY < range.end; ++tileY) {
            const int tileTop = tileY * kTileHeight;
            const int tileHeight = (std::min)(kTileHeight, size_.height - tileTop);
            for (int tileX = firstTileX; tileX <= lastTileX; ++tileX) {
                const int tileLeft = tileX * kTileWidth;
                const int tileWidth = (std::min)(kTileWidth, size_.width - tileLeft);
                const size_t stride = tileWidth * kChannels;
                const size_t rawBytes = stride * tileHeight;
                const int index = tileY * tilesPerRow_ + tileX;
                const Tile& tile = tiles_[index];
                const uint8_t* source = tileData(index);
                std::shared_ptr<const std::vector<uint8_t>> cached;
                if (tile.length < rawBytes && cacheTiles) {
                    cached = decodedTile(index, rawBytes);
                    if (!cached) {
                        valid.store(false, std::memory_order_relaxed);
                        return;
                    }
                    source = cached->data();
                }
                else if (tile.length < rawBytes) {
                    scratch.resize(rawBytes);
                    size_t length = rawBytes;
                    if (snappy_uncompress(reinterpret_cast<const char*>(source), tile.length,
                            reinterpret_cast<char*>(scratch.data()), &length) != kSnappyOk || length != rawBytes) {
                        valid.store(false, std::memory_order_relaxed);
                        return;
                    }
                    source = scratch.data();
                }

                const int left = (std::max)(region.x, tileLeft);
                const int right = (std::min)(region.x + region.width, tileLeft + tileWidth);
                const int top = (std::max)(region.y, tileTop);
                const int bottom = (std::min)(region.y + region.height, tileTop + tileHeight);
                const size_t rowBytes = static_cast<size_t>(right - left) * kChannels;
                for (int y = top; y < bottom; ++y) {
                    const uint8_t* sourceRow = source + size_t(y - tileTop) * stride +
                        size_t(left - tileLeft) * kChannels;
                    uint8_t* targetRow = output.ptr(y - region.y) + size_t(left - region.x) * kChannels;
                    std::memcpy(targetRow, sourceRow, rowBytes);
                }
            }
        }
    });

    return valid.load(std::memory_order_relaxed) ? output : cv::Mat{};
}

cv::Mat PackedImage::decodeRegion(const cv::Rect& region) const {
    return decode(region, true);
}

cv::Mat PackedImage::decodeAll() const {
    return decode({ 0, 0, size_.width, size_.height }, false);
}

} // namespace jark
