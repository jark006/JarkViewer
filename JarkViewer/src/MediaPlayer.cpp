#include "MediaPlayer.h"

#include "AudioSpectrumAnalyzer.h"

#include "AudioOutput.h"
#include "MediaDecoder.h"
#include "jarkUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

namespace jark {
namespace {

    // 视频队列上限：解码最多领先播放这么多帧且受总字节预算约束（至少留 1 帧避免单帧超大时死锁）
    constexpr size_t kMaxQueuedVideoFrames = 6;
    constexpr size_t kMaxQueuedVideoBytes = 256ULL << 20;

    // 显示提前量：让 UI 定时刷新（约 15.6ms）总能拿到到点的帧
    constexpr int64_t kFrameLeadMs = 20;
    constexpr int64_t kAudioFramesPerMs = MediaDecoder::kOutputSampleRate / 1000;
    constexpr int64_t kMaxSafeAudioMs = (std::numeric_limits<int64_t>::max)() / kAudioFramesPerMs;
    constexpr int64_t kMaxInitialSilenceMs = 3600'000; // 单次首包静音补齐上限 1 小时，防恶意极大 PTS 死循环

    int64_t safeMsToAudioFrames(int64_t ms) noexcept {
        if (ms <= 0)
            return 0;
        if (ms >= kMaxSafeAudioMs)
            return kMaxSafeAudioMs * kAudioFramesPerMs;
        return ms * kAudioFramesPerMs;
    }

    size_t queuedFrameBytes(const VideoFrame& vf) noexcept {
        if (!vf.image.empty())
            return vf.image.total() * vf.image.elemSize();
        return 0;
    }

    struct QueuedFrame {
        VideoFrame image;
        int64_t ptsMs = 0;
        size_t bytes = 0;
    };

    int64_t elapsedMs(std::chrono::steady_clock::time_point from) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - from).count();
    }

} // namespace

// 视频与音频各占一个解码器实例 + 一个线程（所以这里有两个 MediaDecoder）。
//
// 为什么不能共用一个线程：视频必须按"播放端取帧"背压（队列只留 6 帧、约 200ms，
// 一帧就是几 MB，不能无上限地解在前面），而音频必须永远跑在播放位置前面（声卡队列
// 空了声音就卡）。两条路抢同一个线程时，视频队列一满，整个循环就卡在等播放端取帧上，
// 音频提交被迫一起停下 —— 于是：
//   视频队满 → 音频提交掉到 1 倍速以下 → 声卡饿死、播放时钟停住 →
//   播放端按时钟判"还没到点"、不再取帧 → 视频队列永远满 —— 自锁成永久卡顿
// （实况照片"画面卡 + 声音一卡一卡"就是这一个故障的两个表现：时钟停住后画面也停）。
// 拆开后视频线程只受队列上限约束、音频线程只受声卡队列约束，互不牵连；音频提前约
// 2 秒提交（AudioOutput::kMaxQueuedFrames），取帧偶发的延迟吃不掉它。
//
// seek 复用同一条分工：命令用序号发布（见 requestSeek），两个线程各自把自家解码器
// 定位到关键帧；谁负责时钟由"有没有声卡"决定（有就由音频线程重设基线，因为时钟就是
// 声卡的已播样本数），这样时钟永远只有一个写者。
struct MediaPlayer::Impl {
    MediaInfo mediaInfo;
    std::vector<int16_t> silenceBuffer;
    std::unique_ptr<MediaDecoder> videoDecoder;   // 只解视频
    std::unique_ptr<MediaDecoder> audioDecoder;   // 只解音频（无音轨时为空）
    std::unique_ptr<AudioOutput> audio;

    std::jthread videoThread;
    std::jthread audioThread;

    std::mutex queueMutex;
    std::condition_variable queueSpaceAvailable;
    std::condition_variable queueNotEmpty;
    std::deque<QueuedFrame> videoQueue;
    size_t queuedVideoBytes = 0;
    VideoFrame currentFrame;

    std::atomic<bool> stopRequested{ false };
    std::atomic<bool> videoDecodeFinished{ true };
    std::atomic<bool> audioDecodeFinished{ true };
    std::atomic<int64_t> decodedFrames{ 0 };
    std::atomic<int64_t> presentedFrames{ 0 };
    std::atomic<int64_t> lastFramePtsMs{ 0 };
    std::atomic<int64_t> lastDecodedVideoPtsMs{ 0 };
    std::atomic<bool> paused{ false };
    std::atomic<bool> videoEof{ false };
    // seek 落点：只交出"覆盖目标时刻"的那一帧，见 acquireFrame
    std::atomic<bool> landingPending{ false };

    // —— 时钟 ——
    // 唯一变量是"播放中累计的毫秒"：有声卡时取已播样本数（voice 一停就冻住，所以
    // 暂停不用另外处理），没有声卡时按墙上时间累计（暂停时停止累计）。
    // 起播与 seek 时重设基线。
    mutable std::mutex clockMutex;
    mutable int64_t clockBaseMs = 0;
    int64_t audioBaseFrames = 0;
    mutable int64_t sysElapsedMs = 0;
    mutable std::chrono::steady_clock::time_point sysSegmentStart;
    mutable bool sysRunning = false;

    // —— seek 命令 ——
    // 目标、模式与序号在 seekMutex 下成组发布，避免读到上一序号与下一目标的混合状态。
    // 只保留最新目标 = 拖动时在途的旧请求自动作废，不做累积记录。
    struct SeekCommand {
        int64_t targetMs = 0;
        bool exact = true;
    };

    std::atomic<uint64_t> seekSerial{ 0 };
    std::atomic<int64_t> seekTargetMs{ 0 };
    std::atomic<bool> seekExact{ true };
    uint64_t videoSeenSerial = 0;
    uint64_t audioSeenSerial = 0;
    std::atomic<uint64_t> videoAppliedSerial{ 0 };
    std::atomic<uint64_t> audioAppliedSerial{ 0 };
    std::mutex seekMutex;
    std::condition_variable seekSignal;

    // 视频线程专用：落点过滤的界线（< 0 表示不作过滤）
    int64_t dropBeforeMs = -1;
    // 视频线程专用：当前这次 seek 是不是"拖动预览"（只跳到关键帧）
    bool previewMode = false;
    // 视频线程专用：拖动预览只交关键帧那一帧，交出后就停下等下一次 seek。
    // 不这么做的话，解码线程会顺着关键帧继续解、把"未到目标"的帧一帧帧送出来
    // （它们的 PTS 都早于已被重设到目标的时钟，全都算"到点"），画面看起来像在追赶
    bool previewHold = false;
    // 音频线程专用：音轨已解到末尾（线程随后转入"补静音 / 等 seek"）
    bool audioEof = false;
    // 原始时间轴上的已提交样本位置，保留每批音频不足一毫秒的部分。
    int64_t submittedAudioFrames = 0;

    bool hasAudio = false;
    int64_t mediaStartMs = 0;
    int64_t mediaDurationMs = 0;
    int64_t frameStepMs = 33;
    double exactFrameDurationMs = 33.333333;
    // 单帧步进连按合并锚点：避免在途异步 seek 未落位时连按回退到旧 PTS，且兼容 23.976fps 交替 41/42ms 间隔。
    std::optional<double> stepAnchorMs;
    bool audioDeviceFailed = false;
    // 播放态精确 seek 期间短暂挂起声卡恢复，等视频侧落位（或短超时）后再同步推进主时钟，减少音画短暂失步跳帧。
    std::atomic<bool> audioHoldForSeek{ false };
    // 记录最近一次有效时钟值，声卡突发 OnVoiceError 掉线时无缝切换到系统时钟不回跳。
    mutable int64_t lastAudioClockMs = 0;
    mutable bool audioFallbackActive = false;

    // 实时频谱：分析器在 start() 里建（那时线程还没起）、stop() 里随线程一起收，
    // 指针本身在整个播放会话里是稳定的，所以音频线程可以直接解引用；
    // 开关是原子的，界面想开就开，不必与音频线程同步
    std::unique_ptr<AudioSpectrumAnalyzer> spectrum;
    std::atomic<bool> spectrumEnabled{ false };

    // 时钟：clockBaseMs + 播放中累计
    int64_t clockMs() const {
        std::lock_guard<std::mutex> lock(clockMutex);

        int64_t elapsed = 0;
        if (audio && !audio->hasError() && !audioFallbackActive) {
            const int64_t played = audio->playedFrames() - audioBaseFrames;
            elapsed = played > 0 ? played * 1000 / MediaDecoder::kOutputSampleRate : 0;
            lastAudioClockMs = clockBaseMs + (elapsed > 0 ? elapsed : 0);
        }
        else {
            if (audio && audio->hasError() && !audioFallbackActive) {
                audioFallbackActive = true;
                clockBaseMs = lastAudioClockMs > 0 ? lastAudioClockMs : clockBaseMs;
                sysElapsedMs = 0;
                sysSegmentStart = std::chrono::steady_clock::now();
                sysRunning = !paused.load();
            }
            if (sysRunning) {
                elapsed = sysElapsedMs + elapsedMs(sysSegmentStart);
            }
            else {
                elapsed = sysElapsedMs;
            }
        }

        int64_t clock = clockBaseMs + (elapsed > 0 ? elapsed : 0);
        // 上限留一帧余量：最后一帧的时间戳常常略超容器时长（切片的 duration 会短一点），
        // 卡死在时长上会让 hasFinished() 的"时钟 ≥ 最后一帧"永远不成立——播完就停不下来了
        const int64_t upper = mediaDurationMs > 0 ? mediaDurationMs + frameStepMs : 0;
        if (upper > 0 && clock > upper)
            clock = upper;
        return clock;
    }

    // 把时钟搬到目标位置（seek / 起播用）。只有声卡那一侧或视频那一侧会来写，
    // 按 hasAudio 二选一，绝不两个线程同时改同一个基线
    void rebaseClockForAudio(int64_t target) {
        std::lock_guard<std::mutex> lock(clockMutex);
        audioBaseFrames = audio ? audio->playedFrames() : 0;
        clockBaseMs = target;
        lastAudioClockMs = target;
        sysElapsedMs = 0;
        sysSegmentStart = std::chrono::steady_clock::now();
    }

    void rebaseClockForSystemClock(int64_t target) {
        std::lock_guard<std::mutex> lock(clockMutex);
        clockBaseMs = target;
        lastAudioClockMs = target;
        sysElapsedMs = 0;
        sysSegmentStart = std::chrono::steady_clock::now();
    }

    // —— seek 命令的发布与取用 ——

    void requestSeek(int64_t target, bool exact) {
        {
            std::lock_guard seekLock(seekMutex);
            std::lock_guard queueLock(queueMutex);
            // 发布命令时立即作废旧帧并置位 landingPending，消除 UI 在 worker 唤醒前的竞态窗口。
            videoQueue.clear();
            queuedVideoBytes = 0;
            if (videoDecoder)
                landingPending.store(true);
            seekTargetMs.store(target);
            seekExact.store(exact);
            seekSerial.fetch_add(1);
        }
        seekSignal.notify_all();
        queueSpaceAvailable.notify_all();
    }

    bool takeSeek(uint64_t& seen, SeekCommand& command) {
        std::lock_guard lock(seekMutex); // 序号、目标与精确模式必须属于同一条命令
        const uint64_t serial = seekSerial.load();
        if (serial == seen)
            return false;
        seen = serial;
        command.targetMs = seekTargetMs.load();
        command.exact = seekExact.load();
        return true;
    }

    // 音轨排空后要补静音到哪：有时长就补到时长；时长未知时补到"已解码最后帧 + 一帧"，
    // 避免视频解到 EOF 但队列里还有未呈现帧时音频线程提前停补静音、主时钟停摆导致死锁。
    int64_t silenceUntilMs() const {
        if (mediaDurationMs > 0)
            return mediaDurationMs;
        if (videoDecodeFinished.load()) {
            const int64_t maxPts = (std::max)(lastFramePtsMs.load(), lastDecodedVideoPtsMs.load());
            constexpr int64_t kMaxI64 = (std::numeric_limits<int64_t>::max)();
            return maxPts <= kMaxI64 - frameStepMs ? maxPts + frameStepMs : kMaxI64;
        }
        return (std::numeric_limits<int64_t>::max)();
    }

    // 把音频摆到 seek 目标上的活儿交给了解码器（MediaDecoder::setSkipBeforeMs）：
    // 这里以前只裁"seek 后的第一块"，而落点常常远在目标之前（视频关键帧上），
    // 于是第二块起就被当成正常音频送出去了 —— 听感就是 seek 之后先冒出半秒到几秒
    // 的旧声音（像在快放）才回到正确位置。
    // 提交一批音频的结果：Ok = 已提交；Seek = 来了新的 seek（回外层处理）；
    // Stop = 停止请求。**提交失败要重试、不能丢**——丢一批就是声音里一个
    // 20ms 的空洞，听感就是"一卡一卡"
    enum class SubmitResult { Ok, Seek, Stop };

    SubmitResult submitAudio(const std::vector<int16_t>& samples, std::stop_token stopToken) {
        while (!stopToken.stop_requested() && !stopRequested.load()) {
            if (audioSeenSerial != seekSerial.load())
                return SubmitResult::Seek;

            if (!audio || audio->hasError())
                return SubmitResult::Ok; // 无输出设备或设备掉线：退回系统时钟，样本不再阻塞队列

            if (audio->queuedFrames() >= AudioOutput::kMaxQueuedFrames ||
                audio->queuedBuffers() >= AudioOutput::kMaxQueuedBuffers) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            if (audio->submit(samples))
                return SubmitResult::Ok;

            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return SubmitResult::Stop;
    }

    SubmitResult submitSilence(int64_t frames, std::stop_token stopToken) {
        silenceBuffer.resize(static_cast<size_t>(frames) * MediaDecoder::kOutputChannels, 0);
        const SubmitResult result = submitAudio(silenceBuffer, stopToken);
        if (result == SubmitResult::Ok) {
            if (spectrum && spectrumEnabled.load())
                spectrum->push(silenceBuffer, submittedAudioFrames / kAudioFramesPerMs);
            submittedAudioFrames += frames;
        }
        return result;
    }

    void videoLoop(std::stop_token stopToken) {
        try {
            MediaDecoder::Chunk chunk;
            SeekCommand command;

            while (!stopToken.stop_requested() && !stopRequested.load()) {
                if (takeSeek(videoSeenSerial, command)) {
                    applyVideoSeek(command);
                    continue;
                }

                if (videoEof || previewHold) {
                    // 解到文件末尾也不退出线程：播放器要停在最后一帧等用户拖回中间，
                    // 线程一退出后面的 seek 就没人执行了；拖动预览交出关键帧后同理
                    std::unique_lock<std::mutex> lock(seekMutex);
                    seekSignal.wait_for(lock, std::chrono::milliseconds(100), [&] {
                        return stopRequested.load() || stopToken.stop_requested() ||
                            videoSeenSerial != seekSerial.load();
                    });
                    continue;
                }

                if (!videoDecoder->readNext(chunk)) {
                    videoEof = true;
                    videoDecodeFinished.store(true);
                    continue;
                }

                if (chunk.type != MediaDecoder::Chunk::Type::Video || (chunk.video.empty() && !chunk.gpuVideo))
                    continue;

                // seek 落点过滤：丢掉"整帧都落在目标之前"的帧，于是队列里的第一帧
                // 就是覆盖目标时刻的那一帧（时间戳 <= 目标），画面真落在松手的位置上。
                // 解码器那边已经按同样的界线在缩放/拷贝之前丢过一遍（省时间），这里是定稿
                if (dropBeforeMs >= 0) {
                    if (chunk.ptsMs + frameStepMs <= dropBeforeMs)
                        continue;
                    dropBeforeMs = -1;
                    videoDecoder->setSkipBeforeMs(-1);
                }

                const size_t frameBytes = queuedFrameBytes(VideoFrame{ chunk.video, chunk.gpuVideo });

                // 队列按帧数与总字节双重背压（队列为空时放行 1 帧，避免大单帧死锁）；来了新 seek 立刻处理
                std::unique_lock<std::mutex> lock(queueMutex);
                while (!stopToken.stop_requested() && !stopRequested.load() &&
                    (videoQueue.size() >= kMaxQueuedVideoFrames ||
                     (!videoQueue.empty() && queuedVideoBytes + frameBytes > kMaxQueuedVideoBytes)) &&
                    videoSeenSerial == seekSerial.load()) {
                    queueSpaceAvailable.wait_for(lock, std::chrono::milliseconds(100));
                }
                if (stopToken.stop_requested() || stopRequested.load())
                    break;
                if (videoSeenSerial != seekSerial.load())
                    continue; // 这一帧作废，回外层处理 seek

                videoQueue.push_back(QueuedFrame{
                    VideoFrame{ std::move(chunk.video), std::move(chunk.gpuVideo) }, chunk.ptsMs, frameBytes });
                queuedVideoBytes += frameBytes;
                const int64_t prevDecoded = lastDecodedVideoPtsMs.load();
                if (chunk.ptsMs > prevDecoded)
                    lastDecodedVideoPtsMs.store(chunk.ptsMs);
                decodedFrames.fetch_add(1);
                queueNotEmpty.notify_all();

                // 预览只交这一帧（拖动中每一下都只要一张关键帧），接下来停下等下一次 seek
                if (dropBeforeMs < 0 && previewMode)
                    previewHold = true;
            }
        }
        catch (const std::exception& error) {
            JARK_LOG("player: videoLoop exception: {}", error.what());
        }
        catch (...) {
            JARK_LOG("player: videoLoop unknown exception");
        }

        videoDecodeFinished.store(true);
    }

    void applyVideoSeek(const SeekCommand& command) {
        const int64_t target = command.targetMs;
        const bool seekOk = videoDecoder->seek(target);

        {
            std::lock_guard<std::mutex> lock(queueMutex);
            videoQueue.clear(); // 旧位置的帧全部作废；当前这一帧先留着，画面不黑不跳
            queuedVideoBytes = 0;
        }

        lastFramePtsMs.store(target);
        lastDecodedVideoPtsMs.store(target);
        videoEof.store(!seekOk);
        videoDecodeFinished.store(!seekOk);
        previewHold = false;
        previewMode = !command.exact;
        // 精确落点要从关键帧向前解码到目标；预览模式不动这个过滤器，
        // 交出来的就是关键帧本身（拖动时快得多，代价是画面与把手差最多一个 GOP）
        dropBeforeMs = command.exact ? target : -1;
        // 解码器侧也在转换之前丢一遍（界线放宽一帧：覆盖目标时刻的那一帧正好在界线之上，
        // 不能被它误杀），落点耗时的大头就在这儿
        videoDecoder->setSkipBeforeMs(command.exact ? target - frameStepMs : -1);
        landingPending.store(seekOk);

        if (!audio || audio->hasError())
            rebaseClockForSystemClock(target); // 没有声卡或声卡已掉线：时钟基线由视频这一侧搬

        videoAppliedSerial.store(videoSeenSerial);
        queueSpaceAvailable.notify_all();
        queueNotEmpty.notify_all();
        JARK_LOG("player: video seek -> {} ms ({}, ok={})", target,
            command.exact ? "精确" : "关键帧预览", seekOk);
    }

    void audioLoop(std::stop_token stopToken) {
        try {
            MediaDecoder::Chunk chunk;
            SeekCommand command;
            bool firstBatch = true;

            while (!stopToken.stop_requested() && !stopRequested.load()) {
                if (takeSeek(audioSeenSerial, command)) {
                    applyAudioSeek(command.targetMs);
                    firstBatch = true;
                    continue;
                }

                if (audioEof) {
                    // 音轨比视频短时补静音。播放时钟由音频队列驱动，音轨一停时钟就停：
                    // 视频最后几帧永远等不到"到点"，播放也永远不结束（画面停在末尾、
                    // 实况照片回不到静态图）。静音补到媒体总时长或最后解码视频帧为止。
                    bool interrupted = false;
                    while (!stopToken.stop_requested() && !stopRequested.load()) {
                        if (audioSeenSerial != seekSerial.load()) {
                            interrupted = true;
                            break;
                        }

                        const int64_t upper = silenceUntilMs();
                        const int64_t frames = upper == (std::numeric_limits<int64_t>::max)()
                            ? 100 * kAudioFramesPerMs
                            : (std::min)(safeMsToAudioFrames(upper) - submittedAudioFrames, 100 * kAudioFramesPerMs);
                        if (frames <= 0)
                            break;
                        const SubmitResult result = submitSilence(frames, stopToken);
                        if (result == SubmitResult::Stop)
                            return;
                        if (result == SubmitResult::Seek) {
                            interrupted = true;
                            break;
                        }
                    }

                    if (interrupted || audioSeenSerial != seekSerial.load())
                        continue; // 来了新的 seek：回外层处理

                    if (stopToken.stop_requested() || stopRequested.load())
                        break;

                    std::unique_lock<std::mutex> lock(seekMutex);
                    seekSignal.wait_for(lock, std::chrono::milliseconds(100), [&] {
                        return stopRequested.load() || stopToken.stop_requested() ||
                            audioSeenSerial != seekSerial.load();
                    });
                    continue;
                }

                if (!audioDecoder->readNext(chunk)) {
                    audioEof = true;
                    audioDecodeFinished.store(true);
                    continue;
                }

                if (chunk.type != MediaDecoder::Chunk::Type::Audio || chunk.audio.empty())
                    continue;

                // 音轨首批样本晚于起播或 seek 目标时补静音，保留该段只有画面的时间。
                // 限制单次首包补静音上限并用无溢出换算，避免畸形极大 PTS 陷入按年计的静音循环。
                if (firstBatch) {
                    const int64_t currentMs = submittedAudioFrames / kAudioFramesPerMs;
                    int64_t gapMs = (chunk.ptsMs > currentMs) ? (chunk.ptsMs - currentMs) : 0;
                    const int64_t maxGapMs = mediaDurationMs > 0
                        ? (std::min)(mediaDurationMs, kMaxInitialSilenceMs)
                        : kMaxInitialSilenceMs;
                    gapMs = (std::min)(gapMs, maxGapMs);
                    int64_t remaining = gapMs > 2 ? safeMsToAudioFrames(gapMs) : 0;
                    while (remaining > 0) {
                        const int64_t frames = (std::min)(remaining, 100 * kAudioFramesPerMs);
                        const SubmitResult result = submitSilence(frames, stopToken);
                        if (result == SubmitResult::Stop)
                            return;
                        if (result == SubmitResult::Seek)
                            break;
                        remaining -= frames;
                    }
                    if (remaining > 0)
                        continue;
                    firstBatch = false;
                }

                // 音频唯一的节流阀是声卡队列：攒满配额就等它播掉一些。
                // 播放时钟就是这个队列的播放位置，余量越足越不怕取帧或解码的抖动
                const SubmitResult result = submitAudio(chunk.audio, stopToken);
                if (result == SubmitResult::Stop)
                    break;
                if (result == SubmitResult::Seek)
                    continue;

                if (spectrum && spectrumEnabled.load())
                    spectrum->push(chunk.audio, chunk.ptsMs);
                submittedAudioFrames += static_cast<int64_t>(chunk.audio.size()) / MediaDecoder::kOutputChannels;
            }
        }
        catch (const std::exception& error) {
            JARK_LOG("player: audioLoop exception: {}", error.what());
        }
        catch (...) {
            JARK_LOG("player: audioLoop unknown exception");
        }

        audioDecodeFinished.store(true);
    }

    void applyAudioSeek(int64_t target) {
        const bool wasPlaying = !paused.load();
        if (audio) {
            audio->flush(); // 丢掉旧位置排队的音频（保留"在播/暂停"的意图）
            // 播放态有视频时短暂暂停音频时钟起跑，等视频落点帧就绪后再恢复，避免音频抢跑导致 1~2 秒跳帧追赶。
            if (wasPlaying && videoDecoder && !audio->hasError()) {
                audio->pause();
                audioHoldForSeek.store(true);
            }
        }

        const bool seekOk = audioDecoder->seek(target);
        // 与视频同一个机制：目标之前的样本由解码器丢掉（含"落点还在目标之前"的整批），
        // 时钟基线随即按目标重设，两边才对得上
        audioDecoder->setSkipBeforeMs(target);
        audioEof = !seekOk;
        audioDecodeFinished.store(!seekOk);
        submittedAudioFrames = safeMsToAudioFrames(target);
        // 频谱历史原地作废：里面全是旧位置的帧，取出来的画面与新的播放位置对不上
        if (spectrum)
            spectrum->reset();

        // 时钟基线交给音频这一侧：已播样本数从"当下读到的值"重新起算，
        // 不依赖 FlushSourceBuffers 会不会把 SamplesPlayed 清零（各版本行为不一致）
        if (audio && !audio->hasError())
            rebaseClockForAudio(target);
        else if (!videoDecoder)
            // 没有声卡**又没有视频线程**（纯音频 + 声卡创建失败）：这一侧是唯一的时钟写者，
            // 不补这一下，seek 之后时钟还按墙上时间从老位置往前跑，永远追不上目标
            rebaseClockForSystemClock(target);

        audioAppliedSerial.store(audioSeenSerial);
        JARK_LOG("player: audio seek -> {} ms (ok={})", target, seekOk);
    }
};

MediaPlayer::MediaPlayer() : impl_(std::make_unique<Impl>()) {}

MediaPlayer::~MediaPlayer() {
    stop();
}

std::unique_ptr<MediaPlayer> MediaPlayer::create() {
    return std::unique_ptr<MediaPlayer>(new MediaPlayer());
}

bool MediaPlayer::start(std::span<const uint8_t> data, float volume,
    ID3D11Device* outputDevice, bool softwareOnly, bool startPaused, int selectedAudioStreamIndex) {
    stop();

    // 视频与音频各自探测：**有哪一路就播哪一路**。纯音频文件（mp3/flac/wav…或只有音轨的
    // mp4/mkv）没有视频轨，于是没有视频线程、没有画面，只剩时钟与声音——
    // 播放器窗口照常可用（界面自己画音频占位画面）。
    auto videoDecoder = MediaDecoder::open(data, MediaDecoder::StreamFilter::VideoOnly,
        softwareOnly ? MediaDecoder::VideoDecodeMode::SoftwareOnly : MediaDecoder::VideoDecodeMode::Auto,
        outputDevice);
    if (!videoDecoder || !videoDecoder->info().hasVideo)
        videoDecoder.reset();

    auto audioDecoder = MediaDecoder::open(data, MediaDecoder::StreamFilter::AudioOnly,
        MediaDecoder::VideoDecodeMode::Auto, nullptr, selectedAudioStreamIndex);
    if (!audioDecoder || !audioDecoder->info().hasAudio)
        audioDecoder.reset();

    if (!videoDecoder && !audioDecoder) {
        JARK_LOG("MediaPlayer: cannot open media");
        return false;
    }
    impl_->videoDecoder = std::move(videoDecoder);
    impl_->audioDecoder = std::move(audioDecoder);

    // 时长/帧率取现有那一路：纯音频的 frameRate 是 0，单帧时长保持默认（只用于 seek 上界
    // 与时钟余量，音频没有帧可言）
    const MediaInfo& info = impl_->videoDecoder ? impl_->videoDecoder->info() : impl_->audioDecoder->info();
    // 元数据在线程启动前合并，此后只读，信息面板无需另开 Both 解码器。
    impl_->mediaInfo = info;
    if (impl_->audioDecoder) {
        const auto& audioInfo = impl_->audioDecoder->info();
        impl_->mediaInfo.hasAudio = audioInfo.hasAudio;
        impl_->mediaInfo.audioSampleRate = audioInfo.audioSampleRate;
        impl_->mediaInfo.audioChannels = audioInfo.audioChannels;
        impl_->mediaInfo.audioCodec = audioInfo.audioCodec;
        impl_->mediaInfo.audioBitRate = audioInfo.audioBitRate;
        impl_->mediaInfo.selectedAudioStreamIndex = audioInfo.selectedAudioStreamIndex;
        impl_->mediaInfo.coverImageData = audioInfo.coverImageData;
    }
    impl_->hasAudio = impl_->audioDecoder != nullptr;
    impl_->mediaDurationMs = info.durationMs;
    impl_->mediaStartMs = info.startTimeMs;
    // 分析器建在线程起来之前（这里是唯一一处新建），有音轨才建；
    // 真正算不算由 spectrumEnabled 决定（视频/实况照片那条路不白算）
    impl_->spectrum = impl_->audioDecoder
        ? std::make_unique<AudioSpectrumAnalyzer>(MediaDecoder::kOutputSampleRate)
        : nullptr;
    impl_->spectrumEnabled.store(false);
    impl_->exactFrameDurationMs = (std::isfinite(info.frameRate) && info.frameRate > 0.0 && info.frameRate <= 1000.0)
        ? std::clamp(1000.0 / info.frameRate, 1.0, 1000.0)
        : 33.333333;
    impl_->frameStepMs = std::clamp<int64_t>(static_cast<int64_t>(std::llround(impl_->exactFrameDurationMs)), 1, 1000);
    impl_->stepAnchorMs.reset();
    impl_->audioDeviceFailed = false;
    impl_->audioHoldForSeek.store(false);
    impl_->lastAudioClockMs = impl_->mediaStartMs;
    impl_->audioFallbackActive = false;
    impl_->stopRequested.store(false);
    impl_->videoDecodeFinished.store(impl_->videoDecoder == nullptr); // 没有视频线程 = 已经"解完"
    impl_->audioDecodeFinished.store(!impl_->audioDecoder);
    impl_->decodedFrames.store(0);
    impl_->presentedFrames.store(0);
    impl_->lastFramePtsMs.store(impl_->mediaStartMs);
    impl_->lastDecodedVideoPtsMs.store(impl_->mediaStartMs);
    impl_->paused.store(startPaused);
    impl_->videoEof.store(false);
    impl_->landingPending.store(false);
    impl_->dropBeforeMs = -1;
    impl_->previewHold = false;
    impl_->previewMode = false;
    impl_->submittedAudioFrames = safeMsToAudioFrames(impl_->mediaStartMs);
    impl_->audioEof = false;
    impl_->videoSeenSerial = 0;
    impl_->audioSeenSerial = 0;
    impl_->videoAppliedSerial.store(0);
    impl_->audioAppliedSerial.store(0);
    impl_->seekSerial.store(0);
    impl_->seekTargetMs.store(0);
    impl_->seekExact.store(true);
    {
        std::lock_guard<std::mutex> lock(impl_->clockMutex);
        impl_->clockBaseMs = impl_->mediaStartMs;
        impl_->audioBaseFrames = 0;
        impl_->sysElapsedMs = 0;
        impl_->sysRunning = !startPaused;
        impl_->sysSegmentStart = std::chrono::steady_clock::now();
    }

    if (impl_->hasAudio) {
        impl_->audio = AudioOutput::create(MediaDecoder::kOutputSampleRate, MediaDecoder::kOutputChannels);
        if (!impl_->audio) {
            JARK_LOG("MediaPlayer: no audio output, falling back to system clock");
            impl_->hasAudio = false;
        }
        else {
            impl_->audio->setVolume(volume);
            // 回退重开要先 seek 到旧位置。在线程提交首批 PCM 前关闭 autoStart，
            // 否则 start 返回之后再 pause 会短暂播出文件开头的声音。
            if (startPaused)
                impl_->audio->pause();
        }
    }

    JARK_LOG("MediaPlayer started: video={} audio={} duration={}ms",
        info.hasVideo, impl_->hasAudio, info.durationMs);

    if (impl_->videoDecoder) {
        impl_->videoThread = std::jthread([this](std::stop_token stopToken) {
            impl_->videoLoop(stopToken);
        });
    }
    if (impl_->audioDecoder) {
        impl_->audioThread = std::jthread([this](std::stop_token stopToken) {
            impl_->audioLoop(stopToken);
        });
    }

    return true;
}

void MediaPlayer::stop() {
    // 判据是"还有没有媒体"，**不能**只看视频那一侧：纯音频文件既没有视频线程也没有
    // 视频解码器，照旧写法会在换片/析构时直接返回，音频线程继续跑、声音停不下来
    if (!impl_->videoDecoder && !impl_->audioDecoder)
        return;

    impl_->stopRequested.store(true);
    if (impl_->videoThread.joinable()) {
        impl_->videoThread.request_stop();
        impl_->queueSpaceAvailable.notify_all();
        impl_->queueNotEmpty.notify_all();
    }
    if (impl_->audioThread.joinable())
        impl_->audioThread.request_stop();
    impl_->seekSignal.notify_all();

    if (impl_->videoThread.joinable())
        impl_->videoThread.join();
    if (impl_->audioThread.joinable())
        impl_->audioThread.join();

    if (impl_->audio)
        impl_->audio->stop();

    {
        std::lock_guard<std::mutex> lock(impl_->queueMutex);
        impl_->videoQueue.clear();
        impl_->queuedVideoBytes = 0;
    }

    impl_->audio.reset();
    impl_->audioDecoder.reset();
    impl_->videoDecoder.reset();
    impl_->spectrumEnabled.store(false);
    impl_->spectrum.reset();
    impl_->currentFrame = {};
}

bool MediaPlayer::isRunning() const noexcept {
    return (impl_->videoDecoder != nullptr && !impl_->videoDecodeFinished.load()) ||
        (impl_->audioDecoder != nullptr && !impl_->audioDecodeFinished.load());
}

bool MediaPlayer::hasFinished() const noexcept {
    if (!impl_->videoDecoder && !impl_->audioDecoder)
        return false;
    const uint64_t serial = impl_->seekSerial.load();
    if ((impl_->videoDecoder && impl_->videoAppliedSerial.load() != serial) ||
        (impl_->audioDecoder && impl_->audioAppliedSerial.load() != serial))
        return false; // 尚未处理的新 seek 不能被上一位置的 EOF 判作播完
    if (!impl_->videoDecodeFinished.load() || !impl_->audioDecodeFinished.load())
        return false;

    {
        std::lock_guard<std::mutex> lock(impl_->queueMutex);
        if (!impl_->videoQueue.empty())
            return false;
    }

    if (impl_->audio && impl_->audio->queuedFrames() > 0)
        return false;

    // 最后一帧显示完毕（给一帧的显示时间）后结束。
    // 纯音频没有帧时间戳：判据就是媒体时长——音频线程解到 EOF 后按 silenceUntilMs()
    // 把静音补到时长，队列排空时钟正好压在结尾；时长未知（0）时压住它的其实是上面的
    // "解码已结束 + 队列已播空"，不会在半路饿一下队列时误判成结尾。
    const int64_t endMs = impl_->videoDecoder ? impl_->lastFramePtsMs.load() : impl_->mediaDurationMs;
    return impl_->clockMs() >= endMs;
}

bool MediaPlayer::getVideoSize(int& width, int& height) const noexcept {
    if (!impl_->videoDecoder || !impl_->videoDecoder->info().hasVideo)
        return false;

    // 给的是"播放端看到的"尺寸（已按显示旋转），与 acquireFrame() 交出来的帧一致；
    // 直接给编码尺寸会在竖拍视频上把宽高弄反，画面被拉伸
    width = impl_->videoDecoder->info().displayWidth();
    height = impl_->videoDecoder->info().displayHeight();
    return true;
}

bool MediaPlayer::hasAudio() const noexcept {
    return impl_->hasAudio;
}

const std::vector<MediaInfo::AudioStream>& MediaPlayer::audioStreams() const noexcept {
    static const std::vector<MediaInfo::AudioStream> empty;
    if (impl_->audioDecoder)
        return impl_->audioDecoder->info().audioStreams;
    if (impl_->videoDecoder)
        return impl_->videoDecoder->info().audioStreams;
    return empty;
}

const MediaInfo& MediaPlayer::info() const noexcept {
    return impl_->mediaInfo;
}

int MediaPlayer::selectedAudioStreamIndex() const noexcept {
    return impl_->audioDecoder ? impl_->audioDecoder->info().selectedAudioStreamIndex : -1;
}

bool MediaPlayer::acquireFrame(cv::Mat& frame) {
    VideoFrame acquired;
    if (!acquireFrame(acquired) || acquired.image.empty())
        return false;
    frame = std::move(acquired.image);
    return true;
}

bool MediaPlayer::acquireFrame(VideoFrame& frame) {
    if (!impl_->videoDecoder)
        return false;
    const uint64_t serial = impl_->seekSerial.load();
    if (impl_->videoAppliedSerial.load() != serial ||
        (impl_->audio && impl_->audioAppliedSerial.load() != serial))
        return false; // 声画的落点与时钟基线都准备好之后才交帧

    const int64_t clock = impl_->clockMs();

    bool updated = false;
    {
        std::lock_guard<std::mutex> lock(impl_->queueMutex);

        // seek 落点：只取"覆盖目标时刻"的那一帧。取多帧的话，暂停态下会一路弹到
        // 队列里最新的一帧（目标之后一两百毫秒），画面就落在松手位置的后面了。
        const bool landingOnly = impl_->landingPending.load() ||
            (impl_->paused.load() && impl_->currentFrame.empty());
        // 暂停落位只交一帧；后续帧不能借 20ms 的播放前瞻再次推进画面。
        // startPaused 的首次画面仍允许从空 currentFrame 取出。
        if (impl_->paused.load() && !landingOnly && !impl_->currentFrame.empty())
            return false;

        // 暂停态 seek/步进/拖完进度条时时钟已冻结，队列头就是 videoLoop 过滤后的真实落点帧；
        // 播放态 seek 且音频被短暂挂起等待视频落位时，同样直接交付首落点帧并同步唤醒音频。
        const bool pausedLanding = landingOnly && (impl_->paused.load() || impl_->audioHoldForSeek.load());
        while (!impl_->videoQueue.empty() &&
            (impl_->videoQueue.front().ptsMs <= clock + kFrameLeadMs || pausedLanding)) {
            auto& front = impl_->videoQueue.front();
            impl_->currentFrame = std::move(front.image);
            impl_->lastFramePtsMs.store(front.ptsMs);
            impl_->queuedVideoBytes = impl_->queuedVideoBytes >= front.bytes ? impl_->queuedVideoBytes - front.bytes : 0;
            impl_->videoQueue.pop_front();
            impl_->presentedFrames.fetch_add(1);
            updated = true;

            if (landingOnly) {
                impl_->landingPending.store(false);
                if (impl_->audioHoldForSeek.exchange(false) && impl_->audio && !impl_->paused.load())
                    impl_->audio->resume();
                JARK_LOG("player: 落点帧已交出 pts={}ms 时钟={}ms", impl_->lastFramePtsMs.load(), clock);
                break;
            }
        }
        // 若视频已到达 EOF 且队列为空，不能让挂起的音频时钟永久卡住
        if (impl_->videoQueue.empty() && impl_->videoDecodeFinished.load() &&
            impl_->audioHoldForSeek.exchange(false) && impl_->audio && !impl_->paused.load()) {
            impl_->audio->resume();
        }
    }

    if (updated)
        impl_->queueSpaceAvailable.notify_all();

    if (updated && !impl_->currentFrame.empty()) {
        frame = impl_->currentFrame;
        return true;
    }

    return false;
}

int64_t MediaPlayer::positionMs() const noexcept {
    return impl_->clockMs();
}

void MediaPlayer::setVolume(float volume) noexcept {
    if (impl_->audio)
        impl_->audio->setVolume(volume);
}

void MediaPlayer::setSpectrumEnabled(bool enabled) noexcept {
    impl_->spectrumEnabled.store(enabled && impl_->spectrum != nullptr);
}

bool MediaPlayer::readSpectrum(std::span<float> out) const noexcept {
    if (!impl_->spectrum || !impl_->spectrumEnabled.load())
        return false;

    // 用**播放时钟**取，不是"最新那一帧"：音频线程提前约 2 秒解码，
    // 拿最新的会让频谱比听到的声音早出这么多
    return impl_->spectrum->readAt(impl_->clockMs(), out);
}

void MediaPlayer::pause() {
    if ((!impl_->videoDecoder && !impl_->audioDecoder) || impl_->paused.exchange(true))
        return;

    impl_->audioHoldForSeek.store(false);
    if (impl_->audio && !impl_->audio->hasError() && !impl_->audioFallbackActive) {
        impl_->audio->pause(); // voice 停在原采样点，时钟跟着停
    }
    else {
        std::lock_guard<std::mutex> lock(impl_->clockMutex);
        if (impl_->sysRunning) {
            impl_->sysElapsedMs += elapsedMs(impl_->sysSegmentStart);
            impl_->sysRunning = false;
        }
    }
}

void MediaPlayer::resume() {
    if ((!impl_->videoDecoder && !impl_->audioDecoder) || !impl_->paused.exchange(false))
        return;

    impl_->stepAnchorMs.reset();
    impl_->audioHoldForSeek.store(false);
    if (impl_->audio && !impl_->audio->hasError() && !impl_->audioFallbackActive) {
        impl_->audio->resume();
    }
    else {
        std::lock_guard<std::mutex> lock(impl_->clockMutex);
        impl_->sysSegmentStart = std::chrono::steady_clock::now();
        impl_->sysRunning = true;
    }
}

bool MediaPlayer::isPaused() const noexcept {
    return impl_->paused.load();
}

bool MediaPlayer::seek(int64_t ms, SeekMode mode) {
    if (!impl_->videoDecoder && !impl_->audioDecoder)
        return false;

    impl_->stepAnchorMs.reset();
    int64_t target = (std::max)(impl_->mediaStartMs, ms);
    if (impl_->mediaDurationMs > 0) {
        // 有视频时目标夹到最后一帧的位置：再往后就只剩"目标之后没有帧"的空档，
        // 拖到最右端反而看不到结尾画面；纯音频没有帧，直接夹到时长
        const int64_t upper = impl_->videoDecoder
            ? (std::max)(impl_->mediaStartMs, impl_->mediaDurationMs - impl_->frameStepMs)
            : impl_->mediaDurationMs;
        target = (std::min)(target, upper);
    }

    impl_->requestSeek(target, mode == SeekMode::Exact);
    return true;
}

bool MediaPlayer::seekLandingPending() const noexcept {
    return impl_->landingPending.load();
}

bool MediaPlayer::seekPending() const noexcept {
    const uint64_t serial = impl_->seekSerial.load();
    return (impl_->videoDecoder && impl_->videoAppliedSerial.load() != serial) ||
        (impl_->audioDecoder && impl_->audioAppliedSerial.load() != serial);
}

bool MediaPlayer::stepFrame(int direction) {
    if (!impl_->videoDecoder)
        return false;
    if (direction == 0)
        return false;

    pause();

    const double exactStep = impl_->exactFrameDurationMs > 0.0 ? impl_->exactFrameDurationMs : 33.333333;
    const int64_t step = impl_->frameStepMs > 0 ? impl_->frameStepMs : 33;
    // 连按单帧步进时基于缓存锚点累积（而非已过时的 lastFramePtsMs），
    // 并在倒退时用 +0.4*step 补偿 23.976fps 交替 41/42ms 间隔下 dropBeforeMs 误留前两帧的问题。
    if (!impl_->stepAnchorMs.has_value() || !impl_->landingPending.load())
        impl_->stepAnchorMs = static_cast<double>(impl_->lastFramePtsMs.load());

    double nextAnchor = *impl_->stepAnchorMs + (direction > 0 ? exactStep : -exactStep);
    const double minAnchor = static_cast<double>(impl_->mediaStartMs);
    const double maxAnchor = impl_->mediaDurationMs > 0
        ? static_cast<double>((std::max)(impl_->mediaStartMs, impl_->mediaDurationMs - step))
        : nextAnchor;
    nextAnchor = std::clamp(nextAnchor, minAnchor, maxAnchor);
    impl_->stepAnchorMs = nextAnchor;

    int64_t target = static_cast<int64_t>(std::llround(nextAnchor));
    if (direction < 0 && nextAnchor > minAnchor + exactStep * 0.5) {
        target = static_cast<int64_t>(std::llround(nextAnchor + static_cast<double>(step) * 0.4));
    }
    target = (std::max)(impl_->mediaStartMs, target);
    if (impl_->mediaDurationMs > 0) {
        const int64_t upper = (std::max)(impl_->mediaStartMs, impl_->mediaDurationMs - step);
        target = (std::min)(target, upper);
    }
    impl_->requestSeek(target, true);
    return true;
}

int64_t MediaPlayer::durationMs() const noexcept {
    return impl_->mediaDurationMs;
}

int64_t MediaPlayer::startTimeMs() const noexcept {
    return impl_->mediaStartMs;
}

double MediaPlayer::frameDurationMs() const noexcept {
    return static_cast<double>(impl_->frameStepMs);
}

bool MediaPlayer::hasVideo() const noexcept {
    return impl_->videoDecoder != nullptr && impl_->videoDecoder->info().hasVideo;
}

int64_t MediaPlayer::currentFramePtsMs() const noexcept {
    return impl_->lastFramePtsMs.load();
}

} // namespace jark
