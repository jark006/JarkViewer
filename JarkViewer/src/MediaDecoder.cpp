#include "MediaDecoder.h"

#include "Localization.h"
#include "MappedFileReader.h"
#include "jarkUtils.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <dxgi1_2.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace jark {
namespace {

    constexpr int kIoBufferSize = 4096;
    constexpr size_t kMaxVideoFrameBytes = 128ull << 20; // 单帧 128MiB 上限（可容纳 8K BGR24，阻断 20000x16000 恶意帧 OOM）
    constexpr int kMaxSoftVideoEdge = 8192;
    constexpr int kMaxAudioSamplesPerChunk = 1 << 18;    // 单批样本上限（约 5 秒 48kHz 立体声）

    // 视频硬件解码只用 D3D11VA：Win10/11 的标准接口，NVIDIA/AMD/Intel 通用，静态库里
    // h264/hevc/av1/vp9/mpeg2/vc1/wmv3 都有对应的硬解器；DXVA2/NVDEC/QSV/AMF 各有各的坑，
    // GPU 播放与 CPU 提帧共用此后端，避免维护多套设备和回退策略。
    constexpr AVHWDeviceType kHwDeviceType = AV_HWDEVICE_TYPE_D3D11VA;

    // 禁止解复用器通过子协议（如 HLS/DASH/concat/MOV dref）主动打开外部网络或任意本地文件。
    int denyExternalIoOpen(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) {
        return AVERROR(EPERM);
    }

    std::string ffmpegError(int errorCode) {
        char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
        return av_make_error_string(buffer, sizeof(buffer), errorCode);
    }

    struct AvMallocDeleter {
        void operator()(void* ptr) const { av_free(ptr); }
    };

    // avio_alloc_context 接收缓冲区所有权；释放时需先释放其内部缓冲区
    struct AvioContextDeleter {
        void operator()(AVIOContext* ctx) const {
            if (ctx) {
                av_freep(&ctx->buffer);
                avio_context_free(&ctx);
            }
        }
    };

    struct FormatContextDeleter {
        void operator()(AVFormatContext* ctx) const {
            if (ctx)
                avformat_close_input(&ctx);
        }
    };

    struct CodecContextDeleter {
        void operator()(AVCodecContext* ctx) const {
            if (ctx)
                avcodec_free_context(&ctx);
        }
    };

    struct FrameDeleter {
        void operator()(AVFrame* frame) const {
            if (frame)
                av_frame_free(&frame);
        }
    };

    struct PacketDeleter {
        void operator()(AVPacket* packet) const {
            if (packet)
                av_packet_free(&packet);
        }
    };

    struct SwsContextDeleter {
        void operator()(SwsContext* ctx) const {
            if (ctx)
                sws_freeContext(ctx);
        }
    };

    struct SwrContextDeleter {
        void operator()(SwrContext* ctx) const {
            if (ctx)
                swr_free(&ctx);
        }
    };

    struct HwDeviceDeleter {
        void operator()(AVBufferRef* ref) const {
            if (ref)
                av_buffer_unref(&ref);
        }
    };

    using FormatContextPtr = std::unique_ptr<AVFormatContext, FormatContextDeleter>;
    using CodecContextPtr = std::unique_ptr<AVCodecContext, CodecContextDeleter>;
    using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;
    using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;
    using AvioContextPtr = std::unique_ptr<AVIOContext, AvioContextDeleter>;
    using HwDevicePtr = std::unique_ptr<AVBufferRef, HwDeviceDeleter>;

    // 进程内共享的 D3D11VA 设备：一个进程里同时可能有多个 MediaDecoder（播放器的视频/音频两路、
    // 预读线程、缩略图后台解码线程），每开一个就 D3D11CreateDevice 一次既慢又白占显存。
    // 设备本身带锁（AVD3D11VADeviceContext 的 lock/unlock 由 ffmpeg 内部设成互斥量，保护的正是
    // device_context 与它内部那张回读用的暂存纹理），多个解码线程共用一个设备是它支持的用法。
    AVBufferRef* acquireSharedHwDevice() {
        static std::mutex mutex;
        static AVBufferRef* shared = nullptr;
        static bool failureLogged = false;

        const std::lock_guard<std::mutex> lock(mutex);
        if (shared)
            return av_buffer_ref(shared);

        // 只缓存成功、不缓存失败：远程桌面重连、驱动复位之后还能自己恢复
        // （每开一个视频多试一次 D3D11CreateDevice，没有显卡的机器上是几毫秒的事）
        const int result = av_hwdevice_ctx_create(&shared, kHwDeviceType, nullptr, nullptr, 0);
        if (result < 0) {
            shared = nullptr;
            if (!failureLogged) {   // 日志只打一次，免得批量开视频时刷屏
                failureLogged = true;
                JARK_LOG("D3D11VA 设备不可用（{}），视频一律软件解码", ffmpegError(result));
            }
            return nullptr;
        }
        // 分发的是引用：调用方各持自己的一份、析构时各自 unref；
        // 共享器里那一份故意不释放，随进程退出一起回收（少一处静态析构顺序的坑）
        return av_buffer_ref(shared);
    }

    AVBufferRef* createRenderHwDevice(ID3D11Device* device) {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
        DXGI_ADAPTER_DESC1 description{};
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter.As(&adapter1)) &&
            SUCCEEDED(adapter1->GetDesc1(&description)) &&
            (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            // WARP 有 D3D11 接口但没有视频硬解能力；不能悄悄借用本机另一块显卡。
            JARK_LOG("D3D11VA 跳过：WARP/software adapter，仅使用 CPU 视频解码");
            return nullptr;
        }
        AVBufferRef* reference = av_hwdevice_ctx_alloc(kHwDeviceType);
        if (!reference)
            return nullptr;
        auto* context = reinterpret_cast<AVHWDeviceContext*>(reference->data);
        auto* d3d = static_cast<AVD3D11VADeviceContext*>(context->hwctx);
        // FFmpeg 释放 context 时会 Release；窗口设备与帧池各持独立引用。
        device->AddRef();
        d3d->device = device;
        const int result = av_hwdevice_ctx_init(reference);
        if (result < 0) {
            JARK_LOG("渲染设备初始化 D3D11VA 失败，回退软件解码: {}", ffmpegError(result));
            av_buffer_unref(&reference);
            return nullptr;
        }
        // FFmpeg 自动建立 recursive mutex 保护视频上下文；窗口创建设备时同时开启
        // ID3D10Multithread，保护 UI 与解码线程共用的 immediate context。
        return reference;
    }

    // 设置允许优先尝试硬解；显式强制软解的调用仍优先于持久设置。
    bool hardwareDecodeAllowed(const MediaDecoder::VideoDecodeMode mode) {
        if (mode == MediaDecoder::VideoDecodeMode::SoftwareOnly)
            return false;
        return GlobalVar::settingParameter.allowVideoHardwareDecode;
    }

    // "J 格式"（yuvj*）的语义就是全范围（JPEG/PC range）：libswscale 自己也是这么认的
    // （swscale 内部的 handle_jpeg()）。硬解回读出来的帧是 NV12/P010，这个语义在回读时
    // 丢掉了（实测 cpuFrame 的 color_range 变成 UNSPECIFIED），必须手工补，
    // 否则全范围片源会被按有限范围解释、整幅发灰（iPhone 拍的 yuvj420p 实测平均差 10 个色阶）。
    bool isFullRangeFormat(AVPixelFormat format) {
        switch (format) {
        case AV_PIX_FMT_YUVJ420P:
        case AV_PIX_FMT_YUVJ422P:
        case AV_PIX_FMT_YUVJ440P:
        case AV_PIX_FMT_YUVJ444P:
        case AV_PIX_FMT_YUVJ411P:
            return true;
        default:
            return false;
        }
    }

    // 该解码器有没有 D3D11VA 的 HW_DEVICE_CTX 档。只认这一种挂法：HW_FRAMES_CTX 要自己建帧池，
    // 对"解完还得回读成 cv::Mat"的用法没有意义。没有的（vp8/mpeg4…）就该老老实实软解。
    const AVCodecHWConfig* findD3D11VAConfig(const AVCodec* codec) {
        for (int index = 0;; ++index) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(codec, index);
            if (!config)
                return nullptr;
            if (config->device_type == kHwDeviceType &&
                (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                return config;
        }
    }

    // 自定义 AVIO：直接在内存缓冲区上读取
    struct BufferContext {
        const uint8_t* data = nullptr;
        size_t size = 0;
        size_t offset = 0;
    };

    size_t id3PrefixedWaveOffset(std::span<const uint8_t> data) {
        size_t offset = 0;
        while (data.size() - offset >= 10 && std::memcmp(data.data() + offset, "ID3", 3) == 0) {
            const auto tag = data.subspan(offset);
            if (tag[3] < 2 || tag[3] > 4 || tag[4] == 0xFF ||
                ((tag[6] | tag[7] | tag[8] | tag[9]) & 0x80))
                return 0;
            const size_t payload = (static_cast<size_t>(tag[6]) << 21) |
                (static_cast<size_t>(tag[7]) << 14) | (static_cast<size_t>(tag[8]) << 7) | tag[9];
            const size_t length = 10 + payload + ((tag[3] == 4 && (tag[5] & 0x10)) ? 10 : 0);
            if (length > tag.size())
                return 0;
            offset += length;
        }
        // 只为确实跟着 WAVE 容器的完整标签启用兼容处理，普通 MP3 保留 ID3/APIC。
        if (offset == 0 || data.size() - offset < 12)
            return 0;
        const auto wave = data.subspan(offset);
        const bool riff = std::memcmp(wave.data(), "RIFF", 4) == 0 ||
            std::memcmp(wave.data(), "RIFX", 4) == 0 || std::memcmp(wave.data(), "RF64", 4) == 0;
        return riff && std::memcmp(wave.data() + 8, "WAVE", 4) == 0 ? offset : 0;
    }

    int ioReadPacket(void* opaque, uint8_t* buffer, int bufferSize) {
        auto* context = static_cast<BufferContext*>(opaque);
        if (!context || !buffer || bufferSize <= 0 || context->offset > context->size)
            return AVERROR(EINVAL);

        const size_t remaining = context->size - context->offset;
        const size_t toCopy = (std::min)(static_cast<size_t>(bufferSize), remaining);
        if (toCopy == 0)
            return AVERROR_EOF;

        if (!safeMappedCopy(buffer, context->data + context->offset, toCopy))
            return AVERROR(EIO);
        context->offset += toCopy;
        return static_cast<int>(toCopy);
    }

    int64_t ioSeek(void* opaque, int64_t offset, int whence) {
        auto* context = static_cast<BufferContext*>(opaque);
        if (!context)
            return AVERROR(EINVAL);

        const int64_t size = static_cast<int64_t>(context->size);
        const int64_t current = static_cast<int64_t>(context->offset);

        if (whence == AVSEEK_SIZE)
            return size;

        const int baseWhence = whence & ~AVSEEK_FORCE;
        int64_t target = 0;
        if (baseWhence == SEEK_SET) {
            if (offset < 0 || offset > size)
                return AVERROR(EINVAL);
            target = offset;
        }
        else if (baseWhence == SEEK_CUR) {
            if (offset < 0) {
                if (offset < -current)
                    return AVERROR(EINVAL);
            }
            else if (offset > size - current) {
                return AVERROR(EINVAL);
            }
            target = current + offset;
        }
        else if (baseWhence == SEEK_END) {
            if (offset > 0 || offset < -size)
                return AVERROR(EINVAL);
            target = size + offset;
        }
        else {
            return AVERROR(EINVAL);
        }

        context->offset = static_cast<size_t>(target);
        return target;
    }

    int rotationFromStream(const AVStream* stream) {
        if (!stream || !stream->codecpar)
            return 0;

        for (int i = 0; i < stream->codecpar->nb_coded_side_data; ++i) {
            const auto& sd = stream->codecpar->coded_side_data[i];
            if (sd.type != AV_PKT_DATA_DISPLAYMATRIX)
                continue;
            if (!sd.data || sd.size < 9u * sizeof(int32_t))
                continue;

            const double angle = av_display_rotation_get(
                reinterpret_cast<const int32_t*>(sd.data));
            if (!std::isfinite(angle))
                continue;

            // 就近四舍五入到 90° 的倍数，避免向零截断把 -0.6° 变成 270°、89° 变成 0°。
            const double normalized = std::fmod(-angle, 360.0);
            const double positive = normalized < 0.0 ? normalized + 360.0 : normalized;
            const int quadrant = static_cast<int>(std::llround(positive / 90.0)) & 3;
            return quadrant * 90;
        }
        return 0;
    }

} // namespace

struct MediaDecoder::Impl {
    BufferContext bufferContext;
    AvioContextPtr avioContext;
    FormatContextPtr formatContext;
    CodecContextPtr videoCodec;
    CodecContextPtr audioCodec;
    int videoStreamIndex = -1;
    int audioStreamIndex = -1;

    // —— 视频硬件解码（D3D11VA）状态，见 openStream() / switchVideoToSoftwareDecode() ——
    HwDevicePtr hwDevice;                            // 进程内共享设备的本实例引用
    AVPixelFormat hwPixelFormat = AV_PIX_FMT_NONE;   // 本次打开要挑的硬解像素格式（get_format 用）
    bool hardwareSupported = false;                  // 该编码器声明了 D3D11VA 的 HW_DEVICE_CTX 配置
    bool hardwareRequested = false;                  // 挂上设备并打开了，运行期回退只做一次就是靠它
    bool hardwareDeclined = false;                   // 挂上了设备，但解码器为这一档内容放弃了硬解
    bool hardwareDecoding = false;                   // 真的解出过硬解帧
    bool hardwareFallback = false;                   // 试过硬解但运行期回退到了软解
    int64_t decodedVideoFrames = 0;                  // 收到过的视频帧数（含被丢掉的，用于判断"一帧都没有"）
    bool deliveredVideoFrame = false;                // 已对外交出过视频帧：之后不许再回退重来
    bool gpuOutput = false;
    int64_t gpuDeliveredFrames = 0;
    int64_t cpuDeliveredFrames = 0;
    int64_t hardwareReadbackFrames = 0;

    FramePtr decodeFrame{ av_frame_alloc() };
    FramePtr cpuFrame{ av_frame_alloc() };           // 硬解帧回读到内存后的落脚处
    FramePtr rgbFrame{ av_frame_alloc() };
    PacketPtr packet{ av_packet_alloc() };

    std::unique_ptr<SwsContext, SwsContextDeleter> swsContext;
    int swsSrcWidth = 0;
    int swsSrcHeight = 0;
    int swsDstWidth = 0;
    int swsDstHeight = 0;
    int swsSrcFormat = -1;
    bool swsSrcFullRange = false;   // 源是全范围（J 格式）：要在 sws 上下文上手工声明
    int swsSrcColorSpace = -1;

    std::unique_ptr<SwrContext, SwrContextDeleter> swrContext;
    int swrInputRate = 0;
    int swrInputChannels = 0;
    int swrInputFormat = -1;

    std::unique_ptr<uint8_t, AvMallocDeleter> videoBuffer;

    bool demuxEof = false;
    bool videoFlushSent = false;
    bool audioFlushSent = false;
    int64_t skipBeforeMs = -1;   // 精确落点：早于它的视频帧不回读、不转换、直接丢
    std::optional<int64_t> lastAudioPtsMs;
    std::optional<int64_t> nextAudioPtsMs;

    // 打开一路解码器：视频那一路按需优先挂 D3D11VA 硬解，其余一律软解
    CodecContextPtr openStream(int streamIndex, bool enableHardware);

    // 运行期回退：硬解一帧都解不出来时，把视频这一路换成软件解码重开
    bool switchVideoToSoftwareDecode();

    // avcodec 的 get_format 回调（挑硬解像素格式），context->opaque 指回本对象
    static AVPixelFormat selectHardwareFormat(AVCodecContext* context, const enum AVPixelFormat* formats);
};

MediaDecoder::MediaDecoder() : impl_(std::make_unique<Impl>()) {}

MediaDecoder::~MediaDecoder() {
    if (impl_->videoStreamIndex >= 0)
        JARK_LOG("media video path: gpu_frames={} cpu_frames={} hw_readbacks={} backend={}",
            impl_->gpuDeliveredFrames, impl_->cpuDeliveredFrames, impl_->hardwareReadbackFrames,
            impl_->hardwareDecoding ? "d3d11va" : "software");
}

// avcodec 的 get_format 回调。挑硬解格式；挑不中就在这个上下文里继续软解
// （挑不中的两种情况：解码器判断这一档内容不支持硬解，比如 H.264 4:4:4；或者硬解格式
// 初始化失败后回调被重新调用）。
//
// 回调契约只允许返回 formats 里的某个格式或 AV_PIX_FMT_NONE，**别顺手返回 formats[0]**：
// 清单里硬件格式排在前面、软件格式排在最后（libavcodec 就是这么摆的——avctx->sw_pix_fmt
// 取的就是最后那个），返回第一个等于让它去初始化一个我们没配过的硬解档（DXVA2_VLD、
// VULKAN…），只会换来一串错误日志再被剔掉重试。照 ffmpeg 自己那份 get_format 的做法：
// 往后走，遇到第一个**没有 HWACCEL 标志**的格式就用它。
AVPixelFormat MediaDecoder::Impl::selectHardwareFormat(AVCodecContext* context, const enum AVPixelFormat* formats) {
    auto* self = static_cast<Impl*>(context->opaque);
    if (self) {
        for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
            if (*format == self->hwPixelFormat)
                return *format;
        }
        // 走到这儿是"编码器有硬解档、但这一档内容它不肯用硬解"。只有上下文里**真挂着设备**
        // 才算——没挂上设备（将来有人把挂设备那一步改坏了）不算"解码器回绝"，
        // 得让自检（--probe --hw-test）把它当异常报出来
        if (context->hw_device_ctx)
            self->hardwareDeclined = true;
    }

    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(*format);
        if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL))
            return *format;
    }
    return AV_PIX_FMT_NONE;   // 一个软件格式都没有：只能失败（调用方据此回退软解重开）
}

// 打开一路解码器：视频那一路 enableHardware 为真时**先试硬解**（D3D11VA），
// 设备不可用 / 编码器没声明 D3D11VA（vp8、mpeg4…）/ 挂上设备后打不开，都退回同一编码器的软解。
// 两条路解出来的是同一套 YUV 帧，后面的缩放与旋转完全一致（`--probe --hw-test` 盯着这件事）。
CodecContextPtr MediaDecoder::Impl::openStream(int streamIndex, bool enableHardware) {
    if (streamIndex < 0)
        return nullptr;

    AVStream* stream = formatContext->streams[streamIndex];
    const AVCodec* softwareCodec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!softwareCodec) {
        JARK_LOG("no decoder for codec id {}", static_cast<int>(stream->codecpar->codec_id));
        return nullptr;
    }
    const AVCodec* codec = softwareCodec;
    // FFmpeg 默认 AV1 可能优先 libdav1d（没有 D3D11VA）。原生 av1 解码器
    // 能走硬解，但未必能软解，因此失败后仍使用默认软件解码器。
    if (enableHardware && stream->codecpar->codec_id == AV_CODEC_ID_AV1) {
        const AVCodec* nativeAv1 = avcodec_find_decoder_by_name("av1");
        if (nativeAv1 && findD3D11VAConfig(nativeAv1))
            codec = nativeAv1;
    }

    const auto fillParameters = [&](AVCodecContext* context) {
        const int copied = avcodec_parameters_to_context(context, stream->codecpar);
        if (copied < 0)
            JARK_LOG("avcodec_parameters_to_context failed: {}", ffmpegError(copied));
        return copied >= 0;
    };

    // 1) 硬件优先。"这个编码器有没有 D3D11VA 档"与"这回要不要用"是两件事，一律先问清楚——
    //    自检要靠它区分"本来就没这个能力"与"有能力却没挂上"。音频那一路没有硬解档，不查。
    const bool isVideoStream = streamIndex == videoStreamIndex;
    const AVCodecHWConfig* hwConfig = isVideoStream ? findD3D11VAConfig(codec) : nullptr;
    const bool useHardware = enableHardware && hwConfig && hwDevice;
    if (isVideoStream) {
        hardwareSupported = hwConfig != nullptr;
        hardwareRequested = useHardware;
        hardwareDecoding = false;
    }

    if (useHardware) {
        CodecContextPtr context(avcodec_alloc_context3(codec));
        if (context && fillParameters(context.get())) {
            context->opaque = this;
            context->get_format = &Impl::selectHardwareFormat;
            context->hw_device_ctx = av_buffer_ref(hwDevice.get());
            hwPixelFormat = hwConfig->pix_fmt;
            // 硬解这一段必须单线程，**别**沿用下面软解的 8（更别留给"自动"，那会按 CPU 核数
            // 开出十几条帧线程）。FFmpeg 允许帧线程与 hwaccel 并存，但 d3d11va 的 hwaccel
            // 没有 HWACCEL_CAP_THREAD_SAFE，所有帧线程要抢同一把锁串行跑；而每条线程各有一份
            // 子上下文、各自建一个硬解帧池（池大小还随线程数线性上涨），4K 上能吃掉好几 GB 显存，
            // 还会引入"每线程多一帧"的解码延迟——和精确 seek 落点、拖动预览只交一帧的语义直接打架。
            // 硬解本来就是 GPU 内部流水，单线程喂它不会掉吞吐
            context->thread_count = 1;
            // GPU 队列会保留六帧，再加当前画面和 UI 交接中的一帧。旧 CPU 路径
            // 立即 unref，不需要这部分；没有额外 surface 时大 DPB 片源会耗尽帧池。
            if (gpuOutput)
                context->extra_hw_frames = 8;
            const int opened = context->hw_device_ctx
                ? avcodec_open2(context.get(), codec, nullptr) : AVERROR(ENOMEM);
            if (opened >= 0)
                return context;

            // 硬解这一趟没成：运行期回退也没意义了（没有硬解可退），直接落到下面那条路
            hardwareRequested = false;
            JARK_LOG("D3D11VA 硬解打不开，改用软件解码: {} {}", codec->name, ffmpegError(opened));
        }
        hwPixelFormat = AV_PIX_FMT_NONE;   // 别让后面那一趟还惦记着硬解格式
    }

    // 2) 软件解码：原生硬解专用 codec 失败后必须恢复默认的软件实现。
    CodecContextPtr context(avcodec_alloc_context3(softwareCodec));
    if (!context)
        return nullptr;

    if (!fillParameters(context.get()))
        return nullptr;

    context->thread_count = 8;
    if (const int opened = avcodec_open2(context.get(), softwareCodec, nullptr); opened < 0) {
        // 别在这里静默失败：帧线程上下文初始化出错时 avcodec_open2 会返回错误，
        // 少了这行日志就只能看到"没有可用的解码器"，看不出原因
        JARK_LOG("avcodec_open2({}) failed: {}", softwareCodec->name, ffmpegError(opened));
        return nullptr;
    }

    return context;
}

// 运行期回退：硬解挂上了、却一帧都解不出来。驱动不支持这一档 profile/分辨率时就是这种表现——
// avcodec_open2 照样成功，之后每一帧的 DecoderBeginFrame 都失败。把视频这一路换成软解重开。
// 只允许在**还没对外交出过视频帧**时做：已经送出去的帧收不回来，半路重来会让播放端拿到重复的
// 时间戳（那比一次回退失败更糟）。音频不算在内：见下。
bool MediaDecoder::Impl::switchVideoToSoftwareDecode() {
    // （"只挡视频帧"是有意的：真正播给用户听的都是各自独立的 VideoOnly / AudioOnly 实例，
    //   视频那一路本来就不会产出音频；会同时拿到声画的是取实况首帧、预解帧、--probe 这类
    //   Both 实例，它们只要视频帧，回退时重复吐一小段音频没有任何影响。）
    if (!hardwareRequested || !hwDevice || videoStreamIndex < 0 || deliveredVideoFrame)
        return false;

    // 先落标记：软解也打不开时不再反复重试（一次回退不成就一路软解跑到底）
    hardwareRequested = false;
    hardwareFallback = true;
    hardwareDecoding = false;

    CodecContextPtr software = openStream(videoStreamIndex, false);
    if (!software) {
        JARK_LOG("硬解解不出画面，软件解码器也打不开，视频这一路放弃");
        return false;
    }

    videoCodec = std::move(software);
    // sws 缓存按像素格式判等（硬解回读是 nv12/p010、软解是 yuv420p），格式一变它自己会重建；
    // 这里只要把上一帧回读的落脚处清掉，别让它继续持有一块没人用的内存
    if (cpuFrame)
        av_frame_unref(cpuFrame.get());

    JARK_LOG("硬解解不出画面，视频解码已回退软件解码");
    return true;
}

// 硬解解不出来时换成软件解码、解复用器与两个解码器一起退回落点重来。
// 退到 **skipBeforeMs**（精确落点那条线）而不是 0：之前若有过精确 seek，播放端还在
// 等着落在那个位置，回到 0 一路丢上去也能对，但要白解一大段。skipBeforeMs 为 -1
// （没在等落点，就是普通开播/拖动预览）才退回文件开头。
// 必须由持有本解码器的那一个线程调用（与 seek 同一份约束）。
bool MediaDecoder::fallbackToSoftwareDecode() {
    if (!impl_->switchVideoToSoftwareDecode())
        return false;

    const int64_t rewindMs = impl_->skipBeforeMs >= 0 ? impl_->skipBeforeMs : 0;
    return seek(rewindMs);
}

std::unique_ptr<MediaDecoder> MediaDecoder::open(std::span<const uint8_t> data, StreamFilter filter,
    VideoDecodeMode videoDecode, ID3D11Device* outputDevice, int selectedAudioStreamIndex) {
    if (data.empty() || data.size() > static_cast<size_t>((std::numeric_limits<int64_t>::max)()))
        return nullptr;

    auto decoder = std::unique_ptr<MediaDecoder>(new MediaDecoder());
    auto& impl = *decoder->impl_;
    if (!impl.decodeFrame || !impl.cpuFrame || !impl.rgbFrame || !impl.packet)
        return nullptr;
    impl.gpuOutput = outputDevice != nullptr;

    impl.bufferContext = BufferContext{ data.data(), data.size(), 0 };

    auto avioBuffer = static_cast<uint8_t*>(av_malloc(kIoBufferSize));
    if (!avioBuffer)
        return nullptr;

    AVIOContext* rawAvio = avio_alloc_context(
        avioBuffer, kIoBufferSize, 0, &impl.bufferContext, ioReadPacket, nullptr, ioSeek);
    if (!rawAvio) {
        av_free(avioBuffer);
        return nullptr;
    }
    impl.avioContext.reset(rawAvio);

    AVFormatContext* rawContext = avformat_alloc_context();
    if (!rawContext)
        return nullptr;

    rawContext->pb = impl.avioContext.get();
    rawContext->flags |= AVFMT_FLAG_CUSTOM_IO;
    rawContext->io_open = denyExternalIoOpen;

    // 部分下载器把 ID3v2 标签放在 WAVE 前，扩展名仍是 mp3。内置 WAV 解复用器
    // 无法自行越过它；保持原 AVIO 坐标，仅在打开时跳到经过边界验证的 RIFF 头，
    // 后续精确 seek 仍使用完整文件偏移，不复制或改写用户文件。
    const size_t waveOffset = id3PrefixedWaveOffset(data);
    rawContext->skip_initial_bytes = static_cast<int64_t>(waveOffset);
    const AVInputFormat* inputFormat = waveOffset ? av_find_input_format("wav") : nullptr;
    if (waveOffset)
        JARK_LOG("media compatibility: ID3-prefixed WAVE, header offset={}", waveOffset);
    const int openResult = avformat_open_input(&rawContext, "", inputFormat, nullptr);
    if (openResult < 0) {
        JARK_LOG("avformat_open_input failed: {}", ffmpegError(openResult));
        avformat_free_context(rawContext);
        return nullptr;
    }
    impl.formatContext.reset(rawContext);

    // Matroska/WebM 的 Segment Duration 从 Segment 的零点计，已包含首包前的偏移。
    // 要在流探测补出估算时长前记录头部值，避免把估算的媒体跨度当成绝对终点。
    const int64_t segmentEndUs = std::strcmp(rawContext->iformat->name, "matroska,webm") == 0
        ? rawContext->duration : AV_NOPTS_VALUE;

    if (avformat_find_stream_info(impl.formatContext.get(), nullptr) < 0) {
        JARK_LOG("avformat_find_stream_info failed");
        return nullptr;
    }

    impl.videoStreamIndex = av_find_best_stream(impl.formatContext.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    impl.audioStreamIndex = av_find_best_stream(impl.formatContext.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    for (unsigned i = 0; i < impl.formatContext->nb_streams; ++i) {
        const AVStream* stream = impl.formatContext->streams[i];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        MediaInfo::AudioStream audioStream;
        audioStream.streamIndex = static_cast<int>(i);
        audioStream.isDefault = (stream->disposition & AV_DISPOSITION_DEFAULT) != 0;
        if (const AVDictionaryEntry* entry = av_dict_get(stream->metadata, "language", nullptr, 0))
            audioStream.language = entry->value;
        if (const AVDictionaryEntry* entry = av_dict_get(stream->metadata, "title", nullptr, 0))
            audioStream.title = entry->value;
        if (const char* name = avcodec_get_name(stream->codecpar->codec_id))
            audioStream.codec = name;
        audioStream.channels = stream->codecpar->ch_layout.nb_channels;
        decoder->info_.audioStreams.push_back(std::move(audioStream));
    }
    if (selectedAudioStreamIndex >= 0) {
        const bool isAudioStream = std::any_of(decoder->info_.audioStreams.begin(), decoder->info_.audioStreams.end(),
            [selectedAudioStreamIndex](const MediaInfo::AudioStream& stream) {
                return stream.streamIndex == selectedAudioStreamIndex;
            });
        if (isAudioStream)
            impl.audioStreamIndex = selectedAudioStreamIndex;
    }
    decoder->info_.selectedAudioStreamIndex = impl.audioStreamIndex;

    // FFmpeg 把 APIC/FLAC/M4A 封面也列为 video。它只有一帧，不能参与播放、EOF 或
    // seek 落位，否则音乐会隐藏条带、关闭频谱，并等待一个永远不会到达的落点帧。
    if (impl.videoStreamIndex >= 0 &&
        (impl.formatContext->streams[impl.videoStreamIndex]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        impl.videoStreamIndex = -1;
        for (unsigned i = 0; i < impl.formatContext->nb_streams; ++i) {
            const AVStream* stream = impl.formatContext->streams[i];
            if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                !(stream->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
                const int candidate = av_find_best_stream(impl.formatContext.get(), AVMEDIA_TYPE_VIDEO,
                    static_cast<int>(i), -1, nullptr, 0);
                if (candidate >= 0) {
                    impl.videoStreamIndex = candidate;
                    break;
                }
            }
        }
    }
    // 仅无真实视频流（纯音频）时提取封面，并限制体积 <= 32 MiB，防止畸形封面撑爆内存或有视频时白拷。
    if (filter == StreamFilter::Both && impl.videoStreamIndex < 0) {
        constexpr int kMaxCoverBytes = 32 << 20;
        for (unsigned i = 0; i < impl.formatContext->nb_streams; ++i) {
            const AVStream* stream = impl.formatContext->streams[i];
            const AVPacket& cover = stream->attached_pic;
            if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
                cover.data && cover.size > 0 && cover.size <= kMaxCoverBytes) {
                decoder->info_.coverImageData.assign(cover.data, cover.data + cover.size);
                break;
            }
        }
    }

    // 先确定两路共同的有效起点，再应用 StreamFilter；两个解码器必须得到同一条
    // 原始时间轴。缺少流起点时沿用容器起点，封面/字幕不参与判断共同前导空段。
    std::optional<int64_t> mediaStartUs;
    int64_t streamEndUs = 0;
    for (const int index : { impl.videoStreamIndex, impl.audioStreamIndex }) {
        if (index < 0)
            continue;
        const AVStream* stream = impl.formatContext->streams[index];
        const int64_t startUs = stream->start_time != AV_NOPTS_VALUE
            ? av_rescale_q(stream->start_time, stream->time_base, AVRational{ 1, AV_TIME_BASE })
            : impl.formatContext->start_time != AV_NOPTS_VALUE ? impl.formatContext->start_time : 0;
        mediaStartUs = mediaStartUs ? (std::min)(*mediaStartUs, startUs) : startUs;
        if (index == impl.videoStreamIndex)
            decoder->info_.videoStartTimeMs = av_rescale(startUs, 1, 1000);
        if (stream->duration > 0) {
            const int64_t spanUs = av_rescale_q(stream->duration, stream->time_base, AVRational{ 1, AV_TIME_BASE });
            if (spanUs > 0) {
                const int64_t end = startUs > 0 && spanUs > (std::numeric_limits<int64_t>::max)() - startUs
                    ? (std::numeric_limits<int64_t>::max)() : startUs + spanUs;
                streamEndUs = (std::max)(streamEndUs, end);
            }
        }
    }
    decoder->info_.startTimeMs = (std::max)(int64_t{ 0 }, mediaStartUs.value_or(0) / 1000);

    // 按过滤条件把不要的那一路当作"没有"：不打开它的解码器，readNext 里也就不会
    // 把它的包送去解码（解复用仍要按文件顺序读过去，只是不花钱解码）
    if (filter == StreamFilter::VideoOnly)
        impl.audioStreamIndex = -1;
    else if (filter == StreamFilter::AudioOnly)
        impl.videoStreamIndex = -1;

    // 视频这一路按需取一份共享的硬解设备（音频没有 D3D11VA 这一档，永远软解；
    // 纯音频文件连设备都不该去要——那是几十 MB 驱动内存加一次初始化，白花的）
    if (impl.videoStreamIndex >= 0 && hardwareDecodeAllowed(videoDecode))
        impl.hwDevice.reset(outputDevice ? createRenderHwDevice(outputDevice) : acquireSharedHwDevice());

    impl.videoCodec = impl.openStream(impl.videoStreamIndex, impl.hwDevice != nullptr);
    impl.audioCodec = impl.openStream(impl.audioStreamIndex, false);

    if (impl.videoStreamIndex >= 0 && !impl.videoCodec) {
        JARK_LOG("no usable video decoder, ignoring video stream");
        impl.videoStreamIndex = -1;
    }
    if (impl.audioStreamIndex >= 0 && !impl.audioCodec) {
        JARK_LOG("no usable audio decoder, ignoring audio stream");
        impl.audioStreamIndex = -1;
    }
    decoder->info_.selectedAudioStreamIndex = impl.audioStreamIndex;
    if (impl.videoStreamIndex < 0 && impl.audioStreamIndex < 0)
        return nullptr;

    auto& info = decoder->info_;
    if (impl.videoStreamIndex >= 0) {
        AVStream* stream = impl.formatContext->streams[impl.videoStreamIndex];
        AVCodecContext* codec = impl.videoCodec.get();

        info.hasVideo = codec->width > 0 && codec->height > 0;
        info.width = codec->width;
        info.height = codec->height;
        info.rotationDegrees = rotationFromStream(stream);
        const auto validFps = [](AVRational r) noexcept -> double {
            if (r.num <= 0 || r.den <= 0)
                return 0.0;
            const double fps = av_q2d(r);
            return (std::isfinite(fps) && fps > 0.0 && fps <= 1000.0) ? fps : 0.0;
        };
        info.frameRate = validFps(stream->avg_frame_rate);
        if (info.frameRate <= 0.0)
            info.frameRate = validFps(stream->r_frame_rate);
        if (const char* name = avcodec_get_name(stream->codecpar->codec_id))
            info.videoCodec = name;
    }

    if (impl.audioStreamIndex >= 0) {
        AVStream* stream = impl.formatContext->streams[impl.audioStreamIndex];
        AVCodecContext* codec = impl.audioCodec.get();
        info.hasAudio = true;
        info.audioSampleRate = codec->sample_rate;
        info.audioChannels = codec->ch_layout.nb_channels;
        if (const char* name = avcodec_get_name(stream->codecpar->codec_id))
            info.audioCodec = name;
        info.audioBitRate = (std::max)(int64_t{ 0 },
            stream->codecpar->bit_rate > 0 ? stream->codecpar->bit_rate : codec->bit_rate);
    }

    // 容器名与总码率（信息面板用；解复用器名形如 "mov,mp4,m4a,3gp,3g2,mj2"，够一眼看出封装）
    if (impl.formatContext->iformat && impl.formatContext->iformat->name)
        info.formatName = impl.formatContext->iformat->name;
    info.bitRate = (std::max)(int64_t{ 0 }, impl.formatContext->bit_rate);

    // 容器给出的跨度要换算成进度条和 EOF 共用的原始 PTS 上界。
    int64_t endUs = streamEndUs;
    if (segmentEndUs > 0) {
        endUs = segmentEndUs;
    }
    else if (impl.formatContext->duration > 0) {
        const int64_t startUs = impl.formatContext->start_time != AV_NOPTS_VALUE
            ? impl.formatContext->start_time : mediaStartUs.value_or(0);
        endUs = startUs > 0 && impl.formatContext->duration > (std::numeric_limits<int64_t>::max)() - startUs
            ? (std::numeric_limits<int64_t>::max)() : impl.formatContext->duration + startUs;
    }
    if (endUs / 1000 > info.startTimeMs)
        info.durationMs = endUs / 1000;

    // 日志里的解码方式以"设备真的挂上了"为准：真硬解还要等 readNext 出帧才算数
    // （挂上设备后 get_format 仍可能退回软件格式），这里给的是打开这一步的结果
    const char* const videoDecodeName = impl.videoCodec && impl.videoCodec->hw_device_ctx
        ? "硬解(d3d11va)" : "软件";

    JARK_LOG("media opened: video={} 编码 {}x{} 显示 {}x{} rot={} fps={:.2f} 解码={} | audio={} {}Hz {}ch | duration={}ms",
        info.hasVideo, info.width, info.height, info.displayWidth(), info.displayHeight(),
        info.rotationDegrees, info.frameRate, videoDecodeName,
        info.hasAudio, info.audioSampleRate, info.audioChannels, info.durationMs);

    return decoder;
}

bool MediaDecoder::readNext(Chunk& chunk) {
    auto& impl = *impl_;

    while (true) {
        // 1) 先取出解码器内部已缓存的视频帧
        if (impl.videoCodec) {
            const int result = avcodec_receive_frame(impl.videoCodec.get(), impl.decodeFrame.get());
            if (result == 0) {
                // selectHardwareFormat 拒绝硬解（如 10-bit/4:4:4）后，当前仍处于 thread_count=1 的硬解上下文；
                // 在尚未对外交付帧前立即切至多线程软解，避免高分辨率 10-bit/4:4:4 长期退化为单核软解。
                if (impl.hardwareDeclined && impl.hardwareRequested && !impl.deliveredVideoFrame &&
                    !impl.decodeFrame->hw_frames_ctx) {
                    av_frame_unref(impl.decodeFrame.get());
                    if (fallbackToSoftwareDecode())
                        continue;
                    continue;
                }
                ++impl.decodedVideoFrames;
                const AVFrame* frame = impl.decodeFrame.get();

                // 丢帧的几条路都要把两个帧松掉：decodeFrame 是解码器交出来的，
                // cpuFrame 是硬解帧回读的落脚处（软解那一路它一直是空的）
                const auto dropFrame = [&impl] {
                    av_frame_unref(impl.decodeFrame.get());
                    av_frame_unref(impl.cpuFrame.get());
                };

                // 时间戳要在转换之前算：早于目标的帧连回读/缩放/拷贝都不做（见 setSkipBeforeMs）
                const AVRational videoTimeBase = impl.formatContext->streams[impl.videoStreamIndex]->time_base;
                const int64_t framePts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                    ? frame->best_effort_timestamp : frame->pts;
                const int64_t framePtsMs = framePts == AV_NOPTS_VALUE ? 0
                    : av_rescale_q(framePts, videoTimeBase, AVRational{ 1, 1000 });

                if (impl.skipBeforeMs >= 0 && framePtsMs < impl.skipBeforeMs) {
                    dropFrame();
                    continue;
                }

                // 这一路实际喂给 sws 的像素格式是不是全范围（J 格式）。硬解回读出来的是
                // NV12/P010，范围内涵在回读时丢了，只能问 avctx->sw_pix_fmt——那是"软解会用"
                // 的那个格式，也正是 sws 判断范围的依据，两条路的范围解释由此保持一致
                const AVColorRange sourceRange = frame->color_range != AVCOL_RANGE_UNSPECIFIED
                    ? frame->color_range : impl.videoCodec->color_range;
                const bool sourceFullRange = sourceRange == AVCOL_RANGE_JPEG ||
                    (sourceRange == AVCOL_RANGE_UNSPECIFIED && isFullRangeFormat(frame->hw_frames_ctx
                    ? impl.videoCodec->sw_pix_fmt
                    : static_cast<AVPixelFormat>(frame->format)));

                const AVColorSpace sourceColorSpace = frame->colorspace != AVCOL_SPC_UNSPECIFIED
                    ? frame->colorspace : impl.videoCodec->colorspace;

                if (impl.gpuOutput && frame->hw_frames_ctx && frame->format == AV_PIX_FMT_D3D11) {
                    AVFrame* retained = av_frame_clone(frame);
                    if (!retained) {
                        JARK_LOG("无法保留 GPU 视频帧引用");
                        dropFrame();
                        continue;
                    }
                    chunk = Chunk{};
                    chunk.type = Chunk::Type::Video;
                    chunk.ptsMs = framePtsMs;
                    auto& gpu = chunk.gpuVideo;
                    gpu.owner = std::shared_ptr<void>(retained, [](void* pointer) {
                        AVFrame* ownedFrame = static_cast<AVFrame*>(pointer);
                        av_frame_free(&ownedFrame);
                    });
                    gpu.texture = reinterpret_cast<ID3D11Texture2D*>(retained->data[0]);
                    gpu.arraySlice = static_cast<UINT>(reinterpret_cast<intptr_t>(retained->data[1]));
                    gpu.width = retained->width;
                    gpu.height = retained->height;
                    gpu.rotationDegrees = info_.rotationDegrees;
                    gpu.fullRange = sourceFullRange;
                    gpu.colorSpace = static_cast<int>(sourceColorSpace);
                    impl.hardwareDecoding = true;
                    if (++impl.gpuDeliveredFrames == 1)
                        JARK_LOG("media render: GPU direct d3d11va {}x{} rotation={} range={} matrix={}",
                            gpu.width, gpu.height, gpu.rotationDegrees, gpu.fullRange, gpu.colorSpace);
                    dropFrame();
                    impl.deliveredVideoFrame = true;
                    return true;
                }

                // 硬解帧先回读到内存（NV12/P010），之后的缩放、旋转、clone 与软解那条路完全一致。
                // 回读排在丢帧判定之后：精确 seek 要从关键帧向前解上百帧，那些帧不值得白花一次拷贝
                if (frame->hw_frames_ctx) {
                    av_frame_unref(impl.cpuFrame.get());
                    const int transferResult = av_hwframe_transfer_data(impl.cpuFrame.get(), frame, 0);
                    if (transferResult < 0) {
                        JARK_LOG("硬解帧回读到内存失败: {}", ffmpegError(transferResult));
                        dropFrame();
                        // "驱动解不了这个流"的另一种表现。还没交出过数据的话就换软解从起点
                        // 重来；已经交出过数据的话这次回退不会生效，这一帧只能丢掉
                        fallbackToSoftwareDecode();
                        continue;
                    }
                    impl.hardwareDecoding = true;
                    ++impl.hardwareReadbackFrames;
                    frame = impl.cpuFrame.get();
                }

                const int srcWidth = frame->width > 0 ? frame->width : info_.width;
                const int srcHeight = frame->height > 0 ? frame->height : info_.height;
                if (srcWidth <= 0 || srcHeight <= 0) {
                    dropFrame();
                    continue;
                }

                int dstWidth = srcWidth;
                int dstHeight = srcHeight;
                const int longEdge = (std::max)(srcWidth, srcHeight);
                const int edgeCap = impl.gpuOutput ? kMaxSoftVideoEdge : kMaxVideoEdge;
                if (longEdge > edgeCap) {
                    const double scale = static_cast<double>(edgeCap) / longEdge;
                    dstWidth = (std::max)(1, static_cast<int>(std::lround(srcWidth * scale)));
                    dstHeight = (std::max)(1, static_cast<int>(std::lround(srcHeight * scale)));
                }
                // 防止恶意超宽/高帧在软解路径触发数百 MB ~ GiB 级分配：超预算时按面积等比缩小。
                const uint64_t bgrBytes = static_cast<uint64_t>(dstWidth) * static_cast<uint64_t>(dstHeight) * 3ULL;
                if (bgrBytes > kMaxVideoFrameBytes) {
                    const double scale = std::sqrt(static_cast<double>(kMaxVideoFrameBytes) / static_cast<double>(bgrBytes));
                    dstWidth = (std::max)(1, static_cast<int>(std::floor(dstWidth * scale)));
                    dstHeight = (std::max)(1, static_cast<int>(std::floor(dstHeight * scale)));
                }

                const bool needNewContext = !impl.swsContext ||
                    impl.swsSrcWidth != srcWidth || impl.swsSrcHeight != srcHeight ||
                    impl.swsDstWidth != dstWidth || impl.swsDstHeight != dstHeight ||
                    impl.swsSrcFormat != frame->format || impl.swsSrcFullRange != sourceFullRange ||
                    impl.swsSrcColorSpace != static_cast<int>(sourceColorSpace);

                if (needNewContext) {
                    impl.swsContext.reset(sws_getContext(srcWidth, srcHeight,
                        static_cast<AVPixelFormat>(frame->format), dstWidth, dstHeight, AV_PIX_FMT_BGR24,
                        SWS_BILINEAR, nullptr, nullptr, nullptr));

                    // GPU 与 CPU 输出都使用片源的 range/matrix。未声明 matrix 的旧片源
                    // 保留 sws 默认值；硬解回读不会替我们传递这两项语义。
                    if (impl.swsContext) {
                        int* inverseTable = nullptr;
                        int* table = nullptr;
                        int srcRange = 0, dstRange = 0, brightness = 0, contrast = 0, saturation = 0;
                        if (sws_getColorspaceDetails(impl.swsContext.get(), &inverseTable, &srcRange,
                                &table, &dstRange, &brightness, &contrast, &saturation) >= 0) {
                            if (sourceColorSpace == AVCOL_SPC_BT709 || sourceColorSpace == AVCOL_SPC_FCC ||
                                sourceColorSpace == AVCOL_SPC_BT470BG || sourceColorSpace == AVCOL_SPC_SMPTE170M ||
                                sourceColorSpace == AVCOL_SPC_SMPTE240M || sourceColorSpace == AVCOL_SPC_BT2020_NCL)
                                inverseTable = const_cast<int*>(sws_getCoefficients(static_cast<int>(sourceColorSpace)));
                            sws_setColorspaceDetails(impl.swsContext.get(), inverseTable, sourceFullRange ? 1 : 0,
                                table, dstRange, brightness, contrast, saturation);
                        }
                    }

                    const int bytes = av_image_get_buffer_size(AV_PIX_FMT_BGR24, dstWidth, dstHeight, 1);
                    if (bytes > 0 && static_cast<size_t>(bytes) <= kMaxVideoFrameBytes)
                        impl.videoBuffer.reset(static_cast<uint8_t*>(av_malloc(static_cast<size_t>(bytes))));
                    else
                        impl.videoBuffer.reset();

                    impl.swsSrcWidth = srcWidth;
                    impl.swsSrcHeight = srcHeight;
                    impl.swsDstWidth = dstWidth;
                    impl.swsDstHeight = dstHeight;
                    impl.swsSrcFormat = frame->format;
                    impl.swsSrcFullRange = sourceFullRange;
                    impl.swsSrcColorSpace = static_cast<int>(sourceColorSpace);
                }

                if (impl.swsContext && impl.videoBuffer &&
                    av_image_fill_arrays(impl.rgbFrame->data, impl.rgbFrame->linesize, impl.videoBuffer.get(),
                        AV_PIX_FMT_BGR24, dstWidth, dstHeight, 1) >= 0) {
                    const int scaledRows = sws_scale(impl.swsContext.get(), frame->data, frame->linesize, 0, srcHeight,
                        impl.rgbFrame->data, impl.rgbFrame->linesize);
                    if (scaledRows > 0) {
                        chunk = Chunk{};
                        chunk.type = Chunk::Type::Video;
                        chunk.video = cv::Mat(dstHeight, dstWidth, CV_8UC3, impl.rgbFrame->data[0],
                            impl.rgbFrame->linesize[0]).clone();
                        chunk.ptsMs = framePtsMs;
                        if (++impl.cpuDeliveredFrames == 1)
                            JARK_LOG("media render: CPU {} {}x{} -> {}x{}",
                                impl.hardwareDecoding ? "d3d11va-readback" : "software",
                                srcWidth, srcHeight, dstWidth, dstHeight);

                        if (info_.rotationDegrees == 90)
                            cv::rotate(chunk.video, chunk.video, cv::ROTATE_90_CLOCKWISE);
                        else if (info_.rotationDegrees == 180)
                            cv::rotate(chunk.video, chunk.video, cv::ROTATE_180);
                        else if (info_.rotationDegrees == 270)
                            cv::rotate(chunk.video, chunk.video, cv::ROTATE_90_COUNTERCLOCKWISE);

                        dropFrame();
                        impl.deliveredVideoFrame = true;
                        return true;
                    }
                }

                // 以前这里是无声 continue：硬解接上之后，"转换这一环失败导致一帧都不出"
                // 会和"这个文件本来就没有帧"在日志上完全分不开，得说一声
                JARK_LOG("视频帧转换失败（{}x{} 像素格式 {}）：{}", srcWidth, srcHeight, frame->format,
                    impl.swsContext ? "目标缓冲分配失败" : "sws 上下文建立失败");
                dropFrame();
                continue;
            }
            if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
                JARK_LOG("video decode error: {}", ffmpegError(result));
                // 硬解解不出画面（驱动不支持这一档 profile/分辨率）时换成软解重来；
                // 只在还没交出过任何数据时生效，见 fallbackToSoftwareDecode
                fallbackToSoftwareDecode();
            }
        }

        // 2) 再取出音频帧
        if (impl.audioCodec) {
            const int result = avcodec_receive_frame(impl.audioCodec.get(), impl.decodeFrame.get());
            if (result == 0) {
                const AVFrame* frame = impl.decodeFrame.get();

                const bool needNewContext = !impl.swrContext ||
                    impl.swrInputRate != frame->sample_rate ||
                    impl.swrInputChannels != frame->ch_layout.nb_channels ||
                    impl.swrInputFormat != frame->format;

                if (needNewContext) {
                    SwrContext* rawSwr = nullptr;
                    AVChannelLayout outputLayout = AV_CHANNEL_LAYOUT_STEREO;
                    const int initResult = swr_alloc_set_opts2(&rawSwr,
                        &outputLayout, AV_SAMPLE_FMT_S16, kOutputSampleRate,
                        &frame->ch_layout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate,
                        0, nullptr);

                    impl.swrContext.reset(rawSwr);
                    const int swrResult = initResult < 0 ? initResult
                        : (impl.swrContext ? swr_init(impl.swrContext.get()) : AVERROR(ENOMEM));
                    if (swrResult < 0) {
                        JARK_LOG("swr init failed: {}", ffmpegError(swrResult));
                        impl.swrContext.reset();
                    }

                    impl.swrInputRate = frame->sample_rate;
                    impl.swrInputChannels = frame->ch_layout.nb_channels;
                    impl.swrInputFormat = frame->format;
                }

                if (impl.swrContext) {
                    int64_t outSamples = av_rescale_rnd(
                        swr_get_delay(impl.swrContext.get(), frame->sample_rate) + frame->nb_samples,
                        kOutputSampleRate, frame->sample_rate, AV_ROUND_UP);
                    outSamples = (std::min)(outSamples, static_cast<int64_t>(kMaxAudioSamplesPerChunk));

                    if (outSamples > 0) {
                        std::vector<int16_t> samples(static_cast<size_t>(outSamples) * kOutputChannels);
                        uint8_t* outputPlanes[1] = { reinterpret_cast<uint8_t*>(samples.data()) };

                        const int converted = swr_convert(impl.swrContext.get(), outputPlanes,
                            static_cast<int>(outSamples),
                            const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);

                        if (converted > 0) {
                            chunk = Chunk{};
                            chunk.type = Chunk::Type::Audio;
                            samples.resize(static_cast<size_t>(converted) * kOutputChannels);
                            chunk.audio = std::move(samples);

                            const AVRational timeBase = impl.formatContext->streams[impl.audioStreamIndex]->time_base;
                            const int64_t pts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                                ? frame->best_effort_timestamp : frame->pts;

                            int64_t scaledPtsMs = AV_NOPTS_VALUE;
                            if (pts != AV_NOPTS_VALUE && timeBase.num > 0 && timeBase.den > 0) {
                                scaledPtsMs = av_rescale_q(pts, timeBase, AVRational{ 1, 1000 });
                            }
                            if (scaledPtsMs != AV_NOPTS_VALUE) {
                                chunk.ptsMs = scaledPtsMs;
                            }
                            else {
                                const int64_t durationMs = static_cast<int64_t>(converted) * 1000 / kOutputSampleRate;
                                if (impl.lastAudioPtsMs &&
                                    *impl.lastAudioPtsMs <= (std::numeric_limits<int64_t>::max)() - durationMs) {
                                    chunk.ptsMs = *impl.lastAudioPtsMs + durationMs;
                                }
                                else {
                                    chunk.ptsMs = 0;
                                }
                            }

                            const int64_t durationMs = static_cast<int64_t>(converted) * 1000 / kOutputSampleRate;
                            impl.nextAudioPtsMs = chunk.ptsMs <= (std::numeric_limits<int64_t>::max)() - durationMs
                                ? chunk.ptsMs + durationMs : chunk.ptsMs;

                            // 精确落点：早于目标的音频一律不出声（与视频的 skipBeforeMs 同一语义，
                            // 但**先 resample 再裁**——swr 的内部历史要连续喂着走，直接跳过输入帧
                            // 会在接缝处留下一声爆音）。整批都在目标之前就整批丢掉，下一批接着裁。
                            if (impl.skipBeforeMs >= 0 && chunk.ptsMs < impl.skipBeforeMs) {
                                const int64_t totalFrames = static_cast<int64_t>(chunk.audio.size()) /
                                    kOutputChannels;
                                // 使用无符号差值并按整批时长上限预判，防止异常极小负 PTS 导致 64 位有符号溢出
                                const uint64_t deltaMs = static_cast<uint64_t>(impl.skipBeforeMs) -
                                    static_cast<uint64_t>(chunk.ptsMs);
                                const uint64_t maxDeltaMsForChunk =
                                    (static_cast<uint64_t>(totalFrames) * 1000ULL) /
                                    static_cast<uint64_t>(kOutputSampleRate) + 1ULL;
                                if (deltaMs >= maxDeltaMsForChunk) {
                                    av_frame_unref(impl.decodeFrame.get());
                                    continue;
                                }
                                const int64_t skipFrames = std::clamp<int64_t>(
                                    static_cast<int64_t>((deltaMs * static_cast<uint64_t>(kOutputSampleRate)) / 1000ULL),
                                    0, totalFrames);
                                if (skipFrames >= totalFrames) {
                                    av_frame_unref(impl.decodeFrame.get());
                                    continue;
                                }
                                if (skipFrames > 0) {
                                    chunk.audio.erase(chunk.audio.begin(),
                                        chunk.audio.begin() + static_cast<size_t>(skipFrames) * kOutputChannels);
                                    chunk.ptsMs += (skipFrames * 1000LL) / kOutputSampleRate;
                                }
                            }

                            impl.lastAudioPtsMs = chunk.ptsMs;
                            av_frame_unref(impl.decodeFrame.get());
                            return true;
                        }
                    }
                }

                av_frame_unref(impl.decodeFrame.get());
                continue;
            }
            if (result != AVERROR(EAGAIN) && result != AVERROR_EOF)
                JARK_LOG("audio decode error: {}", ffmpegError(result));
        }

        // 3) 需要新数据包
        if (!impl.demuxEof) {
            const int readResult = av_read_frame(impl.formatContext.get(), impl.packet.get());
            if (readResult < 0) {
                impl.demuxEof = true;
            }
            else {
                const int streamIndex = impl.packet->stream_index;
                if (streamIndex == impl.videoStreamIndex && impl.videoCodec) {
                    if (avcodec_send_packet(impl.videoCodec.get(), impl.packet.get()) < 0) {
                        JARK_LOG("video: send packet failed");
                        av_packet_unref(impl.packet.get());
                        // 不支持该档位硬解（如无 AV1 硬解显卡）时在首帧前立即回退多线程软解，
                        // 避免反复报 send packet failed 直到读完整个 GB 级文件到 EOF。
                        if (!impl.deliveredVideoFrame && impl.hardwareRequested && fallbackToSoftwareDecode())
                            continue;
                        continue;
                    }
                }
                else if (streamIndex == impl.audioStreamIndex && impl.audioCodec) {
                    if (avcodec_send_packet(impl.audioCodec.get(), impl.packet.get()) < 0)
                        JARK_LOG("audio: send packet failed");
                }
                av_packet_unref(impl.packet.get());
                continue;
            }
        }

        // 4) 输入结束后冲空解码器
        if (impl.videoCodec && !impl.videoFlushSent) {
            impl.videoFlushSent = true;
            avcodec_send_packet(impl.videoCodec.get(), nullptr);
            continue;
        }
        if (impl.audioCodec && !impl.audioFlushSent) {
            impl.audioFlushSent = true;
            avcodec_send_packet(impl.audioCodec.get(), nullptr);
            continue;
        }

        // avcodec 已排空后，重采样滤波器仍可能持有尾部样本；必须交出后才报告 End。
        if (impl.swrContext) {
            std::vector<int16_t> samples(static_cast<size_t>(kMaxAudioSamplesPerChunk) * kOutputChannels);
            uint8_t* outputPlanes[] = { reinterpret_cast<uint8_t*>(samples.data()) };
            const int converted = swr_convert(impl.swrContext.get(), outputPlanes,
                kMaxAudioSamplesPerChunk, nullptr, 0);
            if (converted > 0) {
                samples.resize(static_cast<size_t>(converted) * kOutputChannels);
                chunk = Chunk{};
                chunk.type = Chunk::Type::Audio;
                chunk.ptsMs = impl.nextAudioPtsMs.value_or(0);
                const int64_t durationMs = static_cast<int64_t>(converted) * 1000 / kOutputSampleRate;
                if (chunk.ptsMs <= (std::numeric_limits<int64_t>::max)() - durationMs)
                    impl.nextAudioPtsMs = chunk.ptsMs + durationMs;
                if (impl.skipBeforeMs >= 0 && chunk.ptsMs < impl.skipBeforeMs) {
                    const uint64_t delta = static_cast<uint64_t>(impl.skipBeforeMs) - static_cast<uint64_t>(chunk.ptsMs);
                    if (delta >= static_cast<uint64_t>(converted) * 1000 / kOutputSampleRate + 1)
                        continue;
                    const size_t skip = (std::min)(static_cast<size_t>(converted),
                        static_cast<size_t>(delta * kOutputSampleRate / 1000));
                    if (skip == static_cast<size_t>(converted))
                        continue;
                    samples.erase(samples.begin(), samples.begin() + skip * kOutputChannels);
                    chunk.ptsMs += static_cast<int64_t>(skip) * 1000 / kOutputSampleRate;
                }
                chunk.audio = std::move(samples);
                return true;
            }
            if (converted < 0)
                JARK_LOG("swr drain failed: {}", ffmpegError(converted));
            impl.swrContext.reset();
        }

        // 硬解一路连一帧都没解出来：有些驱动对不支持的档位既不报错也不出帧，到这儿才发现。
        // 换成软解从起点再来一遍，别让用户看到"打得开、画面却一直没有"
        if (impl.decodedVideoFrames == 0 && fallbackToSoftwareDecode())
            continue;

        chunk = Chunk{};
        chunk.type = Chunk::Type::End;
        return false;
    }
}

// —— 视频解码方式（日志与自检用）——

bool MediaDecoder::hardwareDecodeAvailable() {
    const HwDevicePtr device(acquireSharedHwDevice());
    return device != nullptr;
}

bool MediaDecoder::hardwareDecodeSupported() const noexcept {
    return impl_->hardwareSupported;
}

bool MediaDecoder::hardwareDecoding() const noexcept {
    return impl_->hardwareDecoding;
}

bool MediaDecoder::hardwareDecodeFallback() const noexcept {
    return impl_->hardwareFallback;
}

bool MediaDecoder::hardwareDecodeDeclined() const noexcept {
    return impl_->hardwareDeclined;
}

void MediaDecoder::setSkipBeforeMs(int64_t ms) noexcept {
    impl_->skipBeforeMs = ms;
}

bool MediaDecoder::seek(int64_t ms) {
    auto& impl = *impl_;
    if (!impl.formatContext)
        return false;

    // 按**本实例负责的那条流** seek，不用 stream_index = -1（默认流）："视频+音频"的
    // MP4 默认流是视频流，音频实例跟着跳到**视频关键帧**上，于是 seek 之后会先送出最多
    // 一个 GOP 的旧音频（听感就是半秒到几秒的杂音/像在快放），之后才接上正确位置。
    // 音频流每个包都是关键帧，自己 seek 只差一帧；视频流仍按 AVSEEK_FLAG_BACKWARD 落到
    // 关键帧，再由 setSkipBeforeMs 丢掉目标之前的帧补齐到目标。
    int streamIndex = -1;
    if (impl.videoCodec && impl.videoStreamIndex >= 0)
        streamIndex = impl.videoStreamIndex;
    else if (impl.audioCodec && impl.audioStreamIndex >= 0)
        streamIndex = impl.audioStreamIndex;

    // 给了 stream_index 就得用**该流的时间基**（只有不给时才是 AV_TIME_BASE 微秒）
    // AVSEEK_FLAG_BACKWARD 保证落到"不晚于目标"的关键帧；用 av_rescale 避免 ms * 1000 溢出。
    const int64_t clampedMs = ms > 0 ? ms : 0;
    int64_t timestamp = av_rescale(clampedMs, AV_TIME_BASE, 1000);
    if (streamIndex >= 0) {
        const AVRational timeBase = impl.formatContext->streams[streamIndex]->time_base;
        if (timeBase.num > 0 && timeBase.den > 0)
            timestamp = av_rescale_q(clampedMs, AVRational{ 1, 1000 }, timeBase);
        else
            streamIndex = -1;
    }

    const int result = av_seek_frame(impl.formatContext.get(), streamIndex, timestamp, AVSEEK_FLAG_BACKWARD);
    if (result < 0) {
        JARK_LOG("av_seek_frame({}ms) failed: {}", ms, ffmpegError(result));
        return false;
    }

    // 解码器内部还留着旧位置的帧与解析状态（B 帧还要靠它们），必须冲掉；
    // 解复用器侧的 EOF / "已冲空解码器"标记同理，否则 seek 之后读不出新数据
    // 部分 D3D11VA HEVC 解码器在向前解到末尾再回跳时，flush 后仍会先交出末尾 DPB 帧，
    // 播放器暂停在目标位置就会一直等不到落点。硬解已实际出帧时重建视频解码器以清空硬件 DPB，
    // 保留解复用器已定位的位置；重建失败则 openStream 会自动退回软件解码。
    const bool restartHardwareDecoder = impl.videoCodec && impl.hardwareRequested && impl.hardwareDecoding;
    if (restartHardwareDecoder) {
        if (impl.decodeFrame) av_frame_unref(impl.decodeFrame.get());
        if (impl.cpuFrame) av_frame_unref(impl.cpuFrame.get());
        impl.videoCodec.reset();
        impl.videoCodec = impl.openStream(impl.videoStreamIndex, true);
        if (!impl.videoCodec) {
            JARK_LOG("seek 后重建 D3D11VA 解码器失败");
            return false;
        }
        if (!impl.hardwareRequested) {
            impl.hardwareFallback = true;
            JARK_LOG("seek 后 D3D11VA 重开失败，改用软件解码");
        }
        else {
            JARK_LOG("seek 后重建 D3D11VA 解码器以清空硬件帧队列");
        }
    }

    if (impl.videoCodec) avcodec_flush_buffers(impl.videoCodec.get());
    if (impl.audioCodec) avcodec_flush_buffers(impl.audioCodec.get());
    av_packet_unref(impl.packet.get());
    if (impl.decodeFrame) av_frame_unref(impl.decodeFrame.get());
    // 重采样器也持有上一位置的样本与滤波历史；只冲 avcodec 会把旧位置的尾音带过来。
    impl.swrContext.reset();
    impl.demuxEof = false;
    impl.videoFlushSent = false;
    impl.audioFlushSent = false;
    impl.lastAudioPtsMs.reset();
    impl.nextAudioPtsMs.reset();
    return true;
}

namespace {

    // 信息面板的时长：带上毫秒（短的实况视频/音频只在毫秒上分得出差别）
    std::string formatDurationMs(int64_t ms) {
        if (ms < 0)
            ms = 0;

        const int64_t hours = ms / 3600000;
        const int64_t minutes = (ms / 60000) % 60;
        const int64_t seconds = (ms / 1000) % 60;
        const int64_t millis = ms % 1000;

        return hours > 0
            ? std::format("{}:{:02d}:{:02d}.{:03d}", hours, minutes, seconds, millis)
            : std::format("{:02d}:{:02d}.{:03d}", minutes, seconds, millis);
    }

    std::string formatBitRate(int64_t bitsPerSecond) {
        const int64_t value = (std::max)(int64_t{0}, bitsPerSecond);
        return std::format("{} kb/s", value / 1000 + (value % 1000 >= 500));
    }

} // namespace

std::string mediaInfoText(const std::wstring& path, const MediaInfo& info) {
    std::error_code errorCode;
    const auto fileSize = std::filesystem::file_size(path, errorCode);

    // 与看图那条 EXIF 面板同一个排版：每行 "标签: 值"。标签取现有文案
    // （39 路径 / 40 大小 / 164 视频 / 190 音频），流参数用 FFmpeg 的短名与单位，
    // 语言无关，不占多语言表
    std::string text = std::format("{}: {}\n{}: {}\n{}: {}\n",
        getUIString(UIStringId::Path), jarkUtils::wstringToUtf8(path),
        getUIString(UIStringId::ImageFileSize), errorCode ? std::string("-") : jarkUtils::size2Str(fileSize),
        getUIString(UIStringId::Duration), formatDurationMs(info.durationMs));

    if (!info.formatName.empty())
        text += std::format("{}: {}\n", getUIString(UIStringId::Format), info.formatName);
    if (info.bitRate > 0)
        text += std::format("{}: {}\n", getUIString(UIStringId::TotalBitRate), formatBitRate(info.bitRate));

    if (info.hasVideo) {
        text += std::format("{}: {} {}x{}", getUIString(UIStringId::Video),
            info.videoCodec.empty() ? "?" : info.videoCodec, info.width, info.height);
        if (info.displayWidth() != info.width || info.displayHeight() != info.height)
            text += std::format(" → {}x{}", info.displayWidth(), info.displayHeight());
        if (info.rotationDegrees != 0)
            text += " " + formatUIString(UIStringId::MediaRotation, info.rotationDegrees);
        if (info.frameRate > 0.0)
            text += std::format(" {:.2f}fps", info.frameRate);
        text += '\n';
    }

    if (info.hasAudio) {
        text += std::format("{}: {} {}Hz {}", getUIString(UIStringId::Audio),
            info.audioCodec.empty() ? "?" : info.audioCodec, info.audioSampleRate,
            formatUIString(UIStringId::AudioChannelCount, info.audioChannels));
        if (info.audioBitRate > 0)
            text += std::format(" {}", formatBitRate(info.audioBitRate));
        text += '\n';
    }

    return text;
}

} // namespace jark
