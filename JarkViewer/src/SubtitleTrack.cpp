#include "SubtitleTrack.h"

#include "MappedFileReader.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mem.h>
}

namespace jark {
namespace {

constexpr int kSubtitleIoBufferSize = 4096;
constexpr size_t kMaxSubtitleFileBytes = 32ull << 20;
constexpr size_t kMaxSubtitleCues = 50000;
constexpr size_t kMaxCueTextBytes = 4096;

std::string truncateCueUtf8(std::string text) {
    if (text.size() <= kMaxCueTextBytes)
        return text;
    size_t end = kMaxCueTextBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u)
        --end;
    if (end < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[end]);
        size_t seqLen = 1;
        if ((lead & 0xE0u) == 0xC0u) seqLen = 2;
        else if ((lead & 0xF0u) == 0xE0u) seqLen = 3;
        else if ((lead & 0xF8u) == 0xF0u) seqLen = 4;
        if (end + seqLen <= kMaxCueTextBytes)
            end += seqLen;
    }
    text.resize(end);
    return text;
}

struct SubtitleBufferContext {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t offset = 0;
};

int subtitleIoRead(void* opaque, uint8_t* buffer, int bufferSize) {
    auto* ctx = static_cast<SubtitleBufferContext*>(opaque);
    if (!ctx || !buffer || bufferSize <= 0 || ctx->offset > ctx->size)
        return AVERROR(EINVAL);
    const size_t remaining = ctx->size - ctx->offset;
    const size_t toCopy = (std::min)(static_cast<size_t>(bufferSize), remaining);
    if (toCopy == 0)
        return AVERROR_EOF;
    if (!safeMappedCopy(buffer, ctx->data + ctx->offset, toCopy))
        return AVERROR(EIO);
    ctx->offset += toCopy;
    return static_cast<int>(toCopy);
}

int64_t subtitleIoSeek(void* opaque, int64_t offset, int whence) {
    auto* ctx = static_cast<SubtitleBufferContext*>(opaque);
    if (!ctx)
        return AVERROR(EINVAL);
    const int64_t size = static_cast<int64_t>(ctx->size);
    if (whence == AVSEEK_SIZE)
        return size;
    const int64_t current = static_cast<int64_t>(ctx->offset);
    const int baseWhence = whence & ~AVSEEK_FORCE;
    int64_t target = 0;
    if (baseWhence == SEEK_SET) {
        if (offset < 0 || offset > size) return AVERROR(EINVAL);
        target = offset;
    }
    else if (baseWhence == SEEK_CUR) {
        if (offset < 0) { if (offset < -current) return AVERROR(EINVAL); }
        else if (offset > size - current) return AVERROR(EINVAL);
        target = current + offset;
    }
    else if (baseWhence == SEEK_END) {
        if (offset > 0 || offset < -size) return AVERROR(EINVAL);
        target = size + offset;
    }
    else {
        return AVERROR(EINVAL);
    }
    ctx->offset = static_cast<size_t>(target);
    return target;
}

int denyExternalSubtitleIoOpen(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) {
    return AVERROR(EPERM);
}

void finalizeTrack(SubtitleTrack::Track& track) {
    std::stable_sort(track.cues.begin(), track.cues.end(),
        [](const auto& a, const auto& b) { return a.startMs < b.startMs; });
    track.prefixMaxEndMs.resize(track.cues.size());
    int64_t runningMax = (std::numeric_limits<int64_t>::min)();
    for (size_t i = 0; i < track.cues.size(); ++i) {
        if (track.cues[i].endMs > runningMax)
            runningMax = track.cues[i].endMs;
        track.prefixMaxEndMs[i] = runningMax;
    }
}

bool parseUnsignedInt64(std::string_view text, int64_t& value) {
    if (text.empty()) return false;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
    }
    uint64_t parsed = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (ec != std::errc{} || end != text.data() + text.size() ||
        parsed > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))
        return false;
    value = static_cast<int64_t>(parsed);
    return true;
}

bool parseHmsFraction(std::string_view value, bool allowComma, int64_t& result) {
    const size_t colon1 = value.find(':');
    if (colon1 == std::string_view::npos) return false;
    const size_t colon2 = value.find(':', colon1 + 1);
    if (colon2 == std::string_view::npos) return false;
    const size_t sep = allowComma ? value.find_first_of(",.", colon2 + 1) : value.find('.', colon2 + 1);
    if (sep == std::string_view::npos) return false;

    int64_t h = 0, m = 0, s = 0;
    if (!parseUnsignedInt64(value.substr(0, colon1), h) ||
        !parseUnsignedInt64(value.substr(colon1 + 1, colon2 - colon1 - 1), m) ||
        !parseUnsignedInt64(value.substr(colon2 + 1, sep - colon2 - 1), s))
        return false;
    if (h > 100000 || m > 59 || s > 59)
        return false;

    const std::string_view frac = value.substr(sep + 1);
    if (frac.empty()) return false;
    for (const char ch : frac) {
        if (ch < '0' || ch > '9') return false;
    }
    int64_t ms = 0;
    if (frac.size() == 1) {
        ms = (frac[0] - '0') * 100;
    }
    else if (frac.size() == 2) {
        ms = ((frac[0] - '0') * 10 + (frac[1] - '0')) * 10;
    }
    else {
        ms = (frac[0] - '0') * 100 + (frac[1] - '0') * 10 + (frac[2] - '0');
    }
    result = ((h * 60 + m) * 60 + s) * 1000 + ms;
    return true;
}

std::string trim(std::string_view value) {
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return {};
    const size_t last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

bool parseTimestamp(std::string_view value, int64_t& result) {
    if (value.size() < 8)
        return false;
    return parseHmsFraction(value, true, result);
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
        for (int i = 0; i < 9; ++i) {
            comma = value.find(',', comma);
            if (comma == std::string_view::npos)
                return {}; // 逗号不足 9 个说明结构残缺，不能把时间/样式元数据当台词显示
            ++comma;
        }
        value.remove_prefix(comma);
    }
    else {
        // AVSubtitleRect::ass commonly carries the decoded event without its
        // timestamps or Dialogue prefix. Skip through the Effect field so its
        // separator is not accidentally shown when Effect is empty.
        size_t comma = 0;
        for (int i = 0; i < 8; ++i) {
            comma = value.find(',', comma);
            if (comma == std::string_view::npos)
                return {};
            ++comma;
        }
        value.remove_prefix(comma);
    }
    return truncateCueUtf8(cleanAssText(value));
}

bool parseSrt(std::string_view data, SubtitleTrack::Track& track) {
    size_t pos = 0;
    while (pos < data.size() && track.cues.size() < kMaxSubtitleCues) {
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
            if (!text.empty() && text.size() < kMaxCueTextBytes) text.push_back('\n');
            // 仅剥离合法 HTML 标签（如 <i>、</b>、<font ...>），保留数学符号 "x < 5" 或 "<3"。
            for (size_t i = 0; i < line.size() && text.size() < kMaxCueTextBytes; ++i) {
                if (line[i] == '<' && i + 1 < line.size()) {
                    const unsigned char next = static_cast<unsigned char>(line[i + 1]);
                    if (next == '/' || std::isalpha(next)) {
                        const size_t close = line.find('>', i + 2);
                        if (close != std::string::npos && close - i <= 128) {
                            i = close;
                            continue;
                        }
                    }
                }
                text.push_back(line[i]);
            }
        }
        text = truncateCueUtf8(std::move(text));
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
    bool sawSectionHeader = false;
    bool inEventsSection = false;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string_view::npos) end = data.size();
        auto line = data.substr(pos, end - pos);
        pos = end < data.size() ? end + 1 : end;
        const std::string cleanedLine = trim(line);
        line = cleanedLine;
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            sawSectionHeader = true;
            std::string section = trim(line.substr(1, line.size() - 2));
            std::transform(section.begin(), section.end(), section.begin(),
                [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            inEventsSection = (section == "events");
            continue;
        }
        // 只解析 [Events] 节内的 Format，防止 [V4+ Styles] 的 Format 覆盖事件列索引。
        if (line.starts_with("Format:")) {
            if (sawSectionHeader && !inEventsSection)
                continue;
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
        if (sawSectionHeader && !inEventsSection) continue;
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
        if (!parseHmsFraction(trim(values[startField]), false, start) ||
            !parseHmsFraction(trim(values[endField]), false, finish) ||
            finish <= start)
            continue;
        std::string text = truncateCueUtf8(cleanAssText(values[textField]));
        if (!text.empty() && track.cues.size() < kMaxSubtitleCues)
            track.cues.push_back({ start, finish, std::move(text) });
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
    // 改用只读内存映射 + 自定义 AVIO 并禁用子协议 io_open，避免恶意播放列表/MOV dref 触发网络请求或任意本地文件读取。
    MappedFileReader reader(path.wstring());
    const auto data = reader.view();
    if (!reader.isOpen() || data.empty() ||
        data.size() > static_cast<size_t>((std::numeric_limits<int64_t>::max)()))
        return;

    struct AvioDeleter {
        void operator()(AVIOContext* ctx) const {
            if (ctx) {
                av_freep(&ctx->buffer);
                avio_context_free(&ctx);
            }
        }
    };
    SubtitleBufferContext bufferCtx{ data.data(), data.size(), 0 };
    auto* avioBuffer = static_cast<uint8_t*>(av_malloc(kSubtitleIoBufferSize));
    if (!avioBuffer) return;
    AVIOContext* rawAvio = avio_alloc_context(
        avioBuffer, kSubtitleIoBufferSize, 0, &bufferCtx, subtitleIoRead, nullptr, subtitleIoSeek);
    if (!rawAvio) {
        av_free(avioBuffer);
        return;
    }
    std::unique_ptr<AVIOContext, AvioDeleter> avioGuard(rawAvio);

    AVFormatContext* format = avformat_alloc_context();
    if (!format) return;
    format->pb = avioGuard.get();
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    format->io_open = denyExternalSubtitleIoOpen;
    format->interrupt_callback = { interruptRead, &stopToken };
    if (avformat_open_input(&format, "", nullptr, nullptr) < 0) {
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
        if (!stream || !stream->codecpar) continue;
        // 解复用器支持时跳过音视频负载，其它容器仍逐包扫描以保持字幕完整。
        stream->discard = AVDISCARD_ALL;
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec) continue;
        std::unique_ptr<AVCodecContext, CodecContextDeleter> context(avcodec_alloc_context3(codec));
        if (!context || avcodec_parameters_to_context(context.get(), stream->codecpar) < 0)
            continue;
        // 必须告知解码器包时间基，否则 MKV/MP4 的毫秒包时长会被按 AV_TIME_BASE(微秒) 误缩放而一闪而过。
        context->pkt_timebase = stream->time_base;
        if (avcodec_open2(context.get(), codec, nullptr) < 0)
            continue;
        stream->discard = AVDISCARD_DEFAULT;
        EmbeddedTrack entry;
        entry.streamIndex = static_cast<int>(streamIndex);
        entry.codec = std::move(context);
        entry.track.name = streamName(stream, static_cast<int>(embedded.size()));
        trackByStream.emplace(entry.streamIndex, embedded.size());
        embedded.push_back(std::move(entry));
    }
    if (embedded.empty())
        return;

    struct PacketDeleter { void operator()(AVPacket* p) const { av_packet_free(&p); } };
    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    if (!packet) return;
    while (!stopToken.stop_requested() && av_read_frame(format, packet.get()) >= 0) {
        struct UnrefPacket { AVPacket* p; ~UnrefPacket() { av_packet_unref(p); } } unrefGuard{ packet.get() };
        const auto found = trackByStream.find(packet->stream_index);
        if (found != trackByStream.end()) {
            auto& entry = embedded[found->second];
            if (entry.track.cues.size() >= kMaxSubtitleCues)
                continue;
            const AVStream* stream = format->streams[packet->stream_index];
            struct SubtitleGuard {
                AVSubtitle value{};
                bool active = false;
                ~SubtitleGuard() { if (active) avsubtitle_free(&value); }
            } subGuard;
            int got = 0;
            if (avcodec_decode_subtitle2(entry.codec.get(), &subGuard.value, &got, packet.get()) >= 0 && got) {
                subGuard.active = true;
                int64_t base = 0;
                bool validBase = true;
                if (packet->pts != AV_NOPTS_VALUE && stream->time_base.num > 0 && stream->time_base.den > 0) {
                    base = av_rescale_q(packet->pts, stream->time_base, AVRational{ 1, 1000 });
                    validBase = (base != AV_NOPTS_VALUE);
                }
                if (validBase && subGuard.value.rects) {
                    const int64_t startDisp = static_cast<int64_t>(subGuard.value.start_display_time);
                    const int64_t endDisp = subGuard.value.end_display_time > subGuard.value.start_display_time
                        ? static_cast<int64_t>(subGuard.value.end_display_time)
                        : startDisp + 4000LL;
                    constexpr int64_t kMaxI64 = (std::numeric_limits<int64_t>::max)();
                    if (base <= kMaxI64 - endDisp) {
                        const int64_t start = base + startDisp;
                        const int64_t finish = base + endDisp;
                        for (unsigned i = 0; i < subGuard.value.num_rects && entry.track.cues.size() < kMaxSubtitleCues; ++i) {
                            const AVSubtitleRect* rect = subGuard.value.rects[i];
                            if (!rect) continue;
                            const char* raw = rect->ass ? rect->ass : rect->text;
                            if (!raw) continue;
                            std::string text = rect->ass ? assRectText(raw) : truncateCueUtf8(trim(raw));
                            if (text.empty()) continue;
                            entry.track.cues.push_back({ start, finish, std::move(text) });
                        }
                    }
                }
            }
        }
    }
    for (auto& entry : embedded) {
        if (entry.track.cues.empty()) continue;
        finalizeTrack(entry.track);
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
        struct LoadingReset {
            std::atomic<bool>& flag;
            ~LoadingReset() { flag.store(false, std::memory_order_release); }
        } resetGuard{ loading_ };

        try {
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

            if (!loaded.empty() && !stopToken.stop_requested()) {
                std::lock_guard lock(mutex_);
                tracks_ = std::move(loaded);
                selected_ = 0;
            }
        }
        catch (...) {
            // 防止异常逃逸出 std::jthread 导致 std::terminate
        }
    });
}

bool SubtitleTrack::parseFile(const std::filesystem::path& path, Track& track) {
    track = {};
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;
    // 定长分块限额读取（<= 32 MiB），消除 file_size 与 istreambuf_iterator 之间的 TOCTOU 无界读风险。
    std::string data;
    char chunk[65536];
    while (file) {
        file.read(chunk, sizeof(chunk));
        const std::streamsize got = file.gcount();
        if (got <= 0)
            break;
        if (static_cast<size_t>(got) > kMaxSubtitleFileBytes - data.size())
            return false;
        data.append(chunk, static_cast<size_t>(got));
    }
    if (data.empty())
        return false;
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
        finalizeTrack(track);
    return parsed;
}

std::vector<SubtitleTrack::Track> SubtitleTrack::tracks() const {
    std::lock_guard lock(mutex_);
    return tracks_;
}

std::vector<SubtitleTrack::TrackSummary> SubtitleTrack::trackSummaries() const {
    std::lock_guard lock(mutex_);
    std::vector<TrackSummary> summaries;
    summaries.reserve(tracks_.size());
    for (const auto& track : tracks_)
        summaries.push_back({ track.name, track.format, track.external, track.cues.size() });
    return summaries;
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
    const auto& track = tracks_[selected_];
    const auto& cues = track.cues;
    const auto it = std::upper_bound(cues.begin(), cues.end(), positionMs,
        [](int64_t value, const Cue& cue) { return value < cue.startMs; });
    if (it == cues.begin()) return std::nullopt;

    const bool hasPrefix = track.prefixMaxEndMs.size() == cues.size();
    std::vector<const Cue*> active;
    size_t idx = static_cast<size_t>(it - cues.begin());
    while (idx > 0) {
        --idx;
        if (hasPrefix && track.prefixMaxEndMs[idx] <= positionMs)
            break;
        if (positionMs < cues[idx].endMs)
            active.push_back(&cues[idx]);
    }
    if (active.empty()) return std::nullopt;
    if (active.size() == 1) return *active[0];

    std::reverse(active.begin(), active.end());
    Cue merged;
    merged.startMs = active.back()->startMs;
    merged.endMs = active.front()->endMs;
    for (const Cue* cue : active) {
        if (cue->endMs < merged.endMs) merged.endMs = cue->endMs;
        if (!merged.text.empty()) merged.text.push_back('\n');
        merged.text += cue->text;
    }
    return merged;
}

} // namespace jark
