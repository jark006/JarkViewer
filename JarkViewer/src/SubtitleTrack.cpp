#include "SubtitleTrack.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>
#include <unordered_map>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace jark {
namespace {

std::string trim(std::string_view value) {
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return {};
    const size_t last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

bool parseTimestamp(std::string_view value, int64_t& result) {
    int h = 0, m = 0, s = 0, ms = 0;
    if (value.size() < 8)
        return false;
    const size_t decimal = value.find_first_of(",.");
    if (decimal == std::string_view::npos)
        return false;
    std::string normalized(value);
    normalized[decimal] = ',';
    if (std::sscanf(normalized.c_str(), "%d:%d:%d,%d", &h, &m, &s, &ms) != 4)
        return false;
    if (decimal < 6 || h < 0 || m < 0 || m > 59 || s < 0 || s > 59)
        return false;
    const size_t fractionalDigits = value.size() - decimal - 1;
    if (fractionalDigits == 1) ms *= 100;
    else if (fractionalDigits == 2) ms *= 10;
    result = ((int64_t(h) * 60 + m) * 60 + s) * 1000 + std::clamp(ms, 0, 999);
    return true;
}

std::string cleanAssText(std::string_view input) {
    // ASS override blocks contain drawing/style directives. Skip vector drawings while retaining
    // readable dialogue and line breaks before/after a \pN drawing-mode override.
    std::string out;
    bool drawingMode = false;
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '{') {
            const size_t close = input.find('}', i + 1);
            if (close == std::string_view::npos) break;
            const auto overrideText = input.substr(i + 1, close - i - 1);
            for (size_t command = 0; command + 2 < overrideText.size(); ++command) {
                if (overrideText[command] != '\\' || overrideText[command + 1] != 'p' ||
                    !std::isdigit(static_cast<unsigned char>(overrideText[command + 2])))
                    continue;
                size_t digitsEnd = command + 2;
                int drawingLevel = 0;
                while (digitsEnd < overrideText.size() &&
                    std::isdigit(static_cast<unsigned char>(overrideText[digitsEnd]))) {
                    drawingLevel = drawingLevel < 1000
                        ? drawingLevel * 10 + overrideText[digitsEnd] - '0' : 10000;
                    ++digitsEnd;
                }
                drawingMode = drawingLevel != 0;
                command = digitsEnd - 1;
            }
            i = close;
            continue;
        }
        if (input[i] == '}')
            continue;
        if (drawingMode)
            continue;
        if (input[i] == '\\' && i + 1 < input.size() && (input[i + 1] == 'N' || input[i + 1] == 'n')) {
            out.push_back('\n'); ++i;
        }
        else if (input[i] == '\\' && i + 1 < input.size() && input[i + 1] == 'h') {
            out.push_back(' '); ++i;
        }
        else out.push_back(input[i]);
    }
    return trim(out);
}

std::string utf8Path(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

std::string assRectText(const char* raw) {
    std::string_view value(raw);
    if (value.starts_with("Dialogue:")) {
        value.remove_prefix(9);
        size_t comma = 0;
        // FFmpeg may include the Dialogue prefix but omit the trailing Effect field.
        for (int i = 0; i < 9; ++i) {
            comma = value.find(',', comma);
            if (comma == std::string_view::npos) break;
            ++comma;
        }
        if (comma < value.size()) value.remove_prefix(comma);
        else return cleanAssText(value);
    }
    else {
        // AVSubtitleRect::ass commonly carries the decoded event without its
        // timestamps or Dialogue prefix. Skip through the Effect field so its
        // separator is not accidentally shown when Effect is empty.
        size_t comma = 0;
        for (int i = 0; i < 8; ++i) {
            comma = value.find(',', comma);
            if (comma == std::string_view::npos) return cleanAssText(value);
            ++comma;
        }
        value.remove_prefix(comma);
    }
    return cleanAssText(value);
}

bool parseSrt(std::string_view data, SubtitleTrack::Track& track) {
    size_t pos = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string_view::npos) end = data.size();
        std::string line = trim(data.substr(pos, end - pos));
        pos = end < data.size() ? end + 1 : end;
        const size_t arrow = line.find("-->");
        if (arrow == std::string::npos) continue;
        int64_t start = 0, finish = 0;
        const std::string left = trim(std::string_view(line).substr(0, arrow));
        std::string right = trim(std::string_view(line).substr(arrow + 3));
        const size_t settings = right.find_first_of(" \t");
        if (settings != std::string::npos) right.resize(settings);
        if (!parseTimestamp(left, start) || !parseTimestamp(right, finish) || finish <= start) continue;
        std::string text;
        while (pos < data.size()) {
            end = data.find('\n', pos);
            if (end == std::string_view::npos) end = data.size();
            line = trim(data.substr(pos, end - pos));
            pos = end < data.size() ? end + 1 : end;
            if (line.empty()) break;
            if (!text.empty()) text.push_back('\n');
            // SRT's common HTML emphasis tags are removed while preserving their text.
            bool tag = false;
            for (char ch : line) {
                if (ch == '<') tag = true;
                else if (ch == '>') tag = false;
                else if (!tag) text.push_back(ch);
            }
        }
        if (!text.empty()) track.cues.push_back({ start, finish, std::move(text) });
    }
    return !track.cues.empty();
}

bool parseAss(std::string_view data, SubtitleTrack::Track& track) {
    std::vector<std::string> fields{
        "Layer", "Start", "End", "Style", "Name", "MarginL", "MarginR", "MarginV", "Effect", "Text"
    };
    size_t startField = 1;
    size_t endField = 2;
    size_t textField = fields.size() - 1;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string_view::npos) end = data.size();
        auto line = data.substr(pos, end - pos);
        pos = end < data.size() ? end + 1 : end;
        const std::string cleanedLine = trim(line);
        line = cleanedLine;
        if (line.starts_with("Format:")) {
            fields.clear();
            std::string_view format = line.substr(7);
            size_t fieldPos = 0;
            while (fieldPos <= format.size()) {
                const size_t comma = format.find(',', fieldPos);
                fields.push_back(trim(format.substr(fieldPos,
                    comma == std::string_view::npos ? format.size() - fieldPos : comma - fieldPos)));
                if (comma == std::string_view::npos) break;
                fieldPos = comma + 1;
            }
            startField = endField = textField = fields.size();
            for (size_t i = 0; i < fields.size(); ++i) {
                std::string name = fields[i];
                std::transform(name.begin(), name.end(), name.begin(),
                    [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                if (name == "start") startField = i;
                else if (name == "end") endField = i;
                else if (name == "text") textField = i;
            }
            continue;
        }
        if (!line.starts_with("Dialogue:")) continue;
        line.remove_prefix(9);
        if (startField >= fields.size() || endField >= fields.size() || textField >= fields.size() ||
            textField + 1 != fields.size())
            continue;
        std::vector<std::string_view> values;
        values.reserve(fields.size());
        size_t from = 0;
        for (size_t i = 0; i + 1 < fields.size(); ++i) {
            const size_t comma = line.find(',', from);
            if (comma == std::string_view::npos) break;
            values.push_back(line.substr(from, comma - from));
            from = comma + 1;
        }
        if (values.size() != fields.size() - 1)
            continue;
        values.push_back(line.substr(from));
        int64_t start = 0, finish = 0;
        auto assTime = [](std::string_view value, int64_t& ms) {
            int h = 0, m = 0, s = 0, cs = 0;
            if (std::sscanf(std::string(value).c_str(), "%d:%d:%d.%d", &h, &m, &s, &cs) != 4) return false;
            ms = ((int64_t(h) * 60 + m) * 60 + s) * 1000 + cs * 10;
            return true;
        };
        if (!assTime(trim(values[startField]), start) || !assTime(trim(values[endField]), finish) || finish <= start)
            continue;
        std::string text = cleanAssText(values[textField]);
        if (!text.empty()) track.cues.push_back({ start, finish, std::move(text) });
    }
    return !track.cues.empty();
}

std::string streamName(const AVStream* stream, int number) {
    if (const AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0))
        return title->value;
    if (const AVDictionaryEntry* language = av_dict_get(stream->metadata, "language", nullptr, 0))
        return std::string("Track ") + std::to_string(number + 1) + " [" + language->value + "]";
    return "Track " + std::to_string(number + 1);
}

int interruptRead(void* opaque) {
    return static_cast<std::stop_token*>(opaque)->stop_requested() ? 1 : 0;
}

void loadEmbedded(const std::filesystem::path& path, std::vector<SubtitleTrack::Track>& tracks,
    std::stop_token stopToken) {
    AVFormatContext* format = nullptr;
    const std::string pathBytes = utf8Path(path);
    format = avformat_alloc_context();
    if (!format) return;
    format->interrupt_callback = { interruptRead, &stopToken };
    if (avformat_open_input(&format, pathBytes.c_str(), nullptr, nullptr) < 0) {
        if (format) avformat_close_input(&format);
        return;
    }
    struct FormatGuard { AVFormatContext* value; ~FormatGuard() { avformat_close_input(&value); } } formatGuard{ format };
    if (avformat_find_stream_info(format, nullptr) < 0) return;

    struct CodecContextDeleter {
        void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
    };
    struct EmbeddedTrack {
        int streamIndex = -1;
        std::unique_ptr<AVCodecContext, CodecContextDeleter> codec;
        SubtitleTrack::Track track;
    };
    std::vector<EmbeddedTrack> embedded;
    std::unordered_map<int, size_t> trackByStream;
    for (unsigned streamIndex = 0; streamIndex < format->nb_streams; ++streamIndex) {
        AVStream* stream = format->streams[streamIndex];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec) continue;
        std::unique_ptr<AVCodecContext, CodecContextDeleter> context(avcodec_alloc_context3(codec));
        if (!context || avcodec_parameters_to_context(context.get(), stream->codecpar) < 0 ||
            avcodec_open2(context.get(), codec, nullptr) < 0)
            continue;
        EmbeddedTrack entry;
        entry.streamIndex = static_cast<int>(streamIndex);
        entry.codec = std::move(context);
        entry.track.name = streamName(stream, static_cast<int>(embedded.size()));
        trackByStream.emplace(entry.streamIndex, embedded.size());
        embedded.push_back(std::move(entry));
    }
    if (embedded.empty())
        return;

    AVPacket* packet = av_packet_alloc();
    if (!packet) return;
    while (!stopToken.stop_requested() && av_read_frame(format, packet) >= 0) {
        const auto found = trackByStream.find(packet->stream_index);
        if (found != trackByStream.end()) {
            auto& entry = embedded[found->second];
            const AVStream* stream = format->streams[packet->stream_index];
            AVSubtitle subtitle{};
            int got = 0;
            if (avcodec_decode_subtitle2(entry.codec.get(), &subtitle, &got, packet) >= 0 && got) {
                const int64_t base = packet->pts == AV_NOPTS_VALUE ? 0
                    : av_rescale_q(packet->pts, stream->time_base, AVRational{ 1, 1000 });
                for (unsigned i = 0; i < subtitle.num_rects; ++i) {
                    const AVSubtitleRect* rect = subtitle.rects[i];
                    const char* raw = rect->ass ? rect->ass : rect->text;
                    if (!raw) continue;
                    std::string text = rect->ass ? assRectText(raw) : trim(raw);
                    if (text.empty()) continue;
                    const int64_t start = base + subtitle.start_display_time;
                    const int64_t finish = base + (subtitle.end_display_time > subtitle.start_display_time
                        ? subtitle.end_display_time : subtitle.start_display_time + 4000);
                    entry.track.cues.push_back({ start, finish, std::move(text) });
                }
                avsubtitle_free(&subtitle);
            }
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    for (auto& entry : embedded) {
        if (entry.track.cues.empty()) continue;
        std::stable_sort(entry.track.cues.begin(), entry.track.cues.end(),
            [](const auto& a, const auto& b) { return a.startMs < b.startMs; });
        tracks.push_back(std::move(entry.track));
    }
}

} // namespace

SubtitleTrack::~SubtitleTrack() {
    clear();
}

void SubtitleTrack::clear() {
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    std::lock_guard lock(mutex_);
    tracks_.clear();
    selected_ = -1;
    loading_.store(false, std::memory_order_release);
}

void SubtitleTrack::load(const std::filesystem::path& videoPath) {
    clear();
    loading_.store(true, std::memory_order_release);
    worker_ = std::jthread([this, videoPath](std::stop_token stopToken) {
        std::vector<Track> loaded;
        loadEmbedded(videoPath, loaded, stopToken);
        if (stopToken.stop_requested()) return;
        // Keep same-name sidecars available as selectable tracks even when the
        // container has subtitles. Embedded tracks stay first and remain default.
        const auto stem = videoPath.parent_path() / videoPath.stem();
        for (const bool extraDot : { false, true }) {
            bool sidecarLoaded = false;
            for (const auto& extension : { L".srt", L".ass", L".ssa" }) {
                if (stopToken.stop_requested()) return;
                auto path = stem;
                if (extraDot) path += L".";
                path += extension;
                Track track;
                if (parseFile(path, track)) {
                    loaded.push_back(std::move(track));
                    sidecarLoaded = true;
                    break;
                }
            }
            if (sidecarLoaded) break;
        }

        if (!loaded.empty()) {
            std::lock_guard lock(mutex_);
            tracks_ = std::move(loaded);
            selected_ = 0;
        }
        loading_.store(false, std::memory_order_release);
    });
}

bool SubtitleTrack::parseFile(const std::filesystem::path& path, Track& track) {
    track = {};
    std::error_code sizeError;
    const auto fileSize = std::filesystem::file_size(path, sizeError);
    if (sizeError || fileSize > (32ull << 20))
        return false;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    std::string data((std::istreambuf_iterator<char>(file)), {});
    if (data.starts_with("\xEF\xBB\xBF"))
        data.erase(0, 3);
    track.name = utf8Path(path.filename());
    std::wstring extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    track.external = true;
    track.format = extension == L".srt" ? "SRT" : extension == L".ass" ? "ASS" : "SSA";
    const bool parsed = extension == L".srt" ? parseSrt(data, track)
        : (extension == L".ass" || extension == L".ssa") && parseAss(data, track);
    if (parsed)
        std::stable_sort(track.cues.begin(), track.cues.end(), [](const auto& a, const auto& b) { return a.startMs < b.startMs; });
    return parsed;
}

std::vector<SubtitleTrack::Track> SubtitleTrack::tracks() const {
    std::lock_guard lock(mutex_);
    return tracks_;
}

int SubtitleTrack::selected() const {
    std::lock_guard lock(mutex_);
    return selected_;
}

void SubtitleTrack::select(int index) {
    std::lock_guard lock(mutex_);
    selected_ = index >= 0 && index < static_cast<int>(tracks_.size()) ? index : -1;
}

std::optional<SubtitleTrack::Cue> SubtitleTrack::cueAt(int64_t positionMs) const {
    std::lock_guard lock(mutex_);
    if (selected_ < 0 || selected_ >= static_cast<int>(tracks_.size())) return std::nullopt;
    const auto& cues = tracks_[selected_].cues;
    const auto it = std::upper_bound(cues.begin(), cues.end(), positionMs,
        [](int64_t value, const Cue& cue) { return value < cue.startMs; });
    if (it == cues.begin()) return std::nullopt;
    const Cue& cue = *std::prev(it);
    return positionMs < cue.endMs ? std::optional<Cue>(cue) : std::nullopt;
}

} // namespace jark
