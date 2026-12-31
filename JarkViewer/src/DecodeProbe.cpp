#include "AdditionalImageFormats.h"
#include "AiPrompt.h"
#include "DecodeProbe.h"
#include "tinyxml2.h"

#include "FormatSniffer.h"
#include "ImageDatabase.h"
#include "libheif/heif_properties.h"
#include "ColorManager.h"
#include "HdrImage.h"
#include "AudioOutput.h"
#include "AudioSpectrumAnalyzer.h"
#include "lcms2.h"
#include "ImageAdjust.h"
#include "ImageAnnotator.h"
#include "Localization.h"
#include "BatchProcessor.h"
#include "BackgroundService.h"
#include "CanvasRenderer.h"
#include "ImageResampler.h"
#include "ImageDecodeBudget.h"
#include "PackedImage.h"
#include "InfoScreen.h"
#include "NavigationOverlay.h"
#include "PrintWindow.h"
#include "RenameWindow.h"
#include "SVGPreprocessor.h"
#include "ThumbnailService.h"
#include "TextRenderer.h"
#include "UpdateService.h"
#include <atomic>
#include <sstream>
#include "MediaDecoder.h"
#include "MappedFileReader.h"
#include "MediaPlayer.h"
#include "VectorImage.h"
#include "VideoPlayback.h"
#include "SubtitleTrack.h"
#include "jarkUtils.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <print>
#include <span>
#include <string>
#include <windows.h>
#include <dbghelp.h>
#include <d3d10.h>
#include <wrl/client.h>

#pragma comment(lib, "dbghelp.lib")

extern int appVersionCode;

namespace jark {
namespace {

    struct ProbeResult {
        bool sniffOk = false;
        FileFormat sniffed = FileFormat::Unknown;
        bool decodeOk = false;
        const char* kind = "None";
        int width = 0;
        int height = 0;
        size_t frameCount = 0;
        long long frameDurationMs = 0;
        size_t exifBytes = 0;
        PlaceholderKind placeholder = PlaceholderKind::None;
        int orientation = 1;
        double elapsedMs = 0.0;
        std::string firstExifLine;
        std::string exifText;
        std::string vectorReport;
        std::string mediaReport;
    };

    std::string utf8(std::wstring_view text) {
        return jarkUtils::wstringToUtf8(text);
    }

    // 通用 RAII 守卫与安全文件读取：防止自检异常早退遗留全局设置/工作目录，或 tellg() == -1 溢出。
    template <typename T>
    struct ScopedValue {
        T& target;
        T saved;
        ScopedValue(T& ref, T value) : target(ref), saved(std::move(ref)) { target = std::move(value); }
        explicit ScopedValue(T& ref) : target(ref), saved(ref) {}
        ~ScopedValue() { target = std::move(saved); }
        ScopedValue(const ScopedValue&) = delete;
        ScopedValue& operator=(const ScopedValue&) = delete;
    };

    struct ScopedLanguage {
        uint32_t savedSetting = GlobalVar::settingParameter.UI_LANG;
        jark::Language savedLanguage = jark::currentLanguage();
        ~ScopedLanguage() {
            GlobalVar::settingParameter.UI_LANG = savedSetting;
            jark::setCurrentLanguage(savedLanguage);
        }
    };

    struct ScopedCurrentPath {
        std::filesystem::path saved;
        bool active = false;
        explicit ScopedCurrentPath(const std::filesystem::path& next) {
            std::error_code ec;
            saved = std::filesystem::current_path(ec);
            if (!ec) {
                std::filesystem::current_path(next, ec);
                active = !ec;
            }
        }
        ~ScopedCurrentPath() {
            if (active) {
                std::error_code ec;
                std::filesystem::current_path(saved, ec);
            }
        }
        ScopedCurrentPath(const ScopedCurrentPath&) = delete;
        ScopedCurrentPath& operator=(const ScopedCurrentPath&) = delete;
    };

    struct TempDirCleanup {
        std::filesystem::path path;
        bool removeOnExit = true;
        ~TempDirCleanup() {
            if (removeOnExit && !path.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
            }
        }
    };

    std::filesystem::path uniqueTempPath(std::wstring_view prefix) {
        static std::atomic<uint64_t> counter{ 0 };
        return std::filesystem::temp_directory_path() /
            std::format(L"{}-{}-{}-{}", prefix, GetCurrentProcessId(), GetTickCount64(), ++counter);
    }

    bool readBinaryFile(const std::wstring& path, std::vector<uint8_t>& out,
        size_t maxBytes = 512ULL * 1024ULL * 1024ULL) {
        out.clear();
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file.is_open())
            return false;
        const std::streamoff rawSize = file.tellg();
        if (rawSize < 0 || static_cast<uint64_t>(rawSize) > maxBytes)
            return false;
        if (rawSize == 0)
            return true;
        file.seekg(0);
        if (!file.good())
            return false;
        out.resize(static_cast<size_t>(rawSize));
        file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(rawSize));
        const std::streamsize got = file.gcount();
        if (got < 0)
            return false;
        out.resize(static_cast<size_t>(got));
        return true;
    }

    // 仅在显式配置 JARKVIEWER_CRASH_DUMP=<路径> 时用于 --probe 抓崩溃现场。
    // 为规避在崩溃线程原地调用 MiniDumpWriteDump 导致栈损坏/堆锁死锁，在独立辅助线程中执行
    // 并限时 15s 等待；默认仅写轻量转储（设置 JARKVIEWER_CRASH_DUMP_FULL=1 才写入全内存）。
    std::wstring crashDumpPath;
    bool crashDumpFullMemory = false;
    std::atomic_flag crashDumpInProgress = ATOMIC_FLAG_INIT;

    struct CrashDumpContext {
        DWORD threadId = 0;
        EXCEPTION_POINTERS* exceptionPointers = nullptr;
    };

    DWORD WINAPI crashDumpWorker(LPVOID param) {
        const auto* ctx = static_cast<const CrashDumpContext*>(param);
        HANDLE file = CreateFileW(crashDumpPath.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return 1;

        MINIDUMP_EXCEPTION_INFORMATION exceptionInfo{};
        exceptionInfo.ThreadId = ctx->threadId;
        exceptionInfo.ExceptionPointers = ctx->exceptionPointers;
        exceptionInfo.ClientPointers = FALSE;

        const MINIDUMP_TYPE dumpType = crashDumpFullMemory
            ? static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithUnloadedModules)
            : static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
            dumpType, &exceptionInfo, nullptr, nullptr);
        CloseHandle(file);
        return 0;
    }

    LONG WINAPI crashDumpFilter(EXCEPTION_POINTERS* exceptionPointers) {
        if (crashDumpPath.empty() || crashDumpInProgress.test_and_set())
            return EXCEPTION_CONTINUE_SEARCH;

        CrashDumpContext ctx{ GetCurrentThreadId(), exceptionPointers };
        if (HANDLE worker = CreateThread(nullptr, 0, crashDumpWorker, &ctx, 0, nullptr)) {
            WaitForSingleObject(worker, 15000);
            CloseHandle(worker);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void installCrashDumpHandler() {
        wchar_t buffer[MAX_PATH * 2] = {};
        if (GetEnvironmentVariableW(L"JARKVIEWER_CRASH_DUMP", buffer, static_cast<DWORD>(std::size(buffer))) == 0)
            return;

        crashDumpPath = buffer;
        wchar_t fullFlag[16] = {};
        crashDumpFullMemory = GetEnvironmentVariableW(L"JARKVIEWER_CRASH_DUMP_FULL", fullFlag,
            static_cast<DWORD>(std::size(fullFlag))) > 0 && fullFlag[0] == L'1';
        SetUnhandledExceptionFilter(crashDumpFilter);
    }

    std::span<const uint8_t> readHead(const std::wstring& path, std::vector<uint8_t>& storage, size_t maxBytes) {
        storage.clear();

        std::error_code errorCode;
        const auto size = std::filesystem::file_size(path, errorCode);
        if (errorCode || size == 0)
            return {};

        const auto readSize = static_cast<size_t>(std::min<uintmax_t>(size, maxBytes));
        storage.resize(readSize);

        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
            return {};

        file.read(reinterpret_cast<char*>(storage.data()), static_cast<std::streamsize>(readSize));
        storage.resize(static_cast<size_t>(file.gcount()));
        return storage;
    }

    std::string firstLineOf(const std::string& text) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end == std::string::npos ? text.size() : end);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        return line;
    }

    // 视频这一路的解码方式（自检报告用）。"硬解"以真的解出了硬解帧为准——
    // 挂上设备不等于在硬解，get_format 可能已经悄悄退回软件格式了
    std::string videoDecodeName(const MediaDecoder& decoder) {
        if (decoder.hardwareDecoding())
            return "硬解(d3d11va)";
        if (decoder.hardwareDecodeFallback())
            return "软件(硬解回退)";
        return "软件";
    }

    // 视频/音频自检：打开 MediaDecoder 并统计能解出的视频帧与音频样本。
    // decodeAll=false 只报头部信息（实况照片里的视频用它：尺寸/旋转一眼可见，
    // 又不至于把整段视频解一遍拖慢自检）
    std::string buildMediaReport(std::span<const uint8_t> data, bool decodeAll = true) {
        auto decoder = MediaDecoder::open(data);
        if (!decoder)
            return "\n            | media: 无法打开";

        const auto& info = decoder->info();
        std::string report = std::format(
            "\n            | media: video={} 显示 {}x{} (编码 {}x{}) rot={} fps={:.1f} | audio={} {}Hz {}ch | dur={}ms",
            info.hasVideo, info.displayWidth(), info.displayHeight(), info.width, info.height,
            info.rotationDegrees, info.frameRate,
            info.hasAudio, info.audioSampleRate, info.audioChannels, info.durationMs);

        const auto begin = std::chrono::steady_clock::now();
        size_t videoFrames = 0;
        size_t audioSamples = 0;
        size_t audioChunks = 0;
        int64_t lastVideoPts = 0;
        int64_t lastAudioPts = 0;
        int firstFrameWidth = 0;
        int firstFrameHeight = 0;

        MediaDecoder::Chunk chunk;
        while (decoder->readNext(chunk)) {
            if (chunk.type == MediaDecoder::Chunk::Type::Video) {
                if (firstFrameWidth == 0 && !chunk.video.empty()) {
                    firstFrameWidth = chunk.video.cols;
                    firstFrameHeight = chunk.video.rows;
                    if (!decodeAll)
                        break; // 实况照片只核对首帧尺寸，不把整段解完
                }
                ++videoFrames;
                lastVideoPts = chunk.ptsMs;
            }
            else if (chunk.type == MediaDecoder::Chunk::Type::Audio) {
                ++audioChunks;
                audioSamples += chunk.audio.size() / MediaDecoder::kOutputChannels;
                lastAudioPts = chunk.ptsMs;
            }
        }

        const auto elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - begin).count();

        report += std::format(
            "\n            | decoded: {} frames (last {}ms), {} audio samples in {} chunks (last {}ms, {:.0f}ms)",
            videoFrames, lastVideoPts, audioSamples, audioChunks, lastAudioPts, elapsedMs);
        if (info.hasVideo)
            report += std::format(" | 解码={}", videoDecodeName(*decoder));

        // 不变式：帧与对外报的显示尺寸必须是**同一个宽高比**。帧可能被缩到长边上限以内
        // （那是采样密度，不影响尺寸），但宽高比不一致就说明名义尺寸与帧的方向/形状对不上，
        // 绘制端会把画面拉伸——竖拍视频（编码尺寸是横的、帧已旋转）出过这个问题。
        if (firstFrameWidth > 0 && info.displayWidth() > 0 && info.displayHeight() > 0) {
            constexpr double tolerance = 0.01;
            const double frameAspect = static_cast<double>(firstFrameWidth) / firstFrameHeight;
            const double displayAspect = static_cast<double>(info.displayWidth()) / info.displayHeight();
            const bool aspectMatches = std::abs(frameAspect - displayAspect) <= tolerance;
            report += std::format(" | 首帧 {}x{} 与显示尺寸 {}x{} {}",
                firstFrameWidth, firstFrameHeight, info.displayWidth(), info.displayHeight(),
                aspectMatches ? "宽高比一致" : "!! 宽高比不一致，绘制端会按错误的宽高拉伸");
        }

        return report;
    }

    // 视频/音频文件：读盘后交给上面的解码统计（音频打印 video=false + 音频轨信息）
    std::string buildMediaReport(const std::wstring& path, jark::FileFormat sniffed) {
        // 裸 MP3/AAC 可以没有 ID3 或无歧义文件头；与实际播放器一样按媒体扩展名兜底。
        // 嗅探仍保留原结果，完整解码由 MediaDecoder 验证，不把 Unknown 当成没有音轨。
        if (sniffed != jark::FileFormat::Video && sniffed != jark::FileFormat::Audio &&
            (sniffed != jark::FileFormat::Unknown || !isPlayerFile(path)))
            return {};

        std::vector<uint8_t> data;
        if (!readBinaryFile(path, data) || data.empty())
            return {};
        return buildMediaReport(data);
    }

    // 模拟不同缩放级别，验证矢量图的按需光栅化（目标分辨率、滞后策略、耗时）
    std::string buildVectorReport(ImageAsset& imageAsset) {
        const auto& vectorImage = imageAsset.vectorSource;
        if (!vectorImage)
            return {};

        std::string report = std::format("\n            | vector: intrinsic={}x{} initial={}x{}",
            vectorImage->intrinsicWidth, vectorImage->intrinsicHeight,
            vectorImage->rasterWidth, vectorImage->rasterHeight);

        for (const double scale : { 0.25, 1.0, 2.0, 8.0 }) {
            const auto zoom = static_cast<int64_t>(std::llround(scale * ZOOM_BASE));
            const int targetEdge = vectorTargetEdge(imageAsset, zoom, ZOOM_BASE);

            const auto begin = std::chrono::steady_clock::now();
            const bool refreshed = refreshVectorRaster(imageAsset, targetEdge);
            const auto end = std::chrono::steady_clock::now();
            const auto elapsedMs = std::chrono::duration<double, std::milli>(end - begin).count();

            report += std::format("\n            | zoom {:>4.0f}% -> target={} raster={}x{} {} {:.0f}ms",
                scale * 100.0, targetEdge,
                vectorImage->rasterWidth, vectorImage->rasterHeight,
                refreshed ? "rendered" : "kept", elapsedMs);
        }

        return report;
    }

    ProbeResult probeOne(ImageDatabase& imageDatabase, const std::wstring& path) {
        ProbeResult result;

        // 嗅探用于自检的文件头（最多 1MiB，TGA 需要文件尾故尽可能多读）
        std::vector<uint8_t> head;
        const auto headView = readHead(path, head, 1u << 20);
        if (!headView.empty()) {
            result.sniffOk = true;
            result.sniffed = sniffFileFormat(headView);
        }

        const auto begin = std::chrono::steady_clock::now();
        auto imageAsset = imageDatabase.loader(path);
        const auto end = std::chrono::steady_clock::now();
        result.elapsedMs = std::chrono::duration<double, std::milli>(end - begin).count();

        result.decodeOk = imageAsset.format != ImageFormat::None &&
            (!imageAsset.primaryFrame.empty() || !imageAsset.frames.empty() || imageAsset.packedImage);

        const bool isAnimated = imageAsset.format == ImageFormat::Animated;
        result.kind = isAnimated ? "Animated" : "Still";

        const cv::Size size = imageAsset.imageSize();
        result.width = size.width;
        result.height = size.height;

        result.frameCount = imageAsset.frames.empty()
            ? (imageAsset.primaryFrame.empty() && !imageAsset.packedImage ? 0 : 1)
            : imageAsset.frames.size();
        for (const auto duration : imageAsset.frameDurations)
            result.frameDurationMs += duration;

        result.orientation = imageAsset.orientation;
        result.exifBytes = imageAsset.exifInfo.size();
        result.firstExifLine = firstLineOf(imageAsset.exifInfo);
        result.exifText = imageAsset.exifInfo;

        // 解码失败时 myLoader 返回空帧 + 占位类型（界面层才会渲染成画面）
        result.placeholder = imageAsset.placeholder;

        result.vectorReport = buildVectorReport(imageAsset);
        result.mediaReport = buildMediaReport(path, result.sniffed);
        // 实况照片/动图的视频不在文件里独立存在：也报一遍它的尺寸，
        // 否则"竖拍视频被按编码尺寸当横的"这类问题在自检里看不见
        if (result.mediaReport.empty() && imageAsset.videoSource && !imageAsset.videoSource->data.empty())
            result.mediaReport = buildMediaReport(imageAsset.videoSource->data, false);

        return result;
    }

} // namespace

namespace {

    // 音频输出自检：把文件的音频提交给 XAudio2（音量 0，不发声），
    // 观察播放时钟是否按采样率推进——用于无人耳参与时验证音频链路。
    // 语言自检：逐一切换语言并打印若干条文案，验证字符串表与回退逻辑
    std::string runLanguageTest() {
        std::string report = runUIStringResourceTests();
        // 主页/错误页走 TextRenderer，不能只验证 UTF-8 表中有字而实际画成缺字方框。
        TextRenderer renderer;
        for (const wchar_t codePoint : std::wstring_view(L"Français Deutsch Español Português हिन्दी सेटिंग्स दृश्य")) {
            if (codePoint != L' ' && !renderer.hasGlyph(codePoint))
                report += std::format("[FAIL] language glyph U+{:04X}\n", static_cast<uint32_t>(codePoint));
        }
        const uint32_t sampleIds[] = { 1, 2, 28, 39, 41, 54, 124, 126, 127, 129, 146, 149, 151, 156, 165, 190, 191, 192, 193,
            196, 197, 198, 199, 200, 213, 222, 223, 224, 225, 226,
            227, 228, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 239, 240, 241, 242, 243, 244, 245, 246 };
        const uint32_t wideIds[] = { 1, 13, 30, 49, 62, 63, 64, 65, 66 };

        ScopedLanguage languageGuard;
        std::atomic<bool> validLanguage{ true };
        std::jthread reader([&] {
            for (int i = 0; i < 10000; ++i) {
                if (static_cast<size_t>(jark::currentLanguage()) >= jark::kLanguageCount ||
                    getUIStringW(UIStringWideId::BatchEncodingFailed).empty())
                    validLanguage.store(false, std::memory_order_relaxed);
            }
        });
        for (int i = 0; i < 10000; ++i)
            jark::setCurrentLanguage(static_cast<jark::Language>(i % jark::kLanguageCount));
        reader.join();
        report += std::format("[{}] 并发发布语言快照与后台宽字符文案读取\n",
            validLanguage.load(std::memory_order_relaxed) ? "ok" : "FAIL");

        for (size_t index = 0; index < jark::kLanguageCount; ++index) {
            GlobalVar::settingParameter.UI_LANG = static_cast<uint32_t>(index);
            jark::setCurrentLanguage(static_cast<jark::Language>(index));
            const auto language = static_cast<jark::Language>(index);

            report += std::format("\n[{}] ", jark::languageDisplayName(language));
            for (const uint32_t id : sampleIds)
                report += std::format("{} | ", getUIString(id));
            report += "\n     宽字符: ";
            for (const uint32_t id : wideIds)
                report += std::format("{} | ", jarkUtils::wstringToUtf8(getUIStringW(id).c_str()));
            report += std::format("\n     EXIF 标签文案：{}", jark::languageDisplayName(language));
            report += std::format("\n     EXIF 分组：{} | {}", getUIString(UIStringId::EXIFSubImage),
                getUIString(UIStringId::EXIFThumbnail));
            try {
                report += "\n     " + formatUIString(UIStringId::JPEGQualityEstimate, 95);
                report += "\n     " + formatUIString(UIStringId::ImageCacheUsage, 2, 10, 0.25, std::string("1.00"));
                report += "\n     " + formatUIString(UIStringId::ImageCacheCounters, 3, 1, 0);
                report += "\n     " + formatUIString(UIStringId::MetadataValueLength, 120);
                report += "\n     " + formatUIString(UIStringId::BytesCount, 123);
                report += "\n     " + formatUIString(UIStringId::MediaRotation, 90);
                report += "\n     " + formatUIString(UIStringId::AudioChannelCount, 2);
                for (const UIStringWideId id : { UIStringWideId::BatchEncodingFailed,
                    UIStringWideId::BatchEncodingException, UIStringWideId::BatchProcessingFailed,
                    UIStringWideId::BatchFileMissing, UIStringWideId::BatchTargetExistsSkipped,
                    UIStringWideId::BatchRenameFailed, UIStringWideId::BatchDecodeFileFailed,
                    UIStringWideId::BatchNoLiveVideoSkipped, UIStringWideId::AssociatedImageType }) {
                    report += "\n     " + jarkUtils::wstringToUtf8(formatUIStringW(id, std::wstring(L"example.jpg")));
                }
                report += "\n     " + jarkUtils::wstringToUtf8(formatUIStringW(UIStringWideId::BatchFileWriteFailed, 5u));
            }
            catch (const std::format_error& error) {
                report += std::format("\n[FAIL] localized format: {}", error.what());
            }
            // 供帮助页回归核对实际二进制中的全部语言，避免只检查源码却运行旧程序。
            for (uint32_t id = 205; id <= 209; ++id)
                report += std::format("\n[help:{}]\n{}\n[/help]", id, getUIString(id));
        }

        return report;
    }

    // 批量处理自检：对给定文件执行一次批量任务并输出结果
    std::string runBatchTest(const std::vector<std::wstring>& files, const jark::BatchOptions& options,
        bool& ok) {
        std::string report = std::format("批量任务: {} 个文件, 任务类型 {}, 输出格式 {}, 质量 {}\n",
            files.size(), static_cast<int>(options.task),
            jarkUtils::wstringToUtf8(options.outputExtension.empty() ?
                std::wstring(L"(保持原格式)") : options.outputExtension), options.jpegQuality);

        if (options.task == jark::BatchTask::Scale)
            report += std::format("缩放: 方式 {}, 算法 {}, 百分比 {}%, 宽 {}, 高 {}, 长边 {}\n",
                static_cast<int>(options.scaleMode), static_cast<int>(options.scaleAlgorithm),
                options.scalePercent, options.scaleWidth, options.scaleHeight, options.scaleMaxEdge);

        const auto begin = std::chrono::steady_clock::now();
        const auto result = jark::runBatch(files, options);
        ok = !result.hasFailure();
        const auto elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - begin).count();

        report += std::format("成功 {} / 跳过 {} / 失败 {}，用时 {:.0f}ms\n",
            result.succeeded, result.skipped, result.failed, elapsedMs);
        for (const auto& message : result.messages)
            report += std::format("  {}\n", jarkUtils::wstringToUtf8(message));

        return report;
    }

    // 文件写入与批处理回归只操作独立临时目录，用像素/字节核对防止“返回成功但丢原图”。
    std::string runBatchRegressionTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };
        const auto directory = std::filesystem::temp_directory_path() /
            std::format(L"JarkViewer-batch-{}-{}", GetCurrentProcessId(), GetTickCount64());
        if (!std::filesystem::create_directory(directory))
            return "[FAIL] cannot create isolated test directory";
        struct Cleanup {
            std::filesystem::path directory;
            ~Cleanup() { std::error_code error; std::filesystem::remove_all(directory, error); }
        } cleanup{ directory };
        const auto read = [](const std::filesystem::path& path) {
            std::ifstream file(path, std::ios::binary);
            return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), {});
        };
        const auto save = [&](const std::filesystem::path& path, cv::Scalar color) {
            cv::Mat image(12, 20, CV_8UC3, color);
            std::vector<uint8_t> data;
            return cv::imencode(path.extension().string(), image, data) &&
                jarkUtils::writeFileAtomically(path.wstring(), data);
        };
        const auto aJpg = directory / L"same.jpg";
        const auto aPng = directory / L"same.png";
        check(save(aJpg, { 0, 0, 255 }) && save(aPng, { 255, 0, 0 }), "create red JPEG and blue PNG");
        jark::ImageSize jpegSize, pngSize;
        check(jark::loadImageSize(aJpg.wstring(), jpegSize) && jark::loadImageSize(aPng.wstring(), pngSize) &&
            jpegSize == jark::ImageSize{ 20, 12 } && pngSize == jpegSize,
            "metadata-only preview reads JPEG/PNG dimensions without color conversion");
        const auto blueBytes = read(aPng);
        const auto redBytes = read(aJpg);
        check(!jarkUtils::writeFileAtomically(aPng.wstring(), redBytes, false) && read(aPng) == blueBytes,
            "no-overwrite preserves an existing target");
        HANDLE locked = CreateFileW(aPng.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool lockedWrite = jarkUtils::writeFileAtomically(aPng.wstring(), redBytes);
        if (locked != INVALID_HANDLE_VALUE) CloseHandle(locked);
        check(locked != INVALID_HANDLE_VALUE && !lockedWrite && read(aPng) == blueBytes,
            "failed replacement of a locked target preserves original bytes");
        SetFileAttributesW(aPng.c_str(), FILE_ATTRIBUTE_READONLY);
        const bool readonlyWrite = jarkUtils::writeFileAtomically(aPng.wstring(), redBytes);
        SetFileAttributesW(aPng.c_str(), FILE_ATTRIBUTE_NORMAL);
        check(!readonlyWrite && read(aPng) == blueBytes, "read-only target survives a failed save");
        check(!jarkUtils::writeFileAtomically((directory / L"missing" / L"out.png").wstring(), blueBytes),
            "missing destination directory reports failure");

        BatchOptions options;
        options.overwrite = true;
        const auto collision = runBatch({ aJpg.wstring(), aPng.wstring() }, options);
        const auto redOutput = cv::imdecode(read(directory / L"same_1.png"), cv::IMREAD_COLOR);
        check(collision.succeeded == 2 && collision.failed == 0 && !redOutput.empty() &&
            redOutput.at<cv::Vec3b>(0, 0)[2] > 250, "colliding conversion outputs retain the red source");
        check(read(aPng) == blueBytes && read(aJpg) == redBytes,
            "overwrite never destroys another input in the same batch");

        const auto deepPath = directory / L"rgba16.png";
        cv::Mat deep(2, 2, CV_16UC4, cv::Scalar(0, 0, 65535, 32768));
        std::vector<uint8_t> deepBytes;
        check(cv::imencode(".png", deep, deepBytes) &&
            jarkUtils::writeFileAtomically(deepPath.wstring(), deepBytes), "create half-transparent 16-bit red PNG");
        BatchOptions deepOptions;
        deepOptions.outputDirectory = (directory / L"depth-output").wstring();
        const auto deepResult = runBatch({ deepPath.wstring() }, deepOptions);
        const auto deepOutput = cv::imdecode(read(directory / L"depth-output" / L"rgba16.png"), cv::IMREAD_COLOR);
        check(deepResult.succeeded == 1 && !deepOutput.empty() &&
            cv::norm(deepOutput, cv::Mat(2, 2, CV_8UC3, cv::Scalar(127, 127, 255)), cv::NORM_INF) <= 1,
            "16-bit alpha is normalized before color management and white compositing");

        options.task = BatchTask::Scale;
        options.scaleMode = ScaleMode::Percent;
        options.scalePercent = 50;
        options.overwrite = false;
        auto result = runBatch({ aPng.wstring() }, options);
        check(result.skipped == 1 && result.failed == 0 && read(aPng) == blueBytes,
            "in-place conversion/scale respects no-overwrite");
        options.outputDirectory = (directory / L"scaled").wstring();
        result = runBatch({ aPng.wstring() }, options);
        const auto scaled = cv::imdecode(read(directory / L"scaled" / L"same.png"), cv::IMREAD_COLOR);
        check(result.succeeded == 1 && scaled.size() == cv::Size(10, 6), "percent scale writes expected dimensions");

        options.task = BatchTask::Rotate;
        options.outputDirectory.clear();
        options.rotationDegrees = 90;
        result = runBatch({ aPng.wstring() }, options);
        const auto rotated = cv::imdecode(read(aPng), cv::IMREAD_COLOR);
        check(result.succeeded == 1 && rotated.size() == cv::Size(12, 20),
            "explicit in-place rotation still replaces the original");

        // H-39 回归：切换任务后残留在 BatchOptions 里的无关字段不能跨任务生效。
        {
            const auto scopedDir = directory / L"task-scope";
            BatchOptions scopeOpt;
            scopeOpt.task = BatchTask::Convert;
            scopeOpt.outputDirectory = scopedDir.wstring();
            scopeOpt.outputExtension = L"png";
            scopeOpt.rotationDegrees = 90;   // Convert 必须忽略旋转与翻转
            scopeOpt.flipHorizontal = true;
            auto r1 = runBatch({ aJpg.wstring() }, scopeOpt);
            const auto out1Bytes = read(scopedDir / L"same.png");
            const auto out1 = out1Bytes.empty() ? cv::Mat{} : cv::imdecode(out1Bytes, cv::IMREAD_COLOR);
            check(r1.succeeded == 1 && !out1.empty() && out1.size() == cv::Size(20, 12),
                "Convert ignores leftover rotationDegrees/flip fields");

            scopeOpt = {};
            scopeOpt.task = BatchTask::Scale;
            scopeOpt.outputDirectory = (directory / L"task-scope-scale").wstring();
            scopeOpt.outputExtension.clear(); // 缩放保持源格式（.jpg）
            scopeOpt.scaleMode = ScaleMode::Percent;
            scopeOpt.scalePercent = 50;
            scopeOpt.applyAdjustments = true; // Scale 必须忽略图像调整与旋转
            scopeOpt.invertColors = true;
            scopeOpt.rotationDegrees = 90;
            auto r2 = runBatch({ aJpg.wstring() }, scopeOpt);
            const auto out2Bytes = read(directory / L"task-scope-scale" / L"same.jpg");
            const auto out2 = out2Bytes.empty() ? cv::Mat{} : cv::imdecode(out2Bytes, cv::IMREAD_COLOR);
            check(r2.succeeded == 1 && !out2.empty() && out2.size() == cv::Size(10, 6) && out2.at<cv::Vec3b>(0, 0)[2] > 200,
                "Scale ignores leftover applyAdjustments/rotationDegrees fields");
        }

        options = {};
        options.outputDirectory = (directory / L"invalid-format").wstring();
        options.outputExtension = L"unsupported-encoder";
        result = runBatch({ aJpg.wstring() }, options);
        check(result.failed == 1 && read(aJpg) == redBytes, "encoder failure is counted and preserves input");
        options = {};
        options.task = BatchTask::Rename;
        options.renamePrefix = L"../escape";
        result = runBatch({ aJpg.wstring() }, options);
        check(result.failed == 1 && std::filesystem::exists(aJpg), "rename prefix cannot move a file outside its directory");
        options.renamePrefix = L"same";
        options.renameStart = 1;
        options.renameDigits = 1;
        options.overwrite = true;
        const auto renameInput = directory / L"same1.jpg";
        check(save(renameInput, { 0, 255, 0 }), "create a second rename input");
        const auto renameBytes = read(renameInput);
        result = runBatch({ aJpg.wstring(), renameInput.wstring() }, options,
            [](size_t current, size_t, const std::wstring&) { return current == 1; });
        check(result.skipped >= 1 && read(renameInput) == renameBytes && read(aJpg) == redBytes,
            "batch rename protects other source files even with overwrite enabled");

        const auto shortPath = directory / L"x";
        check(jarkUtils::writeFileAtomically(shortPath.wstring(), blueBytes), "create an extensionless image");
        {
            ScopedCurrentPath cwdGuard(directory);
            ImageDatabase database(false);
            auto shortImage = database.myLoader(L"x");
            check(!shortImage.primaryFrame.empty(), "one-character relative file name decodes by content");
        }

        // M-37 回归：仅大小写重命名放行、保留设备名与控制字符拒绝、超大输出缩放防 OOM。
        {
            const auto caseSrc = directory / L"case1.jpg";
            check(save(caseSrc, { 0, 200, 0 }), "create case-only rename source");
            BatchOptions caseOpt;
            caseOpt.task = BatchTask::Rename;
            caseOpt.renamePrefix = L"CASE";
            caseOpt.renameStart = 1;
            caseOpt.renameDigits = 1;
            const auto caseResult = runBatch({ caseSrc.wstring() }, caseOpt);
            check(caseResult.succeeded == 1 && caseResult.failed == 0 &&
                std::filesystem::exists(directory / L"CASE1.jpg"),
                "batch rename allows case-only rename (case1.jpg -> CASE1.jpg)");

            BatchOptions reservedOpt;
            reservedOpt.task = BatchTask::Rename;
            reservedOpt.renamePrefix = L"COM";
            reservedOpt.renameStart = 1;
            reservedOpt.renameDigits = 1;
            const auto reservedResult = runBatch({ (directory / L"CASE1.jpg").wstring() }, reservedOpt);
            check(reservedResult.failed == 1 && reservedResult.succeeded == 0,
                "batch rename rejects Windows reserved device name (COM1)");

            check(!RenameWindow::isValidStem(L"CON") &&
                !RenameWindow::isValidStem(L"CON.foo") &&
                !RenameWindow::isValidStem(L"nul .bar") &&
                !RenameWindow::isValidStem(L"bad\x01name") &&
                RenameWindow::isValidStem(L"CON1"),
                "RenameWindow rejects reserved device names with extensions and control chars");

            BatchOptions hugeScaleOpt;
            hugeScaleOpt.task = BatchTask::Scale;
            hugeScaleOpt.scaleMode = ScaleMode::Stretch;
            hugeScaleOpt.scaleWidth = 20000;
            hugeScaleOpt.scaleHeight = 20000; // 400M 像素 > 256M 上限
            hugeScaleOpt.outputDirectory = (directory / L"huge-scale").wstring();
            const auto hugeResult = runBatch({ aJpg.wstring() }, hugeScaleOpt);
            check(hugeResult.failed == 1 && hugeResult.succeeded == 0,
                "batch scale rejects output exceeding 256M pixel budget");
        }

        // 这里只核对原样提取与取消边界，不解码视频；可播放容器由专项脚本生成并验收。
        const auto live = directory / L"live.jpg";
        const auto nextLive = directory / L"next-live.jpg";
        std::vector<uint8_t> videoBytes(MIN_VIDEO_BUFF_SIZE, 0x5a);
        check(jarkUtils::writeFileAtomically(live.wstring(), redBytes) &&
            jarkUtils::writeFileAtomically(nextLive.wstring(), redBytes) &&
            jarkUtils::writeFileAtomically((directory / L"live.mov").wstring(), videoBytes) &&
            jarkUtils::writeFileAtomically((directory / L"next-live.mov").wstring(), videoBytes),
            "create isolated still/sidecar pairs for video extraction");
        options = {};
        options.task = BatchTask::ExportVideo;
        options.outputDirectory = (directory / L"video-output").wstring();
        options.outputExtension = L"png"; // 视频必须按自身的扩展名输出。
        options.applyAdjustments = options.invertColors = options.flipHorizontal = true;
        options.rotationDegrees = 90;
        result = runBatch({ live.wstring(), aPng.wstring(), nextLive.wstring() }, options,
            [](size_t current, size_t, const std::wstring&) { return current < 3; });
        const auto videoOutput = directory / L"video-output" / L"live.mov";
        check(result.succeeded == 1 && result.skipped == 1 && result.failed == 0 &&
            read(videoOutput) == videoBytes && !std::filesystem::exists(directory / L"video-output" / L"next-live.mov"),
            "video export copies original MOV bytes, skips stills and stops before the next input");
        result = runBatch({ nextLive.wstring() }, options,
            [](size_t, size_t, const std::wstring&) { return false; });
        check(result.succeeded == 0 && result.failed == 0 && result.skipped == 0 &&
            !std::filesystem::exists(directory / L"video-output" / L"next-live.mov"),
            "cancellation before the first input produces no output");
        result = runBatch({ live.wstring() }, options);
        check(result.skipped == 1 && result.failed == 0 && read(videoOutput) == videoBytes,
            "video export respects no-overwrite");
        options.overwrite = true;
        locked = CreateFileW(videoOutput.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        result = runBatch({ live.wstring() }, options);
        if (locked != INVALID_HANDLE_VALUE) CloseHandle(locked);
        check(locked != INVALID_HANDLE_VALUE && result.failed == 1 && result.succeeded == 0 &&
            read(videoOutput) == videoBytes, "failed video replacement preserves the locked target");
        const auto broken = directory / L"broken.jpg";
        check(jarkUtils::writeFileAtomically(broken.wstring(), std::vector<uint8_t>{ 1, 2, 3 }),
            "create corrupt video-export input");
        result = runBatch({ broken.wstring(), nextLive.wstring() }, options);
        check(result.failed == 1 && result.succeeded == 1 &&
            read(directory / L"video-output" / L"next-live.mov") == videoBytes,
            "video export reports corrupt input and continues with the next file");
        check(read(live) == redBytes && read(nextLive) == redBytes &&
            read(directory / L"live.mov") == videoBytes && read(directory / L"next-live.mov") == videoBytes,
            "video extraction preserves photo and sidecar inputs");
        bool temporaryLeft = false;
        for (const auto& item : std::filesystem::directory_iterator(directory))
            temporaryLeft |= item.path().filename().wstring().starts_with(L".jark-");
        check(!temporaryLeft, "successful and failed saves leave no temporary files");
        report += std::format("---- batch: {} ok, {} failed ----", passed, failed);
        return report;
    }

    // 标注自检：在固定尺寸的合成底图上画一遍全部标注类型，用像素断言验证；
    // 传入真实图片时另外输出一张标注结果图，便于人眼确认。
    std::string runAnnotateTest(const std::vector<std::wstring>& files, const std::wstring& outDir) {
        const cv::Vec4b red(0, 0, 255, 255);       // 0xFFFF0000
        const cv::Vec4b background(40, 40, 40, 255);

        std::string report;
        int passed = 0;
        int failed = 0;
        auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("  [{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        auto pixelNear = [](const cv::Mat& canvas, int x, int y, const cv::Vec4b& expected, int tolerance = 24) {
            if (canvas.empty() || x < 0 || y < 0 || x >= canvas.cols || y >= canvas.rows)
                return false;
            const cv::Vec4b value = canvas.at<cv::Vec4b>(y, x);
            return std::abs(value[0] - expected[0]) <= tolerance &&
                std::abs(value[1] - expected[1]) <= tolerance &&
                std::abs(value[2] - expected[2]) <= tolerance;
            };

        cv::Mat base(600, 800, CV_8UC4, background);
        cv::Mat noise(120, 160, CV_8UC4);
        cv::randu(noise, cv::Scalar(0, 0, 0, 255), cv::Scalar(255, 255, 255, 255));
        noise.copyTo(base(cv::Rect(560, 40, 160, 120)));

        jark::AnnotatorDocument document(base);
        jark::AnnoStyle style;
        style.color = 0xFFFF0000;
        style.width = 6;

        document.begin(jark::AnnoTool::Rect, style, { 100, 100 });
        document.update({ 300, 200 });
        document.commit();
        check(pixelNear(document.flatten(), 200, 100, red), "矩形：上边中点着色");
        check(pixelNear(document.flatten(), 200, 150, background), "矩形：内部保持空心");
        check(document.annotations().size() == 1, "矩形：提交后标注数 +1");

        style.filled = true;
        document.begin(jark::AnnoTool::Rect, style, { 340, 100 });
        document.update({ 440, 200 });
        document.commit();
        check(pixelNear(document.flatten(), 390, 150, red), "矩形：填充后内部着色");
        style.filled = false;

        document.begin(jark::AnnoTool::Ellipse, style, { 200, 300 });
        document.update({ 400, 400 });
        document.commit();
        check(pixelNear(document.flatten(), 300, 300, red), "椭圆：顶点着色");
        check(pixelNear(document.flatten(), 300, 350, background), "椭圆：内部保持空心");

        document.begin(jark::AnnoTool::Line, style, { 100, 450 });
        document.update({ 300, 450 });
        document.commit();
        check(pixelNear(document.flatten(), 200, 450, red), "直线：中点着色");

        document.begin(jark::AnnoTool::Arrow, style, { 350, 400 });
        document.update({ 550, 500 });
        document.commit();
        check(pixelNear(document.flatten(), 360, 405, red), "箭头：起点附近着色");
        check(pixelNear(document.flatten(), 540, 495, red), "箭头：箭头附近着色");

        document.begin(jark::AnnoTool::Pen, style, { 100, 550 });
        document.update({ 150, 520 });
        document.update({ 200, 550 });
        document.commit();
        check(pixelNear(document.flatten(), 100, 550, red), "画笔：轨迹起点着色");
        check(pixelNear(document.flatten(), 200, 550, red), "画笔：轨迹终点着色");

        // 马赛克：区域内标准差应明显下降，且同一块内像素一致
        cv::Mat before = document.flatten();
        cv::Mat beforeRegion = before(cv::Rect(560, 40, 160, 120));
        cv::Scalar meanBefore, stddevBefore;
        cv::meanStdDev(beforeRegion, meanBefore, stddevBefore);

        jark::Annotation mosaic;
        mosaic.tool = jark::AnnoTool::Mosaic;
        mosaic.points = { { 560, 40 }, { 720, 160 } };
        mosaic.mosaicBlock = 16;
        document.begin(jark::AnnoTool::Mosaic, style, { 560, 40 });
        document.update({ 720, 160 });
        document.commit();

        cv::Mat after = document.flatten();
        cv::Mat afterRegion = after(cv::Rect(560, 40, 160, 120));
        cv::Scalar meanAfter, stddevAfter;
        cv::meanStdDev(afterRegion, meanAfter, stddevAfter);
        check(stddevAfter[0] < stddevBefore[0] * 0.6, std::format("马赛克：标准差 {:.1f} -> {:.1f}",
            stddevBefore[0], stddevAfter[0]));
        check(pixelNear(after, 562, 42, cv::Vec4b(after.at<cv::Vec4b>(42, 562)), 0), "马赛克：块内像素一致");

        style.fontSize = 48;
        document.begin(jark::AnnoTool::Text, style, { 560, 200 });
        document.setText("Ag中1");
        document.commit();
        style.fontSize = 40;
        {
            const cv::Mat flattened = document.flatten();
            int changed = 0;
            int minX = 1 << 30, minY = 1 << 30, maxX = -1, maxY = -1;
            for (int y = 150; y < 400 && y < flattened.rows; ++y) {
                for (int x = 400; x < 900 && x < flattened.cols; ++x) {
                    if (pixelNear(flattened, x, y, background, 12))
                        continue;

                    minX = (std::min)(minX, x);
                    minY = (std::min)(minY, y);
                    maxX = (std::max)(maxX, x);
                    maxY = (std::max)(maxY, y);

                    if (x >= 560 && x < 560 + 132 && y >= 200 && y < 200 + 53)
                        ++changed;
                }
            }
            check(changed > 50, std::format("文字：包围盒内着色像素 {} 个（实际范围 {}x{}..{}x{}）",
                changed, minX, minY, maxX, maxY));

            if (!outDir.empty()) {
                std::error_code errorCode;
                std::filesystem::create_directories(outDir, errorCode);
                std::vector<uint8_t> encoded;
                if (cv::imencode(".png", document.flatten()(cv::Rect(500, 150, 300, 150)), encoded)) {
                    std::ofstream out(std::filesystem::path(outDir) / L"synthetic.png", std::ios::binary);
                    out.write(reinterpret_cast<const char*>(encoded.data()),
                        static_cast<std::streamsize>(encoded.size()));
                }
            }
        }

        // 撤销 / 重做
        {
            const size_t beforeUndo = document.annotations().size();
            document.undo();
            check(document.annotations().size() == beforeUndo - 1, "撤销：标注数 -1");
            check(pixelNear(document.flatten(), 560, 200, background), "撤销：文字已消失");
            document.redo();
            check(document.annotations().size() == beforeUndo, "重做：标注数恢复");

            while (document.canUndo())
                document.undo();
            check(!document.canUndo() && document.canRedo(), "撤销到底：栈状态正确");
            document.redo();
            check(document.annotations().size() == 1, "重做一步：回到第一个标注");
        }

        {
            jark::AnnotatorDocument snapshots(cv::Mat(16, 32, CV_8UC4, cv::Scalar(0, 0, 0, 255)));
            const cv::Mat before = snapshots.flatten();
            jark::AnnoStyle pen;
            pen.width = 1;
            pen.color = 0xFFFF0000;
            snapshots.begin(jark::AnnoTool::Pen, pen, { 8, 8 });
            snapshots.commit();
            check(before.at<cv::Vec4b>(8, 8)[2] == 0 && snapshots.flatten().at<cv::Vec4b>(8, 8)[2] > 0,
                "增量提交保留已交给外部的像素快照");
        }

        // 连续编辑超过历史上限仍保留早期标注，撤销/重做只保存单个操作。
        {
            jark::AnnotatorDocument bounded(cv::Mat(8, 180, CV_8UC4, cv::Scalar(0, 0, 0, 255)));
            jark::AnnoStyle pen;
            pen.width = 1;
            pen.color = 0xFFFF0000;
            for (int i = 0; i < 150; ++i) {
                bounded.begin(jark::AnnoTool::Pen, pen, { i, 4 });
                bounded.commit();
            }
            const cv::Mat completed = bounded.flatten().clone();
            check(bounded.undoDepth() == 100 && bounded.annotations().size() == 150,
                "标注历史：保留全部内容，最多撤销 100 步");
            for (int i = 0; i < 100; ++i) bounded.undo();
            check(!bounded.canUndo() && bounded.annotations().size() == 50 &&
                bounded.flatten().at<cv::Vec4b>(4, 149)[2] == 0,
                "标注历史：撤销到底后保留早期 50 个标注");
            for (int i = 0; i < 100; ++i) bounded.redo();
            check(!bounded.canRedo() && bounded.annotations().size() == 150 &&
                cv::norm(completed, bounded.flatten(), cv::NORM_INF) == 0,
                "标注历史：增量重做恢复完整像素");
        }

        // 裁剪：先重新画满，再裁到指定矩形
        {
            document.applyEdit(base); // 清空重来，保证裁剪内容可预测
            document.begin(jark::AnnoTool::Rect, style, { 100, 100 });
            document.update({ 300, 200 });
            document.commit();

            const bool ok = document.cropTo({ 50, 60, 400, 300 });
            check(ok && document.width() == 400 && document.height() == 300,
                std::format("裁剪：尺寸 -> {}x{}", document.width(), document.height()));
            check(pixelNear(document.flatten(), 150, 40, red), "裁剪：标注随内容平移");
            check(pixelNear(document.flatten(), 150, 90, background), "裁剪：内部仍空心");
            check(pixelNear(document.flatten(), 250, 90, red), "裁剪：右边缘保留");
            check(!document.canUndo(), "裁剪：历史已重置");
        }

        // 编码：png 保留 alpha，jpg 铺白底
        {
            std::vector<uint8_t> png;
            std::vector<uint8_t> jpg;
            check(jark::encodeAnnotatedImage(document.flatten(), L"png", png) && png.size() > 100, "编码：png 成功");
            check(jark::encodeAnnotatedImage(document.flatten(), L"jpg", jpg) && jpg.size() > 100, "编码：jpg 成功");

            cv::Mat pngBack = cv::imdecode(png, cv::IMREAD_UNCHANGED);
            cv::Mat jpgBack = cv::imdecode(jpg, cv::IMREAD_UNCHANGED);
            check(pngBack.type() == CV_8UC4, "编码：png 保留 4 通道");
            check(jpgBack.type() == CV_8UC3, "编码：jpg 为 3 通道");
        }

        // 透明通道：透明底图另存为 png 时透明区域必须仍然是透的（jpg 不支持，铺白底）
        {
            cv::Mat alphaBase(120, 160, CV_8UC4, cv::Scalar(0, 0, 0, 0));
            alphaBase(cv::Rect(40, 20, 80, 80)) = cv::Scalar(0, 200, 0, 255); // 不透明绿块
            jark::AnnotatorDocument transparent(alphaBase);

            std::vector<uint8_t> alphaPng;
            check(jark::encodeAnnotatedImage(transparent.flatten(), L"png", alphaPng), "透明：png 编码成功");
            cv::Mat alphaBack = cv::imdecode(alphaPng, cv::IMREAD_UNCHANGED);
            check(alphaBack.type() == CV_8UC4 && alphaBack.at<cv::Vec4b>(10, 10)[3] == 0,
                "透明：png 透明区域保持透明");
            check(alphaBack.type() == CV_8UC4 && alphaBack.at<cv::Vec4b>(60, 80)[3] == 255,
                "透明：png 不透明区域保持不透明");

            std::vector<uint8_t> alphaJpg;
            check(jark::encodeAnnotatedImage(transparent.flatten(), L"jpg", alphaJpg), "透明：jpg 编码成功");
            cv::Mat alphaJpgBack = cv::imdecode(alphaJpg, cv::IMREAD_UNCHANGED);
            check(alphaJpgBack.type() == CV_8UC3 && alphaJpgBack.at<cv::Vec3b>(10, 10)[0] > 240,
                "透明：jpg 透明区域铺白底");

            // M-34 回归：半透明像素导出 JPEG 须按白底做 source-over 合成，不可阈值擦成纯白；toBgrImage 兼容 16 位/浮点。
            cv::Mat semiAlpha(32, 32, CV_8UC4, cv::Scalar(0, 0, 0, 128)); // 50% 黑 -> 白底合成后应接近 127
            std::vector<uint8_t> semiJpg;
            check(jark::encodeAnnotatedImage(semiAlpha, L"jpg", semiJpg, 100), "半透明：jpg 编码成功");
            cv::Mat semiBack = cv::imdecode(semiJpg, cv::IMREAD_UNCHANGED);
            const auto semiPx = semiBack.empty() ? cv::Vec3b(255, 255, 255) : semiBack.at<cv::Vec3b>(16, 16);
            check(!semiBack.empty() && std::abs(static_cast<int>(semiPx[0]) - 127) <= 8 &&
                std::abs(static_cast<int>(semiPx[1]) - 127) <= 8 && std::abs(static_cast<int>(semiPx[2]) - 127) <= 8,
                std::format("半透明：jpg 按白底 source-over 合成（中心灰度 {}）", semiPx[0]));

            cv::Mat img16(4, 4, CV_16UC4, cv::Scalar(0, 0, 65535, 32768));
            const cv::Mat bgr16 = jark::toBgrImage(img16);
            check(bgr16.type() == CV_8UC3 && bgr16.at<cv::Vec3b>(0, 0)[2] == 255 &&
                std::abs(static_cast<int>(bgr16.at<cv::Vec3b>(0, 0)[0]) - 127) <= 1,
                "ImageAdjust::toBgrImage 兼容 16 位 RGBA 归一化与白底合成");
            cv::Mat img32(4, 4, CV_32FC3, cv::Scalar(0.5f, 1.0f, 0.0f));
            const cv::Mat bgr32 = jark::toBgrImage(img32);
            check(bgr32.type() == CV_8UC3 && std::abs(static_cast<int>(bgr32.at<cv::Vec3b>(0, 0)[0]) - 128) <= 1 &&
                bgr32.at<cv::Vec3b>(0, 0)[1] == 255,
                "ImageAdjust::toBgrImage 兼容浮点图归一化");
        }

        // 多通道/高位深/浮点输入转标注画布（防止 2 通道无限递归、>4 通道异常、浮点截断黑屏）
        {
            cv::Mat ga8(8, 8, CV_8UC2, cv::Scalar(180, 96));
            const cv::Mat c8 = jark::toAnnoCanvas(ga8);
            check(c8.type() == CV_8UC4 && c8.at<cv::Vec4b>(0, 0) == cv::Vec4b(180, 180, 180, 96),
                "画布转换：2 通道 CV_8UC2 灰度+Alpha 正确展开为 BGRA");

            cv::Mat ga16(8, 8, CV_16UC2, cv::Scalar(65535, 32768));
            const cv::Mat c16 = jark::toAnnoCanvas(ga16);
            check(c16.type() == CV_8UC4 && c16.at<cv::Vec4b>(0, 0)[0] == 255 &&
                std::abs(static_cast<int>(c16.at<cv::Vec4b>(0, 0)[3]) - 128) <= 1,
                "画布转换：2 通道 CV_16UC2 正确缩放并展开为 BGRA");

            cv::Mat multiCh(4, 4, CV_8UC(6), cv::Scalar::all(0));
            for (int y = 0; y < multiCh.rows; ++y) {
                uint8_t* row = multiCh.ptr<uint8_t>(y);
                for (int x = 0; x < multiCh.cols; ++x) {
                    row[x * 6 + 0] = 10; row[x * 6 + 1] = 20; row[x * 6 + 2] = 30; row[x * 6 + 3] = 200;
                    row[x * 6 + 4] = 99; row[x * 6 + 5] = 88;
                }
            }
            const cv::Mat cMulti = jark::toAnnoCanvas(multiCh);
            check(cMulti.type() == CV_8UC4 && cMulti.at<cv::Vec4b>(0, 0) == cv::Vec4b(10, 20, 30, 200),
                "画布转换：>4 通道图像安全裁剪前 4 通道不抛异常");

            cv::Mat floatImg(4, 4, CV_32FC3, cv::Scalar(0.5f, 1.0f, 0.0f));
            floatImg.at<cv::Vec3f>(0, 1) = cv::Vec3f(std::numeric_limits<float>::quiet_NaN(), 0.25f, 0.75f);
            const cv::Mat cFloat = jark::toAnnoCanvas(floatImg);
            check(cFloat.type() == CV_8UC4 && std::abs(static_cast<int>(cFloat.at<cv::Vec4b>(0, 0)[0]) - 128) <= 1 &&
                cFloat.at<cv::Vec4b>(0, 0)[1] == 255 && cFloat.at<cv::Vec4b>(0, 1)[0] == 0,
                "画布转换：浮点图 [0,1] 正确归一化且清洗 NaN");
        }

        // 窄窗口错误占位屏渲染：逻辑宽度 <= 140 时不得触发硬件整数除零，且极小窗口按钮/频谱矩形对齐不越界
        {
            const cv::Mat narrow1 = jark::renderInfoScreen(PlaceholderKind::DecodeFailed,
                L"D:\\test\\broken.bin", { 100, 200 }, 1.0f);
            const cv::Mat narrow2 = jark::renderInfoScreen(PlaceholderKind::DecodeFailed,
                L"D:\\test\\broken.bin", { 280, 200 }, 2.0f);
            check(narrow1.type() == CV_8UC4 && narrow1.cols == 100 && narrow1.rows == 200 &&
                narrow2.type() == CV_8UC4 && narrow2.cols == 280 && narrow2.rows == 200,
                "错误占位屏：窄窗口（逻辑宽 <= 140px）安全渲染不除零");

            const cv::Rect tinyHome = jark::homeButtonRect({ 100, 80 }, 1.0f);
            const cv::Rect tinySpec = jark::audioSpectrumRect({ 100, 80 }, 1.0f);
            const cv::Rect tinyCover = jark::audioCoverRect({ 100, 80 }, 1.0f);
            check(tinyHome.width > 0 && tinyHome.height > 0 && tinySpec.width > 0 && tinySpec.height > 0 &&
                tinyCover.width > 0 && tinyCover.height > 0,
                "InfoScreen：极小窗口下按钮/频谱/封面布局共享尺寸规范化");
        }

        // 真实图片：按宽路径读字节 + imdecode，避免 OpenCV ANSI imread 在中文/Unicode 路径失败
        if (!files.empty()) {
            const auto& path = files.front();
            std::vector<uint8_t> rawBytes;
            cv::Mat source = (readBinaryFile(path, rawBytes) && !rawBytes.empty())
                ? cv::imdecode(rawBytes, cv::IMREAD_UNCHANGED)
                : cv::Mat{};
            if (source.empty()) {
                report += std::format("  [跳过] 无法读取 {}\n", jarkUtils::wstringToUtf8(path));
            }
            else {
                jark::AnnotatorDocument visual(source);
                const int w = visual.width();
                const int h = visual.height();
                const int margin = std::max(10, std::min(w, h) / 12);

                jark::AnnoStyle s;
                s.width = std::max(2, std::min(w, h) / 150);
                s.fontSize = std::max(14, std::min(w, h) / 18);

                s.color = 0xFFFF3B30;
                visual.begin(jark::AnnoTool::Rect, s, { margin, margin });
                visual.update({ w / 2, h / 3 });
                visual.commit();

                s.color = 0xFF34C759;
                visual.begin(jark::AnnoTool::Ellipse, s, { w / 2, margin });
                visual.update({ w - margin, h / 2 });
                visual.commit();

                s.color = 0xFFFFCC00;
                visual.begin(jark::AnnoTool::Arrow, s, { w / 4, h * 3 / 4 });
                visual.update({ w * 3 / 4, h / 2 });
                visual.commit();

                s.color = 0xFF0A84FF;
                visual.begin(jark::AnnoTool::Pen, s, { margin, h - margin });
                for (int i = 1; i <= 20; ++i) {
                    const int x = margin + (w - 2 * margin) * i / 20;
                    const int y = h - margin - static_cast<int>(margin * 2 * std::sin(i * 0.5));
                    visual.update({ x, y });
                }
                visual.commit();

                s.color = 0xFFFFFFFF;
                visual.begin(jark::AnnoTool::Text, s, { margin, h / 2 });
                visual.setText("JarkViewer 标注 Annotate 123");
                visual.commit();

                const cv::Mat result = visual.flatten();
                check(!result.empty() && result.size() == source.size(), "真实图片：标注后尺寸不变");

                if (!outDir.empty()) {
                    std::error_code errorCode;
                    std::filesystem::create_directories(outDir, errorCode);
                    const auto outPath = std::filesystem::path(outDir) / "annotated.png";
                    std::vector<uint8_t> encoded;
                    if (jark::encodeAnnotatedImage(result, L"png", encoded)) {
                        std::ofstream out(outPath, std::ios::binary);
                        out.write(reinterpret_cast<const char*>(encoded.data()),
                            static_cast<std::streamsize>(encoded.size()));
                        report += std::format("  已输出 {}\n", jarkUtils::wstringToUtf8(outPath.wstring()));
                    }
                }
            }
        }

        report = std::format("---- 标注自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    std::string runComparisonTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };
        const cv::Size client(1281, 801);
        for (const size_t count : { size_t(2), size_t(3), size_t(4) }) {
            const auto rects = comparisonLayout(client, count);
            int64_t area = 0;
            for (const auto& rect : rects)
                area += rect.area();
            const int64_t fullArea = int64_t(client.width) * client.height;
            const bool expectedArea = count == 3
                ? area + comparisonLayout(client, 4).back().area() == fullArea
                : area == fullArea;
            check(rects.size() == count && expectedArea,
                std::format("{} 张图按两列或 2×2 网格分配区域", count));
            check(std::all_of(rects.begin(), rects.end(), [](const cv::Rect& rect) { return !rect.empty(); }),
                std::format("{} 张图的每个比较格均非空", count));
        }
        check(comparisonLayout(client, 1).empty() && comparisonLayout(client, 5).empty(),
            "比较布局只接受 2–4 张图");

        for (int rotation = 0; rotation < 4; ++rotation) {
            const cv::Size imageSize(1200, 800);
            const cv::Size viewport(601, 399);
            const auto fitted = comparisonViewState(imageSize, rotation, viewport, 1.0, { 0.5, 0.5 });
            const auto fitGeometry = imageGeometry(fitted, viewport);
            check(fitted.rotation == rotation && std::abs(fitGeometry.visible.x) < 0.002 &&
                std::abs(fitGeometry.visible.y) < 0.002 && fitGeometry.visible.width > 0.998 &&
                fitGeometry.visible.height > 0.998,
                std::format("旋转 {} 的独立适配完整显示图像", rotation));

            const auto zoomed = comparisonViewState(imageSize, rotation, viewport, 2.0, { 0.35, 0.72 });
            const auto geometry = imageGeometry(zoomed, viewport);
            const double halfX = viewport.width / geometry.renderedSize.width / 2.0;
            const double halfY = viewport.height / geometry.renderedSize.height / 2.0;
            const double expectedX = geometry.renderedSize.width <= viewport.width
                ? 0.5 : std::clamp(0.35, halfX, 1.0 - halfX);
            const double expectedY = geometry.renderedSize.height <= viewport.height
                ? 0.5 : std::clamp(0.72, halfY, 1.0 - halfY);
            check(std::abs(zoomed.zoom / static_cast<double>(fitted.zoom) - 2.0) < 0.001 &&
                std::abs(geometry.visible.x + geometry.visible.width / 2.0 - expectedX) < 0.002 &&
                std::abs(geometry.visible.y + geometry.visible.height / 2.0 - expectedY) < 0.002,
                std::format("旋转 {} 的相对倍率与归一化中心保持一致", rotation));
        }
        const auto clamped = comparisonViewState({ 800, 600 }, 0, { 400, 300 }, 2.0, { -2.0, 3.0 });
        const auto clampedGeometry = imageGeometry(clamped, { 400, 300 });
        check(std::abs(clampedGeometry.visible.x) < 0.002 &&
            std::abs(clampedGeometry.visible.y - 0.5) < 0.002,
            "归一化视图中心超出图像时夹回边界");

        const cv::Size panImage(1200, 800);
        const cv::Size panViewport(600, 400);
        const auto leftEdge = comparisonPanCenter({ 0.5, 0.5 }, panImage, 0, panViewport, 3.0, { 100000, 0 });
        const auto leftEdgeView = comparisonViewState(panImage, 0, panViewport, 3.0, leftEdge);
        const auto leftEdgeGeometry = imageGeometry(leftEdgeView, panViewport);
        const auto movedBackFromLeft = comparisonPanCenter(leftEdge, panImage, 0, panViewport, 3.0, { -1, 0 });
        check(std::abs(leftEdge.x - panViewport.width / (2.0 * leftEdgeGeometry.renderedSize.width)) < 0.002 &&
            movedBackFromLeft.x > leftEdge.x,
            "平移到左边界后反向拖动立即移动");

        const auto rightEdge = comparisonPanCenter({ 0.5, 0.5 }, panImage, 1, panViewport, 3.0, { -100000, 0 });
        const auto rightEdgeView = comparisonViewState(panImage, 1, panViewport, 3.0, rightEdge);
        const auto rightEdgeGeometry = imageGeometry(rightEdgeView, panViewport);
        const auto movedBackFromRight = comparisonPanCenter(rightEdge, panImage, 1, panViewport, 3.0, { 1, 0 });
        check(std::abs(rightEdge.x - (1.0 - panViewport.width / (2.0 * rightEdgeGeometry.renderedSize.width))) < 0.002 &&
            movedBackFromRight.x < rightEdge.x,
            "旋转后平移到右边界再反拖立即移动");

        const auto fittedCenter = comparisonPanCenter({ 0.1, 0.9 }, { 400, 200 }, 0,
            { 800, 600 }, 1.0, { 40, -40 });
        check(std::abs(fittedCenter.x - 0.5) < 0.001 && std::abs(fittedCenter.y - 0.5) < 0.001,
            "未超出视口的图像轴保持居中");
        return std::format("---- comparison: {} ok, {} failed ----\n", passed, failed) + report;
    }

    std::string runNavigationTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };
        for (int rotation = 0; rotation < 4; ++rotation) {
            ViewState view{ 1000, 600, 2 << 16, 1 << 16, 0, 0, rotation };
            const cv::Size canvasSize(801, 603);
            auto geometry = imageGeometry(view, canvasSize, { 3000, 1800 });
            check(geometry.nominalSize == (rotation & 1 ? cv::Size(600, 1000) : cv::Size(1000, 600)),
                "旋转后的名义尺寸不受 SVG 位图分辨率影响");
            for (const auto target : { cv::Point2d(0, 0), cv::Point2d(0.4, 0.7), cv::Point2d(1, 1) }) {
                const cv::Point slide = navigationSlide(geometry, canvasSize, target);
                view.slideX = slide.x;
                view.slideY = slide.y;
                const auto next = imageGeometry(view, canvasSize);
                const double halfX = canvasSize.width / next.renderedSize.width / 2;
                const double halfY = canvasSize.height / next.renderedSize.height / 2;
                check(std::abs(next.visible.x + next.visible.width / 2 - std::clamp(target.x, halfX, 1 - halfX)) < 0.002 &&
                    std::abs(next.visible.y + next.visible.height / 2 - std::clamp(target.y, halfY, 1 - halfY)) < 0.002,
                    "鸟瞰定位落点与可见区域中心一致（包括两端夹取）");
                check(next.origin.x <= 0 && next.origin.y <= 0 &&
                    next.origin.x + next.renderedSize.width >= canvasSize.width &&
                    next.origin.y + next.renderedSize.height >= canvasSize.height, "鸟瞰定位不露白边");
            }
        }
        const ViewState small{ 200, 100, 1 << 16, 1 << 16, 0, 0, 0 };
        const auto fitted = imageGeometry(small, { 800, 600 });
        check(fitted.visible == cv::Rect2d(0, 0, 1, 1), "完整可见时框覆盖整图");
        check(navigationSlide(fitted, { 800, 600 }, { 0, 1 }) == cv::Point(0, 0), "小图不产生多余平移");
        check(imageGeometry({}, { 800, 600 }).scale == 0, "空图/零缩放不除零");

        // 比较鸟瞰定位后的主画布像素，覆盖旋转采样与几何取整。
        cv::Mat source(120, 200, CV_8UC4);
        for (int y = 0; y < source.rows; ++y)
            for (int x = 0; x < source.cols; ++x)
                source.at<cv::Vec4b>(y, x) = { static_cast<uchar>(x), static_cast<uchar>(y), 160, 255 };
        for (int rotation = 0; rotation < 4; ++rotation) {
            ViewState view{ 200, 120, 1 << 16, 1 << 16, 0, 0, rotation };
            const auto slide = navigationSlide(imageGeometry(view, { 80, 60 }), { 80, 60 }, { 0.6, 0.7 });
            view.slideX = slide.x;
            view.slideY = slide.y;
            const auto geometry = imageGeometry(view, { 80, 60 });
            cv::Mat rotated;
            if (rotation == 0) rotated = source;
            else cv::rotate(source, rotated, rotation == 1 ? cv::ROTATE_90_COUNTERCLOCKWISE :
                (rotation == 2 ? cv::ROTATE_180 : cv::ROTATE_90_CLOCKWISE));
            cv::Mat canvas(60, 80, CV_8UC4);
            drawImageToCanvas(source, canvas, view);
            check(canvas.at<cv::Vec4b>(30, 40) == rotated.at<cv::Vec4b>(30 - geometry.origin.y, 40 - geometry.origin.x),
                "定位后的中心像素与旋转图像一致");
        }
        ui::NavigationOverlay overlay;
        overlay.sync({ 1000, 600, 2 << 16, 1 << 16, 0, 0, 0 }, { 1280, 800 }, 1, true, false, 1, 0);
        check(overlay.mouseDown({ 1125, 718 }, 1).handled && overlay.ownsGesture(), "鸟瞰按下取得手势");
        check(overlay.mouseMove({ -80, -60 }, false).slide.has_value(), "拖出客户区仍追踪鸟瞰拖动");
        overlay.cancel();
        check(!overlay.ownsGesture() && overlay.mouseUp(1).handled, "失捕获取消后吞掉残余抬起");
        check(!overlay.mouseDown({ 500, 400 }, 1).handled, "非浮层区域不拦截主图");
        // 面板右上角的 ✕：按下即请求收起（上层将 settingParameter.showNavigator 设为 false），且不进入拖动
        const cv::Rect2f closeRect = overlay.closeRect();
        const cv::Point closeCenter{
            static_cast<int>(closeRect.x + closeRect.width / 2),
            static_cast<int>(closeRect.y + closeRect.height / 2) };
        const auto closeEvent = overlay.mouseDown(closeCenter, 1);
        check(closeEvent.handled && closeEvent.closeNavigator && !closeEvent.slide.has_value(),
            "鸟瞰关闭按钮按下请求收起且不触发拖动");
        check(overlay.mouseUp(1).handled, "关闭按钮的抬起仍由浮层收尾");

        // 预览带：整块控件区域都是触发区；展开后当前图片严格水平居中，两侧不够就留空
        ui::NavigationOverlay stripOverlay;
        std::vector<std::wstring> stripFiles;
        for (int i = 0; i < 24; ++i)
            stripFiles.push_back(L"C:\\fake-folder\\image-" + std::to_wstring(i) + L".png");
        stripOverlay.setDirectory(stripFiles, 12);
        stripOverlay.sync({ 1000, 600, 2 << 16, 1 << 16, 0, 0, 0 }, { 1280, 800 }, 1, true, false, 1, 12);
        check(!stripOverlay.mouseMove({ 640, 600 }, false).handled, "预览带区域之外不拦截主图");
        const auto stripEnter = stripOverlay.mouseMove({ 640, 740 }, false);
        check(stripEnter.handled && stripEnter.redraw && stripOverlay.stripVisible(),
            "进入预览带区域立即展开（无需移到最底部）");
        check(stripOverlay.mouseDown({ 640, 740 }, 1).selected == 12, "展开后当前图片位于控件水平正中");
        check(stripOverlay.mouseUp(1).handled, "预览带吞掉对应的抬起");
        // 预览带滚轮每格只移动一张，高精度滚轮按 WHEEL_DELTA 累积
        const auto wheelNext = stripOverlay.mouseWheel({ 640, 740 }, -WHEEL_DELTA);
        check(wheelNext.handled && wheelNext.redraw && stripOverlay.mouseDown({ 640, 740 }, 1).selected == 13,
            "预览带向下滚轮一格恰好右移一张");
        stripOverlay.mouseUp(1);
        const auto wheelPrev = stripOverlay.mouseWheel({ 640, 740 }, WHEEL_DELTA);
        check(wheelPrev.handled && wheelPrev.redraw && stripOverlay.mouseDown({ 640, 740 }, 1).selected == 12,
            "预览带向上滚轮一格恰好左移一张");
        stripOverlay.mouseUp(1);
        stripOverlay.mouseWheel({ 640, 740 }, -(WHEEL_DELTA / 2));
        check(stripOverlay.mouseDown({ 640, 740 }, 1).selected == 12, "高精度滚轮不足一格不提前移动");
        stripOverlay.mouseUp(1);
        stripOverlay.mouseWheel({ 640, 740 }, -(WHEEL_DELTA / 2));
        check(stripOverlay.mouseDown({ 640, 740 }, 1).selected == 13, "高精度滚轮累计满一格恰好移动一张");
        stripOverlay.mouseUp(1);

        // 靠近列表开头：往前没有图片的位置留空，当前图片仍然居中
        ui::NavigationOverlay stripEdgeOverlay;
        std::vector<std::wstring> fewFiles(stripFiles.begin(), stripFiles.begin() + 5);
        stripEdgeOverlay.setDirectory(fewFiles, 0);
        stripEdgeOverlay.sync({ 1000, 600, 2 << 16, 1 << 16, 0, 0, 0 }, { 1280, 800 }, 1, true, false, 1, 0);
        stripEdgeOverlay.mouseMove({ 640, 740 }, false);
        check(stripEdgeOverlay.mouseDown({ 132, 740 }, 1).selected == -1, "往前没有图片的位置留空且不可点");
        check(stripEdgeOverlay.mouseUp(1).handled, "留空位置上的按下仍由预览带收尾");
        check(stripEdgeOverlay.mouseDown({ 640, 740 }, 1).selected == 0, "数量不足时当前图片仍在正中");
        stripEdgeOverlay.mouseUp(1);
        stripEdgeOverlay.mouseWheel({ 640, 740 }, WHEEL_DELTA + WHEEL_DELTA / 2);
        stripEdgeOverlay.mouseWheel({ 640, 740 }, -WHEEL_DELTA);
        check(stripEdgeOverlay.mouseDown({ 640, 740 }, 1).selected == 1,
            "顶到左端后不积压余量，反向滚动一格立即右移一张");
        stripEdgeOverlay.mouseUp(1);

        // 悬停鸟瞰面板不应展开预览带（否则面板会被顶上去，难以操作）
        ui::NavigationOverlay panelOverlay;
        panelOverlay.setDirectory(stripFiles, 12);
        panelOverlay.sync({ 1000, 600, 2 << 16, 1 << 16, 0, 0, 0 }, { 1280, 800 }, 1, true, false, 1, 12);
        check(panelOverlay.mouseMove({ 1125, 718 }, false).handled && !panelOverlay.stripVisible(),
            "悬停鸟瞰面板不会展开预览带");
        return std::format("---- navigation: {} ok, {} failed ----\n", passed, failed) + report;
    }

    std::string runAudioTest(const std::wstring& path) {
        std::string report;

        std::vector<uint8_t> data;
        if (!readBinaryFile(path, data) || data.empty())
            return std::format("cannot open {}", jarkUtils::wstringToUtf8(path));

        auto decoder = MediaDecoder::open(data, MediaDecoder::StreamFilter::AudioOnly);
        if (!decoder || !decoder->info().hasAudio)
            return std::format("no audio stream in {}", jarkUtils::wstringToUtf8(path));

        auto output = AudioOutput::create();
        if (!output)
            return "AudioOutput::create failed (no output device?)";

        output->setVolume(0.0f); // 静音，只看时钟

        const std::array<int16_t, 3> incompleteFrame{};
        report += std::format("[{}] 拒绝无效采样率/声道数与不完整的 PCM 帧\n",
            !AudioOutput::create(0, 2) && !AudioOutput::create(48000, 0) &&
            !output->submit(incompleteFrame) ? "ok" : "FAIL");

        std::vector<int16_t> pending;
        MediaDecoder::Chunk chunk;
        bool submittedAll = false;
        const auto begin = std::chrono::steady_clock::now();
        int64_t lastPlayed = 0;

        while (true) {
            const auto elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - begin).count();

            if (!submittedAll) {
                while (output->queuedFrames() < AudioOutput::kMaxQueuedFrames &&
                    output->queuedBuffers() < AudioOutput::kMaxQueuedBuffers) {
                    if (pending.empty()) {
                        if (!decoder->readNext(chunk)) {
                            submittedAll = true;
                            break;
                        }
                        if (chunk.type != MediaDecoder::Chunk::Type::Audio || chunk.audio.empty())
                            continue;
                        pending = std::move(chunk.audio);
                    }
                    if (!output->submit(pending))
                        break; // 提交失败保留这批，下一轮重试
                    pending.clear();
                }
            }

            const int64_t played = output->playedFrames();
            if (played != lastPlayed) {
                report += std::format("[{:>6.0f}ms] played={} frames ({:.2f}s), queued={}\n",
                    elapsedMs, played, static_cast<double>(played) / 48000.0, output->queuedFrames());
                lastPlayed = played;
            }

            if (elapsedMs > 1500.0)
                break;

            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        const auto totalMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - begin).count();
        const int64_t played = output->playedFrames();
        const double expectedFrames = totalMs / 1000.0 * 48000.0;
        const double ratio = expectedFrames > 0 ? played / expectedFrames : 0.0;

        report += std::format("[audio-test] 用时 {:.0f}ms, 已播放 {} 帧 ({:.2f}s), 期望约 {:.0f} 帧, 比值 {:.3f}",
            totalMs, played, played / 48000.0, expectedFrames, ratio);

        const double mediaMs = decoder->info().durationMs > 0
            ? (std::min)(totalMs, static_cast<double>(decoder->info().durationMs)) : totalMs;
        const double mediaRatio = mediaMs > 0 ? played / (mediaMs * 48.0) : 0.0;
        report += std::format("\n[{}] 音频时钟交付率在 0.70..1.20 内（{:.3f}）",
            mediaRatio >= 0.70 && mediaRatio <= 1.20 ? "ok" : "FAIL", mediaRatio);
        output->pause();
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        output->flush();
        const std::vector<int16_t> silence(4800 * MediaDecoder::kOutputChannels, 0);
        const bool submitted = output->submit(silence);
        report += std::format("\n[{}] seek 冲队列后提交 100ms 音频，队列按新的样本基线计数（{} 帧）",
            submitted && output->queuedFrames() == 4800 ? "ok" : "FAIL", output->queuedFrames());
        const auto pausedFrames = output->playedFrames();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        report += std::format("\n[{}] 暂停后提交与冲队列不自动起播",
            output->playedFrames() == pausedFrames ? "ok" : "FAIL");
        return report;
    }

    // 实时播放自检：把"播放卡不卡"变成数字。
    // 主循环每帧调一次 MediaPlayer::acquireFrame()，这里照做（定时轮询），
    // 统计交付间隔、交付率、播放时钟是否按 1 倍速推进、时钟最长停滞——
    // "画面卡顿 + 声音一卡一卡"在界面上只能靠眼睛看，看不出是解码、队列还是时钟的问题。
    // 关键不变式：**播放时钟必须按 1 倍速推进**。音频时钟一停，取帧判定就不再满足，
    // 画面也跟着停——两者是同一个故障，不是两个。
    std::string runPlaybackTest(const std::vector<std::wstring>& targets) {
        std::string report;
        int passed = 0, failed = 0, skipped = 0;
        const auto check = [&](bool ok, const std::string& name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        for (const auto& path : targets) {
            report += std::format("---- {} ----\n", utf8(std::filesystem::path(path).filename().wstring()));

            std::vector<uint8_t> container;
            if (!readBinaryFile(path, container) || container.empty()) {
                report += "无法读取该文件\n";
                ++failed;
                continue;
            }

            // 实况照片/动图的视频字节藏在容器里，要按查看器的方式取出来；
            // 直接打开的视频文件本身就是媒体数据。mediaBytes 要活得比播放器久
            // （MediaDecoder 只持指针不拷贝）。
            // 注意不能用"直接拿整个文件去解"来试探：JPEG 单帧会被 FFmpeg 当 MJPEG 视频收下，
            // 于是实况照片的静态图被误当成整段视频（时长 0、无音频）。按嗅探结果路由。
            std::vector<uint8_t> head;
            const bool isVideoFile = !readHead(path, head, 1u << 20).empty() &&
                sniffFileFormat(head) == FileFormat::Video;

            std::vector<uint8_t> mediaBytes;
            if (isVideoFile) {
                mediaBytes = std::move(container);
            }
            else {
                ImageDatabase database;
                auto asset = database.loader(path);
                if (asset.videoSource && !asset.videoSource->data.empty())
                    mediaBytes = asset.videoSource->data;
            }

            auto probeDecoder = MediaDecoder::open(mediaBytes);
            if (!probeDecoder || !probeDecoder->info().hasVideo) {
                // 查看器自己也取不出视频流（如 HEIC 里靠 trailer 塞的实况照片）：
                // 这不是播放性能问题，记一笔跳过、但把文件名留在报告里
                report += "跳过：没有可播放的媒体流\n";
                ++skipped;
                continue;
            }

            const auto info = probeDecoder->info();
            const int64_t playableDurationMs = (std::max)(int64_t{ 0 }, info.durationMs - info.startTimeMs);
            probeDecoder.reset();

            if (playableDurationMs <= 0 || info.frameRate <= 0.0) {
                report += std::format("时长/帧率不可知（时长 {}ms 帧率 {:.2f}），无法判定播放节奏\n",
                    playableDurationMs, info.frameRate);
                ++failed;
                continue;
            }

            // 预扫一遍：期望帧数必须来自"这段媒体到底有多少帧"，不能按 fps×时长估算
            // （估出来的数会随帧率有零头，交付率就没法当断言用）；顺便看清楚音轨到底有多长——
            // 播放时钟由音频队列驱动，音轨比视频短的话时钟会提前停住
            size_t expectedFrames = 0;
            int64_t videoEndMs = 0;
            int64_t audioEndMs = 0;
            {
                MediaDecoder::Chunk chunk;
                if (auto scan = MediaDecoder::open(mediaBytes, MediaDecoder::StreamFilter::VideoOnly)) {
                    while (scan->readNext(chunk)) {
                        if (chunk.type == MediaDecoder::Chunk::Type::Video && !chunk.video.empty()) {
                            ++expectedFrames;
                            videoEndMs = chunk.ptsMs;
                        }
                    }
                }
                if (auto scan = MediaDecoder::open(mediaBytes, MediaDecoder::StreamFilter::AudioOnly)) {
                    while (scan->readNext(chunk)) {
                        if (chunk.type == MediaDecoder::Chunk::Type::Audio && !chunk.audio.empty()) {
                            audioEndMs = chunk.ptsMs + static_cast<int64_t>(chunk.audio.size()) /
                                MediaDecoder::kOutputChannels * 1000 / MediaDecoder::kOutputSampleRate;
                        }
                    }
                }
            }
            report += std::format("预扫: {} 帧 视频结束 {}ms 音频结束 {}ms\n",
                expectedFrames, videoEndMs, audioEndMs);

            const double frameMs = info.frameRate > 0.0 ? 1000.0 / info.frameRate : 40.0;
            report += std::format("媒体: 显示 {}x{} fps={:.2f} 音频={} 时长={}ms 单帧={:.1f}ms\n",
                info.displayWidth(), info.displayHeight(), info.frameRate, info.hasAudio, playableDurationMs, frameMs);

            auto player = MediaPlayer::create();
            if (!player || !player->start(mediaBytes, 0.0f)) {
                report += "播放启动失败\n";
                ++failed;
                continue;
            }

            std::vector<double> gaps;
            double lastDeliver = -1.0;
            int64_t lastClock = 0;
            double lastClockChange = 0.0;
            double maxStall = 0.0;
            double maxGap = 0.0;
            double totalGap = 0.0;
            int frames = 0;

            const auto begin = std::chrono::steady_clock::now();
            const auto elapsedMs = [&] {
                return std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - begin).count();
            };
            const double deadline = playableDurationMs * 2.0 + 3000.0;

            while (true) {
                const double now = elapsedMs();

                cv::Mat frame;
                if (player->acquireFrame(frame)) {
                    if (lastDeliver >= 0.0) {
                        gaps.push_back(now - lastDeliver);
                        maxGap = (std::max)(maxGap, gaps.back());
                        totalGap += gaps.back();
                    }
                    lastDeliver = now;
                    ++frames;
                }

                // 时钟停滞算到播放结束为止：结束后时钟本来就不再前进
                if (now <= playableDurationMs + 200.0) {
                    const int64_t clock = player->positionMs();
                    if (clock != lastClock) {
                        lastClock = clock;
                        lastClockChange = now;
                    }
                    else {
                        maxStall = (std::max)(maxStall, now - lastClockChange);
                    }
                }

                if (player->hasFinished())
                    break;
                if (now > deadline)
                    break;

                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }

            const double totalMs = elapsedMs();
            const int64_t clockEnd = player->positionMs();
            const double clockRatio = playableDurationMs > 0
                ? static_cast<double>(clockEnd - info.startTimeMs) / playableDurationMs : 0.0;
            player->stop();

            const double delivered = expectedFrames > 0
                ? static_cast<double>(frames) / static_cast<double>(expectedFrames) : 0.0;

            // 交付间隔：中位数（偶数个取偏小的那个）——卡顿看不出来就靠它
            std::vector<double> sorted = gaps;
            std::sort(sorted.begin(), sorted.end());
            const double medianGap = sorted.empty() ? 0.0 : sorted[sorted.size() / 2];

            report += std::format(
                "结果: 交付 {}/{} 帧 ({:.0f}%) 间隔 中位 {:.1f}ms 平均 {:.1f}ms 最大 {:.1f}ms | "
                "时钟 {:.3f} 倍速 最大停滞 {:.0f}ms | 播放用时 {:.0f}ms (媒体 {}ms)\n",
                frames, expectedFrames, delivered * 100.0,
                medianGap, gaps.empty() ? 0.0 : totalGap / gaps.size(), maxGap,
                clockRatio, maxStall, totalMs, playableDurationMs);

            check(delivered >= 0.85,
                std::format("交付率 {:.0f}% ≥ 85%", delivered * 100.0));
            check(medianGap <= (std::max)(1.6 * frameMs, 50.0),
                std::format("交付间隔中位数 {:.1f}ms ≤ {:.0f}ms（约 1.6 帧）", medianGap, (std::max)(1.6 * frameMs, 50.0)));
            check(maxGap <= (std::max)(6.0 * frameMs, 250.0),
                std::format("最大交付间隔 {:.0f}ms ≤ {:.0f}ms", maxGap, (std::max)(6.0 * frameMs, 250.0)));
            check(totalMs <= playableDurationMs * 1.2 + 500.0,
                std::format("总用时 {:.0f}ms ≤ {}ms（不能慢放）", totalMs, static_cast<int64_t>(playableDurationMs * 1.2 + 500.0)));

            // 音频时钟直接决定声卡是否饿死：它停下就是"声音一卡一卡 + 画面跟着停"
            if (info.hasAudio) {
                check(std::abs(clockRatio - 1.0) <= 0.1,
                    std::format("播放时钟 {:.3f} 倍速（应在 1.0 附近）", clockRatio));
                check(maxStall <= 100.0,
                    std::format("时钟最大停滞 {:.0f}ms ≤ 100ms", maxStall));
            }
        }

        report += std::format("---- playback: {} ok, {} failed, {} skipped ----\n", passed, failed, skipped);
        return report;
    }

    // 硬件解码自检：同一个文件分别用"硬解优先"与"强制软解"各解一遍，逐帧对照。
    // 硬解解得对不对没法靠眼睛验（花屏、绿屏、上下错位往往只在某几块驱动上出现，
    // 开发机上一切正常），所以把"两条路必须是同一段画面"写成断言：
    // 帧数、每帧时间戳、每帧尺寸逐帧一致，像素平均绝对差在容差内——
    // 硬解与软解都是按规范解出来的，差别只来自 IDCT/去块滤波的舍入（1~2 LSB），
    // 真出问题（整块颜色错位那种）时这个数字是几十起步，不会漏。
    std::string runHardwareTest(const std::vector<std::wstring>& targets) {
        std::string report;
        int passed = 0, failed = 0, skipped = 0;
        const auto check = [&](bool ok, const std::string& name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        // 逐帧比对的像素平均差上限。留 4 是给 10bit→8bit 回读与色度上采样留的余量，
        // 实测正常片源在 1 以内；容差写死在这里，改判据就要重跑一遍语料
        constexpr double kMeanTolerance = 4.0;
        constexpr int kMaxFrames = 120;   // 长片只比前一小段：逐帧对比本来就不是性能测试

        const bool deviceAvailable = MediaDecoder::hardwareDecodeAvailable();
        report += std::format("D3D11VA 设备: {}\n", deviceAvailable ? "可用" : "不可用（硬解断言一律跳过）");

        // 一路解到下一个视频帧（音频批直接跳过）
        const auto nextVideoFrame = [](MediaDecoder& decoder, cv::Mat& frame, int64_t& ptsMs) {
            MediaDecoder::Chunk chunk;
            while (decoder.readNext(chunk)) {
                if (chunk.type == MediaDecoder::Chunk::Type::Video && !chunk.video.empty()) {
                    frame = std::move(chunk.video);
                    ptsMs = chunk.ptsMs;
                    return true;
                }
            }
            return false;
        };

        for (const auto& path : targets) {
            const std::string name = utf8(std::filesystem::path(path).filename().wstring());
            report += std::format("---- {} ----\n", name);

            std::vector<uint8_t> data;
            if (!readBinaryFile(path, data) || data.empty()) {
                report += "无法读取该文件\n";
                ++failed;
                continue;
            }

            // 两侧都只要视频那一路：这里比的是视频帧，顺带让"硬解解不出来就回退"这条路径
            // 不受音频进度干扰（Both 实例里音频先出来过的话，回退会为了不重复出声而放弃）
            auto hardware = MediaDecoder::open(data, MediaDecoder::StreamFilter::VideoOnly,
                MediaDecoder::VideoDecodeMode::Auto);
            auto software = MediaDecoder::open(data, MediaDecoder::StreamFilter::VideoOnly,
                MediaDecoder::VideoDecodeMode::SoftwareOnly);
            if (!hardware || !software) {
                report += "打不开：没有可播放的媒体流\n";
                ++skipped;
                continue;
            }
            if (!hardware->info().hasVideo) {
                report += "没有视频轨，跳过（硬解只作用于视频）\n";
                ++skipped;
                continue;
            }

            int compared = 0;
            bool countEqual = true;
            bool ptsEqual = true;
            bool sizeEqual = true;
            double maxMeanDiff = 0.0;
            int maxPixelDiff = 0;
            int64_t ptsDelta = 0;

            for (int index = 0; index < kMaxFrames; ++index) {
                cv::Mat hardwareFrame, softwareFrame;
                int64_t hardwarePts = 0, softwarePts = 0;
                const bool hasHardware = nextVideoFrame(*hardware, hardwareFrame, hardwarePts);
                const bool hasSoftware = nextVideoFrame(*software, softwareFrame, softwarePts);
                if (!hasHardware || !hasSoftware) {
                    // 一方先结束就是帧数不一致（两边都结束才是正常收尾）
                    countEqual = hasHardware == hasSoftware;
                    break;
                }

                ++compared;
                if (hardwarePts != softwarePts) {
                    ptsEqual = false;
                    ptsDelta = hardwarePts - softwarePts;
                }
                if (hardwareFrame.size() != softwareFrame.size() || hardwareFrame.type() != softwareFrame.type()) {
                    sizeEqual = false;
                    continue;
                }
                if (hardwareFrame.empty())
                    continue;

                const double meanDiff = cv::norm(hardwareFrame, softwareFrame, cv::NORM_L1) /
                    (hardwareFrame.total() * hardwareFrame.channels());
                maxMeanDiff = (std::max)(maxMeanDiff, meanDiff);
                maxPixelDiff = (std::max)(maxPixelDiff,
                    static_cast<int>(std::lround(cv::norm(hardwareFrame, softwareFrame, cv::NORM_INF))));
            }

            const char* const encoding = hardware->info().videoCodec.c_str();
            report += std::format("编码={} 尺寸={}x{} 帧数={} 解码={} 回退={}\n",
                encoding, hardware->info().displayWidth(), hardware->info().displayHeight(), compared,
                videoDecodeName(*hardware), hardware->hardwareDecodeFallback() ? "是" : "否");

            check(compared > 0, std::format("{}：解出了可比对的视频帧", name));
            if (compared > 0) {
                check(countEqual, std::format("{}：硬解与软解的帧数一致（都比到第 {} 帧）", name, compared));
                check(ptsEqual, std::format("{}：逐帧时间戳一致（不一致的话差 {}ms）", name, ptsDelta));
                check(sizeEqual, std::format("{}：逐帧尺寸一致", name));
                check(maxMeanDiff <= kMeanTolerance,
                    std::format("{}：逐帧像素平均差 ≤ {}（实测最大 {:.3f}，最大像素差 {}）",
                        name, kMeanTolerance, maxMeanDiff, maxPixelDiff));
            }

            // "该走硬解就得走"只在四个前提都成立时才断言：本机有设备、编码器有 D3D11VA 档、
            // 解码器没为这一档内容放弃硬解（4:4:4 这类）、也没发生运行期回退。
            // 任何一种不成立都是正常结果（没显卡 / 编码器本来就没硬解 / 驱动解不出来），
            // 报告里写明原因即可，不算失败
            if (hardware->hardwareDecodeFallback()) {
                report += std::format("  （本机硬解解不出来，已回退软件解码；{} 这一档驱动不支持就属正常）\n", encoding);
            }
            else if (!deviceAvailable || !hardware->hardwareDecodeSupported()) {
                report += std::format("  跳过硬解断言：{}\n",
                    deviceAvailable ? std::format("{} 没有 D3D11VA 档位", encoding) : "本机没有 D3D11VA 设备");
            }
            else if (hardware->hardwareDecodeDeclined()) {
                report += std::format("  跳过硬解断言：{} 有 D3D11VA 档，但这一档内容解码器不让硬解（正常回退）\n", encoding);
            }
            else {
                check(hardware->hardwareDecoding(),
                    std::format("{}：设备可用且 {} 支持 D3D11VA（没被解码器回绝），确实解出了硬解帧", name, encoding));
            }
        }

        report += std::format("---- hardware: {} ok, {} failed, {} skipped ----\n", passed, failed, skipped);
        return report;
    }

    // 独立视频播放器自检：暂停、精确 seek、单帧步进、播完停在最后一帧。
    // 这些语义在界面上只能靠眼睛看"顺不顺"，看不出落点对不对、时钟有没有偷跑：
    // 暂停后再读一次位置才知道时钟是不是真停了，seek 之后才知道落点偏了几帧。
    // 断言直接打在 MediaPlayer 上（播放器界面只是它的状态机 + 绘制），所以这里过的
    // 就是界面里跑的那一份逻辑。
    // 非零原始时间轴：先用解码器核对 PTS，再验证 UI 共用的 VideoPlayback 控制路径。
    std::string runTimelineTest(const std::vector<std::wstring>& targets) {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, const std::string& name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };
        const auto firstPts = [](MediaDecoder& decoder, MediaDecoder::Chunk::Type type) {
            MediaDecoder::Chunk chunk;
            for (int count = 0; count < 10000 && decoder.readNext(chunk); ++count) {
                if (chunk.type == type)
                    return chunk.ptsMs;
            }
            return int64_t{ -1 };
        };
        for (const auto& path : targets) {
            report += std::format("---- {} ----\n", utf8(std::filesystem::path(path).filename().wstring()));
            MappedFileReader mapping(path);
            auto both = mapping.isOpen() ? MediaDecoder::open(mapping.view(), MediaDecoder::StreamFilter::Both,
                MediaDecoder::VideoDecodeMode::SoftwareOnly) : nullptr;
            if (!both) {
                check(false, "时间轴：文件打开成功");
                continue;
            }
            const MediaInfo info = both->info();
            int64_t videoPts = -1, audioPts = -1;
            for (const auto filter : { MediaDecoder::StreamFilter::VideoOnly, MediaDecoder::StreamFilter::AudioOnly }) {
                const bool video = filter == MediaDecoder::StreamFilter::VideoOnly;
                if (!(video ? info.hasVideo : info.hasAudio))
                    continue;
                auto decoder = MediaDecoder::open(mapping.view(), filter, MediaDecoder::VideoDecodeMode::SoftwareOnly);
                check(decoder && decoder->info().startTimeMs == info.startTimeMs &&
                    decoder->info().durationMs == info.durationMs, "时间轴：分离解码后起点/终点一致");
                if (!decoder)
                    continue;
                const auto type = video ? MediaDecoder::Chunk::Type::Video : MediaDecoder::Chunk::Type::Audio;
                const int64_t pts = firstPts(*decoder, type);
                auto reference = MediaDecoder::open(mapping.view(), MediaDecoder::StreamFilter::Both,
                    MediaDecoder::VideoDecodeMode::SoftwareOnly);
                const int64_t ptsBoth = reference ? firstPts(*reference, type) : -1;
                check(pts >= 0 && pts == ptsBoth, "时间轴：分离解码保留原始首帧 PTS");
                (video ? videoPts : audioPts) = pts;
            }
            report += std::format("timeline: start_ms={} end_ms={} video_pts_ms={} audio_pts_ms={}\n",
                info.startTimeMs, info.durationMs, videoPts, audioPts);
            both.reset();

            VideoPlayback playback;
            playback.adjustVolume(-VideoPlayback::kDefaultVolumePercent);
            if (!playback.open(path, nullptr, true, true)) {
                check(false, "时间轴：暂停会话打开成功");
                continue;
            }
            const auto pump = [&](int milliseconds) {
                const auto begin = std::chrono::steady_clock::now();
                bool delivered = false;
                while (std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - begin).count() < milliseconds) {
                    VideoFrame frame;
                    delivered |= playback.takeFrame(frame);
                    std::this_thread::sleep_for(std::chrono::milliseconds(3));
                }
                return delivered;
            };
            const int64_t start = info.startTimeMs;
            check(playback.startTimeMs() == start && playback.positionMs() == start,
                "时间轴：起播直接定位共同前导空段之后");
            const bool earlyFrame = pump(150);
            check(playback.isPaused() && playback.positionMs() == start, "时间轴：暂停启动冻结在有效起点");
            if (info.hasVideo && videoPts > start + 30)
                check(!earlyFrame, "时间轴：正常起播未提前交付晚到的视频帧");
            playback.resume();
            const bool delivered = pump(600);
            check(playback.positionMs() >= start + 250 && playback.positionMs() <= start + 1000,
                "时间轴：时钟从原始有效起点按一倍速推进");
            if (info.hasVideo && videoPts <= start + 500)
                check(delivered && playback.framePtsMs() >= videoPts, "时间轴：起播及时交付原始 PTS 视频");

            playback.pause();
            playback.seekTo(0);
            pump(300);
            check(playback.positionMs() == start, "时间轴：点选前导空段自动跳到有效起点");
            if (info.hasVideo)
                check(playback.framePtsMs() >= videoPts && playback.framePtsMs() <= videoPts + 50,
                    "时间轴：暂停跳回起点显示第一张有效预览");
            playback.nudge(-5000);
            pump(150);
            check(playback.positionMs() == start, "时间轴：快退不会回到前导空段");
            playback.beginScrub(0);
            pump(100);
            check(playback.scrubTargetMs() == start, "时间轴：拖动把手也跳过前导空段");
            playback.endScrub(0);
            pump(200);
            check(playback.isPaused() && playback.positionMs() == start, "时间轴：松手保持暂停及有效起点");
            playback.resume();
            // 起点后的纯音频段可以正常定位，此时也不能让拖动恢复卡在等待视频帧。
            const int64_t scrubPosition = info.hasVideo && videoPts > start + 60 ? start + 30 : 0;
            playback.beginScrub(scrubPosition);
            pump(100);
            playback.endScrub(scrubPosition);
            pump(500);
            check(playback.isPlaying() && playback.positionMs() > (std::max)(start, scrubPosition),
                "时间轴：播放中拖回起点无需等待超时就能恢复");

            if (info.durationMs > start + 1000) {
                playback.seekTo(info.durationMs - 400);
                const auto begin = std::chrono::steady_clock::now();
                while (!playback.atEnd() && std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - begin).count() < 6)
                    pump(20);
                check(playback.atEnd(), "时间轴：原始时间轴结尾正常 EOF");
                playback.togglePlay();
                pump(500);
                check(playback.isPlaying() && playback.positionMs() >= start && playback.positionMs() < start + 1500,
                    "时间轴：EOF 重播同样跳过前导空段");
            }
            playback.close();
        }
        report += std::format("---- timeline: {} ok, {} failed ----\n", passed, failed);
        return report;
    }

    std::string runVideoTest(const std::vector<std::wstring>& targets) {
        std::string report;
        int passed = 0, failed = 0, skipped = 0;
        const auto check = [&](bool ok, const std::string& name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };
        const auto abs64 = [](int64_t value) { return value < 0 ? -value : value; };
        const auto elapsedMsSince = [](std::chrono::steady_clock::time_point begin) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - begin).count();
        };
        Microsoft::WRL::ComPtr<ID3D11Device> fallbackDevice;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> fallbackContext;
        bool fallbackDeviceAttempted = false;

        for (const auto& path : targets) {
            report += std::format("---- {} ----\n", utf8(std::filesystem::path(path).filename().wstring()));

            std::vector<uint8_t> mediaBytes;
            if (!readBinaryFile(path, mediaBytes) || mediaBytes.empty()) {
                report += "无法读取该文件\n";
                ++failed;
                continue;
            }

            auto player = MediaPlayer::create();
            if (!player || !player->start(mediaBytes, 0.0f)) {
                report += "启动失败：没有可播放的媒体流（视频轨与音频轨都没有）\n";
                ++skipped;
                continue;
            }

            int videoWidth = 0;
            int videoHeight = 0;
            player->getVideoSize(videoWidth, videoHeight);
            const int64_t duration = player->durationMs();
            const int64_t start = player->startTimeMs();
            const int64_t span = (std::max)(int64_t{ 0 }, duration - start);
            int64_t firstVideoPts = start;
            const int64_t frameMs = static_cast<int64_t>(std::lround(player->frameDurationMs()));

            // 信息面板（播放器按 I / Tab）的文本：标签来自多语言表、值来自解码器。
            // 这里钉住"该有的字段在、不存在的轨道不出现"——面板上少一行/多一行都只能靠眼睛看
            {
                auto infoDecoder = MediaDecoder::open(mediaBytes, MediaDecoder::StreamFilter::Both);
                const std::string infoText = infoDecoder ? mediaInfoText(path, infoDecoder->info()) : std::string();
                const std::string fileName = utf8(std::filesystem::path(path).filename().wstring());

                check(!infoText.empty(), "信息面板：文本非空");
                check(infoText.find(fileName) != std::string::npos,
                    std::format("信息面板：含文件名 {}", fileName));
                check(infoText.find(getUIString(UIStringId::Duration)) != std::string::npos, "信息面板：含时长行");
                check(infoText.find(getUIString(UIStringId::Format)) != std::string::npos, "信息面板：含格式行");
                const bool hasVideoLine = infoText.find(getUIString(UIStringId::Video)) != std::string::npos;
                report += "            | 信息面板: " +
                    infoText.substr(0, infoText.find_last_not_of('\n') + 1) + "\n";
                if (infoDecoder && infoDecoder->info().hasVideo) {
                    MediaDecoder::Chunk chunk;
                    while (infoDecoder->readNext(chunk)) {
                        if (chunk.type == MediaDecoder::Chunk::Type::Video) {
                            firstVideoPts = chunk.ptsMs;
                            break;
                        }
                    }
                }
                const bool hasAudioLine = infoText.find(getUIString(UIStringId::Audio)) != std::string::npos;
                check(hasVideoLine == player->hasVideo(),
                    player->hasVideo() ? "信息面板：有视频轨时有视频行" : "信息面板：没有视频轨就没有视频行");
                check(hasAudioLine == player->hasAudio(),
                    player->hasAudio() ? "信息面板：有音频轨时有音频行" : "信息面板：没有音频轨就没有音频行");
                if (player->hasAudio())
                    check(infoText.find("Hz") != std::string::npos, "信息面板：音频行带采样率");
                if (player->hasVideo())
                    check(infoText.find("fps") != std::string::npos, "信息面板：视频行带帧率");
            }

            if (player->audioStreams().size() > 1) {
                VideoPlayback trackPlayback;
                const bool opened = trackPlayback.open(path, nullptr, true);
                check(opened, "多音轨：播放器可打开媒体");
                if (opened) {
                    trackPlayback.adjustVolume(-100);
                    const auto& tracks = trackPlayback.audioStreams();
                    const auto alternate = std::find_if(tracks.begin(), tracks.end(), [&](const MediaInfo::AudioStream& track) {
                        return track.streamIndex != trackPlayback.selectedAudioStreamIndex();
                    });
                    check(alternate != tracks.end(), "多音轨：存在可选的非当前音轨");
                    if (alternate != tracks.end()) {
                        const int originalIndex = trackPlayback.selectedAudioStreamIndex();
                        const int selectedIndex = alternate->streamIndex;
                        const int64_t target = trackPlayback.positionMs() + 500;
                        const bool selected = trackPlayback.selectAudioStream(selectedIndex);
                        check(selected && trackPlayback.selectedAudioStreamIndex() == selectedIndex,
                            "多音轨：切换到指定流");

                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                        cv::Mat frame;
                        while (std::chrono::steady_clock::now() < deadline &&
                            (trackPlayback.waitingForFrame() || !trackPlayback.isPlaying())) {
                            trackPlayback.takeFrame(frame);
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                        check(trackPlayback.isPlaying(), "多音轨：切换后恢复播放");
                        check(abs64(trackPlayback.positionMs() - target) < 1000,
                            "多音轨：切换后保留当前位置");

                        trackPlayback.pause();
                        const int64_t pausedTarget = trackPlayback.positionMs() + 250;
                        const bool switchedWhilePaused = trackPlayback.selectAudioStream(originalIndex);
                        const auto pausedDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                        while (switchedWhilePaused && trackPlayback.waitingForFrame() &&
                            std::chrono::steady_clock::now() < pausedDeadline) {
                            trackPlayback.takeFrame(frame);
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                        check(switchedWhilePaused && trackPlayback.isPaused(),
                            "多音轨：切换后保留暂停状态");
                        check(abs64(trackPlayback.positionMs() - pausedTarget) < 1000,
                            "多音轨：暂停切换后保留当前位置");
                    }
                }
            }

            // —— 纯音频文件（mp3/flac/wav…）：没有视频轨，一帧都取不到 ——
            // 下面那套视频断言（落点帧、单帧步进、拖动预览只交一帧）在这里无从谈起，
            // 但"时钟按 1 倍速推进 / 暂停真的停 / 精确 seek 落在目标上 / 播完要停住 / 从头重播"
            // 一条都不能少：它们是播放器状态机的骨架，在音频上坏了同样是坏。
            if (!player->hasVideo()) {
                report += std::format("媒体: 纯音频 时长={}ms 音频={}\n", duration, player->hasAudio());
                check(player->hasAudio(), "取到音频轨");
                check(player->frameDurationMs() > 0.0, "单帧时长有默认值（音频用它算 seek 余量）");

                // 与视频同一个取帧节奏：主循环就是这么转的，音频虽无帧可取，
                // 但 takeFrame/acquireFrame 是驱动时钟观测的那一条路
                const auto pumpClock = [&](int milliseconds) {
                    const auto begin = std::chrono::steady_clock::now();
                    while (elapsedMsSince(begin) < milliseconds) {
                        cv::Mat frame;
                        player->acquireFrame(frame);
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                    }
                };

                // 1) 起播：时钟按 1 倍速推进（上界严格——声卡不可能播得比媒体时间还快）
                pumpClock(1000);
                const int64_t audioPos1 = player->positionMs();
                check(audioPos1 >= start + 400, std::format("播放 1 秒后相对有效起点前进 {}ms ≥ 400ms（时钟在推进）", audioPos1 - start));
                check(audioPos1 <= start + 1400, std::format("播放 1 秒后相对有效起点前进 {}ms ≤ 1400ms（没有偷跑）", audioPos1 - start));

                // 2) 暂停：时钟必须停住（声卡 voice 停在原采样点）
                player->pause();
                pumpClock(150);
                const int64_t audioPaused0 = player->positionMs();
                pumpClock(500);
                const int64_t audioPaused1 = player->positionMs();
                check(player->isPaused(), "暂停后 isPaused() 为真");
                check(abs64(audioPaused1 - audioPaused0) <= 20,
                    std::format("暂停 500ms 后位置只动了 {}ms", audioPaused1 - audioPaused0));

                // 3) 恢复：从原位置继续，不是从头开始
                player->resume();
                pumpClock(500);
                const int64_t audioResumed = player->positionMs();
                check(!player->isPaused(), "恢复后 isPaused() 为假");
                check(audioResumed >= audioPaused1 + 200,
                    std::format("恢复 500ms 后位置 {}ms ≥ {}ms（从原位继续）", audioResumed, audioPaused1 + 200));

                if (duration <= 0) {
                    report += "时长不可知：跳过 seek / 结尾断言\n";
                    ++skipped;
                    player->stop();
                    continue;
                }

                // 4) 暂停中精确 seek：音频没有帧时间戳，落点只能对着播放时钟量。
                //    容差 120ms = 一帧的量级 + 一批提交的样本（解码器按目标丢样本、整批丢弃，
                //    剩下的零头由时钟基线补偿）——比视频那条"落点帧"断言宽，但仍能抓住
                //    "落到关键帧上"那种几秒级的偏差
                player->pause();
                const int64_t audioTarget = start + span / 2;
                player->seek(audioTarget);
                int64_t audioLanding = 0;
                {
                    const auto begin = std::chrono::steady_clock::now();
                    do {
                        audioLanding = player->positionMs();
                        if (abs64(audioLanding - audioTarget) <= 120)
                            break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    } while (elapsedMsSince(begin) < 2000);
                }
                check(abs64(audioLanding - audioTarget) <= 120,
                    std::format("暂停中 seek 到 {}ms，落点 {}ms（偏差 ≤ 120ms）", audioTarget, audioLanding));
                check(player->isPaused(), "seek 之后仍是暂停态");

                // 5) 播放中 seek：落到目标附近并继续前进。
                //    seek 是**异步**的（命令交给解码线程），目标生效前读到的是老位置——
                //    所以先 pump 一段再采样基准，别拿"刚发完命令"的位置当起点
                //    （视频那条第 6 步同理，这里踩过一次）
                player->resume();
                const int64_t audioQuarter = start + span / 4;
                player->seek(audioQuarter);
                pumpClock(600);
                const int64_t audioAfterSeek = player->positionMs();
                check(audioAfterSeek >= audioQuarter - 20 && audioAfterSeek <= audioQuarter + 1000,
                    std::format("播放中 seek 到 {}ms，600ms 后位置 {}ms", audioQuarter, audioAfterSeek));
                pumpClock(300);
                check(player->positionMs() > audioAfterSeek,
                    std::format("seek 之后继续前进（{}ms → {}ms）", audioAfterSeek, player->positionMs()));

                // 6) 播完停在结尾：hasFinished() 为真（时钟压在媒体时长上、音频队列已播空）
                player->seek((std::max)(int64_t{ 0 }, duration - 300));
                {
                    const auto begin = std::chrono::steady_clock::now();
                    while (!player->hasFinished() && elapsedMsSince(begin) < 10000)
                        pumpClock(20);
                }
                check(player->hasFinished(), "播到结尾后 hasFinished() 为真");
                const int64_t audioEndPos = player->positionMs();
                check(audioEndPos >= duration - 200,
                    std::format("结尾位置 {}ms 落在媒体末尾（≥ {}ms）", audioEndPos, duration - 200));

                // 7) 拖回开头：这是"结尾暂停态按空格从头播"的地基。先暂停再 seek——
                //    暂停时时钟冻住，落点就是 seek 的目标本身，不用去猜"这会儿又播到哪了"
                player->pause();
                player->seek(0);
                pumpClock(400);
                check(player->positionMs() <= start + 120,
                    std::format("seek(0) 后位置 {}ms 回到开头", player->positionMs()));
                player->resume();
                pumpClock(400);
                check(player->positionMs() >= start + 150,
                    std::format("从头继续播放 400ms 后位置 {}ms ≥ 150ms", player->positionMs()));

                player->stop();

                // 8) 界面那一层的状态机（VideoPlayback）在纯音频上也要能开、能拖：
                //    拖动中时钟停在把手位置、松手后恢复播放（没有帧可等，不该白等"落位"）
                {
                    jark::VideoPlayback audioScrub;
                    if (!audioScrub.open(path)) {
                        report += "VideoPlayback 无法打开该音频\n";
                        ++failed;
                        continue;
                    }

                    const auto pumpAudioScrub = [&](int milliseconds) {
                        const auto begin = std::chrono::steady_clock::now();
                        while (elapsedMsSince(begin) < milliseconds) {
                            cv::Mat frame;
                            audioScrub.takeFrame(frame); // 纯音频永远返回 false，但必须照常调
                            std::this_thread::sleep_for(std::chrono::milliseconds(3));
                        }
                    };

                    pumpAudioScrub(500);
                    check(!audioScrub.hasVideo(), "VideoPlayback: 纯音频 hasVideo() 为假");
                    check(audioScrub.isPlaying(), "VideoPlayback: 打开即播放");
                    check(audioScrub.positionMs() >= start + 150,
                        std::format("VideoPlayback: 起播 500ms 后位置 {}ms", audioScrub.positionMs()));

                    const int64_t scrubbedTo = start + span * 2 / 5;
                    audioScrub.beginScrub(scrubbedTo);
                    check(audioScrub.isScrubbing(), "VideoPlayback: 按下进度条进入拖动状态");
                    check(!audioScrub.isPlaying(), "VideoPlayback: 拖动中暂停（时钟与声音都停）");
                    check(abs64(audioScrub.scrubTargetMs() - scrubbedTo) <= 20, "VideoPlayback: 把手停在按下位置");

                    const auto settleBegin = std::chrono::steady_clock::now();
                    while (abs64(audioScrub.positionMs() - scrubbedTo) > 120 &&
                        elapsedMsSince(settleBegin) < 1500)
                        pumpAudioScrub(20);
                    check(abs64(audioScrub.positionMs() - scrubbedTo) <= 120,
                        std::format("VideoPlayback: 拖动到 {}ms，时钟停在把手位置（{}ms）",
                            scrubbedTo, audioScrub.positionMs()));

                    audioScrub.endScrub(scrubbedTo);
                    pumpAudioScrub(100);
                    check(!audioScrub.isScrubbing(), "VideoPlayback: 松手后退出拖动状态");

                    const int64_t landedAudio = audioScrub.positionMs();
                    pumpAudioScrub(500);
                    check(audioScrub.isPlaying(), "VideoPlayback: 松手后恢复播放（拖动前是在播的）");
                    check(audioScrub.positionMs() > landedAudio + 100,
                        std::format("VideoPlayback: 松手后时钟继续前进（{}ms → {}ms）",
                            landedAudio, audioScrub.positionMs()));
                    audioScrub.close();
                }
                continue;
            }

            report += std::format("媒体: 显示 {}x{} 时长={}ms 单帧={}ms 音频={}\n",
                videoWidth, videoHeight, duration, frameMs, player->hasAudio());

            check(player->hasVideo(), "取到视频轨");
            check(videoWidth > 0 && videoHeight > 0, "显示尺寸有效");
            check(frameMs > 0, std::format("单帧时长 {}ms 有效", frameMs));

            // 像主循环那样定时取帧：视频队列靠取帧腾位置，不取帧解码线程会一直等着
            int64_t deliveredPts = -1;
            int deliveries = 0;
            const auto pump = [&](int milliseconds) {
                const auto begin = std::chrono::steady_clock::now();
                while (true) {
                    cv::Mat frame;
                    if (player->acquireFrame(frame)) {
                        deliveredPts = player->currentFramePtsMs();
                        ++deliveries;
                    }
                    if (elapsedMsSince(begin) >= milliseconds)
                        break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(3));
                }
            };

            // 1) 起播：时钟按 1 倍速推进。
            // 下界给得宽（这里量的是"时钟有没有在走"，解码被别的活挤到时声卡会饿一小会儿）；
            // 上界严格，声卡不可能播得比媒体时间还快
            pump(1000);
            const int64_t pos1 = player->positionMs();
            check(pos1 >= start + 400, std::format("播放 1 秒后相对有效起点前进 {}ms ≥ 400ms（时钟在推进）", pos1 - start));
            check(pos1 <= start + 1400, std::format("播放 1 秒后相对有效起点前进 {}ms ≤ 1400ms（没有偷跑）", pos1 - start));

            // 2) 暂停：时钟必须停住（声卡 voice 停在原采样点 / 系统时钟停止累计）
            player->pause();
            pump(150);
            const int64_t paused0 = player->positionMs();
            pump(500);
            const int64_t paused1 = player->positionMs();
            check(player->isPaused(), "暂停后 isPaused() 为真");
            check(abs64(paused1 - paused0) <= 20,
                std::format("暂停 500ms 后位置只动了 {}ms", paused1 - paused0));

            // 3) 恢复：从原位置继续，不是从头开始
            player->resume();
            pump(500);
            const int64_t resumed = player->positionMs();
            check(!player->isPaused(), "恢复后 isPaused() 为假");
            const int64_t resumeFloor = duration > 0 ? (std::min)(paused1 + 200, duration) : paused1 + 200;
            check(resumed >= resumeFloor,
                std::format("恢复 500ms 后位置 {}ms ≥ {}ms（从原位继续）", resumed, resumeFloor));

            if (duration <= 0) {
                report += "时长不可知：跳过 seek / 步进 / 结尾断言\n";
                ++skipped;
                player->stop();
                continue;
            }

            // 4) 暂停中精确 seek 到中点：落点误差不超过一帧，且交出的正是覆盖目标时刻的那一帧
            player->pause();
            const int64_t target = start + span / 2;
            deliveredPts = -1; // 清掉上一步的帧号，不然"没交出帧"会被误读成"交出的帧不对"
            player->seek(target);
            int64_t landingMs = 0;
            {
                const auto begin = std::chrono::steady_clock::now();
                // 长 GOP 的精确落点要从关键帧一路解到目标（4K + 250 帧 GOP 实测要几秒），
                // 这里等够；界面侧这段时间显示的是拖动的预览帧。
                //
                // 判据用"交出的帧时间戳落在目标附近"，不能用"seek 之后第一次交出帧"：
                // seek 只是发布目标、两个解码线程各自动作，在那之前时钟还在旧位置、
                // 队列里也还留着旧位置的帧，取帧照样会把它们交出来（机器忙时这段窗口
                // 会被拉长，压测里真出现过第一帧还是旧位置的 1760ms、而目标是 3000ms）。
                // 记的必须是落点帧本身：落点帧之后还可能有一帧落在 clock+20 以内被一起取走。
                const int64_t landingFloor = target - 4 * frameMs;
                while (elapsedMsSince(begin) < 15000) {
                    cv::Mat frame;
                    if (player->acquireFrame(frame)) {
                        deliveredPts = player->currentFramePtsMs();
                        ++deliveries;
                        if (deliveredPts >= landingFloor)
                            break;
                    }
                    else {
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                    }
                }
                landingMs = elapsedMsSince(begin);
            }
            const int64_t seekPos = player->positionMs();
            check(abs64(seekPos - target) <= frameMs + 20,
                std::format("暂停中 seek 到 {}ms，落点 {}ms（偏差 ≤ {}ms）", target, seekPos, frameMs + 20));
            report += std::format("落点耗时 {}ms\n", landingMs);
            check(deliveredPts >= 0 && deliveredPts <= target && deliveredPts > target - 4 * frameMs,
                std::format("交出的帧时间戳 {}ms 覆盖目标时刻（应落在 ({}ms, {}ms]）",
                    deliveredPts, target - 4 * frameMs, target));

            // 新 seek 发布后第一张交付必须属于新位置，不能漏出旧队列里的帧。
            // 暂停时后台仍会填满队列，交替往前/后跳能稳定覆盖这条竞态。
            bool firstFramesCorrect = true;
            for (int step = 0; step < 4; ++step) {
                const int64_t newTarget = step % 2 == 0 ? start + span / 4 : start + span * 3 / 4;
                player->seek(newTarget);
                bool gotFrame = false;
                const auto begin = std::chrono::steady_clock::now();
                while (elapsedMsSince(begin) < 2000) {
                    cv::Mat frame;
                    if (player->acquireFrame(frame)) {
                        const int64_t pts = player->currentFramePtsMs();
                        firstFramesCorrect &= pts <= newTarget && pts > newTarget - 4 * frameMs;
                        gotFrame = true;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(3));
                }
                firstFramesCorrect &= gotFrame;
                std::this_thread::sleep_for(std::chrono::milliseconds(40)); // 让后台重新填满队列
            }
            check(firstFramesCorrect, "连续双向 seek 的第一张交付没有旧位置的帧");
            player->seek(target);
            pump(250);

            // 5) 单帧步进：前进一帧、再退回原位（暂停态下画面必须跟着换）
            const int64_t before = player->currentFramePtsMs();
            player->stepFrame(1);
            pump(500);
            const int64_t stepped = player->currentFramePtsMs();
            const int64_t stepTolerance = (std::max)(int64_t{ 2 }, frameMs / 2);
            check(abs64(stepped - before - frameMs) <= stepTolerance,
                std::format("单帧前进：{}ms → {}ms（应 +{}ms）", before, stepped, frameMs));

            player->stepFrame(-1);
            pump(500);
            const int64_t back = player->currentFramePtsMs();
            check(abs64(back - before) <= stepTolerance,
                std::format("单帧后退：{}ms → {}ms（应回到 {}ms）", stepped, back, before));

            // 6) 播放中 seek：落到目标附近并继续前进（不能弹回开头）
            player->resume();
            const int64_t quarter = start + span / 4;
            player->seek(quarter);
            pump(600);
            const int64_t afterSeek = player->positionMs();
            check(afterSeek >= quarter - 20 && afterSeek <= quarter + 1000,
                std::format("播放中 seek 到 {}ms，600ms 后位置 {}ms", quarter, afterSeek));
            pump(300);
            check(player->positionMs() > afterSeek,
                std::format("seek 之后继续前进（{}ms → {}ms）", afterSeek, player->positionMs()));

            // 7) 播完自动停在最后一帧（不循环、不回退、不关窗）
            player->seek((std::max)(int64_t{ 0 }, duration - 800));
            {
                const auto begin = std::chrono::steady_clock::now();
                while (!player->hasFinished() && elapsedMsSince(begin) < 6000)
                    pump(20);
            }
            check(player->hasFinished(), "播到结尾后 hasFinished() 为真");
            const int64_t endPos = player->positionMs();
            check(endPos >= duration - 2 * frameMs - 50,
                std::format("结尾位置 {}ms 落在媒体末尾（≥ {}ms）", endPos, duration - 2 * frameMs - 50));
            check(player->currentFramePtsMs() > duration - 2000,
                std::format("停在最后一帧（帧时间戳 {}ms）", player->currentFramePtsMs()));

            // 8) 拖回开头：这是"结尾暂停态按空格从头播"的地基
            player->pause();
            player->seek(0);
            pump(400);
            check(player->positionMs() <= start + frameMs + 30,
                std::format("seek(0) 后位置 {}ms 回到开头", player->positionMs()));
            player->resume();
            pump(400);
            check(player->positionMs() >= start + 150,
                std::format("从头继续播放 400ms 后位置 {}ms ≥ 150ms", player->positionMs()));

            player->stop();

            // GPU 呈现拒绝某格式/驱动时，窗口调用同一个 fallbackToSoftware。
            // 直接触发状态机即可重跑，不需要生产故障变量或真正损坏显卡驱动。
            // CPU 接口也走一次，以便没有硬解设备的机器仍验证重开/音频/seek 语义。
            for (const bool gpuSession : { false, true }) {
                if (gpuSession && !fallbackDeviceAttempted) {
                    fallbackDeviceAttempted = true;
                    const D3D_FEATURE_LEVEL levels[] = {
                        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
                    };
                    D3D_FEATURE_LEVEL featureLevel{};
                    const HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                        &fallbackDevice, &featureLevel, &fallbackContext);
                    Microsoft::WRL::ComPtr<ID3D10Multithread> multithread;
                    const HRESULT protectedContext = SUCCEEDED(created) ? fallbackContext.As(&multithread) : created;
                    if (SUCCEEDED(protectedContext)) {
                        multithread->SetMultithreadProtected(TRUE);
                    }
                    else {
                        fallbackContext.Reset();
                        fallbackDevice.Reset();
                        report += std::format("GPU 回退设备不可用 hr=0x{:08X}\n", static_cast<uint32_t>(protectedContext));
                    }
                }
                if (gpuSession && !fallbackDevice) {
                    report += "跳过 GPU 回退：没有可用且支持多线程保护的 D3D11 渲染设备\n";
                    ++skipped;
                    continue;
                }

                for (int scenario = 0; scenario < 5; ++scenario) {
                    const bool dragging = scenario == 2 || scenario == 4;
                    const char* const state = scenario == 0 ? "暂停" : scenario == 1 ? "播放" :
                        scenario == 2 ? "拖动" : scenario == 3 ? "起点播放" : "拖动到起点";
                    const std::string label = std::format("{}回退/{}", gpuSession ? "GPU" : "CPU接口", state);
                    VideoPlayback fallback;
                    fallback.adjustVolume(-VideoPlayback::kDefaultVolumePercent);
                    if (!fallback.open(path, gpuSession ? fallbackDevice.Get() : nullptr, false, true)) {
                        check(false, label + "：会话打开成功");
                        continue;
                    }

                    VideoFrame delivered;
                    const auto waitForFrame = [&](int timeoutMs, bool keepPausedUntilFrame = false, int64_t targetMs = 0) {
                        delivered = {};
                        const auto begin = std::chrono::steady_clock::now();
                        bool resumedBeforeFrame = false;
                        bool clockPassedTarget = false;
                        while (elapsedMsSince(begin) < timeoutMs) {
                            if (fallback.takeFrame(delivered)) {
                                if (keepPausedUntilFrame)
                                    check(!resumedBeforeFrame && !clockPassedTarget,
                                        label + "：首个落点帧交付前保持暂停且时钟未越过目标");
                                return true;
                            }
                            if (keepPausedUntilFrame) {
                                resumedBeforeFrame |= fallback.isPlaying();
                                clockPassedTarget |= fallback.positionMs() > targetMs + 20;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(3));
                        }
                        return false;
                    };
                    const auto pumpFallback = [&](int milliseconds) {
                        const auto begin = std::chrono::steady_clock::now();
                        while (elapsedMsSince(begin) < milliseconds) {
                            VideoFrame frame;
                            if (fallback.takeFrame(frame))
                                delivered = std::move(frame);
                            std::this_thread::sleep_for(std::chrono::milliseconds(3));
                        }
                    };
                    pumpFallback(100); // 给音频线程时间填队列，不能由 submit 偷偷起播
                    check(fallback.isPaused() && fallback.positionMs() <= start + 20,
                        label + "：暂停启动在首批音频提交后仍冻结时钟");

                    // 普通用例用非零落点识别错误回到开头；另两项专测 0ms 的等待边界。
                    const int64_t initialTarget = scenario == 3 ? start : start + (std::min)(int64_t{ 1000 }, span / 3);
                    fallback.pause();
                    fallback.seekTo(initialTarget);
                    if (!waitForFrame(15000)) {
                        check(false, label + "：初始定位交付帧");
                        continue;
                    }
                    if (gpuSession && !delivered.gpu) {
                        report += "跳过 GPU 回退：此片源/设置/驱动实际交付 CPU 帧，没有命中 GPU 路径\n";
                        ++skipped;
                        break;
                    }
                    check(abs64(fallback.framePtsMs() - initialTarget) <= 4 * frameMs + 20,
                        label + "：回退前已定位到目标附近");
                    if (gpuSession) {
                        Microsoft::WRL::ComPtr<ID3D11Device> frameDevice;
                        delivered.gpu.texture->GetDevice(&frameDevice);
                        check(frameDevice.Get() == fallbackDevice.Get(), label + "：硬解帧使用传入渲染设备");
                    }

                    if (scenario != 0) {
                        fallback.resume();
                        if (scenario == 1)
                            pumpFallback(80);
                        else if (dragging) {
                            fallback.beginScrub(scenario == 4 ? 0 : initialTarget);
                            check(waitForFrame(15000), label + "：交付拖动预览帧");
                            if (scenario == 4) {
                                // 先在原 GPU/CPU 会话里松手到 0，再在回退后重跑。
                                // 两次都观察首帧前的真实暂停/时钟，避免只测目标数值。
                                fallback.endScrub(0);
                                const bool landedAtStart = waitForFrame(15000, true, start);
                                check(landedAtStart && fallback.framePtsMs() >= 0 &&
                                    fallback.framePtsMs() <= firstVideoPts + frameMs + 20,
                                    label + "：原会话松手后首帧落在起点");
                                check(landedAtStart && (gpuSession ? static_cast<bool>(delivered.gpu) :
                                    !delivered.image.empty()) && fallback.isPlaying(),
                                    label + "：原会话交付正确类型的起点帧后恢复播放");
                                fallback.beginScrub(0);
                                check(waitForFrame(15000), label + "：再次进入起点拖动预览");
                            }
                        }
                    }
                    const int64_t beforeFallback = dragging
                        ? fallback.scrubTargetMs() : fallback.positionMs();
                    const bool hadAudio = fallback.hasAudio();
                    const GpuVideoFrame retainedGpu = delivered.gpu;
                    const bool reopened = fallback.fallbackToSoftware();
                    check(reopened, label + "：重开软件解码成功");
                    if (!reopened)
                        continue;
                    check(fallback.hasAudio() == hadAudio && fallback.volumePercent() == 0,
                        label + "：保留音频轨及静音音量");

                    const bool gotSoftware = waitForFrame(15000, true, beforeFallback);
                    check(gotSoftware && !delivered.image.empty() && !delivered.gpu,
                        label + "：回退后的首帧来自软件 CPU 输出");
                    check(gotSoftware && abs64(fallback.framePtsMs() - beforeFallback) <= 4 * frameMs + 20,
                        std::format("{}：首帧 {}ms 保持原位置 {}ms 附近", label,
                            fallback.framePtsMs(), beforeFallback));
                    if (scenario == 3 || scenario == 4)
                        check(gotSoftware && fallback.framePtsMs() >= 0 && fallback.framePtsMs() <= firstVideoPts + frameMs + 20,
                            label + "：回退后的首个软件帧落在起点");
                    if (retainedGpu) {
                        D3D11_TEXTURE2D_DESC retainedDesc{};
                        retainedGpu.texture->GetDesc(&retainedDesc);
                        check(retainedDesc.Width >= static_cast<UINT>(retainedGpu.width) &&
                            retainedDesc.Height >= static_cast<UINT>(retainedGpu.height),
                            label + "：关闭硬解器后旧帧引用仍有效");
                        check(gotSoftware && delivered.image.size() == retainedGpu.displaySize(),
                            label + "：软件回退保留原生分辨率及旋转尺寸");
                    }

                    if (scenario == 0 || dragging) {
                        check(fallback.isPaused() && fallback.isScrubbing() == dragging,
                            label + "：保留暂停/拖动状态");
                        const int64_t frozenPosition = fallback.positionMs();
                        pumpFallback(100);
                        check(abs64(fallback.positionMs() - frozenPosition) <= 20,
                            label + "：回退后的暂停时钟不前进");
                    }
                    if (dragging) {
                        check(abs64(fallback.scrubTargetMs() - beforeFallback) <= frameMs,
                            label + "：保留拖动目标");
                        fallback.endScrub(beforeFallback);
                        const bool landed = waitForFrame(15000, true, beforeFallback);
                        check(landed, label + "：松手后交付软件精确落点帧");
                        if (scenario == 4)
                            check(landed && !delivered.image.empty() && !delivered.gpu &&
                                fallback.framePtsMs() >= 0 && fallback.framePtsMs() <= firstVideoPts + frameMs + 20,
                                label + "：软件会话松手后首帧落在起点");
                        check(!fallback.isScrubbing(), label + "：松手退出拖动状态");
                    }
                    if (scenario != 0) {
                        const int64_t landedPosition = fallback.positionMs();
                        pumpFallback(200);
                        check(fallback.isPlaying() || (fallback.atEnd() &&
                            fallback.positionMs() >= duration - 2 * frameMs), label + "：落点完成后恢复播放意图");
                        check(fallback.positionMs() > landedPosition,
                            label + "：回退/松手后音频或系统主时钟继续前进");
                    }
                    check(!fallback.waitingForFrame(), label + "：软件落点状态已收尾");
                    fallback.close();
                }
            }

            // 9) 拖动进度条：走界面上真正用的那份状态机（VideoPlayback）。
            //    拖动中只出关键帧预览（一帧、时钟停在把手位置、画面不许"追赶"），
            //    松手精确落位之后才恢复播放——这三条只在界面上靠眼睛看会很含糊
            {
                jark::VideoPlayback scrub;
                if (!scrub.open(path)) {
                    report += "VideoPlayback 无法打开该文件\n";
                    ++failed;
                    continue;
                }

                int64_t scrubDeliveredPts = -1;
                int deliveries = 0;
                const auto pumpScrub = [&](int milliseconds) {
                    const auto begin = std::chrono::steady_clock::now();
                    while (true) {
                        cv::Mat frame;
                        if (scrub.takeFrame(frame)) {
                            scrubDeliveredPts = scrub.framePtsMs();
                            ++deliveries;
                        }
                        if (elapsedMsSince(begin) >= milliseconds)
                            break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                    }
                };

                pumpScrub(700);
                check(scrub.isPlaying(), "打开即播放");
                check(scrub.positionMs() > start + 400, std::format("起播 700ms 后位置 {}ms", scrub.positionMs()));

                // 把手位置留在媒体中段：拖到结尾会撞上"播完自动暂停"，那就测不出"恢复播放"了
                const int64_t half = start + span * 2 / 5;
                scrub.beginScrub(half);
                check(scrub.isScrubbing(), "按下进度条进入拖动状态");
                check(!scrub.isPlaying(), "拖动中暂停（时钟与声音都停）");
                check(abs64(scrub.scrubTargetMs() - half) <= frameMs, "把手停在按下位置");

                // 连拖几段：时钟要跟手停在把手位置，且**每一下只交一帧预览**——
                // 少了"只交一帧"，解码线程会把关键帧之后、还没到目标的帧一帧帧送出来
                // （它们的 PTS 都早于已重设到目标的时钟，全都算到点），画面看起来像在追赶
                int64_t worstPts = -1;
                int64_t moveTarget = half;
                for (int step = 1; step <= 4; ++step) {
                    moveTarget = half + span * step / 20;
                    const int deliveriesBefore = deliveries;
                    scrub.updateScrub(moveTarget);
                    pumpScrub(250);
                    const int delivered = deliveries - deliveriesBefore;

                    const auto settleBegin = std::chrono::steady_clock::now();
                    while (abs64(scrub.positionMs() - moveTarget) > frameMs + 20 &&
                        elapsedMsSince(settleBegin) < 1000)
                        pumpScrub(20);

                    worstPts = (std::max)(worstPts, scrubDeliveredPts);
                    check(abs64(scrub.positionMs() - moveTarget) <= frameMs + 20,
                        std::format("拖动到 {}ms：时钟停在把手位置（{}ms）", moveTarget, scrub.positionMs()));
                    check(delivered <= 3,
                        std::format("拖动到 {}ms：一下只交 {} 帧预览（应 ≤ 3）", moveTarget, delivered));
                }
                check(worstPts >= 0 && worstPts <= scrub.scrubTargetMs() + frameMs,
                    std::format("拖动预览只出把手之前的关键帧（最大 {}ms ≤ {}ms）",
                        worstPts, scrub.scrubTargetMs() + frameMs));

                scrub.endScrub(moveTarget);
                check(!scrub.isScrubbing(), "松手后退出拖动状态");

                const auto landBegin = std::chrono::steady_clock::now();
                while ((scrubDeliveredPts < moveTarget - 2 * frameMs) && elapsedMsSince(landBegin) < 5000)
                    pumpScrub(20);
                check(scrubDeliveredPts >= moveTarget - 2 * frameMs,
                    std::format("松手后精确落位到把手位置（帧 {}ms / 目标 {}ms）", scrubDeliveredPts, moveTarget));

                const int64_t landedPos = scrub.positionMs();
                pumpScrub(500);
                check(scrub.isPlaying() || (scrub.atEnd() && scrub.positionMs() >= duration - 2 * frameMs),
                    "落位后恢复播放，短片播完则停在末尾（拖动前是在播的）");
                check(scrub.positionMs() > landedPos,
                    std::format("落位后时钟继续前进（{}ms → {}ms）", landedPos, scrub.positionMs()));
                scrub.close();
            }

            // 10) seek 之后音频必须从**目标附近**开始出声，不能把目标之前的音频也放出来。
            //     这条坏在"落点"上：av_seek_frame 用默认流（视频+音频的 MP4 就是视频流）时，
            //     音频实例跟着跳到**视频关键帧**上，于是 seek 之后先送出最多一个 GOP 的旧音频
            //     （听感：半秒到几秒的杂音 / 像在快放），之后才接上正确位置。音频流每个包都是
            //     关键帧，按自己的流 seek 就只差一帧。
            if (player->hasAudio()) {
                const int64_t audioTarget = start + span * 3 / 5;
                if (auto audioOnly = MediaDecoder::open(mediaBytes, MediaDecoder::StreamFilter::AudioOnly)) {
                    MediaDecoder::Chunk chunk;
                    const bool seeked = audioOnly->seek(audioTarget);
                    int64_t firstAudioPts = -1;
                    for (int i = 0; i < 4000 && firstAudioPts < 0; ++i) {
                        if (!audioOnly->readNext(chunk))
                            break;
                        if (chunk.type == MediaDecoder::Chunk::Type::Audio && !chunk.audio.empty())
                            firstAudioPts = chunk.ptsMs;
                    }
                    check(seeked, "音频实例 seek 成功");
                    check(firstAudioPts >= 0 && firstAudioPts <= audioTarget + 50,
                        std::format("音频 seek 落点 {}ms 不晚于目标 {}ms（向后取关键帧）",
                            firstAudioPts, audioTarget));
                    check(firstAudioPts >= audioTarget - 100,
                        std::format("音频 seek 落点 {}ms 离目标 {}ms 在 100ms 内（不能落到视频关键帧上）",
                            firstAudioPts, audioTarget));
                }
                else {
                    check(false, "音频实例打不开（无法验证 seek 落点）");
                }

                // 落点还可能因为别的原因被拽到目标之前（容器索引粒度、同时解两路流的实例……），
                // 所以"早于目标的样本一律不出声"这条得独立于落点成立：拿一个**同时解音视频**的
                // 实例（seek 按视频流落到关键帧上，实测早 1.4s）来验——它交出的第一批音频
                // 也必须落在目标附近（靠 MediaDecoder::setSkipBeforeMs，与视频丢帧同一机制）
                if (auto both = MediaDecoder::open(mediaBytes)) {
                    both->setSkipBeforeMs(audioTarget);
                    MediaDecoder::Chunk mixed;
                    const bool seeked = both->seek(audioTarget);
                    int64_t firstPts = -1;
                    for (int i = 0; i < 8000 && firstPts < 0; ++i) {
                        if (!both->readNext(mixed))
                            break;
                        if (mixed.type == MediaDecoder::Chunk::Type::Audio && !mixed.audio.empty())
                            firstPts = mixed.ptsMs;
                    }
                    check(seeked && firstPts >= audioTarget - 100 && firstPts <= audioTarget + 50,
                        std::format("落点在目标之前时，交出音频的起点 {}ms 也被拉回目标 {}ms 附近",
                            firstPts, audioTarget));
                }
            }
        }

        report += std::format("---- video: {} ok, {} failed, {} skipped ----\n", passed, failed, skipped);
        return report;
    }

    // 缩放平滑插值自检（ImageResampler + CanvasRenderer 的配合）：
    // 重采样块是"已按 rotation 预旋转的名义空间位图 + 一块归一化区域"，采样端按块尺寸算采样密度。
    // 旋转方向、区域原点取整、源/位图尺寸换算这几处错了都不会崩，只是画面整体镜像/偏移，
    // 必须拿合成图跟"逐帧路径"逐像素对拍。
    std::string runResampleTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        // 对照整块浮点预乘的独立参考，覆盖奇数尺寸、非连续 ROI、低 alpha 和隐藏 RGB。
        {
            cv::Mat parent(19, 23, CV_8UC4);
            cv::RNG random(711);
            random.fill(parent, cv::RNG::UNIFORM, 0, 256);
            cv::Mat source = parent(cv::Rect(2, 3, 17, 13));
            for (int y = 0; y < source.rows; ++y)
                for (int x = 0; x < source.cols; ++x)
                    source.at<cv::Vec4b>(y, x)[3] = ((x + y) % 4 == 0) ? 0 : ((x + y) % 4 == 1 ? 1 : 255);
            for (const cv::Size size : { cv::Size(7, 5), cv::Size(1, 1), cv::Size(17, 2) }) {
                cv::Mat premultiplied;
                source.convertTo(premultiplied, CV_32FC4);
                for (int y = 0; y < source.rows; ++y)
                    for (int x = 0; x < source.cols; ++x) {
                        auto& pixel = premultiplied.at<cv::Vec4f>(y, x);
                        for (int channel = 0; channel < 3; ++channel)
                            pixel[channel] *= pixel[3] / 255.0f;
                    }
                cv::Mat expected;
                cv::resize(premultiplied, expected, size, 0, 0, cv::INTER_AREA);
                for (int y = 0; y < expected.rows; ++y)
                    for (int x = 0; x < expected.cols; ++x) {
                        auto& pixel = expected.at<cv::Vec4f>(y, x);
                        for (int channel = 0; channel < 3; ++channel)
                            pixel[channel] = pixel[3] > 0 ? pixel[channel] * 255.0f / pixel[3] : 0;
                    }
                expected.convertTo(expected, CV_8UC4);
                const auto actual = jark::resizeStraightAlphaArea(source, size);
                check(!actual.empty() && cv::norm(actual, expected, cv::NORM_INF) <= 1,
                    std::format("透明 AREA 奇数/ROI {}x{} 与浮点参考一致", size.width, size.height));
            }
            cv::Mat edge(1, 2, CV_8UC4);
            edge.at<cv::Vec4b>(0, 0) = { 255, 0, 0, 0 };
            edge.at<cv::Vec4b>(0, 1) = { 0, 0, 255, 255 };
            const auto blended = jark::resizeStraightAlphaArea(edge, { 1, 1 });
            check(blended.at<cv::Vec4b>(0, 0) == cv::Vec4b(0, 0, 255, 128), "透明 AREA 不混入隐藏 RGB");
            cv::Mat wide(5, 33001, CV_8UC4, cv::Scalar(11, 22, 33, 1));
            const auto levels = jark::buildDisplayPyramid(wide);
            bool stable = !levels.empty();
            for (const auto& level : levels)
                stable = stable && level.type() == CV_8UC4 &&
                    cv::norm(level, cv::Mat(level.size(), CV_8UC4, cv::Scalar(11, 22, 33, 1)), cv::NORM_INF) == 0;
            check(stable, "超宽透明图显示层级保留低 alpha 颜色");
        }

        // 小预算测试真实解码入口；越界必须在输出分配前失败，不生成巨幅像素。
        {
            cv::Mat image(4, 4, CV_8UC4, cv::Scalar(11, 22, 33, 255));
            std::vector<uint8_t> png;
            cv::imencode(".png", image, png);
            const auto decodeWithLimit = [&](uint64_t bytes) {
                cv::JarkDecodeLimits limits;
                limits.maxBytes = bytes;
                struct RestoreLimits {
                    cv::JarkDecodeLimits previous;
                    ~RestoreLimits() { cv::setJarkDecodeLimits(previous); }
                } restore{ cv::setJarkDecodeLimits(limits) };
                try {
                    return !cv::imdecode(png, cv::IMREAD_UNCHANGED).empty();
                }
                catch (const cv::Exception&) { return false; }
            };
            check(decodeWithLimit(64), "OpenCV 输出字节预算恰好等于边界时允许解码");
            check(!decodeWithLimit(63), "OpenCV 输出超过字节预算时提前拒绝");
            auto strict = std::async(std::launch::async, [&] { return decodeWithLimit(63); });
            auto roomy = std::async(std::launch::async, [&] { return decodeWithLimit(64); });
            check(!strict.get() && roomy.get(), "并行解码的 OpenCV 预算彼此独立");
            check(!jark::ImageDecodeScope::check(UINT64_MAX, 2, 4), "解码尺寸乘法溢出被拒绝");
            std::vector<uint8_t> tiff;
            cv::imencodemulti(".tiff", std::vector<cv::Mat>{ image, image }, tiff);
            cv::JarkDecodeLimits limits;
            limits.maxBytes = 64;
            limits.reserve = [](void*, uint64_t) { return true; };
            const auto previous = cv::setJarkDecodeLimits(limits);
            bool rejected = false;
            try {
                std::vector<cv::Mat> pages;
                rejected = !cv::imdecodemulti(tiff, cv::IMREAD_UNCHANGED, pages);
            }
            catch (const cv::Exception&) { rejected = true; }
            cv::setJarkDecodeLimits(previous);
            check(rejected, "OpenCV 多页 TIFF 按累计输出字节拒绝第二页");
            std::atomic<int> active{ 0 }, maximum{ 0 };
            const auto heavyDecode = [&] {
                jark::ImageDecodeScope scope;
                jark::ImageDecodeScope nested;
                if (!jark::ImageDecodeScope::reserve(uint64_t(128) << 20))
                    return false;
                const int count = active.fetch_add(1) + 1;
                int seen = maximum.load();
                while (seen < count && !maximum.compare_exchange_weak(seen, count)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                active.fetch_sub(1);
                return true;
            };
            auto first = std::async(std::launch::async, heavyDecode);
            auto second = std::async(std::launch::async, heavyDecode);
            check(first.get() && second.get() && maximum == 1, "嵌套解码预算回收且重任务串行进入");
        }

        // 有方向性的合成底图：R 随 x、G 随 y（镜像/转错方向立刻对不上），
        // B 铺 16 像素棋盘（错位超过半格也会对不上）
        const auto makeSource = [](int channels) {
            cv::Mat image(200, 320, CV_MAKETYPE(CV_8U, channels));
            for (int y = 0; y < image.rows; ++y) {
                for (int x = 0; x < image.cols; ++x) {
                    const uint8_t r = static_cast<uint8_t>(x * 255 / (image.cols - 1));
                    const uint8_t g = static_cast<uint8_t>(y * 255 / (image.rows - 1));
                    const uint8_t b = ((x / 16 + y / 16) & 1) ? 230 : 40;
                    if (channels == 1)
                        image.at<uint8_t>(y, x) = r;
                    else if (channels == 3)
                        image.at<cv::Vec3b>(y, x) = cv::Vec3b(b, g, r);
                    else
                        image.at<cv::Vec4b>(y, x) = cv::Vec4b(b, g, r, 255);
                }
            }
            return image;
        };

        const cv::Size canvasSize(420, 320);

        // 图像区域（非背景）的包围盒：两者一致才说明几何/朝向对上了。
        // 背景是打包的主题色（BWRA 一个 uint32），要按整像素比较——拿单通道去比打包值
        // 会永远不相等，包围盒会退化成整块画布，检查就成了摆设。
        const auto imageBounds = [&](const cv::Mat& canvas) {
            const uint32_t background = GlobalVar::currentTheme.BG;
            cv::Rect bounds{};
            for (int y = 0; y < canvas.rows; ++y) {
                const uint32_t* row = reinterpret_cast<const uint32_t*>(canvas.ptr(y));
                for (int x = 0; x < canvas.cols; ++x) {
                    if (row[x] != background) {
                        bounds = bounds.area() == 0 ? cv::Rect(x, y, 1, 1)
                            : bounds | cv::Rect(x, y, 1, 1);
                    }
                }
            }
            return bounds;
        };

        const auto meanDiff = [&](const cv::Mat& a, const cv::Mat& b, cv::Rect area) {
            double sum = 0.0;
            int64_t count = 0;
            for (int y = area.y; y < area.y + area.height; ++y) {
                for (int x = area.x; x < area.x + area.width; ++x) {
                    const cv::Vec4b& pa = a.at<cv::Vec4b>(y, x);
                    const cv::Vec4b& pb = b.at<cv::Vec4b>(y, x);
                    sum += std::abs(pa[0] - pb[0]) + std::abs(pa[1] - pb[1]) + std::abs(pa[2] - pb[2]);
                    count += 3;
                }
            }
            return count == 0 ? 1e9 : sum / static_cast<double>(count);
        };

        struct Case { int rotation; double scale; };
        for (const int channels : { 3, 4 }) {
            const cv::Mat source = makeSource(channels);
            for (const Case testCase : { Case{0, 2.0}, Case{0, 3.5}, Case{0, 0.5}, Case{1, 2.0},
                                          Case{2, 2.0}, Case{3, 2.0}, Case{1, 0.5} }) {
                jark::ViewState view;
                view.imageWidth = source.cols;
                view.imageHeight = source.rows;
                view.zoomBase = 1 << 16;
                view.zoom = static_cast<int64_t>(std::llround(view.zoomBase * testCase.scale));
                view.rotation = testCase.rotation;

                const std::string tag = std::format("{}ch rot={} {:.2f}x", channels, testCase.rotation,
                    testCase.scale);

                cv::Mat reference(canvasSize, CV_8UC4);
                jark::drawImageToCanvas(source, reference, view);

                const auto block = jark::resampleVisibleRegion(source, view, canvasSize);
                if (!block.valid) {
                    check(false, std::format("{}：重采样块生成", tag));
                    continue;
                }

                jark::ViewState blockView = view;
                blockView.sourcePreRotated = true;
                blockView.sourceLeft = block.left;
                blockView.sourceTop = block.top;
                blockView.sourceWidth = block.width;
                blockView.sourceHeight = block.height;

                cv::Mat rendered(canvasSize, CV_8UC4);
                jark::drawImageToCanvas(block.image, rendered, blockView);

                const cv::Rect referenceBounds = imageBounds(reference);
                const cv::Rect renderedBounds = imageBounds(rendered);
                const bool geometryOk = std::abs(referenceBounds.x - renderedBounds.x) <= 1 &&
                    std::abs(referenceBounds.y - renderedBounds.y) <= 1 &&
                    std::abs(referenceBounds.width - renderedBounds.width) <= 2 &&
                    std::abs(referenceBounds.height - renderedBounds.height) <= 2;
                check(geometryOk, std::format("{}：图像矩形一致（{} vs {}）", tag,
                    referenceBounds.width, renderedBounds.width));

                const cv::Rect overlap = referenceBounds & renderedBounds;
                const double diff = meanDiff(reference, rendered, overlap);
                // 普通 CPU 绘制与块绘制采用同一缩小质量策略；同一朝向/位置必须一致，
                // 镜像或转错方向会差到几十。
                check(diff < 12.0, std::format("{}：与逐帧路径逐像素接近（平均差 {:.2f}）", tag, diff));
            }
        }

        // 两条缩小路径都必须滤除细密棋盘，不再把旧逐帧路径的混叠当作比较基准。
        {
            cv::Mat checker(200, 320, CV_8UC3);
            for (int y = 0; y < checker.rows; ++y)
                for (int x = 0; x < checker.cols; ++x)
                    checker.at<cv::Vec3b>(y, x) = cv::Vec3b(((x + y) & 1) ? 235 : 20,
                        ((x + y) & 1) ? 235 : 20, ((x + y) & 1) ? 235 : 20);

            ScopedValue smoothingGuard(GlobalVar::settingParameter.enableZoomSmoothing);
            for (const double scale : { 0.5, 0.137 }) {
                for (const bool smoothingEnabled : { false, true }) {
                    GlobalVar::settingParameter.enableZoomSmoothing = smoothingEnabled;
                    jark::ViewState view;
                    view.imageWidth = checker.cols;
                    view.imageHeight = checker.rows;
                    view.zoomBase = 1 << 16;
                    view.zoom = static_cast<int64_t>(std::llround(view.zoomBase * scale));
                    view.border = false;
                    const std::string tag = std::format("1×1 棋盘 {:.3f}x 平滑={}：", scale, smoothingEnabled);

                    cv::Mat reference(canvasSize, CV_8UC4);
                    jark::drawImageToCanvas(checker, reference, view);
                    const auto block = jark::resampleVisibleRegion(checker, view, canvasSize);
                    check(block.valid, tag + "重采样块生成");
                    if (!block.valid)
                        continue;

                    jark::ViewState blockView = view;
                    blockView.sourcePreRotated = true;
                    blockView.sourceLeft = block.left;
                    blockView.sourceTop = block.top;
                    blockView.sourceWidth = block.width;
                    blockView.sourceHeight = block.height;
                    cv::Mat rendered(canvasSize, CV_8UC4);
                    jark::drawImageToCanvas(block.image, rendered, blockView);

                    const cv::Rect area = imageBounds(reference) & imageBounds(rendered);
                    check(area.area() > 0, tag + "图像区域非空");
                    if (area.empty())
                        continue;
                    cv::Scalar mean, stddev, renderedMean, renderedStddev;
                    cv::meanStdDev(cv::Mat(reference, area), mean, stddev);
                    cv::meanStdDev(cv::Mat(rendered, area), renderedMean, renderedStddev);
                    check(stddev[0] < 3.0 && renderedStddev[0] < 3.0,
                        std::format("{}两条路径均抑制混叠（标准差 {:.2f} / {:.2f}）", tag, stddev[0], renderedStddev[0]));
                    check(std::abs(mean[0] - 128.0) <= 1.0 && std::abs(renderedMean[0] - 128.0) <= 1.0,
                        std::format("{}平均亮度接近128（{:.2f} / {:.2f}）", tag, mean[0], renderedMean[0]));
                }
            }
        }

        // 透明像素的隐藏绿色不得参与颜色平均：红/透明相间缩半后应为半透明纯红。
        {
            cv::Mat source(16, 16, CV_8UC4);
            for (int y = 0; y < source.rows; ++y)
                for (int x = 0; x < source.cols; ++x)
                    source.at<cv::Vec4b>(y, x) = x & 1 ? cv::Vec4b(0, 255, 0, 0) : cv::Vec4b(0, 0, 255, 255);
            jark::ViewState view;
            view.imageWidth = source.cols;
            view.imageHeight = source.rows;
            view.zoomBase = 1 << 16;
            view.zoom = view.zoomBase / 2;
            const auto block = jark::resampleVisibleRegion(source, view, canvasSize);
            check(block.valid, "透明边缘：缩小重采样块生成");
            if (block.valid) {
                const cv::Mat expected(block.image.size(), CV_8UC4, cv::Scalar(0, 0, 255, 128));
                check(cv::norm(block.image, expected, cv::NORM_INF) <= 1.0,
                    "透明边缘：隐藏绿色不污染半透明纯红");
            }
            check(source.at<cv::Vec4b>(0, 1) == cv::Vec4b(0, 255, 0, 0), "透明边缘：过滤不修改源图");
        }

        // 巨幅显示层级：奇数边界、面积滤波、100% 原像素和缓存预算都必须保持正确。
        {
            cv::Mat source(17, 16385, CV_8UC3);
            for (int y = 0; y < source.rows; ++y)
                for (int x = 0; x < source.cols; ++x)
                    source.at<cv::Vec3b>(y, x) = cv::Vec3b(x & 1 ? 255 : 0, y * 15, x % 251);
            const auto pyramid = jark::buildDisplayPyramid(source);
            check(!pyramid.empty(), "巨幅位图：后台生成显示层级");
            if (!pyramid.empty()) {
                cv::Mat reference;
                cv::resize(source, reference, { 4097, 5 }, 0, 0, cv::INTER_AREA);
                check(pyramid.front().size() == reference.size() &&
                    cv::norm(pyramid.front(), reference, cv::NORM_INF) == 0,
                    "巨幅位图：奇数尺寸的面积平均保留末行末列");
                check(jark::selectDisplaySource(source, pyramid, 0.1).data == pyramid.front().data,
                    "巨幅位图：缩小时选择足够清晰的层级");
                check(jark::selectDisplaySource(source, pyramid, 1.0).data == source.data &&
                    jark::selectDisplaySource(source, pyramid, 2.0).data == source.data,
                    "巨幅位图：100% 及放大始终保留原像素");
                ImageAsset asset{ ImageFormat::Still, source };
                const auto before = asset.memoryBytes();
                asset.displayPyramid = pyramid;
                size_t pixels = 0;
                for (const auto& level : pyramid)
                    pixels += level.total() * level.elemSize();
                check(asset.memoryBytes() >= before + pixels, "巨幅位图：显示层级计入缓存字节预算");
            }
            check(source.at<cv::Vec3b>(16, 16384) == cv::Vec3b(0, 240, 16384 % 251),
                "巨幅位图：准备层级不修改原图像素");
        }

        // 软件画布的显示层级必须保留原图名义尺寸和四种朝向，不能按层级尺寸缩小几何。
        {
            cv::Mat source(129, 16385, CV_8UC3, cv::Scalar(17, 83, 209));
            const auto pyramid = jark::buildDisplayPyramid(source);
            for (int rotation = 0; rotation < 4; ++rotation) {
                jark::ViewState view;
                view.imageWidth = source.cols;
                view.imageHeight = source.rows;
                view.zoomBase = 1 << 16;
                view.zoom = view.zoomBase / 8;
                view.rotation = rotation;
                cv::Mat reference(96, 128, CV_8UC4), rendered(96, 128, CV_8UC4);
                jark::drawImageToCanvas(source, reference, view);
                const auto& level = jark::selectDisplaySource(source, pyramid, 0.125);
                jark::drawImageToCanvas(level, rendered, view);
                check(level.data != source.data && cv::norm(reference, rendered, cv::NORM_INF) == 0,
                    std::format("CPU 显示层级：旋转 {} 的原图几何和实色像素一致", rotation));
            }
        }

        // 用实际画布像素验证阈值，覆盖 100% 点对点及紧邻 200% 的两侧。
        {
            cv::Mat checker(96, 128, CV_8UC3);
            for (int y = 0; y < checker.rows; ++y)
                for (int x = 0; x < checker.cols; ++x) {
                    const uint8_t value = ((x / 8 + y / 8) & 1) ? 255 : 0;
                    checker.at<cv::Vec3b>(y, x) = cv::Vec3b(value, value, value);
                }
            ScopedValue smoothingGuard(GlobalVar::settingParameter.enableZoomSmoothing);
            jark::ViewState view;
            view.imageWidth = checker.cols;
            view.imageHeight = checker.rows;
            view.zoomBase = 1 << 16;
            view.border = false;
            for (const int64_t zoom : { view.zoomBase / 2, view.zoomBase, view.zoomBase * 3 / 2,
                    view.zoomBase * 2 - 1, view.zoomBase * 2, view.zoomBase * 2 + 1,
                    view.zoomBase * 5 / 2 }) {
                view.zoom = zoom;
                for (const bool smoothingEnabled : { false, true }) {
                    GlobalVar::settingParameter.enableZoomSmoothing = smoothingEnabled;
                    cv::Mat rendered(canvasSize, CV_8UC4);
                    jark::drawImageToCanvas(checker, rendered, view);
                    const auto geometry = jark::imageGeometry(view, canvasSize);
                    const cv::Rect area(geometry.origin.x + 8, geometry.origin.y + 8,
                        static_cast<int>(geometry.renderedSize.width) - 16,
                        static_cast<int>(geometry.renderedSize.height) - 16);
                    int intermediate = 0;
                    for (int y = area.y; y < area.y + area.height; ++y)
                        for (int x = area.x; x < area.x + area.width; ++x) {
                            const auto value = rendered.at<cv::Vec4b>(y, x)[0];
                            intermediate += value > 16 && value < 239;
                        }
                    const double fraction = static_cast<double>(intermediate) / area.area();
                    const bool expectedSmooth = zoom != view.zoomBase &&
                        (zoom < view.zoomBase * 2 || smoothingEnabled);
                    // 50% 是整数面积平均，棋盘边缘仍能精确对齐；由前面的细棋盘用例验证低通。
                    if (zoom >= view.zoomBase)
                        check(expectedSmooth ? fraction > 0.025 : fraction == 0.0,
                            std::format("平滑阈值：倍率 {}/{}，设置={}，中间色比例 {:.3f}",
                                zoom, view.zoomBase, smoothingEnabled, fraction));
                    if (zoom == view.zoomBase) {
                        cv::Mat expected;
                        cv::cvtColor(checker, expected, cv::COLOR_BGR2BGRA);
                        const cv::Rect imageArea(geometry.origin, checker.size());
                        check(cv::norm(expected, rendered(imageArea), cv::NORM_INF) == 0,
                            std::format("100% 平滑设置={}：逐像素等于原图", smoothingEnabled));
                    }
                }
            }
        }

        // 1:1 时不做重采样（最近邻就是精确值）
        {
            jark::ViewState view;
            view.imageWidth = 320;
            view.imageHeight = 200;
            view.zoomBase = 1 << 16;
            view.zoom = view.zoomBase;
            check(!jark::shouldResample(view), "1:1 缩放不做重采样");
            view.zoom = view.zoomBase + 1;
            check(jark::shouldResample(view), "非 1:1 缩放做重采样");
        }

        // 余量：可视区域挪一点还能复用同一块，挪出去就得重算
        {
            jark::ViewState view;
            view.imageWidth = 320;
            view.imageHeight = 200;
            view.zoomBase = 1 << 16;
            view.zoom = view.zoomBase * 2;
            const cv::Mat source = makeSource(3);
            const auto block = jark::resampleVisibleRegion(source, view, canvasSize);
            check(block.valid, "余量用例：重采样块生成");

            if (block.valid) {
                const auto geometry = jark::imageGeometry(view, canvasSize, source.size());
                check(block.covers(geometry), "原视图落在块内");

                jark::ViewState moved = view;
                moved.slideX += static_cast<int>(geometry.visible.width * geometry.renderedSize.width * 0.1);
                check(block.covers(jark::imageGeometry(moved, canvasSize, source.size())),
                    "视图挪一小段仍在块内（余量生效）");

                jark::ViewState far_ = view;
                far_.slideX += static_cast<int>(geometry.renderedSize.width);
                check(!block.covers(jark::imageGeometry(far_, canvasSize, source.size())),
                    "视图挪出块外不复用");
            }
        }

        // 超宽位图（宽 > SHRT_MAX）：warpAffine 的非最近邻插值内部走 cv::remap，而 remap 断言
        // src/dst 两个方向都 < SHRT_MAX(32767)——把**整幅**位图喂进去，宽或高超过 32767 的图
        // （长卷轴、大扫描件）在放大到 100% 以上时就会抛 cv::Exception：界面线程没人接，
        // 进程直接退出（用户的报告就是"打开没问题、放大到一百多个百分点时闪退"）。
        // 这条用例钉住"先裁出用得到的源区再仿射"这个修法：把裁剪去掉，这里会 FAIL
        // （OpenCV 抛的异常被 resampleVisibleRegion 的兜底接住，退化成 valid=false）。
        {
            constexpr int WIDE_W = 33000, WIDE_H = 40; // 宽超过 SHRT_MAX(32767)
            cv::Mat wide(WIDE_H, WIDE_W, CV_8UC4);
            for (int y = 0; y < wide.rows; ++y) {
                for (int x = 0; x < wide.cols; ++x) {
                    // 4 像素竖条 + 横条：裁剪原点算错一个像素，相位立刻对不上
                    wide.at<cv::Vec4b>(y, x) = cv::Vec4b(((x / 4) & 1) ? 235 : 20,
                        ((y / 4) & 1) ? 235 : 20,
                        static_cast<uint8_t>(x * 255 / (wide.cols - 1)), 255);
                }
            }

            jark::ViewState view;
            view.imageWidth = wide.cols;
            view.imageHeight = wide.rows;
            view.zoomBase = 1 << 16;
            view.zoom = view.zoomBase * 2; // 放大分支（缩小走 resize，不受这条断言约束）
            view.rotation = 0;
            view.border = false; // 逐字节比像素，别把图像边框算进去

            cv::Mat reference(canvasSize, CV_8UC4);
            jark::drawImageToCanvas(wide, reference, view);

            const auto block = jark::resampleVisibleRegion(wide, view, canvasSize);
            check(block.valid, std::format("超宽位图 {}x{} 2.0x：放大分支照常出块", WIDE_W, WIDE_H));

            if (block.valid) {
                jark::ViewState blockView = view;
                blockView.border = false;
                blockView.sourcePreRotated = true;
                blockView.sourceLeft = block.left;
                blockView.sourceTop = block.top;
                blockView.sourceWidth = block.width;
                blockView.sourceHeight = block.height;
                cv::Mat rendered(canvasSize, CV_8UC4);
                jark::drawImageToCanvas(block.image, rendered, blockView);

                const cv::Rect referenceBounds = imageBounds(reference);
                const cv::Rect renderedBounds = imageBounds(rendered);
                const bool geometryOk = std::abs(referenceBounds.x - renderedBounds.x) <= 1 &&
                    std::abs(referenceBounds.y - renderedBounds.y) <= 1 &&
                    std::abs(referenceBounds.width - renderedBounds.width) <= 2 &&
                    std::abs(referenceBounds.height - renderedBounds.height) <= 2;
                check(geometryOk, std::format("超宽位图：图像矩形一致（{}x{} vs {}x{}）",
                    referenceBounds.width, referenceBounds.height,
                    renderedBounds.width, renderedBounds.height));

                // 内容没挪动：2.00x 时"离图像原点偶数个画布像素"的位置正好落在源像素中心
                // （Lanczos 核在整数处取 1、别处取 0），块与逐帧路径在这些位置都等于同一个源像素；
                // 只有两点都不在整像素上的位置才允许被插值糊开。裁剪原点错 1 个源像素，这些位置
                // 就落到半像素上，差值立刻变成一整条条纹的反差（215）。
                const auto geometry = jark::imageGeometry(view, canvasSize, wide.size());
                int phaseCount = 0;
                int phaseMaxDiff = 0;
                for (int y = 0; y < canvasSize.height; ++y) {
                    const int srcY = (y - geometry.origin.y) / 2;
                    if ((y - geometry.origin.y) % 2 != 0 || srcY < 0 || srcY >= wide.rows)
                        continue;
                    for (int x = 0; x < canvasSize.width; ++x) {
                        const int srcX = (x - geometry.origin.x) / 2;
                        if ((x - geometry.origin.x) % 2 != 0 || srcX < 0 || srcX >= wide.cols)
                            continue;
                        const cv::Vec4b& a = rendered.at<cv::Vec4b>(y, x);
                        const cv::Vec4b& b = reference.at<cv::Vec4b>(y, x);
                        for (int c = 0; c < 3; ++c)
                            phaseMaxDiff = (std::max)(phaseMaxDiff, std::abs(a[c] - b[c]));
                        ++phaseCount;
                    }
                }
                check(phaseCount > 100 && phaseMaxDiff <= 2,
                    std::format("超宽位图：裁剪没挪动内容（{} 个整像素点，最大差 {}）",
                        phaseCount, phaseMaxDiff));
            }
        }

        // H-27（前半段）/ H-28 回归：超大名义尺寸 + 高倍率（renderedSize > INT32_MAX）下 64 位坐标不溢出且 vectorTargetEdge 钳制安全。
        {
            cv::Mat tiny(16, 16, CV_8UC4, cv::Scalar(40, 120, 220, 255));
            jark::ViewState extreme;
            extreme.imageWidth = 100000000;
            extreme.imageHeight = 100000000;
            extreme.zoomBase = 1 << 16;
            extreme.zoom = extreme.zoomBase * 30; // renderedSize = 3e9 > INT32_MAX，且 visibleW = 64/30 > 1.0
            extreme.border = false;
            cv::Mat canvas(64, 64, CV_8UC4, cv::Scalar(0, 0, 0, 255));
            jark::drawImageToCanvas(tiny, canvas, extreme);
            const cv::Vec4b center = canvas.at<cv::Vec4b>(32, 32);
            check(center[0] == 40 && center[1] == 120 && center[2] == 220,
                "超大名义尺寸极高缩放：64 位画布坐标不溢出");

            const auto block = jark::resampleVisibleRegion(tiny, extreme, { 64, 64 });
            check(block.valid && !block.image.empty(),
                "超大名义尺寸极高缩放：重采样裁剪不溢出");

            ImageAsset vecAsset;
            vecAsset.vectorSource = std::make_shared<jark::VectorImage>();
            vecAsset.vectorSource->intrinsicWidth = 4096;
            vecAsset.vectorSource->intrinsicHeight = 4096;
            const int targetEdge = jark::vectorTargetEdge(vecAsset, extreme.zoomBase * 1000000LL, extreme.zoomBase);
            check(targetEdge > 0 && targetEdge <= jark::VECTOR_RASTER_MAX_EDGE,
                std::format("矢量目标边长极高缩放不溢出：{}", targetEdge));
        }

        report = std::format("---- 缩放平滑插值自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    std::string runPackedImageTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        cv::Mat source(517, 529, CV_8UC3);
        for (int y = 0; y < source.rows; ++y) {
            auto* row = source.ptr<cv::Vec3b>(y);
            for (int x = 0; x < source.cols; ++x) {
                row[x] = cv::Vec3b(static_cast<uint8_t>((x / 11 + y / 7) & 0xFF),
                    static_cast<uint8_t>((x / 5 + y / 19) & 0xFF),
                    static_cast<uint8_t>((x / 23 + y / 3) & 0xFF));
            }
        }

        const cv::Mat original = source.clone();
        const auto packed = jark::PackedImage::compress(source);
        check(packed && packed->size() == source.size(), "边缘瓦片：压缩后保留原图尺寸");
        if (packed) {
            const size_t packedBytes = packed->storageBytes();
            check(packedBytes < source.total() * source.elemSize(),
                "缓存估算：可压缩图像低于解码像素尺寸");
            const cv::Mat restored = packed->decodeAll();
            check(!restored.empty() && restored.type() == CV_8UC3 &&
                cv::norm(original, restored, cv::NORM_INF) == 0,
                "全图：压缩与还原逐像素无损");

            const cv::Rect area(199, 173, 319, 331);
            const cv::Mat region = packed->decodeRegion(area);
            check(!region.empty() && cv::norm(original(area), region, cv::NORM_INF) == 0,
                "跨瓦片区域：裁剪坐标和边缘像素逐字节一致");
            ImageAsset asset{ ImageFormat::Still };
            asset.packedImage = packed;
            check(asset.memoryBytes() == sizeof(ImageAsset) + asset.iccProfile.capacity() +
                asset.exifInfo.capacity() + asset.placeholderDetail.capacity() * sizeof(wchar_t) +
                packedBytes + jark::PackedImage::maxDecodedTileCacheBytes(),
                "整图缓存预算包含热点瓦片上限");
            for (int rotation = 0; rotation < 4; ++rotation) {
                for (const int64_t zoom : { ZOOM_BASE / 2, ZOOM_BASE * 3 / 2, ZOOM_BASE * 4 }) {
                    jark::ViewState view;
                    view.imageWidth = source.cols;
                    view.imageHeight = source.rows;
                    view.zoom = zoom;
                    view.rotation = rotation;
                    view.slideX = 27;
                    view.slideY = -19;
                    const cv::Size canvas(259, 193);
                    const auto raw = jark::resampleVisibleRegion(original, view, canvas);
                    const auto restoredView = jark::resampleVisibleRegion(*packed, view, canvas);
                    check(raw.valid && restoredView.valid && raw.left == restoredView.left &&
                        raw.top == restoredView.top && raw.width == restoredView.width &&
                        raw.height == restoredView.height && raw.image.size() == restoredView.image.size() &&
                        cv::norm(raw.image, restoredView.image, cv::NORM_INF) == 0,
                        std::format("软件重采样：旋转 {}，缩放 {}% 逐像素相同",
                            rotation * 90, 100 * zoom / ZOOM_BASE));
                }
            }
        }

        cv::Mat noise(256, 256, CV_8UC3);
        cv::RNG random(0x4A41524B);
        random.fill(noise, cv::RNG::UNIFORM, 0, 256);
        check(!jark::PackedImage::compress(noise), "高熵图像：收益不足时保留原解码缓存");
        check(cv::norm(source, original, cv::NORM_INF) == 0, "压缩过程不修改输入像素");

        return std::format("---- 巨幅位图内存压缩自检：{} 通过, {} 失败 ----\n{}",
            passed, failed, report);
    }

    // 图像缓存自检：容量是"条数 + 总字节"双重约束，字节那条是给大图兜底的——一张
    // 43890x38875 的扫描件解码后 6.36GB，按条数留 4 张就是 25GB（32GB 机器直接爆）。
    // 这里直接继承生产用的 ImageAssetCache，loader 造 1KB 的小真图（量的是同一套
    // ImageAsset::memoryBytes()），把预算淘汰、LRU 顺序、"外部持有的条目踢了也不省内存"、
    // 单条超预算、最少留 2 张这几种情况全钉住。用例里每条一样大，所以 unit 的整数倍
    // 就是预算，"能装几条"一眼能对上。
    std::string runCacheTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        const auto makeAsset = [] {
            ImageAsset asset;
            asset.primaryFrame = cv::Mat(1, 1024, CV_8UC1); // 1KB
            return asset;
        };
        const size_t unit = makeAsset().memoryBytes(); // 一条（含 sizeof 等固定开销）的字节数

        // 局部的测试缓存：loader 造 1KB 的小真图（局部类抓不到外面的 lambda，自己造一遍）
        class TestCache : public ImageAssetCache {
        public:
            static ImageAsset smallAsset() {
                ImageAsset asset;
                asset.primaryFrame = cv::Mat(1, 1024, CV_8UC1);
                return asset;
            }
            ImageAsset loader(const std::wstring&) override { return smallAsset(); }
        };
        const auto put = [](TestCache& cache, const wchar_t* key) {
            cache.put(key, TestCache::smallAsset());
        };

        // 1) 预算满了从最久未用的那头踢
        {
            TestCache cache;
            cache.setCapacity(64);
            cache.setMinEntries(1);
            cache.setByteBudget(3 * unit);
            put(cache, L"1");
            put(cache, L"2");
            put(cache, L"3");
            check(cache.size() == 3 && cache.bytes() == 3 * unit,
                std::format("预算内三条都在（{} 条 / {} 字节）", cache.size(), cache.bytes()));
            put(cache, L"4"); // 4*unit > 3*unit：踢最久未用的 1
            check(cache.size() == 3 && cache.bytes() == 3 * unit,
                std::format("超预算按最久未用淘汰（剩 {} 条 / {} 字节）", cache.size(), cache.bytes()));
            check(cache.tryGetPtr(L"1") == nullptr && cache.tryGetPtr(L"2") != nullptr &&
                cache.tryGetPtr(L"4") != nullptr,
                "被淘汰的取不到、留着的取得到");
        }

        // 2) 刚用过的不会被踢（LRU 顺序，不是"按插入时间"）
        {
            TestCache cache;
            cache.setCapacity(64);
            cache.setMinEntries(1);
            cache.setByteBudget(2 * unit);
            put(cache, L"1");
            put(cache, L"2");
            cache.tryGetPtr(L"1"); // 用一下 1：队列变成 [1, 2]，最久未用的成了 2
            put(cache, L"3");      // 3*unit > 2*unit：该踢的是 2，不是刚用过的 1
            check(cache.tryGetPtr(L"1") != nullptr && cache.tryGetPtr(L"3") != nullptr,
                "预算内留着的条目都在");
            check(cache.tryGetPtr(L"2") == nullptr && cache.bytes() == 2 * unit,
                std::format("踢掉的是最久未用的那条，不是刚用过的（{} 字节）", cache.bytes()));
        }

        // 3) 至少留 2 张（用户口径：最少缓存 2 张）——单张都超预算时也保住两条
        {
            TestCache cache;
            cache.setCapacity(64);
            cache.setByteBudget(unit / 2); // 比任何一条都小
            put(cache, L"1");
            put(cache, L"2");
            check(cache.size() == 2 && cache.bytes() == 2 * unit,
                std::format("预算装不下两张时仍保住 2 条（{} 条 / {} 字节）", cache.size(), cache.bytes()));
            put(cache, L"3");
            check(cache.size() == 2, std::format("第 3 条进来后仍然只有 2 条（{} 条）", cache.size()));
        }

        // 4) 外部还持有引用的条目：踢了也不释放内存（只是白丢一次命中），所以轮不到它
        {
            TestCache cache;
            cache.setCapacity(64);
            put(cache, L"1");
            auto held = cache.tryGetPtr(L"1"); // 模拟主窗口持着当前显示的那张图
            put(cache, L"2");
            cache.setByteBudget(2 * unit);
            put(cache, L"3"); // 3*unit > 2*unit：最久未用的是 1，但它被持有 → 踢 2
            check(held != nullptr && held->primaryFrame.cols == 1024,
                "被持有的条目没有被释放（use-after-free）");
            check(cache.tryGetPtr(L"1") != nullptr && cache.tryGetPtr(L"3") != nullptr,
                "被持有的条目留在缓存里（踢它不省内存）");
            check(cache.tryGetPtr(L"2") == nullptr && cache.bytes() == 2 * unit,
                std::format("踢掉的是没人持有的那条（{} 字节）", cache.bytes()));
        }

        // 5) 单条就超预算：进来先留着（没得挑），下一条进来时被踢出去，不空转
        {
            TestCache cache;
            cache.setCapacity(64);
            cache.setMinEntries(1);
            cache.setByteBudget(unit / 2);
            put(cache, L"1");
            check(cache.size() == 1 && cache.bytes() == unit, "单条超预算时不会反复空转（保留它）");
            put(cache, L"2");
            check(cache.tryGetPtr(L"1") == nullptr && cache.bytes() == unit,
                std::format("有别的可踢时立刻回收（{} 字节）", cache.bytes()));
        }

        // 6) 调小预算立刻回收
        {
            TestCache cache;
            cache.setCapacity(64);
            cache.setMinEntries(1);
            put(cache, L"1");
            put(cache, L"2");
            put(cache, L"3");
            check(cache.bytes() == 3 * unit, "不限字节时三条都留着");
            cache.setByteBudget(unit);
            check(cache.bytes() <= unit && cache.size() == 1,
                std::format("调小预算立即回收到 {} 字节", cache.bytes()));
        }

        // 7) 条数上限仍然兜底（不限字节时），clear 归零
        {
            TestCache cache;
            cache.setByteBudget(0); // 0 = 不限
            cache.setCapacity(3);
            for (const wchar_t* key : { L"1", L"2", L"3", L"4", L"5" })
                put(cache, key);
            check(cache.size() == 3 && cache.bytes() == 3 * unit,
                std::format("条数上限兜底（{} 条 / {} 字节）", cache.size(), cache.bytes()));
            check(cache.tryGetPtr(L"2") == nullptr, "尾部条目被条数上限淘汰");
            // 条数上限那条路径也要计数：不然界面上"淘汰 0"而实际每翻一张都在踢
            check(cache.stats().evictions == 2,
                std::format("条数上限淘汰计入统计（{} 条）", cache.stats().evictions));
            cache.clear();
            check(cache.size() == 0 && cache.bytes() == 0, "clear 后字节数归零");
        }

        // 用可控的最后引用析构模拟大图释放，检查清空不会占住读缓存所需的锁。
        {
            TestCache cache;
            std::promise<void> entered, release;
            auto enteredFuture = entered.get_future();
            auto releaseFuture = release.get_future().share();
            auto asset = std::shared_ptr<ImageAsset>(new ImageAsset, [&](ImageAsset* value) {
                entered.set_value();
                releaseFuture.wait();
                delete value;
            });
            const bool inserted = cache.renameKey(L"missing", L"retired", asset);
            if (inserted) {
                asset.reset();
                auto clearing = std::async(std::launch::async, [&] { cache.clear(); });
                const bool began = enteredFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
                auto reading = std::async(std::launch::async, [&] { return cache.size(); });
                const bool unlocked = reading.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready;
                release.set_value();
                clearing.get(); reading.get();
                check(began && unlocked, "大图最后引用在解锁后析构，缓存查询不被释放过程阻塞");
            }
            else {
                release.set_value();
                check(false, "prepare cache retirement fixture");
            }
        }

        // 8) 运行计数（EXIF 面板那两行与日志读的就是它）：解码次数 / 命中 / 淘汰 / 放弃回收
        {
            TestCache cache;
            cache.setCapacity(64);
            cache.setMinEntries(1);
            cache.setByteBudget(2 * unit);
            // 走 loader 的路（getSafePtr 会排队等预读线程解码）——decodes 只该由它 +1
            auto loaded = cache.getSafePtr(L"7");
            const auto afterLoad = cache.stats();
            check(loaded != nullptr && afterLoad.decodes == 1,
                std::format("解码次数按真解码计（{} 次）", afterLoad.decodes));
            check(afterLoad.hits == 1 && afterLoad.entries == 1 && afterLoad.capacity == 64 &&
                afterLoad.budget == 2 * unit,
                std::format("统计快照：命中 {} / {} 条 / 上限 {}", afterLoad.hits, afterLoad.entries, afterLoad.capacity));

            put(cache, L"1");
            put(cache, L"2"); // 3*unit > 2*unit：踢掉最久未用的
            const auto afterEvict = cache.stats();
            check(afterEvict.evictions == 1 && afterEvict.bytes <= 2 * unit,
                std::format("淘汰计数与字节数一致（淘汰 {} 条 / {} 字节）",
                    afterEvict.evictions, afterEvict.bytes));

            // 把剩下的两条都握在手里 → 回收只能放弃，要记一笔 gaveUp（而不是空转）
            auto heldA = cache.tryGetPtr(L"7"); // loaded 也还持着它
            auto heldB = cache.tryGetPtr(L"2");
            check(heldA != nullptr && heldB != nullptr, "两条都在缓存里等着被持有");
            cache.setByteBudget(unit / 2);
            const auto afterGiveUp = cache.stats();
            check(afterGiveUp.gaveUp == 1 && afterGiveUp.entries == 2 && afterGiveUp.bytes == 2 * unit,
                std::format("放弃回收计数（{} 次，仍留 {} 条 / {} 字节）",
                    afterGiveUp.gaveUp, afterGiveUp.entries, afterGiveUp.bytes));
        }

        // 9) 邻图预取的边界：两张装得下才预取（纯判定，看图窗口与自检用的是同一个函数）
        {
            const size_t budget = size_t(1) << 30; // 1GB
            check(ImageAssetCache::shouldPrefetchNeighbor(budget / 3, budget), "当前图占三分之一：预取");
            check(ImageAssetCache::shouldPrefetchNeighbor(budget / 2, budget), "正好一半：预取（两张刚好装下）");
            check(!ImageAssetCache::shouldPrefetchNeighbor(budget / 2 + 1, budget), "超过一半：跳过预取");
            check(ImageAssetCache::shouldPrefetchNeighbor(budget, 0), "不限字节：照旧预取");
            check(ImageAssetCache::shouldPrefetchNeighbor(budget, SIZE_MAX), "SIZE_MAX 视作不限：照旧预取");
        }

        // 10) 真缓存接上线：预算 = 物理内存的一半（下限 512MB）
        {
            MEMORYSTATUSEX status{};
            status.dwLength = sizeof(status);
            const bool haveMem = GlobalMemoryStatusEx(&status) != FALSE;
            const size_t budget = ImageDatabase::defaultCacheBudgetBytes();
            check(budget >= (size_t(512) << 20), std::format("预算不低于 512MB（{} MB）", budget >> 20));
            if (haveMem) {
                // 内存够大时就是内存的一半；内存特别小时落到 512MB 下限
                const size_t half = static_cast<size_t>(status.ullTotalPhys / 2);
                check(budget >= (std::min)(half, size_t(512) << 20) &&
                    budget <= (std::max)(half, size_t(512) << 20),
                    std::format("预算 = 物理内存的 50%（{} MB / {} MB）",
                        budget >> 20, status.ullTotalPhys >> 20));
            }

            ImageDatabase database;
            check(database.byteBudgetBytes() == budget && database.bytes() == 0,
                std::format("ImageDatabase 构造后预算已生效（{} MB）", database.byteBudgetBytes() >> 20));

            const auto blob = [](int cols) {
                ImageAsset asset;
                asset.primaryFrame = cv::Mat(1, cols, CV_8UC4);
                return asset;
            };
            const size_t single = blob(64).memoryBytes();
            check(single >= size_t(64) * 4 + sizeof(ImageAsset),
                std::format("ImageAsset 字节估算含像素（{} 字节）", single));
            // 共享同一份像素的多个成员只算一次（实况/动图的 primaryFrame 与 frames[0] 是浅拷贝）
            ImageAsset shared;
            shared.primaryFrame = cv::Mat(4, 64, CV_8UC4);
            shared.frames.push_back(shared.primaryFrame);
            shared.frames.push_back(shared.primaryFrame);
            check(shared.memoryBytes() < single * 3,
                std::format("共享像素只算一次（{} 字节）", shared.memoryBytes()));
        }

        // 改名迁移保持同一份像素与邻图缓存；路径变化不算一次访问，不提升 LRU。
        {
            TestCache cache;
            cache.setCapacity(3);
            put(cache, L"old");
            put(cache, L"neighbor");
            put(cache, L"recent");
            const auto before = cache.stats();
            check(cache.renameKey(L"old", L"renamed"), "改名：迁移已解码条目");
            const auto after = cache.stats();
            check(after.entries == before.entries && after.bytes == before.bytes && after.decodes == before.decodes,
                "改名：条数、字节与解码计数不变");
            check(!cache.tryGetPtr(L"old"), "改名：旧路径不再命中");
            // 先验证 LRU 再读取新键（且不持外部强引用，允许容量上限正常淘汰队尾），避免测试本身把条目刷新到队首。
            put(cache, L"newest");
            check(!cache.tryGetPtr(L"renamed") && cache.tryGetPtr(L"neighbor"),
                "改名：保留原 LRU 位置，邻图缓存不失效");
            auto original = std::make_shared<ImageAsset>(TestCache::smallAsset());
            check(cache.renameKey(L"renamed", L"restored", original) && cache.tryGetPtr(L"restored") == original,
                "改名：已淘汰时复用界面持有的同一份真图");
            check(cache.renameKey(L"restored", L"again") && cache.tryGetPtr(L"again") == original,
                "改名：连续迁移保持 shared_ptr 与像素身份");
            check(cache.renameKey(L"again", L"again") && cache.tryGetPtr(L"again") == original,
                "改名：同路径调用不丢失条目");
            put(cache, L"stale-target");
            check(cache.renameKey(L"again", L"stale-target") && cache.tryGetPtr(L"stale-target") == original,
                "改名：目标残留缓存被当前图替换");
            const auto bytes = cache.bytes();
            check(!cache.renameKey(L"missing", L"absent") && !cache.tryGetPtr(L"absent") && cache.bytes() == bytes,
                "改名：尚未解码时不伪造图像或改变字节计数");
            ImageAsset failure;
            failure.placeholder = PlaceholderKind::DecodeFailed;
            failure.placeholderDetail = L"bad";
            failure.placeholderStamp = 1;
            const auto beforeFailure = cache.bytes();
            cache.put(L"bad", std::move(failure));
            cache.renameKey(L"bad", L"a-much-longer-failed-image-path");
            const auto renamedFailure = cache.tryGetPtr(L"a-much-longer-failed-image-path");
            check(renamedFailure && renamedFailure->placeholderDetail == L"a-much-longer-failed-image-path" &&
                renamedFailure->placeholderStamp == 0, "改名：失败占位更新路径并重新绘制提示");
            check(renamedFailure && cache.bytes() == beforeFailure + renamedFailure->memoryBytes(),
                "改名：占位路径变长后字节计量仍一致");
        }

        // H-20 / H-29 回归：无预读线程模式同步加载不挂死；loader 异常兜底不 terminate。
        {
            class SyncNoWorkerCache : public ImageAssetCache {
            public:
                SyncNoWorkerCache() : ImageAssetCache(false) {}
                ImageAsset loader(const std::wstring&) override {
                    ImageAsset asset;
                    asset.primaryFrame = cv::Mat(2, 2, CV_8UC4, cv::Scalar(10, 20, 30, 255));
                    return asset;
                }
            };
            SyncNoWorkerCache syncCache;
            auto loaded = syncCache.getSafePtr(L"sync-key");
            check(loaded != nullptr && !loaded->primaryFrame.empty(),
                "无预读线程缓存：getSafePtr 同步加载不阻塞");

            class ThrowingCache : public ImageAssetCache {
            public:
                ~ThrowingCache() override { stopPreloadWorker(); }
                ImageAsset loader(const std::wstring&) override {
                    throw std::runtime_error("simulated decoder failure");
                }
            };
            ThrowingCache throwCache;
            auto safeResult = throwCache.getSafePtr(L"boom");
            check(safeResult != nullptr && safeResult->primaryFrame.empty(),
                "后台预读 loader 抛异常时安全兜底不终止进程");
        }

        // 用条件变量固定在途/排队次序，不靠大图耗时碰运气。析构先放行 loader 再回收线程。
        {
            class ControlledCache : public ImageAssetCache {
                std::mutex mutex_;
                std::condition_variable wake_;
                std::vector<std::wstring> started_;
                size_t released_ = 0;
            public:
                ~ControlledCache() override {
                    releaseThrough(SIZE_MAX);
                    stopPreloadWorker();
                }
                ImageAsset loader(const std::wstring& key) override {
                    std::unique_lock lock(mutex_);
                    started_.push_back(key);
                    const size_t call = started_.size();
                    wake_.notify_all();
                    wake_.wait(lock, [&] { return released_ >= call; });
                    ImageAsset asset;
                    asset.primaryFrame = cv::Mat(1, 1, CV_8UC1, cv::Scalar(static_cast<double>(call))).clone();
                    return asset;
                }
                bool waitFor(size_t call, const std::wstring& key) {
                    std::unique_lock lock(mutex_);
                    return wake_.wait_for(lock, std::chrono::seconds(3), [&] { return started_.size() >= call; }) &&
                        started_[call - 1] == key;
                }
                void releaseThrough(size_t call) {
                    std::lock_guard lock(mutex_);
                    released_ = call;
                    wake_.notify_all();
                }
            } cache;
            cache.requestPreload(L"old");
            check(cache.waitFor(1, L"old"), "改名竞态：旧路径解码已在途");
            cache.requestPreloadBatch({ L"target", L"neighbor" });
            check(!cache.renameKey(L"old", L"target"), "改名竞态：取消旧路径与目标路径的请求");
            cache.requestPreloadBatch({ L"target", L"old" }); // 同名新请求必须有独立编号。
            cache.releaseThrough(1);
            check(cache.waitFor(2, L"neighbor") && !cache.tryGetPtr(L"old") && !cache.tryGetPtr(L"target"),
                "改名竞态：丢弃在途旧结果和排队旧目标，邻图继续解码");
            cache.releaseThrough(2);
            check(cache.waitFor(3, L"target") && cache.tryGetPtr(L"neighbor"),
                "改名竞态：邻图结果保留，新路径正常启动");
            cache.releaseThrough(3);
            check(cache.waitFor(4, L"old") && cache.tryGetPtr(L"target"),
                "改名竞态：旧任务收尾不删除同路径的新请求");
            // clear 同样取消在途结果；复用旧路径时也不能让 clear 前的结果混进来。
            cache.clear();
            cache.requestPreload(L"old");
            cache.releaseThrough(4);
            check(cache.waitFor(5, L"old") && !cache.tryGetPtr(L"old") && cache.bytes() == 0,
                "clear 竞态：同路径重请求拒收清理前的迟到结果");
            cache.releaseThrough(5);
            const auto loaded = cache.getSafePtr(L"old");
            check(loaded && loaded->primaryFrame.at<uchar>(0, 0) == 5 && cache.stats().decodes == 5,
                "clear 竞态：只发布最新请求的图像");
        }

        // M-22 回归：setCapacity(>4096) 钳制为 4096、容量淘汰跳过外部持有项、refreshBytes 同步更新字节统计
        {
            TestCache cache;
            cache.setCapacity(99999);
            cache.setByteBudget(0);
            for (int i = 0; i < 10; ++i)
                put(cache, (L"k" + std::to_wstring(i)).c_str());
            check(cache.size() == 10, "setCapacity(>4096) 钳制为 4096 而非误置为 3");

            cache.setCapacity(3);
            cache.setMinEntries(1);
            cache.clear();
            put(cache, L"held");
            put(cache, L"mid");
            put(cache, L"new");
            auto heldRef = cache.tryGetPtr(L"held");
            put(cache, L"extra"); // 队尾 held 被外部强引用，应淘汰无外部引用的 mid
            check(cache.tryGetPtr(L"held") == heldRef && cache.tryGetPtr(L"mid") == nullptr &&
                cache.tryGetPtr(L"extra") != nullptr,
                "容量淘汰跳过外部强引用项，优先淘汰空闲项");

            const size_t beforeBytes = cache.bytes();
            heldRef->primaryFrame = cv::Mat(1, 16384, CV_8UC1);
            cache.refreshBytes(L"held");
            check(cache.bytes() > beforeBytes + 10000,
                std::format("refreshBytes 同步更新矢量升级后的字节统计（{} -> {}）", beforeBytes, cache.bytes()));
        }

        report = std::format("---- 图像缓存自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    // 色彩管理自检：源与目标同为 sRGB 时变换是恒等的（跳过可省几百毫秒），大图按行并行——
    // 这两类改动出错不会崩也不会报错，只是颜色悄悄变了，必须用像素断言钉住。
    std::string runColorTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        // gamma 1.8 的 RGB profile：与 sRGB 明显不同，保证变换非恒等
        const auto makeGammaProfile = []() -> std::vector<uint8_t> {
            cmsToneCurve* curve = cmsBuildGamma(nullptr, 1.8);
            cmsCIExyY white{ 0.3127, 0.3290, 1.0 };
            cmsCIExyYTRIPLE primaries{
                { 0.6400, 0.3300, 1.0 },
                { 0.3000, 0.6000, 1.0 },
                { 0.1500, 0.0600, 1.0 } };
            cmsToneCurve* curves[3] = { curve, curve, curve };
            cmsHPROFILE profile = cmsCreateRGBProfile(&white, &primaries, curves);
            cmsFreeToneCurve(curve);

            std::vector<uint8_t> bytes;
            cmsUInt32Number size = 0;
            if (profile && cmsSaveProfileToMem(profile, nullptr, &size) && size > 0) {
                bytes.resize(size);
                cmsSaveProfileToMem(profile, bytes.data(), &size);
                bytes.resize(size);
            }
            if (profile)
                cmsCloseProfile(profile);
            return bytes;
        };

        cv::Mat source(300, 400, CV_8UC3);
        for (int y = 0; y < source.rows; ++y)
            for (int x = 0; x < source.cols; ++x)
                source.at<cv::Vec3b>(y, x) = cv::Vec3b(static_cast<uint8_t>(x * 255 / 399),
                    static_cast<uint8_t>(y * 255 / 299), static_cast<uint8_t>((x + y) * 255 / 698));

        // 1) 源与目标都没有 profile（都按 sRGB 处理）：恒等跳过、像素一个都不动
        {
            cv::Mat mat = source.clone();
            const bool transformed = ColorManager::applyToMat(mat, {}, {});
            check(!transformed && cv::norm(mat, source, cv::NORM_INF) == 0.0,
                "空 profile 双双按 sRGB：恒等跳过且像素不变");
        }

        // 2) 图文 profile 与显示器 profile 逐字节相同：恒等跳过
        const auto gammaProfile = makeGammaProfile();
        check(!gammaProfile.empty(), "自检 profile 构造成功");
        {
            cv::Mat mat = source.clone();
            const bool transformed = ColorManager::applyToMat(mat, gammaProfile, gammaProfile);
            check(!transformed && cv::norm(mat, source, cv::NORM_INF) == 0.0,
                "同一 profile：恒等跳过且像素不变");
        }

        // 3) sRGB → gamma1.8：变换必须真的执行并改变像素
        {
            cv::Mat mat = source.clone();
            const bool transformed = ColorManager::applyToMat(mat, {}, gammaProfile);
            check(transformed && cv::norm(mat, source, cv::NORM_INF) > 0.0,
                "sRGB 到 gamma1.8：变换执行且像素变化");
        }

        // 4) 四通道：alpha 不参与变换（cmsFLAGS_COPY_ALPHA）
        {
            cv::Mat mat(64, 64, CV_8UC4);
            for (int y = 0; y < mat.rows; ++y)
                for (int x = 0; x < mat.cols; ++x)
                    mat.at<cv::Vec4b>(y, x) = cv::Vec4b(static_cast<uint8_t>(x * 4),
                        static_cast<uint8_t>(y * 4), 90, static_cast<uint8_t>(x + y));
            const cv::Mat before = mat.clone();
            ColorManager::applyToMat(mat, {}, gammaProfile);
            bool alphaSame = true;
            for (int y = 0; y < mat.rows && alphaSame; ++y) {
                for (int x = 0; x < mat.cols; ++x) {
                    if (mat.at<cv::Vec4b>(y, x)[3] != before.at<cv::Vec4b>(y, x)[3]) {
                        alphaSame = false;
                        break;
                    }
                }
            }
            check(alphaSame, "四通道图像：alpha 通道不被变换");
        }

        // 5) 超过并行门槛（约 200 万像素）的大图：按行并行与单线程串行逐字节一致
        {
            cv::Mat big(1200, 2000, CV_8UC3);
            for (int y = 0; y < big.rows; ++y)
                for (int x = 0; x < big.cols; ++x)
                    big.at<cv::Vec3b>(y, x) = cv::Vec3b(static_cast<uint8_t>(x * 255 / 1999),
                        static_cast<uint8_t>(y * 255 / 1199), static_cast<uint8_t>((x * 7 + y * 3) & 0xFF));

            cv::Mat parallelMat = big.clone();
            ColorManager::applyToMat(parallelMat, {}, gammaProfile);

            cv::Mat serialMat = big.clone();
            bool serialOk = false;
            {
                cmsHPROFILE sourceProfile = cmsCreate_sRGBProfile();
                cmsHPROFILE targetProfile = cmsOpenProfileFromMem(gammaProfile.data(),
                    static_cast<cmsUInt32Number>(gammaProfile.size()));
                cmsHTRANSFORM transform = (sourceProfile && targetProfile)
                    ? cmsCreateTransform(sourceProfile, TYPE_BGR_8, targetProfile, TYPE_BGR_8, INTENT_PERCEPTUAL, 0)
                    : nullptr;
                if (transform) {
                    for (int y = 0; y < serialMat.rows; ++y) {
                        cmsDoTransform(transform, serialMat.ptr(y), serialMat.ptr(y),
                            static_cast<cmsUInt32Number>(serialMat.cols));
                    }
                    cmsDeleteTransform(transform);
                    serialOk = true;
                }
                if (sourceProfile) cmsCloseProfile(sourceProfile);
                if (targetProfile) cmsCloseProfile(targetProfile);
            }
            check(serialOk && cv::norm(parallelMat, serialMat, cv::NORM_INF) == 0.0,
                "大图按行并行与逐行串行结果逐字节一致");
        }

        // 6) Display P3 → sRGB：变换方向、通道顺序与色域剪裁。
        // 这一组钉的是"看起来像 bug 的正确行为"：P3 的两个超饱和红（255,0,0 与 242,0,0）
        // 转成 sRGB 后都是 (255,0,0)——两者都在 sRGB 色域之外，被剪裁到同一个边界值，
        // 图案因此消失。用户拿到的 P3 测试图（如 Webkit-logo-P3.jxl：整幅只有这两种红）
        // 在 sRGB 显示器上"只剩纯红"是**正确**渲染，不是色彩管理坏了；关掉色彩管理看到的
        // 是把 P3 数值直接当 sRGB 用的未管理画面，那个"隐约的图案"才是假的。
        // 数值可与 lcms2 参考实现（PIL/ImageCms 同参数）逐字节对上。
        {
            const auto makeP3Profile = []() -> std::vector<uint8_t> {
                // Display P3：与 sRGB 同一白点(D65)、同一 TRC（sRGB 曲线），只有原色不同
                const cmsFloat64Number srgbCurve[5] = { 2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045 };
                cmsToneCurve* curve = cmsBuildParametricToneCurve(nullptr, 4, srgbCurve);
                cmsCIExyY white{ 0.3127, 0.3290, 1.0 };
                cmsCIExyYTRIPLE primaries{
                    { 0.6800, 0.3200, 1.0 },
                    { 0.2650, 0.6900, 1.0 },
                    { 0.1500, 0.0600, 1.0 } };
                cmsToneCurve* curves[3] = { curve, curve, curve };
                cmsHPROFILE profile = cmsCreateRGBProfile(&white, &primaries, curves);
                cmsFreeToneCurve(curve);

                std::vector<uint8_t> bytes;
                cmsUInt32Number size = 0;
                if (profile && cmsSaveProfileToMem(profile, nullptr, &size) && size > 0) {
                    bytes.resize(size);
                    cmsSaveProfileToMem(profile, bytes.data(), &size);
                    bytes.resize(size);
                }
                if (profile)
                    cmsCloseProfile(profile);
                return bytes;
            };

            const auto p3Profile = makeP3Profile();
            check(!p3Profile.empty(), "Display P3 自检 profile 构造成功");

            // 一行 4 个色块（BGRA：Mat 是 8UC4，红在 [2]）：纯红 / 次级饱和红 / 中灰 / 纯绿
            cv::Mat patches(1, 4, CV_8UC4);
            patches.at<cv::Vec4b>(0, 0) = cv::Vec4b(0, 0, 255, 255);
            patches.at<cv::Vec4b>(0, 1) = cv::Vec4b(0, 0, 242, 255);
            patches.at<cv::Vec4b>(0, 2) = cv::Vec4b(128, 128, 128, 255);
            patches.at<cv::Vec4b>(0, 3) = cv::Vec4b(0, 255, 0, 255);

            const bool transformed = ColorManager::applyToMat(patches, p3Profile, {});
            check(transformed, "P3 → sRGB：变换执行");
            check(patches.at<cv::Vec4b>(0, 0) == cv::Vec4b(0, 0, 255, 255),
                "P3 纯红 → sRGB 仍是纯红（超色域原色剪裁回自身）");
            check(patches.at<cv::Vec4b>(0, 1) == cv::Vec4b(0, 0, 255, 255),
                "P3 (242,0,0) → sRGB (255,0,0)：次级饱和红也被剪裁到同一个红（图案消失的机制）");
            check(patches.at<cv::Vec4b>(0, 2) == cv::Vec4b(128, 128, 128, 255),
                "P3 中灰 → sRGB 中灰不变（同白点同 TRC）");
            check(patches.at<cv::Vec4b>(0, 3) == cv::Vec4b(0, 255, 0, 255),
                "P3 纯绿 → sRGB 仍是纯绿（通道顺序没反）");
        }

        // 7) 并发色彩管理与显示缓存失效：多线程共享 ColorManager / 失效缓存不竞争崩溃
        {
            ScopedValue colorGuard(GlobalVar::settingParameter.enableColorManagement, true);
            ColorManager manager;
            manager.setWindow(GetDesktopWindow());
            std::atomic<bool> raceOk{ true };
            std::vector<std::thread> workers;
            for (int t = 0; t < 4; ++t) {
                workers.emplace_back([&, t]() {
                    for (int iter = 0; iter < 16; ++iter) {
                        if ((iter + t) % 4 == 0)
                            ColorManager::invalidateMonitorIccCache();
                        ImageAsset asset{ ImageFormat::Still };
                        asset.primaryFrame = cv::Mat(16, 16, CV_8UC4, cv::Scalar(10, 20, 30, 255));
                        asset.iccProfile = gammaProfile;
                        manager.applyToImageAsset(asset);
                        if (asset.primaryFrame.empty() || asset.primaryFrame.type() != CV_8UC4)
                            raceOk.store(false, std::memory_order_relaxed);
                    }
                });
            }
            for (auto& w : workers)
                w.join();
            check(raceOk.load(), "多线程并发应用 ICC 与缓存失效无竞争崩溃");
        }

        // 8) M-24 回归：CV_8UC1 灰度图色彩管理（内嵌线性灰度 ICC 转 sRGB 后中灰 128 提亮）
        {
            cmsToneCurve* linearCurve = cmsBuildGamma(nullptr, 1.0);
            cmsHPROFILE grayProfile = linearCurve ? cmsCreateGrayProfile(cmsD50_xyY(), linearCurve) : nullptr;
            std::vector<uint8_t> grayIcc;
            if (grayProfile) {
                cmsUInt32Number sz = 0;
                if (cmsSaveProfileToMem(grayProfile, nullptr, &sz) && sz > 0) {
                    grayIcc.resize(sz);
                    if (!cmsSaveProfileToMem(grayProfile, grayIcc.data(), &sz))
                        grayIcc.clear();
                }
                cmsCloseProfile(grayProfile);
            }
            if (linearCurve) cmsFreeToneCurve(linearCurve);
            cv::Mat gray(4, 4, CV_8UC1, cv::Scalar(128));
            const bool applied = !grayIcc.empty() && ColorManager::applyToMat(gray, grayIcc, {});
            const cv::Vec3b px = gray.type() == CV_8UC3 ? gray.at<cv::Vec3b>(0, 0) : cv::Vec3b(0, 0, 0);
            check(applied && gray.type() == CV_8UC3 && px[0] > 165 && px[1] > 165 && px[2] > 165,
                std::format("CV_8UC1 线性灰度图经 ICC 转 sRGB 正确提亮（128 -> {},{},{}）",
                    static_cast<int>(px[0]), static_cast<int>(px[1]), static_cast<int>(px[2])));
        }

        report = std::format("---- 色彩管理自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    // SVG 自检：验证 CSS 函数折叠（light-dark/var）与光栅化的反预乘
    std::string runVectorTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        // 半透明方块：fill-opacity 0.5 的纯红，四周透明
        const std::string translucentSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">)svg"
            R"svg(<rect x="25" y="25" width="50" height="50" fill="#ff0000" fill-opacity="0.5"/></svg>)svg";

        // CSS 5 特性：--accent 定义在 :root，light-dark 与 var（含回退值）分别用在不同图元上
        const std::string cssSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">)svg"
            R"svg(<style>:root { --accent: #00ff00; } .box { fill: light-dark(#ff0000, #121212); stroke: var(--accent); }</style>)svg"
            R"svg(<rect class="box" x="20" y="20" width="60" height="60"/>)svg"
            R"svg(<rect x="120" y="20" width="60" height="60" style="fill: var(--accent);"/>)svg"
            R"svg(<rect x="60" y="60" width="10" height="10" fill="var(--undefined, #0000ff)"/>)svg"
            R"svg(</svg>)svg";

        SVGPreprocessor preprocessor;
        const std::string folded = preprocessor.preprocessSVG(cssSvg.data(), cssSvg.size());
        check(!folded.empty(), "CSS 用例预处理成功");
        check(folded.find("light-dark(") == std::string::npos && folded.find("var(") == std::string::npos,
            "light-dark()/var() 全部折叠成字面量");
        check(folded.find("#ff0000") != std::string::npos, "light-dark 取亮色分支");
        check(folded.find("#00ff00") != std::string::npos, "var() 解析 :root 定义的自定义属性");
        check(folded.find("#0000ff") != std::string::npos, "var() 未定义时使用回退值");

        // 光栅化 + 反预乘：lunasvg 输出的是预乘 alpha，若不反预乘，纯红在 alpha=0.5 处会变成 (0,0,128,128)
        const auto rasterize = [](const std::string& svg, int width, int height) {
            const std::string processed = SVGPreprocessor().preprocessSVG(svg.data(), svg.size());
            const std::string& source = processed.empty() ? svg : processed;
            auto document = lunasvg::Document::loadFromData(source.data(), source.size());
            if (!document)
                return cv::Mat();
            jark::VectorImage vectorImage;
            vectorImage.document = std::move(document);
            vectorImage.intrinsicWidth = width;
            vectorImage.intrinsicHeight = height;
            return jark::renderVectorImage(vectorImage, width, height);
        };

        const cv::Mat translucent = rasterize(translucentSvg, 100, 100);
        check(!translucent.empty() && translucent.type() == CV_8UC4, "半透明 SVG 光栅化为 BGRA 位图");
        if (!translucent.empty()) {
            const cv::Vec4b center = translucent.at<cv::Vec4b>(50, 50);
            check(center[2] >= 250 && center[1] <= 5 && center[0] <= 5 && std::abs(center[3] - 128) <= 2,
                std::format("半透明纯红反预乘为直通 alpha：(B,G,R,A)=({},{},{},{}) 期望约 (0,0,255,128)",
                    center[0], center[1], center[2], center[3]));
            const cv::Vec4b corner = translucent.at<cv::Vec4b>(5, 5);
            check(corner[3] == 0, "SVG 空白区域保持全透明");
        }

        const cv::Mat css = rasterize(cssSvg, 200, 100);
        check(!css.empty(), "CSS 用例光栅化成功");
        if (!css.empty()) {
            const cv::Vec4b lightDark = css.at<cv::Vec4b>(50, 50);
            check(lightDark[2] >= 250 && lightDark[3] == 255, "light-dark 图元按亮色分支绘制");
            const cv::Vec4b inlineVar = css.at<cv::Vec4b>(50, 150);
            check(inlineVar[1] >= 250 && inlineVar[3] == 255, "内联 style 中的 var() 生效");
        }

        // 可视区域光栅化：四象限图（TL 红 / TR 绿 / BL 蓝 / BR 白，均不透明），
        // 逐块渲染后按颜色断言——同时钉死 lunasvg::Document::render(matrix) 的坐标语义
        const std::string quadrantSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">)svg"
            R"svg(<rect x="0" y="0" width="50" height="50" fill="#ff0000"/>)svg"
            R"svg(<rect x="50" y="0" width="50" height="50" fill="#00ff00"/>)svg"
            R"svg(<rect x="0" y="50" width="50" height="50" fill="#0000ff"/>)svg"
            R"svg(<rect x="50" y="50" width="50" height="50" fill="#ffffff"/></svg>)svg";

        const auto makeVectorImage = [](const std::string& svg, int width, int height) {
            const std::string processed = SVGPreprocessor().preprocessSVG(svg.data(), svg.size());
            const std::string& source = processed.empty() ? svg : processed;
            jark::VectorImage vectorImage;
            vectorImage.document = lunasvg::Document::loadFromData(source.data(), source.size());
            vectorImage.intrinsicWidth = width;
            vectorImage.intrinsicHeight = height;
            return vectorImage;
        };

        jark::VectorImage quadrants = makeVectorImage(quadrantSvg, 100, 100);
        check(quadrants.document != nullptr, "四象限用例加载成功");

        const auto regionCenter = [&](const cv::Rect2d& rect, int rotation) {
            const cv::Mat tile = jark::renderVectorImageRegion(quadrants, rect, rotation,
                static_cast<int>(rect.width), static_cast<int>(rect.height));
            if (tile.empty() || tile.type() != CV_8UC4)
                return cv::Vec4b(0, 0, 0, 0);
            return tile.at<cv::Vec4b>(tile.rows / 2, tile.cols / 2);
        };
        const auto nearColor = [](const cv::Vec4b& value, int b, int g, int r) {
            return std::abs(value[0] - b) <= 4 && std::abs(value[1] - g) <= 4 &&
                std::abs(value[2] - r) <= 4 && value[3] >= 250;
        };

        {
            const cv::Vec4b tl = regionCenter({ 0, 0, 50, 50 }, 0);
            check(nearColor(tl, 0, 0, 255), std::format("区域渲染（旋转 0）左上块为红：(B,G,R,A)=({},{},{},{})",
                tl[0], tl[1], tl[2], tl[3]));
            const cv::Vec4b tr = regionCenter({ 50, 0, 50, 50 }, 0);
            check(nearColor(tr, 0, 255, 0), "区域渲染（旋转 0）右上块为绿");
            const cv::Vec4b bl = regionCenter({ 0, 50, 50, 50 }, 0);
            check(nearColor(bl, 255, 0, 0), "区域渲染（旋转 0）左下块为蓝");
        }
        {
            // 旋转 1 时名义空间 = 文档逆时针转 90°：名义左上块对应文档右上块
            const cv::Vec4b tile = regionCenter({ 0, 0, 50, 50 }, 1);
            check(nearColor(tile, 0, 255, 0), "区域渲染（旋转 1）名义左上块对应文档右上块（绿）");
            const cv::Vec4b lower = regionCenter({ 0, 50, 50, 50 }, 1);
            check(nearColor(lower, 0, 0, 255), "区域渲染（旋转 1）名义左下块对应文档左上块（红）");
        }
        {
            // 半透明：区域渲染同样要反预乘（与整幅渲染口径一致）
            jark::VectorImage translucent = makeVectorImage(translucentSvg, 100, 100);
            const cv::Mat tile = jark::renderVectorImageRegion(translucent, { 25, 25, 50, 50 }, 0, 20, 20);
            check(!tile.empty(), "半透明用例区域渲染成功");
            if (!tile.empty()) {
                const cv::Vec4b center = tile.at<cv::Vec4b>(10, 10);
                check(nearColor(center, 0, 0, 255) == false && center[2] >= 250 && std::abs(center[3] - 128) <= 2,
                    std::format("区域渲染同样反预乘：(B,G,R,A)=({},{},{},{})", center[0], center[1], center[2], center[3]));
            }
        }

        // <switch> 与 foreignObject：draw.io 导出把 XHTML 文本放 foreignObject、等价的
        // <text> 作兜底；lunasvg 画不了 foreignObject，必须落到 <text> 上，否则文字全丢
        const std::string switchSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="60" viewBox="0 0 200 60">)svg"
            R"svg(<rect width="200" height="60" fill="#ffffff"/>)svg"
            R"svg(<switch>)svg"
            R"svg(<foreignObject requiredFeatures="http://www.w3.org/TR/SVG11/feature#Extensibility" x="20" y="10" width="160" height="40">)svg"
            R"svg(<div xmlns="http://www.w3.org/1999/xhtml">FOREIGN</div></foreignObject>)svg"
            R"svg(<text x="100" y="40" font-size="30" text-anchor="middle" fill="#000000">兜底文字</text>)svg"
            R"svg(</switch></svg>)svg";

        const std::string switchFolded = SVGPreprocessor().preprocessSVG(switchSvg.data(), switchSvg.size());
        check(!switchFolded.empty(), "<switch> 用例预处理成功");
        check(switchFolded.find("foreignObject") == std::string::npos,
            "<switch>：不支持 Extensibility 的 foreignObject 被丢弃");
        check(switchFolded.find("<text") != std::string::npos,
            "<switch>：落到等价的 <text> 兜底而不是把它一起删掉");
        {
            // <text> 需要先注册系统字体（lunasvg 无内置字体），与查看器走同一套
            const bool hasFont = jark::ensureVectorFonts();
            jark::VectorImage textImage = makeVectorImage(switchSvg, 200, 60);
            const cv::Mat raster = jark::renderVectorImage(textImage, 200, 60);
            int darkPixels = 0;
            for (int y = 0; y < raster.rows; ++y)
                for (int x = 0; x < raster.cols; ++x) {
                    const cv::Vec4b px = raster.at<cv::Vec4b>(y, x);
                    if (px[3] > 128 && px[0] < 96 && px[1] < 96 && px[2] < 96)
                        ++darkPixels;
                }
            check(!hasFont || darkPixels > 50,
                hasFont ? std::format("<switch>：兜底 <text> 真的画出了文字（暗像素 {}）", darkPixels)
                        : std::string("<switch>：本机没有可注册的系统字体，跳过文字像素断言"));
        }

        // lunasvg 的能力边界（换渲染库或升级时这几条会先报到）：
        // ① SVG filter（feGaussianBlur/feDropShadow…）不支持——**图元必须照常画出来**，
        //    只是没有滤镜效果；真要哪天整块图元被丢掉（比"没模糊"严重得多），这条会失败。
        {
            const std::string filterSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="100" height="100" viewBox="0 0 100 100">)svg"
                R"svg(<defs><filter id="blur"><feGaussianBlur stdDeviation="6"/></filter></defs>)svg"
                R"svg(<rect x="20" y="20" width="60" height="60" fill="#ff0000" filter="url(#blur)"/></svg>)svg";
            const cv::Mat filtered = rasterize(filterSvg, 100, 100);
            check(!filtered.empty(), "filter 用例光栅化成功");
            if (!filtered.empty()) {
                const cv::Vec4b center = filtered.at<cv::Vec4b>(50, 50);
                check(center[3] >= 250 && center[2] >= 250 && center[1] <= 5 && center[0] <= 5,
                    std::format("filter 不支持但图元仍绘制（中心 (B,G,R,A)=({},{},{},{})，滤镜被忽略而非丢图元）",
                        center[0], center[1], center[2], center[3]));
            }
        }
        // ② textPath 不支持（整段不画）——记录下来，真补上支持时这条断言会失败，提醒改文档
        {
            const std::string textPathSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="200" height="100" viewBox="0 0 200 100">)svg"
                R"svg(<rect width="200" height="100" fill="#ffffff"/>)svg"
                R"svg(<defs><path id="curve" d="M10,80 Q100,10 190,80"/></defs>)svg"
                R"svg(<text font-size="20" fill="#000000"><textPath href="#curve">JarkViewer</textPath></text></svg>)svg";
            jark::ensureVectorFonts();
            const cv::Mat alongPath = rasterize(textPathSvg, 200, 100);
            check(!alongPath.empty(), "textPath 用例光栅化成功");
            if (!alongPath.empty()) {
                int darkPixels = 0;
                for (int y = 0; y < alongPath.rows; ++y)
                    for (int x = 0; x < alongPath.cols; ++x) {
                        const cv::Vec4b px = alongPath.at<cv::Vec4b>(y, x);
                        if (px[3] > 128 && px[0] < 96 && px[1] < 96 && px[2] < 96)
                            ++darkPixels;
                    }
                check(darkPixels == 0,
                    std::format("textPath 已知缺失：不渲染任何文字（暗像素 {}；支持后此条会失败，改文档即可）", darkPixels));
            }
        }

        // 安全边界回归（C-01 / C-02 / C-11）：tinyxml2 切片越界/非法实体/深嵌套、CSS var() 炸弹与截断 EMF
        {
            // 非 NUL 结尾的全空白与截断 BOM 切片：不得越过 len 读取后续内容
            const std::string wsTail = "   <svg/>";
            cv::tinyxml2::XMLDocument wsDoc;
            check(wsDoc.Parse(wsTail.data(), 3) == cv::tinyxml2::XML_ERROR_EMPTY_DOCUMENT,
                "tinyxml2：全空白切片严格限制在 len 内");

            const std::string bomTail = "\xEF\xBB\xBF<svg/>";
            cv::tinyxml2::XMLDocument bomDoc;
            check(bomDoc.Parse(bomTail.data(), 2) != cv::tinyxml2::XML_SUCCESS &&
                !bomDoc.HasBOM() && bomDoc.RootElement() == nullptr,
                "tinyxml2：截断 UTF-8 BOM 切片严格限制在 len 内");

            // 非法数字字符实体：不得返回空指针解引用崩溃
            const std::string badEntityXml = "<root>&#abc; &#xZ; &#; &#x; &#99999999999999999999; &#0; &#65;</root>";
            cv::tinyxml2::XMLDocument entDoc;
            const bool entParsed = entDoc.Parse(badEntityXml.data(), badEntityXml.size()) == cv::tinyxml2::XML_SUCCESS;
            const char* entText = (entParsed && entDoc.RootElement()) ? entDoc.RootElement()->GetText() : nullptr;
            check(entParsed && entText != nullptr && std::string_view(entText).find('A') != std::string_view::npos,
                "tinyxml2：非法数字实体不崩溃且保留合法实体解码");

            // 超深元素嵌套：按 TINYXML2_MAX_ELEMENT_DEPTH 拒绝且析构不栈溢出
            std::string deepXml = "<svg>";
            for (int i = 0; i < 200; ++i) deepXml += "<g>";
            deepXml += "<rect/>";
            for (int i = 0; i < 200; ++i) deepXml += "</g>";
            deepXml += "</svg>";
            cv::tinyxml2::XMLDocument deepDoc;
            check(deepDoc.Parse(deepXml.data(), deepXml.size()) == cv::tinyxml2::XML_ELEMENT_DEPTH_EXCEEDED,
                "tinyxml2：超深嵌套返回 XML_ELEMENT_DEPTH_EXCEEDED 且不栈溢出");

            // CSS var() 环引用与指数炸弹：有界快速返回
            const std::string cycleSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)svg"
                R"svg(<style>:root{--a:var(--b);--b:var(--a);--s:var(--s);}</style>)svg"
                R"svg(<rect fill="var(--a)" stroke="var(--s)" width="16" height="16"/></svg>)svg";
            check(!SVGPreprocessor().preprocessSVG(cycleSvg.data(), cycleSvg.size()).empty(),
                "SVG CSS var()：环引用安全终止");

            std::string bombStyle = ":root{--v0:#0123456789abcdef0123456789abcdef;";
            for (int i = 1; i <= 8; ++i) {
                bombStyle += std::format("--v{}:", i);
                for (int k = 0; k < 16; ++k) bombStyle += std::format("var(--v{}) ", i - 1);
                bombStyle += ";";
            }
            bombStyle += "}";
            const std::string bombSvg = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\"><style>" +
                bombStyle + "</style><rect fill=\"var(--v8)\" width=\"16\" height=\"16\"/></svg>";
            const std::string bombOut = SVGPreprocessor().preprocessSVG(bombSvg.data(), bombSvg.size());
            check(!bombOut.empty() && bombOut.size() < 256 * 1024,
                std::format("SVG CSS var()：指数展开受预算限制（输出 {} 字节）", bombOut.size()));

            // 截断 48 字节 EMF 区域渲染：不得向外抛出未捕获 InvalidImage 终止进程
            std::vector<uint8_t> truncEmf(48, 0);
            truncEmf[0] = 1; truncEmf[4] = 48;
            std::memcpy(truncEmf.data() + 40, " EMF", 4);
            jark::formats::Bitmap emfOut;
            const jark::formats::MetafileRegion region{ 0, 0, 16, 16, 0 };
            check(!jark::formats::renderMetafileRegion(truncEmf, emfOut, 16, 16, region),
                "WMF/EMF：截断 EMF 区域渲染安全返回 false 不触发 terminate");

            // M-15 回归：未解析 var() 不阻断后续替换、词边界不误伤 my-var()、混合文本与 <switch> 过滤
            const std::string cssAdvanceSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16">)svg"
                R"svg(<style>:root{--ok:#123456;} .a{fill:var(--missing);stroke:var(--ok);}</style>)svg"
                R"svg(<rect class="a" data-x="my-var(--ok)" width="16" height="16"/></svg>)svg";
            const std::string cssAdvanceOut = SVGPreprocessor().preprocessSVG(cssAdvanceSvg.data(), cssAdvanceSvg.size());
            check(cssAdvanceOut.find("#123456") != std::string::npos &&
                cssAdvanceOut.find("my-var(--ok)") != std::string::npos,
                "SVG CSS：未解析 var() 后继续替换，且标识符边界不误匹配 my-var()");

            const std::string switchSvg = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="64" height="32">)svg"
                R"svg(<switch><foreignObject systemLanguage="en, zh" width="64" height="32"/>)svg"
                R"svg(<text systemLanguage="en-US, zh-CN">A<tspan>B</tspan>C</text></switch></svg>)svg";
            const std::string switchOut = SVGPreprocessor().preprocessSVG(switchSvg.data(), switchSvg.size());
            check(switchOut.find("foreignObject") == std::string::npos &&
                switchOut.find(">A<tspan>B</tspan>C<") != std::string::npos,
                "SVG <switch>：先排除 foreignObject 并完整保留混合文本 A<tspan>B</tspan>C");
        }

        report = std::format("---- SVG 自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    // Exif UserComment 编码自检：AI 生图工具把提示词塞在 UserComment 里，各自的编码五花八门
    // （UNICODE 前缀 + UTF-16 大端/小端、带不带 BOM、ASCII 前缀、无前缀 UTF-8/UTF-16、
    // 8 个 0 前缀）。只按固定端序解，ASCII 提示词会整段变成汉字（"hyperdetailed" -> "栀礀瀀攀爀"）。
    // 这里现造最小 JPEG（SOI + APP1 + EOI），逐个断言解出来的文本。
    std::string runExifTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name, std::string_view got) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}{}\n", ok ? "ok" : "FAIL", name,
                ok ? std::string() : std::format("（解出来是：{}）", got));
        };

        check(ExifParse::handleMathDiv("12/0").empty(), "EXIF 零分母不伪造有效数值", "12/0");

        const std::string english = "hyperdetailed ultra-detailed realistic, dark shot, rtx";
        const std::string chinese = "雾中古塔，水墨风格，极致细节，No.0123456789";

        const auto utf16 = [](const std::string& utf8, bool bigEndian, bool withBom) {
            std::vector<uint8_t> out;
            if (withBom) {
                out.push_back(bigEndian ? 0xFE : 0xFF);
                out.push_back(bigEndian ? 0xFF : 0xFE);
            }
            // 输入是 ASCII / UTF-8：这里只做测试用，中文按 UTF-8 切码位再转 UTF-16
            for (size_t i = 0; i < utf8.size();) {
                uint32_t code = static_cast<uint8_t>(utf8[i]);
                size_t length = 1;
                if (code >= 0xF0) { code &= 0x07; length = 4; }
                else if (code >= 0xE0) { code &= 0x0F; length = 3; }
                else if (code >= 0xC0) { code &= 0x1F; length = 2; }
                for (size_t k = 1; k < length && i + k < utf8.size(); ++k)
                    code = (code << 6) | (static_cast<uint8_t>(utf8[i + k]) & 0x3F);
                i += length;
                if (bigEndian) {
                    out.push_back(static_cast<uint8_t>(code >> 8));
                    out.push_back(static_cast<uint8_t>(code & 0xFF));
                }
                else {
                    out.push_back(static_cast<uint8_t>(code & 0xFF));
                    out.push_back(static_cast<uint8_t>(code >> 8));
                }
            }
            return out;
        };

        // 最小 JPEG：SOI + APP1(Exif) + EOI；UserComment 直接放 IFD0
        const auto makeJpeg = [](const std::vector<uint8_t>& body, bool bigEndianTiff) {
            std::vector<uint8_t> tiff;
            const auto u16 = [&](uint16_t v) {
                tiff.push_back(static_cast<uint8_t>(bigEndianTiff ? v >> 8 : v & 0xFF));
                tiff.push_back(static_cast<uint8_t>(bigEndianTiff ? v & 0xFF : v >> 8));
            };
            const auto u32 = [&](uint32_t v) {
                for (int shift : { bigEndianTiff ? 24 : 0, bigEndianTiff ? 16 : 8,
                                   bigEndianTiff ? 8 : 16, bigEndianTiff ? 0 : 24 })
                    tiff.push_back(static_cast<uint8_t>((v >> shift) & 0xFF));
            };
            tiff.push_back(bigEndianTiff ? 'M' : 'I');
            tiff.push_back(bigEndianTiff ? 'M' : 'I');
            u16(42);
            u32(8);              // IFD0 偏移
            u16(1);              // 条目数
            u16(0x9286);         // UserComment
            u16(7);              // UNDEFINED
            u32(static_cast<uint32_t>(body.size()));
            u32(8 + 2 + 12 + 4); // 正文偏移：目录(2) + 一项(12) + next IFD(4)
            u32(0);              // 没有下一个 IFD
            tiff.insert(tiff.end(), body.begin(), body.end());

            std::vector<uint8_t> app1{ 'E', 'x', 'i', 'f', 0, 0 };
            app1.insert(app1.end(), tiff.begin(), tiff.end());

            std::vector<uint8_t> jpeg{ 0xFF, 0xD8, 0xFF, 0xE1 };
            const uint16_t segmentLength = static_cast<uint16_t>(app1.size() + 2);
            jpeg.push_back(static_cast<uint8_t>(segmentLength >> 8));
            jpeg.push_back(static_cast<uint8_t>(segmentLength & 0xFF));
            jpeg.insert(jpeg.end(), app1.begin(), app1.end());
            jpeg.push_back(0xFF);
            jpeg.push_back(0xD9);
            return jpeg;
        };

        const auto prefix = [](const char* code) {
            std::vector<uint8_t> out(8, 0);
            std::memcpy(out.data(), code, std::strlen(code));
            return out;
        };
        const auto text = [&](const std::string& s) {
            std::vector<uint8_t> out(s.begin(), s.end());
            return out;
        };
        const auto concat = [](std::vector<uint8_t> head, const std::vector<uint8_t>& tail) {
            head.insert(head.end(), tail.begin(), tail.end());
            return head;
        };

        const auto decode = [&](const std::vector<uint8_t>& body, bool bigEndianTiff,
            const std::string& name, const std::string& expected) {
            const auto jpeg = makeJpeg(body, bigEndianTiff);
            const std::string decoded = ExifParse::getExif(L"uc-test.jpg", jpeg.data(), jpeg.size());
            check(decoded.find(expected) != std::string::npos, name,
                decoded.substr(0, 60));
        };

        decode(concat(prefix("UNICODE"), utf16(english, false, false)), false,
            "UNICODE 前缀 + UTF-16LE（无 BOM）", english);
        decode(concat(prefix("UNICODE"), utf16(english, true, false)), false,
            "UNICODE 前缀 + UTF-16BE（无 BOM）", english);
        decode(concat(prefix("UNICODE"), utf16(english, false, true)), false,
            "UNICODE 前缀 + UTF-16LE + BOM", english);
        decode(concat(prefix("UNICODE"), utf16(english, true, true)), true,
            "UNICODE 前缀 + UTF-16BE + BOM", english);
        decode(concat(prefix("UNICODE"), utf16(chinese, false, false)), false,
            "UNICODE 前缀 + 中文 UTF-16LE", chinese);
        decode(concat(prefix("UNICODE"), utf16(chinese, true, false)), true,
            "UNICODE 前缀 + 中文 UTF-16BE", chinese);
        decode(concat(prefix("ASCII"), text(english)), false,
            "ASCII 前缀 + 单字节正文", english);
        decode(text(chinese), false, "无前缀 + UTF-8 正文", chinese);
        decode(utf16(chinese, false, false), false, "无前缀 + 中文 UTF-16LE", chinese);
        decode(concat(std::vector<uint8_t>(8, 0), text(english)), false,
            "8 个 0 前缀（未指定字符集）+ 单字节正文", english);

        Exiv2::ExifData groupedExif;
        groupedExif["Exif.SubImage1.ImageWidth"] = uint32_t{ 160 };
        groupedExif["Exif.SubImage9.ImageLength"] = uint32_t{ 120 };
        groupedExif["Exif.SubImage1.0xc7fe"] = uint16_t{ 7 };
        groupedExif["Exif.Thumbnail.ImageWidth"] = uint32_t{ 80 };
        groupedExif["Exif.Thumbnail.0xc7fe"] = uint16_t{ 9 };
        groupedExif["Exif.Image.ImageWidth"] = uint32_t{ 640 };

        // 直接走实际 EXIF 文本生成，覆盖分组翻译、编号、未知字段和主图优先顺序。
        const char* subImageLabels[] = { "子图", "子圖", "Subimage", "サブ画像", "하위 이미지", "Подизображение",
            "Sous-image", "Teilbild", "Subimagen", "Subimagem", "उपचित्र" };
        const char* thumbnailLabels[] = { "缩略图", "縮圖", "Thumbnail", "サムネイル", "썸네일", "Миниатюра",
            "Miniature", "Vorschaubild", "Miniatura", "Miniatura", "थंबनेल" };
        const char* widthLabels[] = { "图像宽度", "圖像寬度", "Image width", "画像の幅", "이미지 너비", "Ширина изображения",
            "Largeur de l'image", "Bildbreite", "Ancho de imagen", "Largura da imagem", "चित्र की चौड़ाई" };
        const char* heightLabels[] = { "图像长度", "圖像長度", "Image height", "画像の高さ", "이미지 높이", "Высота изображения",
            "Hauteur de l'image", "Bildhöhe", "Alto de imagen", "Altura da imagem", "चित्र की ऊँचाई" };
        static_assert(std::size(subImageLabels) == jark::kLanguageCount);
        static_assert(std::size(thumbnailLabels) == jark::kLanguageCount);
        static_assert(std::size(widthLabels) == jark::kLanguageCount);
        static_assert(std::size(heightLabels) == jark::kLanguageCount);
        {
            ScopedLanguage languageGuard;
            for (size_t index = 0; index < jark::kLanguageCount; ++index) {
                GlobalVar::settingParameter.UI_LANG = static_cast<uint32_t>(index);
                jark::setCurrentLanguage(static_cast<jark::Language>(index));
                const auto languageName = jark::languageDisplayName(static_cast<jark::Language>(index));
                const std::string groupedText = ExifParse::exifDataToString(L"grouped-exif-test.tif", groupedExif);
                const std::string widthLabel = widthLabels[index];
                const std::string heightLabel = heightLabels[index];
                const auto subImageLine = std::format("\n{}1.{}: 160", subImageLabels[index], widthLabel);
                const auto thumbnailLine = std::format("\n{}.{}: 80", thumbnailLabels[index], widthLabel);
                check(groupedText.contains(subImageLine), std::format("{} 子图前缀与字段", languageName), groupedText);
                check(groupedText.contains(std::format("\n{}9.{}: 120", subImageLabels[index], heightLabel)),
                    std::format("{} 子图编号保留", languageName), groupedText);
                check(groupedText.contains(thumbnailLine), std::format("{} 缩略图前缀与字段", languageName), groupedText);
                check(groupedText.contains(std::format("\n{}1.0xc7fe: 7", subImageLabels[index])) &&
                    groupedText.contains(std::format("\n{}.0xc7fe: 9", thumbnailLabels[index])),
                    std::format("{} 未知分组字段保留原名", languageName), groupedText);
                const auto mainImageLine = std::format("\n{}: 640", widthLabel);
                const auto mainImagePosition = groupedText.find(mainImageLine);
                check(mainImagePosition != std::string::npos && mainImagePosition < groupedText.find(subImageLine) &&
                    mainImagePosition < groupedText.find(thumbnailLine),
                    std::format("{} 主图字段先于子图与缩略图", languageName), groupedText);
            }
        }

        // H-24 回归：XPTitle 尾部 NUL 截断与 JPEG 量化表 Zigzag 质量估算精度。
        {
            Exiv2::ExifData xpExif;
            const std::vector<Exiv2::byte> xpBytes{ 'H', 0, 'i', 0, 0, 0, 'X', 0 };
            xpExif["Exif.Image.XPTitle"] = Exiv2::DataValue(xpBytes.data(), xpBytes.size(), Exiv2::invalidByteOrder, Exiv2::unsignedByte);
            const std::string xpText = ExifParse::exifDataToString(L"xp-test.jpg", xpExif);
            check(xpText.find("Hi") != std::string::npos && xpText.find('\0') == std::string::npos &&
                xpText.find("HiX") == std::string::npos, "XPTitle 按首 NUL 截断且不含嵌入式 NUL", xpText);

            cv::Mat sample(32, 32, CV_8UC3);
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x)
                    sample.at<cv::Vec3b>(y, x) = cv::Vec3b(x * 7, y * 7, (x + y) * 3);
            for (const int q : { 50, 90 }) {
                std::vector<uint8_t> jpg;
                cv::imencode(".jpg", sample, jpg, { cv::IMWRITE_JPEG_QUALITY, q });
                const int est = ExifParse::jpegQualityFromBytes(jpg);
                check(std::abs(est - q) <= 2,
                    std::format("JPEG 量化表 Zigzag 质量估算准确（Q={}）", q), std::to_string(est));
            }
        }

        // H-18 回归：PNG 含 >8 MiB 非文本块（IDAT）时跳过并仍提取后续 tEXt AI 提示词。
        {
            auto appendBe32 = [](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(static_cast<uint8_t>(x >> 24));
                v.push_back(static_cast<uint8_t>(x >> 16));
                v.push_back(static_cast<uint8_t>(x >> 8));
                v.push_back(static_cast<uint8_t>(x));
            };
            std::vector<uint8_t> png{ 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
            constexpr uint32_t kBigIdat = 9u * 1024u * 1024u;
            appendBe32(png, kBigIdat);
            png.insert(png.end(), { 'I', 'D', 'A', 'T' });
            png.resize(png.size() + kBigIdat + 4, 0);
            const std::string payload = std::string("parameters") + '\0' +
                "a glowing forest\nNegative prompt: blurry\nSteps: 20, Sampler: Euler, CFG scale: 7, Seed: 42";
            appendBe32(png, static_cast<uint32_t>(payload.size()));
            png.insert(png.end(), { 't', 'E', 'X', 't' });
            png.insert(png.end(), payload.begin(), payload.end());
            appendBe32(png, 0);
            appendBe32(png, 0);
            png.insert(png.end(), { 'I', 'E', 'N', 'D', 0, 0, 0, 0 });
            const auto sections = jark::extractAiPrompts(png);
            check(!sections.empty() && sections.front().text.find("glowing forest") != std::string::npos,
                "PNG 跳过 >8 MiB 非文本块后仍提取后续 tEXt 提示词",
                sections.empty() ? std::string("<empty>") : sections.front().text);
        }

        // M-03 / M-09 / M-16 / M-17 & 畸形容器安全冒烟
        {
            // M-03：UTF-16 代理对合成与孤立代理项替换 U+FFFD
            const std::string surrogateUtf8 = jarkUtils::convertUnicodeEscapesToUTF8("\\uD83D\\uDE00-\\uD800");
            check(surrogateUtf8 == "\xF0\x9F\x98\x80-\xEF\xBF\xBD",
                "UTF-16 代理对转义合成四字节 UTF-8 且孤立代理项替换为 U+FFFD", surrogateUtf8);

            // M-09：BMFF 严格盒边界解析（纯文本伪造与 minor_version 不得误识别为 AVIF）
            const std::string fakeText = "prefix ftyp avif body";
            check(sniffFileFormat(std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(fakeText.data()), fakeText.size())) == FileFormat::Unknown,
                "BMFF 嗅探拒绝纯文本中伪造的 ftyp/avif 字节", "Unknown");
            // 合法 ftyp 盒但 avif 只出现在 minor_version 字段（偏移 12..15），主品牌为 isom
            const std::vector<uint8_t> minorOnly{
                0, 0, 0, 20, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 'a', 'v', 'i', 'f', 'm', 'p', '4', '1'
            };
            check(sniffFileFormat(minorOnly) != FileFormat::Avif,
                "BMFF 嗅探跳过 minor_version，不误判为 AVIF", "non-AVIF");

            // M-16：极小曝光时间不溢出成负分母、UTF-8 截断不劈裂多字节汉字
            Exiv2::ExifData edgeExif;
            edgeExif["Exif.Photo.ExposureTime"] = Exiv2::URationalValue(Exiv2::URational(1, 0x7FFFFFFF));
            std::string longChinese;
            for (int i = 0; i < 60; ++i) longChinese += "汉"; // 180 字节 UTF-8
            edgeExif["Exif.Image.Software"] = longChinese;
            const std::string edgeText = ExifParse::exifDataToString(L"edge-exif.jpg", edgeExif);
            check(edgeText.find("1/-") == std::string::npos &&
                edgeText.find("\xE6\xB1...") == std::string::npos &&
                edgeText.find("\xE6...") == std::string::npos,
                "EXIF 极小曝光时间不负溢出且 100 字节截断保持 UTF-8 码点完整", edgeText);

            // M-17：WebUI 提示词正文含 "parameters" 时不误删字符
            const std::string promptWithWord =
                "custom parameters showcase, high detail\nNegative prompt: lowres\nSteps: 20, Sampler: Euler, CFG scale: 7, Seed: 1";
            const std::string formatted = jark::formatWebUiParameters(promptWithWord);
            check(formatted.find("custom parameters showcase") != std::string::npos,
                "formatWebUiParameters 仅剥离开头前缀，不破坏正文中的 parameters", formatted);

            // M-40：畸形/截断容器安全冒烟（不崩溃、不抛出未捕获异常）
            ImageDatabase smokeDb(false);
            const std::vector<std::pair<std::wstring, std::vector<uint8_t>>> malformed{
                { L"bad.png", { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13 } },
                { L"bad.psd", { '8', 'B', 'P', 'S', 0, 1, 0, 0, 0, 0, 0, 0 } },
                { L"bad.ico", { 0, 0, 1, 0, 1, 0, 16, 16, 0, 0, 1, 0, 32, 0 } },
                { L"bad.icns", { 'i', 'c', 'n', 's', 0, 0, 0, 16, 'i', 'c', '0', '9', 0, 0, 0, 8 } },
                { L"bad.xcf", { 'g', 'i', 'm', 'p', ' ', 'x', 'c', 'f', ' ', 'v', '0', '1', '1', 0 } },
                { L"bad.ase", { 0x10, 0, 0, 0, 0xE0, 0xA5, 1, 0, 16, 0, 16, 0 } },
                { L"bad.blp", { 'B', 'L', 'P', '2', 1, 0, 0, 0, 1, 8, 1, 1, 16, 0, 0, 0 } },
                { L"bad.exr", { 0x76, 0x2F, 0x31, 0x01, 2, 0, 0, 0 } },
            };
            const auto smokeDir = uniqueTempPath(L"JarkViewer-malformed-smoke");
            std::error_code smokeEc;
            std::filesystem::create_directories(smokeDir, smokeEc);
            TempDirCleanup smokeCleanup{ smokeDir, true };
            bool smokeAllSafe = !smokeEc;
            for (const auto& [name, bytes] : malformed) {
                const auto p = smokeDir / name;
                std::ofstream out(p, std::ios::binary);
                out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                out.close();
                auto asset = smokeDb.myLoader(p.wstring());
                if (!ImageDatabase::isDecodeFailed(asset) && !asset.primaryFrame.empty())
                    smokeAllSafe = false;
            }
            check(smokeAllSafe, "畸形/截断多格式容器安全冒烟：全部安全拒绝不崩溃", "");
        }

        report = std::format("---- Exif 自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    std::string runRotationSaveTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        static constexpr int expected[8][4] = {
            { 1, 8, 3, 6 }, { 2, 5, 4, 7 }, { 3, 6, 1, 8 }, { 4, 7, 2, 5 },
            { 5, 4, 7, 2 }, { 6, 1, 8, 3 }, { 7, 2, 5, 4 }, { 8, 3, 6, 1 },
        };
        for (int orientation = 1; orientation <= 8; ++orientation) {
            for (int rotation = 0; rotation < 4; ++rotation) {
                check(ImageDatabase::composeExifOrientation(orientation, rotation) ==
                    expected[orientation - 1][rotation],
                    std::format("EXIF {} 与查看器旋转 {} 合成", orientation, rotation));
            }
        }

        // H-10 回归：EXIF Orientation 5（主对角转置）与 7（副对角转置）像素映射与 HDR 路径完全一致。
        {
            ImageDatabase oriDb(false);
            cv::Mat asymmetric(2, 3, CV_8UC3);
            for (int y = 0; y < 2; ++y)
                for (int x = 0; x < 3; ++x)
                    asymmetric.at<cv::Vec3b>(y, x) = cv::Vec3b(static_cast<uint8_t>(x + 1), static_cast<uint8_t>(y + 1), 100);
            cv::Mat ori5 = asymmetric.clone(), hdr5 = asymmetric.clone();
            oriDb.handleExifOrientation(5, ori5);
            jark::applyExifOrientation(5, hdr5);
            check(ori5.size() == cv::Size(2, 3) &&
                ori5.at<cv::Vec3b>(0, 0) == cv::Vec3b(1, 1, 100) &&
                ori5.at<cv::Vec3b>(2, 0) == cv::Vec3b(3, 1, 100) &&
                ori5.at<cv::Vec3b>(0, 1) == cv::Vec3b(1, 2, 100) &&
                cv::norm(ori5, hdr5, cv::NORM_INF) == 0,
                "EXIF 5（主对角转置）方向与 HDR 路径一致");

            cv::Mat ori7 = asymmetric.clone(), hdr7 = asymmetric.clone();
            oriDb.handleExifOrientation(7, ori7);
            jark::applyExifOrientation(7, hdr7);
            check(ori7.size() == cv::Size(2, 3) &&
                ori7.at<cv::Vec3b>(0, 0) == cv::Vec3b(3, 2, 100) &&
                ori7.at<cv::Vec3b>(2, 0) == cv::Vec3b(1, 2, 100) &&
                ori7.at<cv::Vec3b>(0, 1) == cv::Vec3b(3, 1, 100) &&
                cv::norm(ori7, hdr7, cv::NORM_INF) == 0,
                "EXIF 7（副对角转置）方向与 HDR 路径一致");
        }

        // HEVC encoders may signal a clean-aperture crop when dimensions do not match coding blocks.
        // A 16-pixel multiple keeps this generated HEIF sample free of non-identity clap metadata.
        cv::Mat source(64, 80, CV_8UC3);
        for (int y = 0; y < source.rows; ++y) {
            auto* row = source.ptr<cv::Vec3b>(y);
            for (int x = 0; x < source.cols; ++x)
                row[x] = { static_cast<uint8_t>(x * 3), static_cast<uint8_t>(y * 5),
                    static_cast<uint8_t>((x + y) * 2) };
        }

        const auto orientationOf = [](std::span<const uint8_t> encoded, int& orientation,
            std::string& make) {
            try {
                auto image = Exiv2::ImageFactory::open(encoded.data(), encoded.size());
                if (!image)
                    return false;
                image->readMetadata();
                orientation = 1;
                make.clear();
                for (const auto& tag : image->exifData()) {
                    if (tag.key() == "Exif.Image.Orientation")
                        orientation = static_cast<int>(tag.toInt64());
                    else if (tag.key() == "Exif.Image.Make")
                        make = tag.toString();
                }
                return true;
            }
            catch (...) {
                return false;
            }
        };

        const auto addMake = [](std::span<const uint8_t> encoded, std::vector<uint8_t>& output,
            std::string& error) {
            try {
                auto io = std::make_unique<Exiv2::MemIo>(encoded.data(), encoded.size());
                auto image = Exiv2::ImageFactory::open(std::move(io));
                if (!image) {
                    error = "ImageFactory returned null";
                    return false;
                }
                const auto mode = image->checkMode(Exiv2::mdExif);
                if (mode != Exiv2::amReadWrite) {
                    error = std::format("imageType={} mdExif mode={}", static_cast<int>(image->imageType()),
                        static_cast<int>(mode));
                    return false;
                }
                image->readMetadata();
                image->exifData()["Exif.Image.Make"] = std::string("JarkViewer probe");
                image->writeMetadata();
                auto& result = image->io();
                const size_t size = result.size();
                if (!size || size == SIZE_MAX) {
                    error = std::format("invalid MemIo size {}", size);
                    return false;
                }
                auto* bytes = result.mmap();
                if (!bytes) {
                    error = "MemIo mmap returned null";
                    return false;
                }
                output.assign(bytes, bytes + size);
                if (result.munmap() != 0) {
                    error = "MemIo munmap failed";
                    return false;
                }
                return true;
            }
            catch (const Exiv2::Error& exception) { error = exception.what(); }
            catch (const std::exception& exception) { error = exception.what(); }
            catch (...) {
                error = "unknown exception";
            }
            return false;
        };

        const auto encodeHeif = [&](heif_orientation orientation, std::vector<uint8_t>& output,
            bool includeExif = false) {
            const auto releaseContext = [](heif_context* value) { heif_context_free(value); };
            const auto releaseEncoder = [](heif_encoder* value) { heif_encoder_release(value); };
            const auto releaseImage = [](heif_image* value) { heif_image_release(value); };
            const auto releaseHandle = [](heif_image_handle* value) { heif_image_handle_release(value); };
            std::unique_ptr<heif_context, decltype(releaseContext)> context(heif_context_alloc(), releaseContext);
            if (!context)
                return false;

            heif_encoder* rawEncoder = nullptr;
            if (heif_context_get_encoder_for_format(context.get(), heif_compression_HEVC, &rawEncoder).code)
                return false;
            std::unique_ptr<heif_encoder, decltype(releaseEncoder)> encoder(rawEncoder, releaseEncoder);
            if (heif_encoder_set_lossy_quality(encoder.get(), 90).code)
                return false;

            heif_image* rawImage = nullptr;
            if (heif_image_create(source.cols, source.rows, heif_colorspace_RGB,
                heif_chroma_interleaved_RGB, &rawImage).code)
                return false;
            std::unique_ptr<heif_image, decltype(releaseImage)> image(rawImage, releaseImage);
            if (heif_image_add_plane(image.get(), heif_channel_interleaved,
                source.cols, source.rows, 8).code)
                return false;
            int stride = 0;
            uint8_t* pixels = heif_image_get_plane(image.get(), heif_channel_interleaved, &stride);
            if (!pixels || stride < source.cols * 3)
                return false;
            for (int y = 0; y < source.rows; ++y) {
                const auto* input = source.ptr<cv::Vec3b>(y);
                auto* outputRow = pixels + static_cast<size_t>(y) * stride;
                for (int x = 0; x < source.cols; ++x) {
                    outputRow[x * 3 + 0] = input[x][2];
                    outputRow[x * 3 + 1] = input[x][1];
                    outputRow[x * 3 + 2] = input[x][0];
                }
            }

            heif_encoding_options* rawOptions = nullptr;
            std::unique_ptr<heif_encoding_options, decltype(&heif_encoding_options_free)> options(
                nullptr, heif_encoding_options_free);
            if (orientation != heif_orientation_normal) {
                rawOptions = heif_encoding_options_alloc();
                if (!rawOptions)
                    return false;
                rawOptions->version = 5;
                rawOptions->image_orientation = orientation;
                options.reset(rawOptions);
            }

            heif_image_handle* rawHandle = nullptr;
            if (heif_context_encode_image(context.get(), image.get(), encoder.get(),
                options.get(), &rawHandle).code)
                return false;
            std::unique_ptr<heif_image_handle, decltype(releaseHandle)> handle(rawHandle, releaseHandle);

            if (includeExif) {
                // HEIF Exif item: four-byte offset followed by a tiny little-endian TIFF IFD0
                // containing Make plus an existing Orientation SHORT value.
                std::vector<uint8_t> exif{ 0, 0, 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0 };
                const auto append16 = [&exif](uint16_t value) {
                    exif.push_back(static_cast<uint8_t>(value));
                    exif.push_back(static_cast<uint8_t>(value >> 8));
                };
                const auto append32 = [&exif](uint32_t value) {
                    for (int shift = 0; shift < 32; shift += 8)
                        exif.push_back(static_cast<uint8_t>(value >> shift));
                };
                append16(2); // two IFD0 entries
                append16(0x010f); append16(2); append32(17); append32(38); // Make ASCII at TIFF offset 38
                append16(0x0112); append16(3); append32(1); append16(1); append16(0); // Orientation=1
                append32(0); // no next IFD
                const char make[] = "JarkViewer probe";
                exif.insert(exif.end(), std::begin(make), std::end(make));
                if (heif_context_add_exif_metadata(context.get(), handle.get(), exif.data(),
                    static_cast<int>(exif.size())).code)
                    return false;
            }

            const heif_writer writer{
                1,
                [](heif_context*, const void* data, size_t size, void* userdata) -> heif_error {
                    try {
                        auto& bytes = *static_cast<std::vector<uint8_t>*>(userdata);
                        const auto* begin = static_cast<const uint8_t*>(data);
                        bytes.insert(bytes.end(), begin, begin + size);
                        return heif_error_success;
                    }
                    catch (...) {
                        return { heif_error_Memory_allocation_error, heif_suberror_Unspecified, "allocation failed" };
                    }
                },
            };
            output.clear();
            return heif_context_write(context.get(), const_cast<heif_writer*>(&writer), &output).code == heif_error_Ok &&
                !output.empty();
        };

        const auto testDirectory = uniqueTempPath(L"JarkViewer-rotation-probe");
        std::error_code fileError;
        std::filesystem::create_directories(testDirectory, fileError);
        TempDirCleanup rotationDirCleanup{ testDirectory, true };
        const bool canTestDecode = !fileError;
        check(canTestDecode, "TEMP 方向解码测试目录可创建");
        ScopedValue colorGuard(GlobalVar::settingParameter.enableColorManagement, false);
        ImageDatabase decoder(false);

        std::vector<uint8_t> animatedPng;
        const bool pngEncoded = cv::imencode(".png", source, animatedPng);
        if (pngEncoded) {
            const uint8_t animationControl[] = {
                0, 0, 0, 8, 'a', 'c', 'T', 'L', 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0,
            };
            animatedPng.insert(animatedPng.begin() + 8, std::begin(animationControl), std::end(animationControl));
        }
        check(pngEncoded && !ImageDatabase::isSimpleExifStill(animatedPng),
            "APNG 即使只有一帧也排除方向写入");

        const std::vector<uint8_t> animatedWebp{
            'R', 'I', 'F', 'F', 12, 0, 0, 0, 'W', 'E', 'B', 'P', 'A', 'N', 'I', 'M', 0, 0, 0, 0,
        };
        check(!ImageDatabase::isSimpleExifStill(animatedWebp), "WebP 动画容器排除方向写入");

        for (const char* extension : { ".jpg", ".png", ".webp" }) {
            std::vector<uint8_t> original;
            bool encodedOk = false;
            try {
                encodedOk = cv::imencode(extension, source, original);
            }
            catch (...) {}
            if (!encodedOk || original.empty()) {
                check(false, std::format("{} 测试图片编码", extension));
                continue;
            }

            check(ImageDatabase::isSimpleExifStill(original),
                std::format("{} 静态容器可保存方向", extension));
            if (std::string_view(extension) == ".jpg") {
                auto mpfJpeg = original;
                mpfJpeg.insert(mpfJpeg.end() - 2, { 'M', 'P', 'F', 0 });
                check(!ImageDatabase::isSimpleExifStill(mpfJpeg),
                    "含 MPF 的 JPEG 容器排除方向写入");
            }

            std::vector<uint8_t> withMake;
            std::string metadataError;
            if (!addMake(original, withMake, metadataError)) {
                check(false, std::format("{} 写入测试用原有 EXIF", extension));
                continue;
            }

            cv::Mat originalPixels = cv::imdecode(original, cv::IMREAD_UNCHANGED);
            std::vector<uint8_t> current = std::move(withMake);
            int currentOrientation = 1;
            const int turns[] = { 1, 3, 2, 1 };
            for (const int turn : turns) {
                std::vector<uint8_t> updated;
                const bool ok = ImageDatabase::rewriteExifOrientation(current, turn, updated);
                check(ok && !updated.empty(), std::format("{} 应用旋转 {}", extension, turn));
                if (!ok)
                    break;

                int actualOrientation = 0;
                std::string make;
                const bool metadataOk = orientationOf(updated, actualOrientation, make);
                currentOrientation = ImageDatabase::composeExifOrientation(currentOrientation, turn);
                check(metadataOk && actualOrientation == currentOrientation,
                    std::format("{} EXIF 方向累计为 {}", extension, currentOrientation));
                check(make == "JarkViewer probe",
                    std::format("{} 保留已有 Make 元数据", extension));

                const cv::Mat decoded = cv::imdecode(updated, cv::IMREAD_UNCHANGED);
                check(!originalPixels.empty() && decoded.size() == originalPixels.size() &&
                    decoded.type() == originalPixels.type() && cv::countNonZero(
                        decoded.reshape(1) != originalPixels.reshape(1)) == 0,
                    std::format("{} 只改元数据、不改像素", extension));
                current = std::move(updated);
            }

            if (canTestDecode && currentOrientation == 6 && !originalPixels.empty()) {
                const auto path = testDirectory / (std::string("oriented") + extension);
                check(jarkUtils::writeFileAtomically(path.wstring(), current),
                    std::format("{} 有方向测试文件可原子写入", extension));
                const ImageAsset decoded = decoder.loader(path.wstring());
                cv::Mat expectedPixels;
                cv::rotate(originalPixels, expectedPixels, cv::ROTATE_90_CLOCKWISE);
                check(decoded.format == ImageFormat::Still && decoded.orientation == 6 &&
                    decoded.primaryFrame.size() == expectedPixels.size() &&
                    decoded.primaryFrame.type() == expectedPixels.type() &&
                    cv::countNonZero(decoded.primaryFrame.reshape(1) != expectedPixels.reshape(1)) == 0,
                    std::format("{} 重开时应用 EXIF 方向且不重复旋转", extension));
            }
        }

        std::vector<uint8_t> heifEncoded;
        if (encodeHeif(heif_orientation_normal, heifEncoded, true)) {
            std::unique_ptr<heif_context, decltype(&heif_context_free)> inspectContext(
                heif_context_alloc(), heif_context_free);
            heif_context_read_from_memory_without_copy(inspectContext.get(),
                heifEncoded.data(), heifEncoded.size(), nullptr);
            const int topLevelCount = heif_context_get_number_of_top_level_images(inspectContext.get());
            heif_item_id primaryId = 0;
            heif_context_get_primary_image_ID(inspectContext.get(), &primaryId);
            const int transformCount = heif_item_get_transformation_properties(
                inspectContext.get(), primaryId, nullptr, 0);
            std::vector<heif_property_id> transformIds(static_cast<size_t>((std::max)(transformCount, 0)));
            if (transformCount > 0)
                heif_item_get_transformation_properties(inspectContext.get(), primaryId,
                    transformIds.data(), transformCount);
            heif_image_handle* inspectRawHandle = nullptr;
            heif_context_get_image_handle(inspectContext.get(), primaryId, &inspectRawHandle);
            std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> inspectHandle(
                inspectRawHandle, heif_image_handle_release);
            std::string transformTypes;
            for (const auto property : transformIds) {
                const auto type = heif_item_get_property_type(inspectContext.get(), primaryId, property);
                transformTypes += std::format("{} ", static_cast<int>(type));
                if (type == heif_item_property_type_transform_crop) {
                    int left = 0, top = 0, right = 0, bottom = 0;
                    heif_item_get_property_transform_crop_borders(inspectContext.get(), primaryId, property,
                        heif_image_handle_get_ispe_width(inspectHandle.get()),
                        heif_image_handle_get_ispe_height(inspectHandle.get()),
                        &left, &top, &right, &bottom);
                    transformTypes += std::format("({},{},{},{}) ", left, top, right, bottom);
                }
            }
            const int auxiliaryCount = heif_image_handle_get_number_of_auxiliary_images(inspectHandle.get(), 0);
            report += std::format("[info] HEIF generated sample: top-level={}, transforms={} [{}], auxiliary={}\n",
                topLevelCount, transformCount, transformTypes, auxiliaryCount);
            check(ImageDatabase::isSimpleExifStill(heifEncoded), "HEIF 静态单图可写方向");
            int originalHeifOrientation = 0;
            std::string originalHeifMake;
            check(orientationOf(heifEncoded, originalHeifOrientation, originalHeifMake) &&
                originalHeifOrientation == 1 && originalHeifMake == "JarkViewer probe",
                "HEIF 测试样本含原有 Orientation 与 Make EXIF");
            {
                std::vector<uint8_t> oriented;
                check(ImageDatabase::rewriteExifOrientation(heifEncoded, 3, oriented) && !oriented.empty(),
                    "HEIF 写入 EXIF 方向");
                int orientation = 0;
                std::string make;
                check(orientationOf(oriented, orientation, make) && orientation == 6,
                    "HEIF EXIF Orientation 写入正确");
                check(make == "JarkViewer probe", "HEIF 保留已有 Make 元数据");

                if (!oriented.empty() && canTestDecode) {
                    for (const auto& [extension, label] : {
                        std::pair{ L"heic", "HEIC" }, std::pair{ L"heif", "HEIF" } }) {
                        const auto path = testDirectory / (std::wstring(L"oriented.") + extension);
                        check(jarkUtils::writeFileAtomically(path.wstring(), oriented),
                            std::format("{} 测试文件可原子写入", label));
                        const ImageAsset decoded = decoder.loader(path.wstring());
                        check(decoded.format == ImageFormat::Still && decoded.orientation == 6 &&
                            decoded.primaryFrame.rows == source.cols && decoded.primaryFrame.cols == source.rows,
                            std::format("{} 重开应用 EXIF 方向", label));
                    }
                }
            }

            std::vector<uint8_t> transformed;
            if (encodeHeif(heif_orientation_rotate_90_cw, transformed))
                check(!ImageDatabase::isSimpleExifStill(transformed), "含 irot 的 HEIF 排除 EXIF 写入，避免双重旋转");

            std::vector<uint8_t> heifWithoutExif;
            if (encodeHeif(heif_orientation_normal, heifWithoutExif))
                check(!ImageDatabase::isSimpleExifStill(heifWithoutExif),
                    "缺少可原位更新的 HEIF Orientation 时不进入自动保存");
        }
        else {
            check(false, "本机 libheif HEVC 编码器可生成 HEIF 回归样本");
        }

        const std::vector<uint8_t> invalid{ 1, 2, 3, 4 };
        std::vector<uint8_t> rewritten{ 9 };
        check(!ImageDatabase::rewriteExifOrientation(invalid, 1, rewritten) && rewritten.empty(),
            "损坏输入失败且不产生部分输出");

        report = std::format("---- 旋转保存自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    // 文件列表排序自检：造三个文件，使名称序、修改时间序、大小序互不相同，
    // 逐个排序方式断言顺序，并验证"当前图片"的下标能跟着重排走。
    std::string runSortTest() {
        namespace fs = std::filesystem;

        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, std::string_view name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        const fs::path dir = uniqueTempPath(L"JarkViewer-sort-tests");
        std::error_code ec;
        fs::create_directories(dir, ec);
        TempDirCleanup sortDirCleanup{ dir, true };
        if (ec) {
            report += std::format("无法创建测试目录 {}\n", jarkUtils::wstringToUtf8(dir.wstring()));
            return std::format("---- 排序自检：0 通过, 1 失败 ----\n{}", report);
        }

        // 名称自然序：img1 < img2 < img10；大小降序：img10 > img1 > img2；时间降序：img2 > img10 > img1
        const auto writeFile = [&](const wchar_t* name, size_t bytes, int minutesAgo) {
            const fs::path path = dir / name;
            std::ofstream(path, std::ios::binary).write(std::string(bytes, 'x').data(),
                static_cast<std::streamsize>(bytes));
            fs::last_write_time(path, fs::file_time_type::clock::now() -
                std::chrono::minutes(minutesAgo), ec);
            return path.wstring();
        };

        const std::wstring file1 = writeFile(L"img1.png", 200, 30);
        const std::wstring file2 = writeFile(L"img2.png", 100, 10);
        const std::wstring file10 = writeFile(L"img10.png", 300, 20);

        const auto byName = [](const std::wstring& path) {
            return fs::path(path).filename().wstring();
        };
        // files 顺序与目录枚举无关，这里按固定的初始顺序摆放
        const std::vector<std::wstring> seed{ file1, file2, file10 };

        const auto orderedBy = [&](uint32_t mode, int currentIndex) {
            std::vector<std::wstring> files = seed;
            int index = currentIndex;
            jarkUtils::sortImageFileList(files, mode, index);
            std::wstring order;
            for (const auto& path : files)
                order += byName(path) + L" ";
            return std::pair<std::wstring, int>{ order, index };
        };

        {
            const auto [order, index] = orderedBy(0, 1); // 当前图片 = img2（初始下标 1）
            check(order == L"img1.png img2.png img10.png ", "名称：数字感知自然序");
            check(index == 1, "名称：当前图片下标跟随重排");
        }
        {
            const auto [order, index] = orderedBy(1, 1);
            check(order == L"img2.png img10.png img1.png ", "修改时间：新的在前");
            check(index == 0, "修改时间：当前图片下标跟随重排");
        }
        {
            const auto [order, index] = orderedBy(2, 1);
            check(order == L"img10.png img1.png img2.png ", "文件大小：大的在前");
            check(index == 2, "文件大小：当前图片下标跟随重排");
        }

        report = std::format("---- 排序自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    // 实时频谱自检（纯合成，不需要语料）：频段映射、电平标定、衰减、以及"按播放位置取帧"。
    // 这几条坏掉时界面上只表现为"条在跳"，看不出跳得对不对——尤其"取哪一帧"这一条：
    // 拿解码线程最新算出的那一帧也能跳，但会比听到的声音早一两秒。
    std::string runSpectrumTest() {
        std::string report;
        int passed = 0, failed = 0;
        const auto check = [&](bool ok, const std::string& name) {
            ok ? ++passed : ++failed;
            report += std::format("[{}] {}\n", ok ? "ok" : "FAIL", name);
        };

        constexpr int kRate = 48000;
        constexpr int kBandCount = jark::AudioSpectrumAnalyzer::kDefaultBandCount;
        constexpr double kPi = 3.14159265358979323846;

        // 立体声交错样本：正弦（幅度按满幅的几分之一）与静音
        const auto makeSine = [&](double hz, int milliseconds, double amplitude) {
            const int frames = kRate * milliseconds / 1000;
            std::vector<int16_t> samples(static_cast<size_t>(frames) * 2);
            for (int i = 0; i < frames; ++i) {
                const auto value = static_cast<int16_t>(std::lround(std::sin(2.0 * kPi * hz * i / kRate) * amplitude * 32767.0));
                samples[static_cast<size_t>(i) * 2] = value;
                samples[static_cast<size_t>(i) * 2 + 1] = value;
            }
            return samples;
        };
        const auto makeSilence = [&](int milliseconds) {
            return std::vector<int16_t>(static_cast<size_t>(kRate) * milliseconds / 1000 * 2, 0);
        };
        // 标称频率范围含 hz 的那一段（映射对不对，就看最强段是不是它）
        const auto bandOf = [&](const jark::AudioSpectrumAnalyzer& analyzer, double hz) {
            for (int band = 0; band < analyzer.bandCount(); ++band) {
                double lowHz = 0.0;
                double highHz = 0.0;
                analyzer.bandRangeHz(band, lowHz, highHz);
                if (hz >= lowHz && hz < highHz)
                    return band;
            }
            return analyzer.bandCount() - 1; // 高过最上段：归到最后一段
        };
        const auto strongestBand = [](const std::vector<float>& levels) {
            return static_cast<int>(std::max_element(levels.begin(), levels.end()) - levels.begin());
        };
        const auto inRange = [](const std::vector<float>& levels) {
            return std::all_of(levels.begin(), levels.end(),
                [](float value) { return std::isfinite(value) && value >= 0.0f && value <= 1.0f; });
        };
        // 高频段（上 1/4）与最低三段（40~120Hz）的平均电平：纯单音在两侧都应该几乎是 0。
        // 最低那三段是"直流偏置有没有滤掉"的哨兵——它们挤在同一个 bin 上，最容易被点亮
        const auto highMean = [](const std::vector<float>& levels) {
            const size_t from = levels.size() * 3 / 4;
            double sum = 0.0;
            for (size_t i = from; i < levels.size(); ++i)
                sum += levels[i];
            return levels.size() > from ? sum / static_cast<double>(levels.size() - from) : 0.0;
        };
        const auto lowMean = [](const std::vector<float>& levels) {
            const size_t count = (std::min)(size_t{ 3 }, levels.size());
            double sum = 0.0;
            for (size_t i = 0; i < count; ++i)
                sum += levels[i];
            return count > 0 ? sum / static_cast<double>(count) : 0.0;
        };

        // 1) 442Hz 级别的单音落在哪一段、电平标定对不对（幅度 1/4 ≈ -12dBFS）
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            analyzer.push(makeSine(440.0, 400, 0.25), 0);

            std::vector<float> levels(kBandCount, 0.0f);
            check(analyzer.readAt(300, levels), "喂过样本之后能取到频谱帧");
            check(inRange(levels), "所有频段电平都在 [0,1] 且有限");

            const int expected = bandOf(analyzer, 440.0);
            check(strongestBand(levels) == expected,
                std::format("440Hz 单音的最强段是第 {} 段（含 440Hz），实际第 {} 段", expected, strongestBand(levels)));
            check(levels[expected] > 0.4,
                std::format("单音段电平 {:.2f} > 0.4（幅度 1/4 ≈ -12dBFS）", levels[expected]));
            check(highMean(levels) < 0.2,
                std::format("纯单音在高频段几乎没有能量（上 1/4 平均 {:.2f}）", highMean(levels)));
        }

        // 2) 换成高频单音：最强段要跟着挪（映射在整个频段上都对，不是只在低频段对）
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            analyzer.push(makeSine(8000.0, 400, 0.25), 0);

            std::vector<float> levels(kBandCount, 0.0f);
            analyzer.readAt(300, levels);
            const int expected = bandOf(analyzer, 8000.0);
            check(strongestBand(levels) == expected,
                std::format("8kHz 单音的最强段是第 {} 段（含 8kHz），实际第 {} 段", expected, strongestBand(levels)));
            check(levels[bandOf(analyzer, 440.0)] < 0.3,
                std::format("8kHz 单音在 440Hz 段上很弱（{:.2f}）", levels[bandOf(analyzer, 440.0)]));
            check(inRange(levels), "8kHz 单音的电平仍在 [0,1] 内");
            check(lowMean(levels) < 0.1,
                std::format("8kHz 单音在最低三段上几乎是 0（平均 {:.2f}）", lowMean(levels)));
        }

        // 2b) 带直流偏置的单音：直流必须被高通掉。素材里几十 LSB 的直流偏置会全落进
        //     最低那一两个 bin，而低频那几段挤在同一个 bin 上——不滤掉的话最低几根条
        //     会一直亮着（实测 440Hz 的测试音就带 -50dBFS 的偏置）
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            const auto samples = makeSine(8000.0, 400, 0.25);
            std::vector<int16_t> biased = samples;
            for (auto& sample : biased) {
                const int32_t value = sample + 2000; // ≈ -24dBFS 的直流
                sample = static_cast<int16_t>(std::clamp(value, -32768, 32767));
            }
            analyzer.push(biased, 0);

            std::vector<float> levels(kBandCount, 0.0f);
            analyzer.readAt(300, levels);
            check(lowMean(levels) < 0.1,
                std::format("直流偏置不会把最低几段点亮（平均 {:.2f}）", lowMean(levels)));
            check(strongestBand(levels) == bandOf(analyzer, 8000.0), "带直流偏置时最强段仍是 8kHz");
        }

        // 3) 时间戳取用：同一个分析器里"前半段有声、后半段静音"，按不同播放位置取到不同结果
        //    ——"频谱跟着播放位置走"就是这一条，也是不直接用最新一帧的原因
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            analyzer.push(makeSine(440.0, 400, 0.25), 0);
            analyzer.push(makeSilence(600), 400);

            std::vector<float> levels(kBandCount, 0.0f);
            const int expected = bandOf(analyzer, 440.0);
            analyzer.readAt(200, levels);
            const float duringTone = levels[expected];
            analyzer.readAt(950, levels);
            const float duringSilence = levels[expected];

            check(duringTone > 0.4, std::format("位置 200ms（有声段）取到电平 {:.2f} > 0.4", duringTone));
            check(duringSilence < 0.05,
                std::format("位置 950ms（静音段）取到电平 {:.2f} < 0.05（没有拿旧的那一帧顶替）", duringSilence));
        }

        // 4) 衰减：静音之后要看得见"落下去"，且单调不增（不许反弹）
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            analyzer.push(makeSine(440.0, 400, 0.25), 0);

            std::vector<float> levels(kBandCount, 0.0f);
            const int expected = bandOf(analyzer, 440.0);
            analyzer.readAt(300, levels);
            float previous = levels[expected];

            bool monotonic = true;
            int64_t pts = 400;
            for (int step = 0; step < 12; ++step) {
                analyzer.push(makeSilence(50), pts);
                pts += 50;
                analyzer.readAt(pts - 1, levels);
                if (levels[expected] > previous + 1e-4f)
                    monotonic = false;
                previous = levels[expected];
            }

            check(monotonic, "静音段里电平单调不增（不会反弹）");
            check(previous < 0.05, std::format("静音 600ms 后电平落到 {:.2f} < 0.05", previous));
        }

        // 5) reset：seek 会调它，清掉之后不该再取到旧位置的帧
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            analyzer.push(makeSine(440.0, 400, 0.25), 0);

            std::vector<float> levels(kBandCount, 0.0f);
            check(analyzer.readAt(300, levels), "reset 之前能取到帧");
            analyzer.reset();
            check(!analyzer.readAt(300, levels), "reset 之后取不到帧（旧位置的帧已作废）");
        }

        // 6) H-33 回归：非整毫秒步长长流不累积时间戳漂移（441 样本 @ 48kHz = 9.1875ms）
        {
            jark::AudioSpectrumAnalyzer analyzer(kRate);
            std::vector<int16_t> chunk(441 * 2, 0);
            constexpr int kChunks = 600; // 600 * 9.1875ms = 5512.5ms；旧版截断 9ms 会漂移 112.5ms
            for (int i = 0; i < kChunks; ++i) {
                const int64_t expectedPts = (static_cast<int64_t>(i) * 441 * 1000) / kRate;
                analyzer.push(chunk, expectedPts);
            }
            // 在末尾推一段 440Hz 单音（起点 ~5512ms），验证在 5750ms 能读到声音而非漂移错过
            const int64_t toneStart = (static_cast<int64_t>(kChunks) * 441 * 1000) / kRate;
            analyzer.push(makeSine(440.0, 300, 0.25), toneStart);
            std::vector<float> levels(kBandCount, 0.0f);
            const bool got = analyzer.readAt(toneStart + 250, levels);
            check(got && levels[bandOf(analyzer, 440.0)] > 0.4f,
                std::format("非整毫秒长流 600 批后无时间戳漂移（{}ms 电平 {:.2f}）",
                    toneStart + 250, got ? levels[bandOf(analyzer, 440.0)] : 0.0f));
        }

        // 7) H-34 / M-30 回归：ASS [V4+ Styles] 不污染 [Events]、重叠字幕合并、畸形行不泄漏元数据、SRT 保留普通 '<'
        {
            const auto tmpDir = uniqueTempPath(L"JarkViewer-sub-test");
            std::error_code ec;
            std::filesystem::create_directories(tmpDir, ec);
            TempDirCleanup subCleanup{ tmpDir, true };
            const auto tmpAss = tmpDir / L"test.ass";
            {
                std::ofstream out(tmpAss, std::ios::binary | std::ios::trunc);
                out << "[V4+ Styles]\n"
                    << "Format: Name, Fontname, Fontsize\n"
                    << "Style: Default,Arial,20\n"
                    << "[Events]\n"
                    << "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                    << "Dialogue: 0,0:00:01.00,0:00:05.00,Default,,0,0,0,,LongLine\n"
                    << "Dialogue: 0,0:00:02.00,0:00:03.00,Default,,0,0,0,,ShortLine\n";
            }
            jark::SubtitleTrack::Track track;
            const bool parsed = jark::SubtitleTrack::parseFile(tmpAss, track);
            check(parsed && track.cues.size() == 2 && track.prefixMaxEndMs.size() == 2 &&
                track.prefixMaxEndMs[1] == 5000,
                "ASS 解析区分节区并构建前缀最大结束时间");
            if (parsed) {
                // 使用与 SubtitleTrack::cueAt 相同的前缀最大结束时间扫描验证 2500ms/4000ms 重叠行为
                auto activeAt = [&](int64_t posMs) {
                    std::string merged;
                    auto it = std::upper_bound(track.cues.begin(), track.cues.end(), posMs,
                        [](int64_t t, const jark::SubtitleTrack::Cue& c) { return t < c.startMs; });
                    for (size_t idx = static_cast<size_t>(it - track.cues.begin()); idx > 0; --idx) {
                        const size_t i = idx - 1;
                        if (track.prefixMaxEndMs[i] <= posMs) break;
                        if (track.cues[i].endMs > posMs)
                            merged = merged.empty() ? track.cues[i].text : (track.cues[i].text + "\n" + merged);
                    }
                    return merged;
                };
                const auto at2500 = activeAt(2500);
                const auto at4000 = activeAt(4000);
                check(at2500 == "LongLine\nShortLine" && at4000 == "LongLine",
                    std::format("重叠字幕在 2500ms 合并显示并在短字幕结束后保留长字幕（'{}' / '{}'）", at2500, at4000));
            }

            const auto tmpSrt = tmpDir / L"test.srt";
            {
                std::ofstream out(tmpSrt, std::ios::binary | std::ios::trunc);
                out << "1\n00:00:01,000 --> 00:00:03,000\n<i>Hello</i> x < 5 and <3\n";
            }
            jark::SubtitleTrack::Track srtTrack;
            const bool srtOk = jark::SubtitleTrack::parseFile(tmpSrt, srtTrack);
            check(srtOk && srtTrack.cues.size() == 1 && srtTrack.cues[0].text == "Hello x < 5 and <3",
                std::format("SRT 剥离 HTML 标签同时保留普通小于号与 <3（'{}'）",
                    srtTrack.cues.empty() ? std::string() : srtTrack.cues[0].text));
        }

        report = std::format("---- 频谱自检：{} 通过, {} 失败 ----\n", passed, failed) + report;
        return report;
    }

    std::string runHdrTest(const std::vector<std::wstring>& targets) {
        std::ostringstream out;
        int passed = 0;
        int failed = 0;
        auto check = [&](bool cond, std::string_view name) {
            if (cond) {
                ++passed;
                out << "[PASS] " << name << '\n';
            }
            else {
                ++failed;
                out << "[FAIL] " << name << '\n';
            }
        };

        // 1) Adobe hdrgm XMP 解析与权重/求值
        {
            constexpr std::string_view kSampleXmp =
                "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
                "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                "<rdf:Description rdf:about=\"\" xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" "
                "hdrgm:Version=\"1.0\" hdrgm:GainMapMin=\"0.0\" hdrgm:GainMapMax=\"2.0\" "
                "hdrgm:HDRCapacityMin=\"0.0\" hdrgm:HDRCapacityMax=\"2.0\" "
                "hdrgm:OffsetSDR=\"0.0\" hdrgm:OffsetHDR=\"0.0\"/>"
                "</rdf:RDF></x:xmpmeta>";
            jark::GainMapMetadata meta{};
            check(jark::parseAdobeGainMapXmp(kSampleXmp, meta), "adobe_hdrgm_xmp_attr");
            check(std::abs(meta.computeWeight(1.0f) - 0.0f) < 1e-4f, "gainmap_weight_sdr");
            check(std::abs(meta.computeWeight(2.0f) - 0.5f) < 1e-4f, "gainmap_weight_hdr400");
            check(std::abs(meta.computeWeight(4.0f) - 1.0f) < 1e-4f, "gainmap_weight_full");

            constexpr std::array<float, 9> kId{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
            const auto sdrWhite = jark::evaluateGainMapScRgb({ 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, meta, kId, 1.0f, 2.5f);
            check(std::abs(sdrWhite[0] - 2.5f) < 1e-3f, "gainmap_eval_sdr_matches_white_scale");
            const auto hdr400 = jark::evaluateGainMapScRgb({ 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, meta, kId, 2.0f, 2.5f);
            check(std::abs(hdr400[0] - 5.0f) < 1e-3f, "gainmap_eval_hdr400_boosts_to_400nits");
        }

        // 2) ISO 21496-1 二进制载荷解析
        {
            std::vector<uint8_t> bin;
            auto pushBe16 = [&](uint16_t v) { bin.push_back(uint8_t(v >> 8)); bin.push_back(uint8_t(v)); };
            auto pushBe32 = [&](uint32_t v) {
                bin.push_back(uint8_t(v >> 24)); bin.push_back(uint8_t(v >> 16));
                bin.push_back(uint8_t(v >> 8)); bin.push_back(uint8_t(v));
            };
            pushBe16(0); // minVersion
            pushBe16(0); // writerVersion
            bin.push_back(0x40); // single channel, useBaseColorSpace
            pushBe32(0); pushBe32(1);   // baseHeadroom = 0
            pushBe32(25); pushBe32(10); // altHeadroom = 2.5
            pushBe32(0); pushBe32(1);   // gainMapMin = 0
            pushBe32(25); pushBe32(10); // gainMapMax = 2.5
            pushBe32(1); pushBe32(1);   // gamma = 1.0
            pushBe32(1); pushBe32(64);  // baseOffset
            pushBe32(1); pushBe32(64);  // altOffset
            jark::GainMapMetadata isoMeta{};
            check(jark::parseIso21496GainMap(bin, isoMeta) &&
                std::abs(isoMeta.gainMapMax[0] - 2.5f) < 1e-4f &&
                std::abs(isoMeta.hdrCapacityMax - 2.5f) < 1e-4f, "iso21496_binary_parse");
        }

        // 3) 线性浮点 HDR 识别与 SDR 浮点过滤
        {
            cv::Mat hdrFloat(8, 8, CV_32FC3, cv::Scalar(0.5f, 1.0f, 3.5f));
            auto hdr = jark::tryBuildLinearHdr(hdrFloat);
            check(hdr && hdr->kind == jark::HdrKind::LinearFloat && hdr->isValid(), "linear_float_hdr_detected");
            cv::Mat sdrFloat(8, 8, CV_32FC3, cv::Scalar(0.2f, 0.5f, 1.0f));
            check(!jark::tryBuildLinearHdr(sdrFloat), "linear_float_sdr_ignored");
            constexpr std::array<float, 9> identity{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
            const auto sdr = jark::encodeLinearSdr(sdrFloat, identity);
            check(sdr.at<cv::Vec3b>(0, 0) == cv::Vec3b(124, 188, 255), "linear_sdr_uses_srgb_transfer");

            // H-25 回归：CV_32FC3 含 NaN/Inf 必须被清洗，极端 GainMap gamma 不产生 Inf/NaN。
            cv::Mat dirtyFloat(4, 4, CV_32FC3, cv::Scalar(0.5f, 2.5f, 0.8f));
            dirtyFloat.at<cv::Vec3f>(0, 0) = cv::Vec3f(std::numeric_limits<float>::quiet_NaN(),
                std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity());
            auto cleanedHdr = jark::tryBuildLinearHdr(dirtyFloat);
            bool allFinite = cleanedHdr && cleanedHdr->isValid();
            if (allFinite) {
                const auto px = cleanedHdr->baseImage.at<cv::Vec3f>(0, 0);
                allFinite = std::isfinite(px[0]) && std::isfinite(px[1]) && std::isfinite(px[2]);
            }
            check(allFinite, "linear_float_3ch_nan_inf_sanitized");

            jark::GainMapMetadata extremeMeta{};
            extremeMeta.gamma = { 1e-40f, 0.0f, std::numeric_limits<float>::quiet_NaN() };
            extremeMeta.gainMapMin = { -1e30f, 0.0f, 0.0f };
            extremeMeta.gainMapMax = { 1e30f, 1e30f, 1e30f };
            extremeMeta.hdrCapacityMin = 0.0f;
            extremeMeta.hdrCapacityMax = 1e30f;
            const auto eval = jark::evaluateGainMapScRgb({ 0.5f, 0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f },
                extremeMeta, identity, 4.0f, 2.5f);
            check(std::isfinite(eval[0]) && std::isfinite(eval[1]) && std::isfinite(eval[2]),
                "gainmap_extreme_gamma_and_bounds_finite");
        }

        // 3b) JPEG MPF 32 位偏移/计数回绕防御（C-06）
        {
            const auto makeMpfJpeg = [](const std::vector<uint8_t>& mpfPayload) {
                std::vector<uint8_t> jpg{ 0xFF, 0xD8, 0xFF, 0xE2 };
                const uint16_t segLen = static_cast<uint16_t>(mpfPayload.size() + 2);
                jpg.push_back(static_cast<uint8_t>(segLen >> 8));
                jpg.push_back(static_cast<uint8_t>(segLen & 0xFF));
                jpg.insert(jpg.end(), mpfPayload.begin(), mpfPayload.end());
                jpg.resize(std::max<size_t>(jpg.size(), 140), 0);
                jpg[jpg.size() - 2] = 0xFF;
                jpg[jpg.size() - 1] = 0xD9;
                return jpg;
            };
            const auto appendLe16 = [](std::vector<uint8_t>& v, uint16_t x) {
                v.push_back(static_cast<uint8_t>(x & 0xFF));
                v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
            };
            const auto appendLe32 = [](std::vector<uint8_t>& v, uint32_t x) {
                v.push_back(static_cast<uint8_t>(x & 0xFF));
                v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
                v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
                v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
            };
            const cv::Mat baseImg(8, 8, CV_8UC3, cv::Scalar(128, 128, 128));

            // Case 1: ifdOffset = 0xFFFFFFFE
            std::vector<uint8_t> p1{ 'M', 'P', 'F', 0, 'I', 'I', 42, 0 };
            appendLe32(p1, 0xFFFFFFFEu);
            p1.resize(32, 0);
            check(!jark::tryExtractJpegUltraHdr(makeMpfJpeg(p1), baseImg, 1, {}), "mpf_ifd_offset_wrap_rejected");

            // Case 2: numImages = 0x10000001, mpEntryBytes = 16
            std::vector<uint8_t> p2{ 'M', 'P', 'F', 0, 'I', 'I', 42, 0 };
            appendLe32(p2, 8u);
            appendLe16(p2, 2u);
            appendLe16(p2, 0xB001u); appendLe16(p2, 4u); appendLe32(p2, 1u); appendLe32(p2, 0x10000001u);
            appendLe16(p2, 0xB002u); appendLe16(p2, 7u); appendLe32(p2, 16u); appendLe32(p2, 40u);
            appendLe32(p2, 0u);
            p2.resize(64, 0);
            check(!jark::tryExtractJpegUltraHdr(makeMpfJpeg(p2), baseImg, 1, {}), "mpf_num_images_wrap_rejected");

            // Case 3: mpEntryOffset = 0xFFFFFFE0, mpEntryBytes = 32
            std::vector<uint8_t> p3{ 'M', 'P', 'F', 0, 'I', 'I', 42, 0 };
            appendLe32(p3, 8u);
            appendLe16(p3, 2u);
            appendLe16(p3, 0xB001u); appendLe16(p3, 4u); appendLe32(p3, 1u); appendLe32(p3, 2u);
            appendLe16(p3, 0xB002u); appendLe16(p3, 7u); appendLe32(p3, 32u); appendLe32(p3, 0xFFFFFFE0u);
            appendLe32(p3, 0u);
            p3.resize(64, 0);
            check(!jark::tryExtractJpegUltraHdr(makeMpfJpeg(p3), baseImg, 1, {}), "mpf_entry_offset_wrap_rejected");
        }

        // ST 2084 的 100 / 1000 nit 编码值，与 Windows scRGB 的 80 nit 单位对照。
        {
            const auto matrix = jark::pqColorMatrix(9, 16);
            check(matrix && std::abs((*matrix)[0] - 1.66049f) < 1e-4f &&
                !jark::pqColorMatrix(9, 13), "pq_cicp_rec2020_vs_sdr");
            if (matrix) {
                cv::Mat encoded(1, 3, CV_16UC4);
                encoded.at<cv::Vec4w>(0, 0) = { 33297, 33297, 33297, 65535 };
                encoded.at<cv::Vec4w>(0, 1) = { 49271, 49271, 49271, 65535 };
                encoded.at<cv::Vec4w>(0, 2) = { 49271, 49271, 49271, 32768 };
                auto hdr = jark::tryBuildPqHdr(encoded, *matrix, 65535);
                check(hdr && hdr->isValid() && hdr->kind == jark::HdrKind::Pq &&
                    std::abs(hdr->baseImage.at<cv::Vec4f>(0, 0)[0] - 1.25f) < 0.005f &&
                    std::abs(hdr->baseImage.at<cv::Vec4f>(0, 1)[0] - 12.5f) < 0.015f,
                    "pq_absolute_sc_rgb_100_and_1000_nits");
                if (hdr) {
                    const auto sdr = jark::makeSdrImage(*hdr);
                    const auto full = sdr.at<cv::Vec4b>(0, 1);
                    const auto half = sdr.at<cv::Vec4b>(0, 2);
                    check(std::abs(hdr->baseImage.at<cv::Vec4f>(0, 2)[0] - 6.25f) < 0.01f &&
                        full[0] > sdr.at<cv::Vec4b>(0, 0)[0] && full[0] < 255 &&
                        half[0] == full[0] && half[3] == 128,
                        "pq_sdr_tone_mapping_and_alpha");
                }
            }
        }

        // M-20 / M-24 回归：非连续浮点 ROI + ±Inf/NaN 转 8 位不抛异常不变全黑；Adobe GainMap 省略 GainMapMax 默认 1.0。
        {
            cv::Mat backing(6, 8, CV_32FC3, cv::Scalar(0.5f, 1.0f, 0.25f));
            backing.at<cv::Vec3f>(1, 1) = cv::Vec3f(std::numeric_limits<float>::infinity(),
                -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN());
            cv::Mat roi = backing(cv::Rect(1, 1, 4, 4));
            check(!roi.isContinuous(), "float_roi_non_continuous");
            ImageDatabase::convertMatToCV_8U(roi);
            check(roi.type() == CV_8UC3 && roi.at<cv::Vec3b>(1, 1)[1] == 255 &&
                std::abs(static_cast<int>(roi.at<cv::Vec3b>(1, 1)[0]) - 128) <= 1,
                "convertMatToCV_8U_non_continuous_inf_nan_safe");

            const std::string omittedMaxXmp =
                R"(<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">)"
                R"(<rdf:Description xmlns:hdrgm="http://ns.adobe.com/hdr-gain-map/1.0/" hdrgm:Version="1.0" hdrgm:HDRCapacityMax="1.0"/>)"
                R"(</rdf:RDF></x:xmpmeta>)";
            jark::GainMapMetadata omittedMeta{};
            check(jark::parseAdobeGainMapXmp(omittedMaxXmp, omittedMeta) &&
                std::abs(omittedMeta.gainMapMax[0] - 1.0f) < 1e-4f,
                "adobe_gainmap_omitted_max_defaults_to_1");
        }

        // 可选文件必须解码出 HDR 源，同时交付同方向、同尺寸的 SDR 位图。
        if (!targets.empty()) {
            ImageDatabase db(false);
            for (const auto& target : targets) {
                auto asset = db.loader(target);
                const bool ok = asset.hdrImage && asset.hdrImage->isValid() &&
                    !asset.primaryFrame.empty() && asset.primaryFrame.depth() == CV_8U &&
                    asset.hdrImage->baseImage.size() == asset.primaryFrame.size();
                if (ok) {
                    out << std::format("[FILE] {} primary={}x{} hdr={} gainMap={}x{} levels={} mat00={:.5f}\n",
                        utf8(target), asset.primaryFrame.cols, asset.primaryFrame.rows,
                        asset.hdrImage->description, asset.hdrImage->gainMap.cols, asset.hdrImage->gainMap.rows,
                        asset.hdrImage->displayPyramid.size(), asset.hdrImage->baseToRec709[0]);
                }
                else {
                    out << std::format("[FILE] {} NO_HDR primary={}x{}\n",
                        utf8(target), asset.primaryFrame.cols, asset.primaryFrame.rows);
                }
                check(ok, "file_hdr_decoded");
            }
        }

        out << std::format("SUMMARY passed={} failed={}\n", passed, failed);
        return out.str();
    }

} // namespace

int runDecodeProbe(const std::vector<std::wstring>& argv) {
    // GUI 子系统可附着父控制台，但不能覆盖调用脚本指定的管道/文件/NUL 重定向。
    // 尤其不要把 stderr 重新打开为 CONOUT$：当前预编译 libwebp2 带 WP2_TRACE，
    // 一张图能输出几十 MB 的逐符号诊断，刷控制台的耗时会被误算成解码耗时。
    const HANDLE outputHandle = GetStdHandle(STD_OUTPUT_HANDLE);
    const DWORD outputType = GetFileType(outputHandle);
    DWORD outputMode = 0;
    const bool outputRedirected = outputType == FILE_TYPE_DISK || outputType == FILE_TYPE_PIPE ||
        (outputType == FILE_TYPE_CHAR && !GetConsoleMode(outputHandle, &outputMode));
    if (::AttachConsole(ATTACH_PARENT_PROCESS)) {
        if (!outputRedirected) {
            FILE* stream = nullptr;
            freopen_s(&stream, "CONOUT$", "w", stdout);
        }
        ::SetConsoleOutputCP(CP_UTF8);
    }

    installCrashDumpHandler();

    std::vector<std::wstring> targets;
    std::wstring reportPath = L"decode-probe.txt";
    bool fullExif = false;
    bool audioTest = false;
    bool playbackTest = false;
    bool hardwareTest = false;
    bool videoTest = false;
    bool subtitleDump = false;
    bool subtitleMediaTargets = false;
    std::vector<std::wstring> subtitleMediaPaths;
    bool timelineTest = false;
    bool languageTest = false;
    bool batchTest = false;
    bool batchRegressionTest = false;
    bool backgroundTest = false;
    bool updateTest = false, updateCheck = false;
    int updateSource = -1;
    bool annotateTest = false;
    bool navigationTest = false;
    bool comparisonTest = false;
    bool colorTest = false;
    bool hdrTest = false;
    bool resampleTest = false;
    bool packedImageTest = false;
    bool cacheTest = false;
    bool spectrumTest = false;
    bool thumbnailTest = false;
    bool shellThumbnailTest = false;
    bool vectorTest = false;
    bool sortTest = false;
    bool exifTest = false;
    bool rotationSaveTest = false;
    bool printTest = false;
    int thumbnailWriter = -1;
    std::wstring annotateOutDir;
    jark::BatchOptions batchOptions;
    bool outputFormatGiven = false;

    for (size_t i = 1; i < argv.size(); ++i) {
        if (argv[i] == L"--probe")
            continue;
        if (argv[i] == L"--full") {
            fullExif = true;
            continue;
        }
        if (argv[i] == L"--audio-test") {
            audioTest = true;
            continue;
        }
        if (argv[i] == L"--playback-test") {
            playbackTest = true;
            continue;
        }
        if (argv[i] == L"--hw-test") {
            hardwareTest = true;
            continue;
        }
        if (argv[i] == L"--timeline-test") {
            timelineTest = true;
            continue;
        }
        if (argv[i] == L"--video-test") {
            videoTest = true;
            continue;
        }
        if (argv[i] == L"--subtitle-dump") {
            subtitleDump = true;
            subtitleMediaTargets = false;
            continue;
        }
        if (argv[i] == L"--subtitle-dump-media") {
            subtitleDump = true;
            subtitleMediaTargets = true;
            continue;
        }
        if (argv[i] == L"--lang-test") {
            languageTest = true;
            continue;
        }
        if (argv[i] == L"--batch-test") {
            batchRegressionTest = true;
            continue;
        }
        if (argv[i] == L"--update-test") { updateTest = true; continue; }
        if (argv[i] == L"--update-check") { updateCheck = true; continue; }
        if (argv[i] == L"--update-source" && i + 1 < argv.size()) {
            const auto value = argv[++i];
            if (value != L"0" && value != L"1" && value != L"2") return 2;
            updateSource = ::_wtoi(value.c_str());
            continue;
        }
        if (argv[i] == L"--background-test") {
            backgroundTest = true;
            continue;
        }
        if (argv[i] == L"--batch") {
            batchTest = true;
            continue;
        }
        if (argv[i] == L"--navigation-test") {
            navigationTest = true;
            continue;
        }
        if (argv[i] == L"--compare-test") {
            comparisonTest = true;
            continue;
        }
        if (argv[i] == L"--color-test") {
            colorTest = true;
            continue;
        }
        if (argv[i] == L"--hdr-test") {
            hdrTest = true;
            continue;
        }
        if (argv[i] == L"--resample-test") {
            resampleTest = true;
            continue;
        }
        if (argv[i] == L"--packed-image-test") {
            packedImageTest = true;
            continue;
        }
        if (argv[i] == L"--cache-test") {
            cacheTest = true;
            continue;
        }
        if (argv[i] == L"--spectrum-test") {
            spectrumTest = true;
            continue;
        }
        if (argv[i] == L"--svg-test") {
            vectorTest = true;
            continue;
        }
        if (argv[i] == L"--sort-test") {
            sortTest = true;
            continue;
        }
        if (argv[i] == L"--exif-test") {
            exifTest = true;
            continue;
        }
        if (argv[i] == L"--rotation-save-test") {
            rotationSaveTest = true;
            continue;
        }
        if (argv[i] == L"--print-test") {
            printTest = true;
            continue;
        }
        if (argv[i] == L"--thumbnail-writer" && i + 1 < argv.size()) {
            thumbnailWriter = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--thumbnail-test") {
            thumbnailTest = true;
            continue;
        }
        if (argv[i] == L"--shell-thumbnail") {
            shellThumbnailTest = true;
            continue;
        }
        if (argv[i] == L"--annotate") {
            annotateTest = true;
            continue;
        }
        if (argv[i] == L"--annotate-out" && i + 1 < argv.size()) {
            annotateOutDir = argv[++i];
            continue;
        }
        if (argv[i] == L"--out-dir" && i + 1 < argv.size()) {
            batchOptions.outputDirectory = argv[++i];
            continue;
        }
        if (argv[i] == L"--to" && i + 1 < argv.size()) {
            batchOptions.outputExtension = argv[++i];
            outputFormatGiven = true;
            continue;
        }
        if (argv[i] == L"--export-video") {
            batchOptions.task = jark::BatchTask::ExportVideo;
            batchOptions.outputExtension.clear();
            continue;
        }
        if (argv[i] == L"--scale-percent" && i + 1 < argv.size()) {
            batchOptions.task = jark::BatchTask::Scale;
            batchOptions.scaleMode = jark::ScaleMode::Percent;
            batchOptions.scalePercent = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--scale-width" && i + 1 < argv.size()) {
            batchOptions.task = jark::BatchTask::Scale;
            batchOptions.scaleMode = jark::ScaleMode::Width;
            batchOptions.scaleWidth = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--scale-height" && i + 1 < argv.size()) {
            batchOptions.task = jark::BatchTask::Scale;
            batchOptions.scaleMode = jark::ScaleMode::Height;
            batchOptions.scaleHeight = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--scale-size" && i + 1 < argv.size()) {
            const std::wstring value = argv[++i];
            const size_t separator = value.find_first_of(L"xX*");
            if (separator != std::wstring::npos) {
                batchOptions.task = jark::BatchTask::Scale;
                batchOptions.scaleMode = jark::ScaleMode::Stretch;
                batchOptions.scaleWidth = ::_wtoi(value.substr(0, separator).c_str());
                batchOptions.scaleHeight = ::_wtoi(value.substr(separator + 1).c_str());
            }
            continue;
        }
        if (argv[i] == L"--max-edge" && i + 1 < argv.size()) {
            batchOptions.task = jark::BatchTask::Scale;
            batchOptions.scaleMode = jark::ScaleMode::LongEdge;
            batchOptions.scaleMaxEdge = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--scale-algo" && i + 1 < argv.size()) {
            batchOptions.scaleAlgorithm = static_cast<jark::ScaleAlgorithm>(
                std::clamp(::_wtoi(argv[++i].c_str()), 0, 5));
            continue;
        }
        if (argv[i] == L"--quality" && i + 1 < argv.size()) {
            batchOptions.jpegQuality = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--rotate" && i + 1 < argv.size()) {
            batchOptions.task = jark::BatchTask::Rotate;
            batchOptions.rotationDegrees = ::_wtoi(argv[++i].c_str());
            continue;
        }
        if (argv[i] == L"--flip-h") {
            batchOptions.task = jark::BatchTask::Rotate;
            batchOptions.flipHorizontal = true;
            continue;
        }
        if (argv[i] == L"--flip-v") {
            batchOptions.task = jark::BatchTask::Rotate;
            batchOptions.flipVertical = true;
            continue;
        }
        if (argv[i] == L"--gray") {
            batchOptions.applyAdjustments = true;
            batchOptions.colorMode = 1;
            continue;
        }
        if (argv[i] == L"--invert") {
            batchOptions.applyAdjustments = true;
            batchOptions.invertColors = true;
            continue;
        }
        if (argv[i] == L"--rename") {
            batchOptions.task = jark::BatchTask::Rename;
            if (i + 1 < argv.size() && argv[i + 1].starts_with(L"--") == false) {
                batchOptions.renamePrefix = argv[++i];
            }
            continue;
        }
        if (argv[i] == L"--overwrite") {
            batchOptions.overwrite = true;
            continue;
        }
        if (argv[i] == L"--out" && i + 1 < argv.size()) {
            reportPath = argv[++i];
            continue;
        }
        (subtitleMediaTargets ? subtitleMediaPaths : targets).push_back(argv[i]);
    }

    // 合成类自检不需要输入文件（用合成底图/纯逻辑断言），用真实图片只是额外输出可视化结果
    if (targets.empty() && !updateTest && !updateCheck && !backgroundTest && !batchRegressionTest && !annotateTest &&
        !languageTest && !navigationTest && !comparisonTest && !colorTest && !hdrTest && !resampleTest &&
        !packedImageTest && !spectrumTest &&
        !thumbnailTest && !vectorTest && !sortTest && !exifTest && !rotationSaveTest && !printTest && !cacheTest &&
        !subtitleDump && thumbnailWriter < 0) {
        std::println("usage: JarkViewer.exe --probe <file> [<file>...] [--out <report>]");
        return 2;
    }

    std::ofstream report(reportPath, std::ios::binary | std::ios::trunc);
    auto emit = [&](std::string_view line) {
        std::println("{}", line);
        if (report.is_open())
            report.write(line.data(), static_cast<std::streamsize>(line.size())) << '\n';
    };

    if (updateTest) {
        const auto text = runUpdateTests();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (updateCheck) {
        bool ok = false;
        emit(runUpdateCheck(::appVersionCode, updateSource, ok));
        return ok ? 0 : 1;
    }
    if (backgroundTest) {
        if (batchOptions.outputDirectory.empty()) {
            emit("[FAIL] --background-test requires --out-dir");
            return 2;
        }
        std::ostringstream output;
        const bool ok = runBackgroundTests(output, batchOptions.outputDirectory);
        emit(output.str());
        return ok ? 0 : 1;
    }
    if (navigationTest) {
        const auto text = runNavigationTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (comparisonTest) {
        const auto text = runComparisonTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (colorTest) {
        const auto text = runColorTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (hdrTest) {
        const auto text = runHdrTest(targets);
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (resampleTest) {
        const auto text = runResampleTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (packedImageTest) {
        const auto text = runPackedImageTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (cacheTest) {
        const auto text = runCacheTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (spectrumTest) {
        const auto text = runSpectrumTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (vectorTest) {
        const auto text = runVectorTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (sortTest) {
        const auto text = runSortTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (exifTest) {
        const auto text = runExifTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (rotationSaveTest) {
        const auto text = runRotationSaveTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (printTest) {
        const auto text = PrintWindow::runBitmapTests();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }
    if (thumbnailTest || shellThumbnailTest || thumbnailWriter >= 0) {
        if (shellThumbnailTest && targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --shell-thumbnail <file...> [--out-dir <dir>] [--out <report>]");
            return 2;
        }
        // probe 在 GUI 设置初始化前运行，明确使用独立随机临时目录，不迁移或清理用户缓存。
        const bool ephemeralDir = batchOptions.outputDirectory.empty();
        const std::filesystem::path directory = ephemeralDir
            ? uniqueTempPath(L"JarkViewer-thumbnail-tests")
            : std::filesystem::path(batchOptions.outputDirectory);
        std::filesystem::create_directories(directory);
        TempDirCleanup thumbDirCleanup{ directory, ephemeralDir };
        std::ostringstream output;
        bool ok = true;
        if (thumbnailWriter >= 0)
            ok = !batchOptions.outputDirectory.empty() && runThumbnailCacheWriter(output, directory, thumbnailWriter);
        else if (thumbnailTest)
            ok = runThumbnailCacheTests(output, directory);
        else {
            size_t index = 0;
            for (const auto& path : targets)
                ok = probeShellThumbnail(path, directory / std::format(L"shell-{}.png", index++), output) && ok;
        }
        emit(output.str());
        return ok ? 0 : 1;
    }

    if (languageTest) {
        const auto text = runLanguageTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (annotateTest) {
        const auto text = runAnnotateTest(targets, annotateOutDir);
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (batchRegressionTest) {
        const auto text = runBatchRegressionTest();
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (batchTest) {
        if (targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --batch <file...> [--out-dir 目录] [--to 格式] [--quality N] [--rotate 90|180|270] [--flip-h|--flip-v] [--gray] [--invert] [--rename 前缀] [--overwrite]\n"
                "       缩放: [--scale-percent N | --scale-width N | --scale-height N | --scale-size 宽x高 | --max-edge N] [--scale-algo 0..5]\n"
                "       提取实况原视频: --export-video（保留 MP4/MOV 等原格式，不转码）");
            return 2;
        }
        // 缩放任务不指定 --to 时保持原格式（与界面一致）
        if (!outputFormatGiven && batchOptions.task == jark::BatchTask::Scale)
            batchOptions.outputExtension.clear();

        bool ok = false;
        const auto text = runBatchTest(targets, batchOptions, ok);
        emit(text);
        return ok ? 0 : 1;
    }

    if (audioTest) {
        if (targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --audio-test <media-file> [--out <report>]");
            return 2;
        }
        const auto text = runAudioTest(targets.front());
        emit(text);
        return text.find("比值") != std::string::npos && text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (playbackTest) {
        if (targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --playback-test <media-file...> [--out <report>]");
            return 2;
        }
        const auto text = runPlaybackTest(targets);
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (hardwareTest) {
        if (targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --hw-test <media-file...> [--out <report>]");
            return 2;
        }
        const auto text = runHardwareTest(targets);
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (timelineTest) {
        if (targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --timeline-test <media-file...> [--out <report>]");
            return 2;
        }
        const auto text = runTimelineTest(targets);
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (videoTest) {
        if (targets.empty()) {
            std::println("usage: JarkViewer.exe --probe --video-test <media-file...> [--out <report>]");
            return 2;
        }
        const auto text = runVideoTest(targets);
        emit(text);
        return text.find("FAIL") == std::string::npos ? 0 : 1;
    }

    if (subtitleDump) {
        if (targets.empty() && subtitleMediaPaths.empty()) {
            std::println("usage: JarkViewer.exe --probe --subtitle-dump <subtitle-file...> --subtitle-dump-media <video-file...> --out <report>");
            return 2;
        }
        std::string text;
        const auto appendTrack = [&](size_t trackIndex, bool selected,
            const jark::SubtitleTrack::Track& track) {
            text += std::format("TRACK\t{}\t{}\t{}\t{}\n",
                trackIndex, selected ? 1 : 0, track.name, track.cues.size());
            for (const auto& cue : track.cues) {
                std::string cueText = cue.text;
                std::replace(cueText.begin(), cueText.end(), '\t', ' ');
                std::string escaped;
                escaped.reserve(cueText.size());
                for (char ch : cueText) {
                    if (ch == '\n') escaped += "\\n";
                    else if (ch != '\r') escaped.push_back(ch);
                }
                text += std::format("CUE\t{}\t{}\t{}\t{}\n",
                    trackIndex, cue.startMs, cue.endMs, escaped);
            }
        };
        for (const auto& path : targets) {
            jark::SubtitleTrack::Track track;
            const bool parsed = jark::SubtitleTrack::parseFile(std::filesystem::path(path), track);
            text += std::format("FILE\t{}\n", utf8(path));
            if (!parsed) {
                text += "ERROR\tNo displayable cues parsed\nEND\t0\n";
                continue;
            }
            appendTrack(0, true, track);
            text += std::format("END\t{}\n", track.cues.size());
        }
        for (const auto& path : subtitleMediaPaths) {
            text += std::format("FILE\t{}\n", utf8(path));
            jark::SubtitleTrack subtitles;
            subtitles.load(std::filesystem::path(path));
            while (subtitles.isLoading())
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto tracks = subtitles.tracks();
            if (tracks.empty()) {
                text += "ERROR\tNo embedded or matching sidecar subtitles\nEND\t0\n";
                continue;
            }
            for (size_t i = 0; i < tracks.size(); ++i)
                appendTrack(i, static_cast<int>(i) == subtitles.selected(), tracks[i]);
            text += std::format("END\t{}\n", tracks.size());
        }
        emit(text);
        return text.find("ERROR\t") == std::string::npos ? 0 : 1;
    }

    ImageDatabase imageDatabase;
    size_t okCount = 0;
    size_t failCount = 0;

    for (const auto& target : targets) {
        const auto result = probeOne(imageDatabase, target);
        const bool filled = result.decodeOk;
        filled ? ++okCount : ++failCount;

        std::string status = filled
            ? std::format("[{:>8}]", result.kind)
            : std::string("[  FAILED]");

        auto line = std::format("{} sniff={:<8} {}x{} frames={} ori={} {}ms exif={}B",
            status,
            fileFormatName(result.sniffed),
            result.width,
            result.height,
            result.frameCount,
            result.orientation,
            static_cast<int>(result.elapsedMs),
            result.exifBytes);

        if (filled && result.frameCount > 1)
            line += std::format(" total={}ms", result.frameDurationMs);
        if (result.placeholder != PlaceholderKind::None)
            line += std::format(" placeholder={}", placeholderName(result.placeholder));

        line += " | " + utf8(target);
        if (fullExif) {
            for (const auto& exifLine : std::views::split(result.exifText, '\n'))
                line += std::format("\n            | {:.{}}", std::string_view(exifLine), 200);
        }
        else if (!result.firstExifLine.empty()) {
            line += std::format("\n            | {}", result.firstExifLine);
        }

        // 矢量图：模拟若干缩放级别，验证按需光栅化的目标分辨率与耗时
        if (filled && !result.vectorReport.empty())
            line += result.vectorReport;
        if (!result.mediaReport.empty())
            line += result.mediaReport;

        emit(line);
    }

    emit(std::format("---- {} ok, {} failed, {} total ----", okCount, failCount, targets.size()));
    return failCount == 0 ? 0 : 1;
}

} // namespace jark
