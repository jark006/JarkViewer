#pragma once
#include "jarkUtils.h"
#include "Localization.h"
#include "ImageAssetCache.h"
#include "ColorManager.h"
#include "FormatSniffer.h"

#include "videoDecoder.h"
#include "SVGPreprocessor.h"


// stb_image v2.30  https://github.com/nothings/stb
#ifndef STBI_MAX_DIMENSIONS
#define STBI_MAX_DIMENSIONS 65536
#endif
#include "stb_image.h"

// QOI v2025.4.29  https://github.com/phoboslab/qoi
#include "qoi.h"

// opencv 4.14.0  https://github.com/opencv/opencv
// IPP / IPP-IW / ITT 已关闭（build-opencv.ps1 里有实测数据：本工程的主路径本来就不走 IPP，
// 关掉省下约 25 MiB，且 copyTo 等操作反而更快）
#pragma comment(lib, "IlmImf.lib")
#pragma comment(lib, "libjpeg-turbo.lib")
#pragma comment(lib, "libopenjp2.lib")
#pragma comment(lib, "libpng.lib")
#pragma comment(lib, "libtiff.lib")
#pragma comment(lib, "opencv_world4140.lib")
#pragma comment(lib, "zlib.lib")
#pragma comment(lib, "libwebp.lib")

// webp2 v0.0.1  https://chromium.googlesource.com/codecs/libwebp2
#include "src/wp2/base.h"
#include "src/wp2/decode.h"
#pragma comment(lib, "webp2.lib")
#pragma comment(lib, "imageio.lib")

// heif v1.23.5（libde265 v1.1.3）  https://github.com/strukturag/libheif
// 1.20.1/1.0.15 受 CVE-2026-32741（libheif 掩码图 memcpy 堆溢出）与 CVE-2026-33165
// （libde265 SPS 变更后越界写）影响，务必用 ≥1.22.0 / ≥1.0.17 重建静态库（见 README）
#include "libheif/heif.h"
#pragma comment(lib, "heif.lib")
#pragma comment(lib, "libde265.lib")
#pragma comment(lib, "x265-static.lib")

// avif v1.4.2  https://github.com/AOMediaCodec/libavif
#include "avif/avif.h"
#pragma comment(lib, "avif.lib")
#pragma comment(lib, "yuv.lib")
#pragma comment(lib, "dav1d.lib")
#pragma comment(lib, "aom.lib")

// libraw  v0.22.2  https://www.libraw.org/
#include "libraw/libraw.h"
#pragma comment(lib, "raw_r.lib")
#pragma comment(lib, "jasper.lib")
#pragma comment(lib, "lcms2.lib")

// exiv2  v0.28.9  https://exiv2.org/download.html
#include "exifParse.h"
#pragma comment(lib, "exiv2.lib")
#pragma comment(lib, "charset.lib")
#pragma comment(lib, "iconv.lib")
#pragma comment(lib, "inih.lib")
#pragma comment(lib, "INIReader.lib")
#pragma comment(lib, "intl.lib")
#pragma comment(lib, "libexpatMT.lib")
#pragma comment(lib, "brotlicommon.lib")
#pragma comment(lib, "brotlidec.lib")
#pragma comment(lib, "brotlienc.lib")

// libjxl v0.12.0  https://github.com/libjxl/libjxl
#include "jxl/decode_cxx.h"
#include "jxl/resizable_parallel_runner_cxx.h"
#include "jxl/types.h"
#pragma comment(lib, "jxl.lib")
#pragma comment(lib, "jxl_cms.lib")
#pragma comment(lib, "jxl_extras_codec.lib")
#pragma comment(lib, "jxl_threads.lib")

#pragma comment(lib, "hwy.lib")
#pragma comment(lib, "fontconfig.lib")

// psdsdk  https://github.com/MolecularMatters/psd_sdk
#include "psdsdk.h"
#pragma comment(lib, "Psd_MT.lib")

// lunasvg v3.5.0  https://github.com/sammycage/lunasvg
#include "lunasvg.h"
#pragma comment(lib, "lunasvg.lib")
#pragma comment(lib, "plutovg.lib")

// minizip  1.3.2
#include "minizip/unzip.h"
#pragma comment(lib, "minizips.lib")
#pragma comment(lib, "bz2.lib")

// lepton  https://github.com/jark006/liblepton
#include "liblepton.h"
#pragma comment(lib, "liblepton.lib")

// DirectXTex https://github.com/microsoft/DirectXTex
#include "DirectXTex.h"
#pragma comment(lib, "DirectXTex.lib")

// ffmpeg 9.0.2  https://ffmpeg.org/
#pragma comment(lib, "swscale.lib")
#pragma comment(lib, "avcodec.lib")
#pragma comment(lib, "avdevice.lib")
#pragma comment(lib, "avfilter.lib")
#pragma comment(lib, "avformat.lib")
#pragma comment(lib, "avutil.lib")
#pragma comment(lib, "swresample.lib")

// ffmpeg 相关的第三方库
#pragma comment(lib, "snappy.lib")
#pragma comment(lib, "speex.lib")
#pragma comment(lib, "soxr.lib")
#pragma comment(lib, "SDL2-static.lib")
#pragma comment(lib, "opus.lib")
#pragma comment(lib, "openh264.lib")
#pragma comment(lib, "OpenCL.lib")
#pragma comment(lib, "OpenCLExt.lib")
#pragma comment(lib, "OpenCLUtils.lib")
#pragma comment(lib, "OpenCLUtilsCpp.lib")
#pragma comment(lib, "libmpghip-static.lib")
// ffmpeg 9 的 QSV 走 oneVPL 调度器：MFXLoad/MFXCreateSession 在 vpl.lib 里。
// 不能连 libmfx.lib（mfx-dispatch 的旧调度器）——两者都带 mfx_function_table.cpp.obj，会撞 LNK2005。
#pragma comment(lib, "vpl.lib")
// libssh 改用 Windows CNG，不再走 OpenSSL
#pragma comment(lib, "ncrypt.lib")
// 已删：SvtAv1Enc / twolame / fastfeat。三者原先是被 ffmpeg 的 libsvtav1、libtwolame
// **编码器**拉进来的（SvtAv1Enc 又引用 fastfeat 的 fast9_detect_nonmax）；工程用的是
// 「只解不编」的 ffmpeg 构建，已无人引用。同理去掉 libmp3lame-static 与 theoraenc。
#pragma comment(lib, "libxml2.lib")
#pragma comment(lib, "vpx.lib")
#pragma comment(lib, "theora.lib")
#pragma comment(lib, "theoradec.lib")
#pragma comment(lib, "ssh.lib")
#pragma comment(lib, "srt.lib")
#pragma comment(lib, "libcrypto.lib")
#pragma comment(lib, "libssl.lib")
#pragma comment(lib, "openmpt.lib")
#pragma comment(lib, "mpg123.lib")
#pragma comment(lib, "out123.lib")
#pragma comment(lib, "syn123.lib")
#pragma comment(lib, "vorbis.lib")
#pragma comment(lib, "vorbisenc.lib")
#pragma comment(lib, "vorbisfile.lib")
#pragma comment(lib, "ogg.lib")
#pragma comment(lib, "modplug.lib")
#pragma comment(lib, "lzma.lib")
#pragma comment(lib, "ilbc.lib")
#pragma comment(lib, "ass.lib")
#pragma comment(lib, "fribidi.lib")

#pragma comment(lib, "absl_random_seed_sequences.lib")
#pragma comment(lib, "absl_raw_hash_set.lib")
#pragma comment(lib, "absl_raw_logging_internal.lib")
#pragma comment(lib, "absl_scoped_set_env.lib")
#pragma comment(lib, "absl_spinlock_wait.lib")
#pragma comment(lib, "absl_stacktrace.lib")
#pragma comment(lib, "absl_status.lib")
#pragma comment(lib, "absl_statusor.lib")
#pragma comment(lib, "absl_str_format_internal.lib")
#pragma comment(lib, "absl_strerror.lib")
#pragma comment(lib, "absl_strings.lib")
#pragma comment(lib, "absl_strings_internal.lib")
#pragma comment(lib, "absl_symbolize.lib")
#pragma comment(lib, "absl_synchronization.lib")
#pragma comment(lib, "absl_throw_delegate.lib")
#pragma comment(lib, "absl_time.lib")
#pragma comment(lib, "absl_time_zone.lib")
#pragma comment(lib, "absl_tracing_internal.lib")
#pragma comment(lib, "absl_utf8_for_code_point.lib")
#pragma comment(lib, "absl_vlog_config_internal.lib")
#pragma comment(lib, "absl_base.lib")
#pragma comment(lib, "absl_city.lib")
#pragma comment(lib, "absl_civil_time.lib")
#pragma comment(lib, "absl_cord.lib")
#pragma comment(lib, "absl_cord_internal.lib")
#pragma comment(lib, "absl_cordz_functions.lib")
#pragma comment(lib, "absl_cordz_handle.lib")
#pragma comment(lib, "absl_cordz_info.lib")
#pragma comment(lib, "absl_cordz_sample_token.lib")
#pragma comment(lib, "absl_crc_cord_state.lib")
#pragma comment(lib, "absl_crc_cpu_detect.lib")
#pragma comment(lib, "absl_crc_internal.lib")
#pragma comment(lib, "absl_crc32c.lib")
#pragma comment(lib, "absl_debugging_internal.lib")
#pragma comment(lib, "absl_decode_rust_punycode.lib")
#pragma comment(lib, "absl_demangle_internal.lib")
#pragma comment(lib, "absl_demangle_rust.lib")
#pragma comment(lib, "absl_die_if_null.lib")
#pragma comment(lib, "absl_examine_stack.lib")
#pragma comment(lib, "absl_exponential_biased.lib")
#pragma comment(lib, "absl_failure_signal_handler.lib")
#pragma comment(lib, "absl_flags_commandlineflag.lib")
#pragma comment(lib, "absl_flags_commandlineflag_internal.lib")
#pragma comment(lib, "absl_flags_config.lib")
#pragma comment(lib, "absl_flags_internal.lib")
#pragma comment(lib, "absl_flags_marshalling.lib")
#pragma comment(lib, "absl_flags_parse.lib")
#pragma comment(lib, "absl_flags_private_handle_accessor.lib")
#pragma comment(lib, "absl_flags_program_name.lib")
#pragma comment(lib, "absl_flags_reflection.lib")
#pragma comment(lib, "absl_flags_usage.lib")
#pragma comment(lib, "absl_flags_usage_internal.lib")
#pragma comment(lib, "absl_graphcycles_internal.lib")
#pragma comment(lib, "absl_hash.lib")
#pragma comment(lib, "absl_hashtablez_sampler.lib")
#pragma comment(lib, "absl_int128.lib")
#pragma comment(lib, "absl_kernel_timeout_internal.lib")
#pragma comment(lib, "absl_leak_check.lib")
#pragma comment(lib, "absl_log_entry.lib")
#pragma comment(lib, "absl_log_flags.lib")
#pragma comment(lib, "absl_log_globals.lib")
#pragma comment(lib, "absl_log_initialize.lib")
#pragma comment(lib, "absl_log_internal_check_op.lib")
#pragma comment(lib, "absl_log_internal_conditions.lib")
#pragma comment(lib, "absl_log_internal_fnmatch.lib")
#pragma comment(lib, "absl_log_internal_format.lib")
#pragma comment(lib, "absl_log_internal_globals.lib")
#pragma comment(lib, "absl_log_internal_log_sink_set.lib")
#pragma comment(lib, "absl_log_internal_message.lib")
#pragma comment(lib, "absl_log_internal_nullguard.lib")
#pragma comment(lib, "absl_log_internal_proto.lib")
#pragma comment(lib, "absl_log_internal_structured_proto.lib")
#pragma comment(lib, "absl_log_severity.lib")
#pragma comment(lib, "absl_log_sink.lib")
#pragma comment(lib, "absl_malloc_internal.lib")
#pragma comment(lib, "absl_periodic_sampler.lib")
#pragma comment(lib, "absl_poison.lib")
#pragma comment(lib, "absl_random_distributions.lib")
#pragma comment(lib, "absl_random_internal_distribution_test_util.lib")
#pragma comment(lib, "absl_random_internal_platform.lib")
#pragma comment(lib, "absl_random_internal_randen.lib")
#pragma comment(lib, "absl_random_internal_randen_hwaes.lib")
#pragma comment(lib, "absl_random_internal_randen_hwaes_impl.lib")
#pragma comment(lib, "absl_random_internal_randen_slow.lib")
#pragma comment(lib, "absl_random_internal_seed_material.lib")
#pragma comment(lib, "absl_random_seed_gen_exception.lib")



class ImageDatabase :public ImageAssetCache {
public:

    // 自 OpenCV 4.12 起支持的动态图像格式 gif png webp
    static inline const unordered_set<wstring_view> opencvAnimationExt{
        L"gif", L"png", L"apng", L"webp",
    };

    // 视频扩展名：这些文件归**独立播放器**（命令行/拖放/Ctrl+O 一律换成播放器窗口，
    // 也不进看图的文件夹列表），列表内容必须与 FormatSniffer 里判为 Video 的扩展名一致
    // ——那条表就是 jark::isVideoFile() 的判定依据。
    static inline const unordered_set<wstring_view> videoExt{
        L"mp4", L"mov", L"mkv", L"avi", L"wmv", L"flv", L"m4v", L"3gp",
        L"mts", L"m2ts", L"vob", L"evo", L"ts", L"mxf", L"webm",
    };

    // 图片扩展名（**不含视频**：webm 之类的视频一旦列在这里，看图列表里就会出现
    // 一个"点开却跳到播放器"的项，规则就不唯一了）
    static inline const unordered_set<wstring_view> supportExt{
        L"apng", L"avif", L"avifs", L"blp", L"bmp", L"dds", L"dib", L"exr",
        L"gif", L"hdr", L"heic", L"heif", L"ico", L"icon", L"cur", L"ani", L"icns", L"jfif", L"jp2",
        L"jpe", L"jpeg", L"jpg", L"jxl", L"jxr", L"lep", L"livp", L"pbm",
        L"pcx", L"pfm", L"pgm", L"pic", L"png", L"pnm", L"ppm", L"psb", L"psd",
        L"psdt", L"pxm", L"qoi", L"ras", L"sr", L"svg", L"tga", L"tif",
        L"tiff", L"webp", L"wp2",
        L"svgz", L"kra", L"ora", L"wdp", L"hdp", L"hif", L"xcf",
        L"aseprite", L"ase", L"ktx", L"vtf", L"wmf", L"emf", L"emz", L"wmz",
    };

    static inline const unordered_set<wstring_view> supportRaw{
        L"crw", L"cr2", L"cr3", // Canon
        L"arw", L"srf", L"sr2", // Sony
        L"raw", L"dng", // Leica
        L"nef", // Nikon
        L"pef", // Pentax
        L"orf", // Olympus
        L"rw2", // Panasonic
        L"raf", // Fujifilm
        L"kdc", // Kodak
        L"x3f", // Sigma
        L"mrw", // Minolta
        L"3fr", // Hasselblad
        L"ari", // ARRIRAW
        L"bay", // Casio
        L"cap", // Phase One
        L"dcr", // Kodak
        L"dcs", // Kodak
        L"drf", // DNG+
        L"eip", // Enhanced Image Package, Phase One
        L"erf", // Epson
        L"fff", // Imacon/Hasselblad
        L"gpr", // GoPro
        L"iiq", // Phase One
        L"k25", // Kodak
        L"mdc", // Minolta
        L"mef", // Mamiya
        L"mos", // Leaf
        L"nrw", // Nikon
        L"ptx", // Pentax
        L"r3d", // Red Digital Cinema
        L"rwl", // Leica
        L"rwz", // Leica
        L"srw", // Samsung
    };

    // 从文件里取内嵌 ICC。`myLoader` 只在部分格式（JXL/HEIF/实况）里填 iccProfile，
    // 其余格式（JPEG/PNG/WebP/TIFF…）用这个补读。
    static std::vector<uint8_t> readIccProfile(const std::wstring& path);

    // 合成原始 EXIF 方向与查看器的四向旋转，并在内存中只更新 EXIF 元数据。
    static int composeExifOrientation(int sourceOrientation, int viewRotation) noexcept;
    static bool isSimpleExifStill(std::span<const uint8_t> encoded);
    static bool rewriteExifOrientation(std::span<const uint8_t> encoded, int viewRotation,
        std::vector<uint8_t>& rewritten);

    // 同步解码的线程局部实例传 false：TLS 析构时不能 join 子线程（Windows loader lock）。
    explicit ImageDatabase(bool startPreloadWorker = true);

    // 缓存预算：物理内存的 50%（下限 512MB）。与"最多 10 张"（ImageAssetCache::CAPACITY）
    // 两个上限先到先算，并保证至少留住 2 张（minEntries）。
    // 超大图会优先采用无损内存压缩，复杂/带 alpha/HDR 图仍可能保留原始像素，需按字节淘汰。
    static size_t defaultCacheBudgetBytes() noexcept;

    ~ImageDatabase() override {
        // 先停预读线程再析构本类成员：线程跑的是本类 loader()、用本类成员（colorManager 等），
        // 等基类 ~ImageAssetCache() 才停线程时这些成员已销毁，在途的那次解码会访问已释放的内存。
        stopPreloadWorker();
    }

    void setColorManagementWindow(HWND hwnd) {
        colorManager.setWindow(hwnd);
    }

    ColorManager colorManager;


    static uint32_t swap_endian(uint32_t value) {
        return (value >> 24) |
            ((value >> 8) & 0x0000FF00) |
            ((value << 8) & 0x00FF0000) |
            (value << 24);
    }

    struct IconDirEntry {
        uint8_t width;
        uint8_t height;
        uint8_t colorCount;
        uint8_t reserved;
        uint16_t planes;
        uint16_t bitsPerPixel;
        uint32_t dataSize;
        uint32_t dataOffset;
    };

    cv::Mat readDibFromMemory(const uint8_t* data, size_t dataSize, const IconDirEntry& entry);

    // https://github.com/corkami/pics/blob/master/binary/ico_bmp.png
    std::tuple<cv::Mat, string> loadICO(wstring_view path, std::span<const uint8_t> buf);


    template <typename T, typename DataHolder>
    void* ExpandChannelToCanvas(psd::Allocator* allocator, const DataHolder* layer, const void* data, unsigned int canvasWidth, unsigned int canvasHeight)
    {
        if (!allocator || !layer || !data || canvasWidth == 0 || canvasHeight == 0)
            return nullptr;
        const uint64_t pixelCount = static_cast<uint64_t>(canvasWidth) * static_cast<uint64_t>(canvasHeight);
        if (pixelCount > (std::numeric_limits<size_t>::max)() / sizeof(T))
            return nullptr;
        const size_t bytes = static_cast<size_t>(pixelCount) * sizeof(T);
        T* canvasData = static_cast<T*>(allocator->Allocate(bytes, 16u));
        if (!canvasData)
            return nullptr;
        memset(canvasData, 0u, bytes);

        psd::imageUtil::CopyLayerData(static_cast<const T*>(data), canvasData, layer->left, layer->top, layer->right, layer->bottom, canvasWidth, canvasHeight);

        return canvasData;
    }


    void* ExpandChannelToCanvas(const psd::Document* document, psd::Allocator* allocator, psd::Layer* layer, psd::Channel* channel)
    {
        if (document->bitsPerChannel == 8)
            return ExpandChannelToCanvas<uint8_t>(allocator, layer, channel->data, document->width, document->height);
        else if (document->bitsPerChannel == 16)
            return ExpandChannelToCanvas<uint16_t>(allocator, layer, channel->data, document->width, document->height);
        else if (document->bitsPerChannel == 32)
            return ExpandChannelToCanvas<float32_t>(allocator, layer, channel->data, document->width, document->height);

        return nullptr;
    }


    template <typename T>
    void* ExpandMaskToCanvas(const psd::Document* document, psd::Allocator* allocator, T* mask)
    {
        if (document->bitsPerChannel == 8)
            return ExpandChannelToCanvas<uint8_t>(allocator, mask, mask->data, document->width, document->height);
        else if (document->bitsPerChannel == 16)
            return ExpandChannelToCanvas<uint16_t>(allocator, mask, mask->data, document->width, document->height);
        else if (document->bitsPerChannel == 32)
            return ExpandChannelToCanvas<float32_t>(allocator, mask, mask->data, document->width, document->height);

        return nullptr;
    }


    unsigned int FindChannel(psd::Layer* layer, int16_t channelType) {
        const int32_t CHANNEL_NOT_FOUND = UINT_MAX;

        for (unsigned int i = 0; i < layer->channelCount; ++i)
        {
            psd::Channel* channel = &layer->channels[i];
            if (channel->data && channel->type == channelType)
                return i;
        }

        return CHANNEL_NOT_FOUND;
    }

    template <typename T>
    struct TmpValue;

    // uint8_t的特化
    template <>
    struct TmpValue<uint8_t> {
        static constexpr uint8_t alphaMax = 255;
    };

    // uint16_t的特化
    template <>
    struct TmpValue<uint16_t> {
        static constexpr uint16_t alphaMax = 65535;
    };

    // float的特化
    template <>
    struct TmpValue<float> {
        static constexpr float alphaMax = 1.0f;
    };

    template <typename T>
    T* CreateInterleavedImage(psd::Allocator* allocator, const void* srcR, const void* srcG, const void* srcB, unsigned int width, unsigned int height)
    {
        if (!allocator || !srcR || !srcG || !srcB || width == 0 || height == 0)
            return nullptr;
        const uint64_t pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        if (pixelCount > (std::numeric_limits<size_t>::max)() / (4ULL * sizeof(T)))
            return nullptr;
        T* image = static_cast<T*>(allocator->Allocate(static_cast<size_t>(pixelCount) * 4u * sizeof(T), 16u));
        if (!image)
            return nullptr;

        const T* r = static_cast<const T*>(srcR);
        const T* g = static_cast<const T*>(srcG);
        const T* b = static_cast<const T*>(srcB);
        psd::imageUtil::InterleaveRGB(b, g, r, TmpValue<T>::alphaMax, image, width, height); // RGB -> BGR

        return image;
    }


    template <typename T>
    T* CreateInterleavedImage(psd::Allocator* allocator, const void* srcR, const void* srcG, const void* srcB, const void* srcA, unsigned int width, unsigned int height)
    {
        if (!allocator || !srcR || !srcG || !srcB || !srcA || width == 0 || height == 0)
            return nullptr;
        const uint64_t pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
        if (pixelCount > (std::numeric_limits<size_t>::max)() / (4ULL * sizeof(T)))
            return nullptr;
        T* image = static_cast<T*>(allocator->Allocate(static_cast<size_t>(pixelCount) * 4u * sizeof(T), 16u));
        if (!image)
            return nullptr;

        const T* r = static_cast<const T*>(srcR);
        const T* g = static_cast<const T*>(srcG);
        const T* b = static_cast<const T*>(srcB);
        const T* a = static_cast<const T*>(srcA);
        psd::imageUtil::InterleaveRGBA(b, g, r, a, image, width, height); // RGB -> BGR

        return image;
    }


    // https://github.com/MolecularMatters/psd_sdk
    cv::Mat loadPSD(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadSTB(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadSVG(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadPFM(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadQOI(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadPCX(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadBLP(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadHeic(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadRaw(wstring_view path, std::span<const uint8_t> buf);

    cv::Mat loadImageWinCOM(wstring_view path, std::span<const uint8_t> buf);
    cv::Mat loadImageOpenCV(wstring_view path, std::span<const uint8_t> buf, bool keepDepth = false);

    ImageAsset loadAvif(wstring_view path, std::span<const uint8_t> buf, bool* appliedContainerOrientation = nullptr);
    ImageAsset loadJXL(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadWP2(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadLivp(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadMotionPhoto(wstring_view path, std::span<const uint8_t> buf, bool isJPG);
    ImageAsset loadAnimation(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadTiff(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadLEP(wstring_view path, std::span<const uint8_t> buf);
    ImageAsset loadDDS(wstring_view path, std::span<const uint8_t> buf);

    void handleExifOrientation(int orientation, cv::Mat& img);

    // EXIF 后处理策略：不同解码路径对 EXIF 的需求不同（见 decodeByFormat 中的路由表）
    enum class ExifPolicy : uint8_t {
        None,                 // 解码器已自行填充 exifInfo 并处理方向
        SimpleOnly,           // 仅文件基础信息（宽高、文件大小、时间……）
        Full,                 // 基础信息 + 完整 EXIF
        FullWithOrientation,  // 完整 EXIF，并按 EXIF 方向旋转像素
    };

    // 按格式解码；失败返回 format == ImageFormat::None（不含错误提示图，便于继续尝试其它路由）
    ImageAsset decodeByFormat(jark::FileFormat format, const wstring& path, std::span<const uint8_t> buf);

    // 通用兜底解码：OpenCV → WIC
    ImageAsset decodeFallback(const wstring& path, std::span<const uint8_t> buf);

    // 统一的 EXIF 后处理，替代原先散落在各分支里的重复代码
    void applyExifInfo(ImageAsset& imageAsset, const wstring& path, std::span<const uint8_t> buf, ExifPolicy policy);

    static bool isDecodeFailed(const ImageAsset& imageAsset) noexcept;

    // 任意深度 → 8 位的统一转换：查看器显示与缩略图服务的兜底解码共用同一套语义
    static void convertMatToCV_8U(cv::Mat& mat);

    ImageAsset myLoader(const wstring& path);
    ImageAsset loader(const wstring& path);
};
