#pragma once

// 内存媒体文件（视频/音频）解码。
//
// 一次解复用、按出现顺序产出「一个视频帧」或「一批音频样本」：这样调用方
// 不需要在两个流之间做队列同步，也不会因为交错顺序而丢包。
// 解码器内部持有 AVFormatContext，必须由单一线程调用。

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>
#include "GpuVideoFrame.h"

namespace jark {

struct MediaInfo {
    struct AudioStream {
        int streamIndex = -1;
        bool isDefault = false;
        std::string language;
        std::string title;
        std::string codec;
        int channels = 0;
    };

    bool hasVideo = false;
    bool hasAudio = false;
    int width = 0;             // 编码尺寸（未旋转）
    int height = 0;
    int rotationDegrees = 0;   // 元数据里的显示旋转角（0/90/180/270）
    double frameRate = 0.0;
    int64_t durationMs = 0;    // 原始时间轴的结束位置（播放器进度条上界）
    int64_t startTimeMs = 0;   // 音视频共同的首个有效位置；分离解码前确定，不改写帧 PTS
    int64_t videoStartTimeMs = 0;
    int audioSampleRate = 0;
    int audioChannels = 0;

    // —— 信息面板（播放器按 I / Tab）用的补充信息 ——
    // 名字都是 FFmpeg 的短名（"h264"/"aac"），语言无关，不占多语言文案
    std::string formatName;      // 容器（解复用器名，如 "mov,mp4,m4a,3gp,3g2,mj2"）
    std::string videoCodec;      // 视频编码
    std::string audioCodec;      // 音频编码
    int64_t bitRate = 0;         // 容器总码率（bit/s，0 = 未知）
    int64_t audioBitRate = 0;    // 音轨码率（bit/s，0 = 未知）
    std::vector<AudioStream> audioStreams;
    int selectedAudioStreamIndex = -1;
    // 内嵌封面属于元数据，不是可播放的视频轨；只在 Both 信息探测时复制一次。
    std::vector<uint8_t> coverImageData;

    // CPU 帧已旋转，GPU 帧携带旋转元数据；播放端的显示尺寸均需换轴。
    int displayWidth() const { return rotationDegrees % 180 != 0 ? height : width; }
    int displayHeight() const { return rotationDegrees % 180 != 0 ? width : height; }
};

class MediaDecoder {
public:
    ~MediaDecoder();

    // 只解某一路流：视频与音频各自需要独立的解复用进度时才开两个实例
    // （两个实例各读一遍同一段内存，被排除那一路的包只解复用不送去解码）。
    // 见 MediaPlayer 为什么要拆成两个线程：视频要按播放进度背压，音频必须永远跑在前面。
    enum class StreamFilter { Both, VideoOnly, AudioOnly };

    // 视频解码方式。Auto（默认）优先硬件加速（D3D11VA）：本机设备可用、且这一路的编码器
    // 声明了 D3D11VA 时才挂硬解，其它情况（vp8/mpeg4 这类没有硬解的编码、没有显卡、
    // 驱动解不出来）一律回退默认软件解码器；设置页的
    // SettingParameter::allowVideoHardwareDecode 控制是否尝试硬解。SoftwareOnly 强制软解，
    // 供自检做"两种解码方式必须解出同一段画面"的对照。
    enum class VideoDecodeMode { Auto, SoftwareOnly };

    // 打开内存中的媒体数据；失败返回 nullptr。传入渲染设备时交付原始分辨率 GPU/CPU 帧；
    // 设备的 immediate context 必须开启多线程保护。省略设备则保留 CPU 预览/探针接口。
    static std::unique_ptr<MediaDecoder> open(std::span<const uint8_t> data,
        StreamFilter filter = StreamFilter::Both,
        VideoDecodeMode videoDecode = VideoDecodeMode::Auto,
        ID3D11Device* outputDevice = nullptr,
        int selectedAudioStreamIndex = -1);

    const MediaInfo& info() const noexcept { return info_; }

    // —— 视频这一路的解码方式（日志与自检用；媒体信息面板不显示它，那里只放语言无关的流参数）——
    // 分层记录："挂上了设备"不等于"真在硬解"：硬解格式初始化不了时 get_format 会被重新调用、
    // 退回软件格式，而 avcodec_open2 这时照样返回成功。所以只看硬解帧有没有真的出来。
    static bool hardwareDecodeAvailable();                // 本机有可用的 D3D11VA 设备（结果进程内缓存）
    bool hardwareDecodeSupported() const noexcept;        // 该编码器声明了 D3D11VA 的 HW_DEVICE_CTX 配置
    bool hardwareDecoding() const noexcept;               // 真的解出过硬解帧（回退后为 false）
    bool hardwareDecodeFallback() const noexcept;         // 试过硬解但运行期回退到了软解
    bool hardwareDecodeDeclined() const noexcept;         // 挂上了设备，但解码器为这一档内容放弃了硬解

    struct Chunk {
        enum class Type { Video, Audio, End };

        Type type = Type::End;
        cv::Mat video;                // BGR，已按元数据旋转
        GpuVideoFrame gpuVideo;       // outputDevice 非空时，硬解帧直接留在 GPU
        std::vector<int16_t> audio;   // 交错立体声（见 kOutputChannels），采样率 kOutputSampleRate
        int64_t ptsMs = 0;            // 该帧/该批样本的显示时间
    };

    // 取下一个解码结果；返回 false 表示已结束（chunk.type == End）
    bool readNext(Chunk& chunk);

    // 跳到指定位置（毫秒）：解复用器退到不晚于目标的关键帧，并冲掉解码器内部缓冲。
    // 只负责"定位到关键帧"——**精确落点由调用方丢弃 PTS 早于目标的帧完成**
    // （见 MediaPlayer 的落点过滤：从关键帧向前解码到目标，画面才真落在松手的位置上）。
    // 必须由持有该解码器的那一个线程调用（解码器内部状态不是线程安全的）。
    bool seek(int64_t ms);

    // 精确落点用：丢弃时间戳早于该值的视频帧与音频样本（< 0 表示不过滤）。
    // 视频侧关键是**在缩放与拷贝之前**就丢掉：从关键帧向前解码到目标要解上百帧，
    // 每帧 sws_scale + clone 就是几毫秒，那是落点耗时的大头（实测长 GOP 1080p
    // 一次精确落点 1.5s，其中绝大部分花在把要丢掉的帧也转换了一遍）。
    // 音频侧相反，必须**在 resample 之后**才裁（swr 的历史要连续喂着走），
    // 并把裁过的批的 ptsMs 一起往前推——播放端用它判断"到目标了没有"。
    // 只能由持有该解码器的那一个线程调用。
    void setSkipBeforeMs(int64_t ms) noexcept;

    // 音频统一转换到的输出格式
    static constexpr int kOutputSampleRate = 48000;
    static constexpr int kOutputChannels = 2;

    // 仅省略 outputDevice 的 CPU 预览/探针输出按该边长等比缩小；窗口输出保留原始分辨率。
    static constexpr int kMaxVideoEdge = 1920;

private:
    MediaDecoder();

    // 硬解解不出画面时换成软件解码、并退回起点重来；只在还没对外交出过数据时生效
    bool fallbackToSoftwareDecode();

    struct Impl;
    std::unique_ptr<Impl> impl_;
    MediaInfo info_;
};

// 播放器信息面板（按 I / Tab 打开）的文本：文件属性 + 容器/流信息，多行 "标签: 值"。
// 纯函数（只读 MediaInfo 与文件属性），所以 --probe 也能拿它做断言。
std::string mediaInfoText(const std::wstring& path, const MediaInfo& info);

} // namespace jark
