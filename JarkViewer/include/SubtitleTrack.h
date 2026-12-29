#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace jark {

class SubtitleTrack {
public:
    struct Cue {
        int64_t startMs = 0;
        int64_t endMs = 0;
        std::string text;
    };

    struct Track {
        std::string name;
        std::string format;
        bool external = false;
        std::vector<Cue> cues;
        std::vector<int64_t> prefixMaxEndMs; // 与 cues 对齐，用于 O(logN+K) 检索重叠字幕
    };

    ~SubtitleTrack();
    struct TrackSummary {
        std::string name;
        std::string format;
        bool external = false;
        size_t cueCount = 0;
    };
    SubtitleTrack() = default;
    SubtitleTrack(const SubtitleTrack&) = delete;
    SubtitleTrack& operator=(const SubtitleTrack&) = delete;

    void load(const std::filesystem::path& videoPath);
    static bool parseFile(const std::filesystem::path& path, Track& track);
    void clear();
    bool isLoading() const noexcept { return loading_.load(std::memory_order_acquire); }
    std::vector<Track> tracks() const;
    std::vector<TrackSummary> trackSummaries() const;
    int selected() const;
    void select(int index);
    std::optional<Cue> cueAt(int64_t positionMs) const;

private:
    mutable std::mutex mutex_;
    std::vector<Track> tracks_;
    int selected_ = -1;
    std::atomic<bool> loading_ = false;
    std::jthread worker_;
};

} // namespace jark
