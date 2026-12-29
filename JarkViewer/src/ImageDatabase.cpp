#include "IconContainers.h"
#include "ImageDatabase.h"
#include "libheif/heif_properties.h"

#ifndef STBI_MAX_DIMENSIONS
#define STBI_MAX_DIMENSIONS 65536
#endif
#ifndef STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#endif

#ifndef QOI_IMPLEMENTATION
#define QOI_IMPLEMENTATION
#include "qoi.h"
#endif

#include "blpDecoder.h"
#include "MappedFileReader.h"
#include "MediaDecoder.h"
#include "MediaPlayer.h"
#include "PsdDecoder.h"
#include "AdditionalImageFormats.h"
#include "HdrImage.h"
#include "ImageResampler.h"
#include "PackedImage.h"
#include "VectorImage.h"

#include <intrin.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <limits>
#include <memory>
#include <string_view>
#pragma intrinsic(_BitScanForward)

namespace {
    // 超过该体积的视频不做内存实时播放，退回预解码帧序列或跳过侧车全量拷贝（避免占用过多内存）
    constexpr size_t MAX_PLAYABLE_VIDEO_BYTES = 256ull << 20;
}

size_t ImageDatabase::defaultCacheBudgetBytes() noexcept {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status))
        return size_t(2) << 30;
    return (std::max)(static_cast<size_t>(status.ullTotalPhys / 2), size_t(512) << 20);
}

ImageDatabase::ImageDatabase(bool startPreloadWorker) : ImageAssetCache(startPreloadWorker) {
    setByteBudget(defaultCacheBudgetBytes());
}

class ScopedComApartment {
public:
    ScopedComApartment() noexcept {
        hr_ = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ownsApartment_ = SUCCEEDED(hr_);
    }

    ~ScopedComApartment() {
        if (ownsApartment_) {
            CoUninitialize();
        }
    }

    ScopedComApartment(const ScopedComApartment&) = delete;
    ScopedComApartment& operator=(const ScopedComApartment&) = delete;

    bool isUsable() const noexcept {
        return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE;
    }

    HRESULT result() const noexcept {
        return hr_;
    }

private:
    HRESULT hr_ = E_FAIL;
    bool ownsApartment_ = false;
};

template <typename T>
class ComPtr {
public:
    ComPtr() = default;

    ~ComPtr() {
        reset();
    }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : ptr_(other.release()) {}

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    T* get() const noexcept {
        return ptr_;
    }

    T** put() noexcept {
        reset();
        return &ptr_;
    }

    T* release() noexcept {
        T* ptr = ptr_;
        ptr_ = nullptr;
        return ptr;
    }

    void reset(T* ptr = nullptr) noexcept {
        if (ptr_ == ptr) {
            return;
        }
        if (ptr_) {
            ptr_->Release();
        }
        ptr_ = ptr;
    }

    T* operator->() const noexcept {
        return ptr_;
    }

    explicit operator bool() const noexcept {
        return ptr_ != nullptr;
    }

private:
    T* ptr_ = nullptr;
};

struct HeifContextDeleter {
    void operator()(heif_context* ctx) const noexcept {
        if (ctx) heif_context_free(ctx);
    }
};

struct HeifImageHandleDeleter {
    void operator()(heif_image_handle* handle) const noexcept {
        if (handle) heif_image_handle_release(handle);
    }
};

struct HeifImageDeleter {
    void operator()(heif_image* image) const noexcept {
        if (image) heif_image_release(image);
    }
};

using HeifContextPtr = std::unique_ptr<heif_context, HeifContextDeleter>;
using HeifImageHandlePtr = std::unique_ptr<heif_image_handle, HeifImageHandleDeleter>;
using HeifImagePtr = std::unique_ptr<heif_image, HeifImageDeleter>;

static std::vector<uint8_t> readHeifIccProfile(const heif_image_handle* handle) {
    const size_t profileSize = heif_image_handle_get_raw_color_profile_size(handle);
    if (profileSize == 0 || profileSize > (16u << 20))
        return {};

    std::vector<uint8_t> profile(profileSize);
    const auto err = heif_image_handle_get_raw_color_profile(handle, profile.data());
    if (err.code)
        return {};

    return profile;
}

static void setHdrImage(ImageAsset& asset, std::shared_ptr<jark::HdrImageData> hdr) {
    if (!hdr)
        return;
    asset.primaryFrame = jark::makeSdrImage(*hdr);
    asset.iccProfile = jark::hdrFallbackSrgbProfile();
    asset.hdrImage = std::move(hdr);
}

static void setPqImage(ImageAsset& asset, const std::array<float, 9>& toRec709) {
    const unsigned maxCode = asset.primaryFrame.depth() == CV_16U ? 65535 : 255;
    setHdrImage(asset, jark::tryBuildPqHdr(asset.primaryFrame, toRec709, maxCode));
}


static std::string jxlStatusCode2String(JxlDecoderStatus status) {
    switch (status) {
    case JXL_DEC_SUCCESS:
        return "Success: Function call finished successfully or decoding is finished.";
    case JXL_DEC_ERROR:
        return "Error: An error occurred, e.g. invalid input file or out of memory.";
    case JXL_DEC_NEED_MORE_INPUT:
        return "Need more input: The decoder needs more input bytes to continue.";
    case JXL_DEC_NEED_PREVIEW_OUT_BUFFER:
        return "Need preview output buffer: The decoder requests setting a preview output buffer.";
    case JXL_DEC_NEED_IMAGE_OUT_BUFFER:
        return "Need image output buffer: The decoder requests an output buffer for the full resolution image.";
    case JXL_DEC_JPEG_NEED_MORE_OUTPUT:
        return "JPEG needs more output: The JPEG reconstruction buffer is too small.";
    case JXL_DEC_BOX_NEED_MORE_OUTPUT:
        return "Box needs more output: The box contents output buffer is too small.";
    case JXL_DEC_BASIC_INFO:
        return "Basic info: Basic information such as image dimensions and extra channels is available.";
    case JXL_DEC_COLOR_ENCODING:
        return "Color encoding: Color encoding or ICC profile from the codestream header is available.";
    case JXL_DEC_PREVIEW_IMAGE:
        return "Preview image: A small preview frame has been decoded.";
    case JXL_DEC_FRAME:
        return "Frame: Beginning of a frame, frame header information is available.";
    case JXL_DEC_FULL_IMAGE:
        return "Full image: A full frame or layer has been decoded.";
    case JXL_DEC_JPEG_RECONSTRUCTION:
        return "JPEG reconstruction: JPEG reconstruction data is decoded.";
    case JXL_DEC_BOX:
        return "Box: The header of a box in the container format (BMFF) is decoded.";
    case JXL_DEC_FRAME_PROGRESSION:
        return "Frame progression: A progressive step in decoding the frame is reached.";
    default:
        return "Unknown status code.";
    }
}


ImageAsset ImageDatabase::loadJXL(wstring_view path, std::span<const uint8_t> buf) {
    ImageAsset imageAsset;
    if (buf.empty())
        return imageAsset;

    // Multi-threaded parallel runner.
    auto runner = JxlResizableParallelRunnerMake(nullptr);
    auto decoder = JxlDecoderMake(nullptr);
    if (!runner || !decoder) {
        JARK_LOG("Failed to create JXL runner or decoder: {}", jarkUtils::wstringToUtf8(path));
        return imageAsset;
    }
    const int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FRAME | JXL_DEC_FULL_IMAGE;

    JxlDecoderStatus status = JxlDecoderSubscribeEvents(decoder.get(), events);
    if (JXL_DEC_SUCCESS != status) {
        JARK_LOG("JxlDecoderSubscribeEvents failed\n{}\n{}",
            jarkUtils::wstringToUtf8(path),
            jxlStatusCode2String(status));
        return imageAsset;
    }

    status = JxlDecoderSetParallelRunner(decoder.get(), JxlResizableParallelRunner, runner.get());
    if (JXL_DEC_SUCCESS != status) {
        JARK_LOG("JxlDecoderSetParallelRunner failed\n{}\n{}",
            jarkUtils::wstringToUtf8(path),
            jxlStatusCode2String(status));
        return imageAsset;
    }

    JxlBasicInfo basic_info{};
    JxlPixelFormat format = { 4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0 };

    JxlDecoderSetInput(decoder.get(), buf.data(), buf.size());
    JxlDecoderCloseInput(decoder.get());

    constexpr uint32_t kMaxStillJxlEdge = 131072;
    constexpr uint64_t kMaxStillJxlPixels = 2ULL << 30;      // 兼容超大扫描件（如 43890x38875 = 1.7G 像素）
    constexpr uint32_t kMaxAnimJxlEdge = 16384;
    constexpr size_t kMaxAnimJxlFrames = 4096;
    constexpr uint64_t kMaxAnimJxlBytes = 1024ULL << 20;     // 动图累计帧内存上限 1 GiB
    constexpr size_t kMaxJxlIccBytes = 16ULL << 20;          // 防止 brotli 压缩 ICC 炸弹

    cv::Mat image;
    int duration_ms = 0;
    bool got_basic_info = false;
    uint64_t totalAnimBytes = 0;
    std::optional<std::array<float, 9>> pqMatrix;

    while(true) {
        status = JxlDecoderProcessInput(decoder.get());

        if (status == JXL_DEC_ERROR) {
            JARK_LOG("Decoder error\n{}\n{}",
                jarkUtils::wstringToUtf8(path),
                jxlStatusCode2String(status));
            break;
        }
        else if (status == JXL_DEC_NEED_MORE_INPUT) {
            JARK_LOG("Error, already provided all input\n{}\n{}",
                jarkUtils::wstringToUtf8(path),
                jxlStatusCode2String(status));
            break;
        }
        else if (status == JXL_DEC_BASIC_INFO) {
            if (JXL_DEC_SUCCESS != JxlDecoderGetBasicInfo(decoder.get(), &basic_info)) {
                JARK_LOG("JxlDecoderGetBasicInfo failed\n{}\n{}",
                    jarkUtils::wstringToUtf8(path),
                    jxlStatusCode2String(status));
                break;
            }
            const uint32_t maxEdge = basic_info.have_animation ? kMaxAnimJxlEdge : kMaxStillJxlEdge;
            const uint64_t pixels = static_cast<uint64_t>(basic_info.xsize) * static_cast<uint64_t>(basic_info.ysize);
            if (basic_info.xsize == 0 || basic_info.ysize == 0 ||
                basic_info.xsize > maxEdge || basic_info.ysize > maxEdge ||
                pixels == 0 || pixels > kMaxStillJxlPixels) {
                JARK_LOG("Rejected JXL dimensions: {}x{} (anim={})\n{}",
                    basic_info.xsize, basic_info.ysize, basic_info.have_animation,
                    jarkUtils::wstringToUtf8(path));
                break;
            }
            got_basic_info = true;

            // 不透明图不输出恒定为 255 的 alpha：17 亿像素的扫描件可少分配约 1.6 GiB。
            // 仍请求 RGB，让灰度源由 libjxl 扩展；带 alpha 的图保持四通道及直通 alpha 语义。
            format.num_channels = basic_info.alpha_bits ? 4 : 3;

            JxlResizableParallelRunnerSetThreads(
                runner.get(),
                JxlResizableParallelRunnerSuggestThreads(basic_info.xsize, basic_info.ysize));
        }
        else if (status == JXL_DEC_COLOR_ENCODING) {
            JxlColorEncoding color{};
            const bool hasEncoding = JxlDecoderGetColorAsEncodedProfile(
                decoder.get(), JXL_COLOR_PROFILE_TARGET_DATA, &color) == JXL_DEC_SUCCESS;
            const bool useIcc = GlobalVar::settingParameter.enableColorManagement ||
                (!basic_info.have_animation && (!hasEncoding || color.transfer_function == JXL_TRANSFER_FUNCTION_PQ));
            size_t iccSize = 0;
            if (useIcc &&
                JxlDecoderGetICCProfileSize(decoder.get(), JXL_COLOR_PROFILE_TARGET_DATA, &iccSize) == JXL_DEC_SUCCESS &&
                iccSize > 0 && iccSize <= kMaxJxlIccBytes) {
                imageAsset.iccProfile.resize(iccSize);
                if (JxlDecoderGetColorAsICCProfile(
                    decoder.get(),
                    JXL_COLOR_PROFILE_TARGET_DATA,
                    imageAsset.iccProfile.data(),
                    imageAsset.iccProfile.size()) != JXL_DEC_SUCCESS) {
                    imageAsset.iccProfile.clear();
                }
            }
            if (!basic_info.have_animation) {
                int primaries = 2;
                if (hasEncoding && color.white_point == JXL_WHITE_POINT_D65)
                    primaries = color.primaries == JXL_PRIMARIES_P3 ? 12 : static_cast<int>(color.primaries);
                pqMatrix = jark::pqColorMatrix(primaries, hasEncoding ? color.transfer_function : 2, imageAsset.iccProfile);
                if (pqMatrix)
                    format.data_type = JXL_TYPE_UINT16;
            }
        }
        else if (status == JXL_DEC_FRAME) {
            JxlFrameHeader frame_header{};
            if (JxlDecoderGetFrameHeader(decoder.get(), &frame_header) == JXL_DEC_SUCCESS) {
                if (basic_info.have_animation && got_basic_info) {
                    const uint64_t duration_ticks = frame_header.duration;
                    const uint64_t tps_num = basic_info.animation.tps_numerator;
                    const uint64_t tps_den = basic_info.animation.tps_denominator;
                    if (tps_num > 0) {
                        const double msD = (static_cast<double>(duration_ticks) * 1000.0 * static_cast<double>(tps_den)) /
                            static_cast<double>(tps_num);
                        duration_ms = std::isfinite(msD)
                            ? static_cast<int>(std::clamp(msD, 0.0, 3600000.0))
                            : 33;
                    }
                    else {
                        duration_ms = 33;
                    }
                }
            }
            else {
                duration_ms = 33;
            }
        }
        else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!got_basic_info)
                break;
            size_t buffer_size = 0;

            status = JxlDecoderImageOutBufferSize(decoder.get(), &format, &buffer_size);
            if (JXL_DEC_SUCCESS != status) {
                JARK_LOG("JxlDecoderImageOutBufferSize failed\n{}\n{}",
                    jarkUtils::wstringToUtf8(path),
                    jxlStatusCode2String(status));
                break;
            }
            const int depth = pqMatrix ? CV_16U : CV_8U;
            const auto byteSizeRequire = uint64_t(format.num_channels) * basic_info.xsize * basic_info.ysize * CV_ELEM_SIZE1(depth);
            if (buffer_size != byteSizeRequire || byteSizeRequire == 0) {
                JARK_LOG("Invalid out buffer size {} {}\n{}\n{}",
                    buffer_size, byteSizeRequire,
                    jarkUtils::wstringToUtf8(path),
                    jxlStatusCode2String(status));
                break;
            }
            if (basic_info.have_animation &&
                (imageAsset.frames.size() >= kMaxAnimJxlFrames ||
                 byteSizeRequire > kMaxAnimJxlBytes ||
                 totalAnimBytes > kMaxAnimJxlBytes - byteSizeRequire)) {
                JARK_LOG("JXL animation frame/memory budget exceeded: frames={}, bytes={}\n{}",
                    imageAsset.frames.size(), totalAnimBytes, jarkUtils::wstringToUtf8(path));
                break;
            }
            image = cv::Mat(static_cast<int>(basic_info.ysize), static_cast<int>(basic_info.xsize),
                CV_MAKETYPE(depth, format.num_channels));
            status = JxlDecoderSetImageOutBuffer(decoder.get(), &format, image.ptr(), byteSizeRequire);
            if (JXL_DEC_SUCCESS != status) {
                JARK_LOG("JxlDecoderSetImageOutBuffer failed\n{}\n{}",
                    jarkUtils::wstringToUtf8(path),
                    jxlStatusCode2String(status));
                break;
            }
        }
        else if (status == JXL_DEC_FULL_IMAGE) {
            // cv::cvtColor(image, image, cv::COLOR_BGRA2RGBA); // 会额外分配内存，影响性能

            // 原地转换避免另分配整图，按行并行避免巨幅图的串行 B/R 交换占住一个核心。
            const int channels = image.channels();
            cv::parallel_for_(cv::Range(0, image.rows), [&](const cv::Range& rows) {
                for (int y = rows.start; y < rows.end; ++y) {
                    if (pqMatrix) {
                        auto* row = image.ptr<uint16_t>(y);
                        for (int x = 0; x < image.cols; ++x)
                            std::swap(row[x * channels], row[x * channels + 2]);
                    }
                    else {
                        auto* row = image.ptr<uint8_t>(y);
                        for (int x = 0; x < image.cols; ++x)
                            std::swap(row[x * channels], row[x * channels + 2]);
                    }
                }
            });

            totalAnimBytes += static_cast<uint64_t>(image.total()) * image.elemSize();
            imageAsset.frames.emplace_back(std::move(image));
            imageAsset.frameDurations.emplace_back(duration_ms);
        }
        else if (status == JXL_DEC_SUCCESS) {
            // All decoding successfully finished.
            // It's not required to call JxlDecoderReleaseInput(decoder.get()) here since
            // the decoder will be destroyed.

            break;
        }
        else {
            JARK_LOG("Unknown decoder status\n{}\n{}",
                jarkUtils::wstringToUtf8(path),
                jxlStatusCode2String(status));
            break;
        }
    }

    if (imageAsset.frames.empty()) {
        imageAsset.format = ImageFormat::None;
    }
    else if (imageAsset.frames.size() == 1) {
        imageAsset.format = ImageFormat::Still;
        imageAsset.primaryFrame = std::move(imageAsset.frames[0]);
        imageAsset.frames.clear();
        imageAsset.frameDurations.clear();
        if (pqMatrix)
            setPqImage(imageAsset, *pqMatrix);
    }
    else {
        imageAsset.format = ImageFormat::Animated;
    }
    return imageAsset;
}

static std::string statusExplain(WP2Status status) {
    switch (status) {
    case WP2_STATUS_OK:
        return "Operation completed successfully.";
    case WP2_STATUS_VERSION_MISMATCH:
        return "Version mismatch.";
    case WP2_STATUS_OUT_OF_MEMORY:
        return "Memory error allocating objects.";
    case WP2_STATUS_INVALID_PARAMETER:
        return "A parameter value is invalid.";
    case WP2_STATUS_NULL_PARAMETER:
        return "A pointer parameter is NULL.";
    case WP2_STATUS_BAD_DIMENSION:
        return "Picture has invalid width/height.";
    case WP2_STATUS_USER_ABORT:
        return "Abort request by user.";
    case WP2_STATUS_UNSUPPORTED_FEATURE:
        return "Unsupported feature.";
    case WP2_STATUS_BITSTREAM_ERROR:
        return "Bitstream has syntactic error.";
    case WP2_STATUS_NOT_ENOUGH_DATA:
        return "Premature EOF during decoding.";
    case WP2_STATUS_BAD_READ:
        return "Error while reading bytes.";
    case WP2_STATUS_NEURAL_DECODE_FAILURE:
        return "Neural decoder failed.";
    case WP2_STATUS_BITSTREAM_OUT_OF_MEMORY:
        return "Memory error while flushing bits.";
    case WP2_STATUS_INVALID_CONFIGURATION:
        return "Encoding configuration is invalid.";
    case WP2_STATUS_BAD_WRITE:
        return "Error while flushing bytes.";
    case WP2_STATUS_FILE_TOO_BIG:
        return "File is bigger than 4G.";
    case WP2_STATUS_INVALID_COLORSPACE:
        return "Encoder called with bad colorspace.";
    case WP2_STATUS_NEURAL_ENCODE_FAILURE:
        return "Neural encoder failed.";
    default:
        return "Unknown status.";
    }
}

// https://chromium.googlesource.com/codecs/libwebp2  commit 96720e6410284ebebff2007d4d87d7557361b952  Date:   Mon Sep 9 18:11:04 2024 +0000
// 网络找的不少wp2图像无法解码，使用 libwebp2 的 cwp2.exe 工具编码的 .wp2 图片可以正常解码
ImageAsset ImageDatabase::loadWP2(wstring_view path, std::span<const uint8_t> buf) {
    ImageAsset imageAsset;
    if (buf.empty())
        return imageAsset;

    constexpr uint32_t kMaxWp2Edge = 65536;
    constexpr uint64_t kMaxWp2Pixels = 256ULL * 1024ULL * 1024ULL;
    constexpr size_t kMaxWp2Frames = 4096;
    constexpr uint64_t kMaxWp2AnimBytes = 512ULL << 20;

    WP2::BitstreamFeatures features;
    if (features.Read(buf.data(), buf.size()) != WP2_STATUS_OK ||
        features.width == 0 || features.height == 0 ||
        features.width > kMaxWp2Edge || features.height > kMaxWp2Edge ||
        static_cast<uint64_t>(features.width) * static_cast<uint64_t>(features.height) > kMaxWp2Pixels) {
        return imageAsset;
    }

    auto unpremultiply8 = [](uint8_t c, uint8_t a) -> uint8_t {
        if (a == 0) return 0;
        if (a == 255) return c;
        const uint32_t v = (static_cast<uint32_t>(c) * 255u + static_cast<uint32_t>(a) / 2u) / static_cast<uint32_t>(a);
        return static_cast<uint8_t>((std::min<uint32_t>)(255u, v));
    };

    WP2::ArrayDecoder decoder(buf.data(), buf.size());
    uint32_t duration_ms = 0;
    uint64_t totalBytes = 0;

    while (decoder.ReadFrame(&duration_ms)) {
        const auto& output_buffer = decoder.GetPixels();
        const uint32_t w = output_buffer.width();
        const uint32_t h = output_buffer.height();
        if (w == 0 || h == 0 || w > kMaxWp2Edge || h > kMaxWp2Edge ||
            static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > kMaxWp2Pixels) {
            break;
        }
        const uint64_t frameBytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
        if (imageAsset.frames.size() >= kMaxWp2Frames ||
            (!imageAsset.frames.empty() &&
             (frameBytes > kMaxWp2AnimBytes || totalBytes > kMaxWp2AnimBytes - frameBytes))) {
            break;
        }

        const auto fmt = output_buffer.format();
        const size_t minRowBytes = static_cast<size_t>(w) * WP2FormatBpp(fmt);
        if (output_buffer.stride() < minRowBytes)
            break;

        // 严禁原地篡改 output_buffer（后续增量动画帧依赖它，且行尾可能存在 stride 填充）。
        cv::Mat img;
        switch (fmt) {
        case WP2_Argb_32:
        case WP2_ARGB_32:
        case WP2_XRGB_32: {
            const bool premul = (fmt == WP2_Argb_32);
            const bool opaqueX = (fmt == WP2_XRGB_32);
            img.create(static_cast<int>(h), static_cast<int>(w), CV_8UC4);
            for (uint32_t y = 0; y < h; ++y) {
                const auto* src = static_cast<const uint8_t*>(output_buffer.GetRow(y));
                auto* dst = img.ptr<cv::Vec4b>(static_cast<int>(y));
                for (uint32_t x = 0; x < w; ++x) {
                    const uint8_t a = opaqueX ? 255u : src[x * 4 + 0];
                    const uint8_t r = premul ? unpremultiply8(src[x * 4 + 1], a) : src[x * 4 + 1];
                    const uint8_t g = premul ? unpremultiply8(src[x * 4 + 2], a) : src[x * 4 + 2];
                    const uint8_t b = premul ? unpremultiply8(src[x * 4 + 3], a) : src[x * 4 + 3];
                    dst[x] = cv::Vec4b(b, g, r, a);
                }
            }
        } break;

        case WP2_rgbA_32:
        case WP2_RGBA_32:
        case WP2_RGBX_32: {
            const bool premul = (fmt == WP2_rgbA_32);
            const bool opaqueX = (fmt == WP2_RGBX_32);
            img.create(static_cast<int>(h), static_cast<int>(w), CV_8UC4);
            for (uint32_t y = 0; y < h; ++y) {
                const auto* src = static_cast<const uint8_t*>(output_buffer.GetRow(y));
                auto* dst = img.ptr<cv::Vec4b>(static_cast<int>(y));
                for (uint32_t x = 0; x < w; ++x) {
                    const uint8_t a = opaqueX ? 255u : src[x * 4 + 3];
                    const uint8_t r = premul ? unpremultiply8(src[x * 4 + 0], a) : src[x * 4 + 0];
                    const uint8_t g = premul ? unpremultiply8(src[x * 4 + 1], a) : src[x * 4 + 1];
                    const uint8_t b = premul ? unpremultiply8(src[x * 4 + 2], a) : src[x * 4 + 2];
                    dst[x] = cv::Vec4b(b, g, r, a);
                }
            }
        } break;

        case WP2_bgrA_32:
        case WP2_BGRA_32:
        case WP2_BGRX_32: {
            const bool premul = (fmt == WP2_bgrA_32);
            const bool opaqueX = (fmt == WP2_BGRX_32);
            img.create(static_cast<int>(h), static_cast<int>(w), CV_8UC4);
            for (uint32_t y = 0; y < h; ++y) {
                const auto* src = static_cast<const uint8_t*>(output_buffer.GetRow(y));
                auto* dst = img.ptr<cv::Vec4b>(static_cast<int>(y));
                if (!premul && !opaqueX) {
                    std::memcpy(dst, src, static_cast<size_t>(w) * 4u);
                }
                else {
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint8_t a = opaqueX ? 255u : src[x * 4 + 3];
                        const uint8_t b = premul ? unpremultiply8(src[x * 4 + 0], a) : src[x * 4 + 0];
                        const uint8_t g = premul ? unpremultiply8(src[x * 4 + 1], a) : src[x * 4 + 1];
                        const uint8_t r = premul ? unpremultiply8(src[x * 4 + 2], a) : src[x * 4 + 2];
                        dst[x] = cv::Vec4b(b, g, r, a);
                    }
                }
            }
        } break;

        case WP2_RGB_24: {
            img.create(static_cast<int>(h), static_cast<int>(w), CV_8UC3);
            for (uint32_t y = 0; y < h; ++y) {
                const auto* src = static_cast<const uint8_t*>(output_buffer.GetRow(y));
                auto* dst = img.ptr<cv::Vec3b>(static_cast<int>(y));
                for (uint32_t x = 0; x < w; ++x) {
                    dst[x] = cv::Vec3b(src[x * 3 + 2], src[x * 3 + 1], src[x * 3 + 0]);
                }
            }
        } break;

        case WP2_BGR_24: {
            img.create(static_cast<int>(h), static_cast<int>(w), CV_8UC3);
            for (uint32_t y = 0; y < h; ++y) {
                std::memcpy(img.ptr(static_cast<int>(y)), output_buffer.GetRow(y), static_cast<size_t>(w) * 3u);
            }
        } break;

        case WP2_Argb_38: { // libwebp2 规范：每像素 4 个 uint16_t（8 字节），A(8-bit) + 预乘 r,g,b(10-bit)
            if (output_buffer.stride() < static_cast<size_t>(w) * 8u)
                break;
            img.create(static_cast<int>(h), static_cast<int>(w), CV_8UC4);
            auto unpremul10To8 = [](uint16_t c10, uint8_t a) -> uint8_t {
                if (a == 0) return 0;
                const uint32_t clamped = (std::min<uint32_t>)(c10, 1023u);
                if (a == 255) return static_cast<uint8_t>(clamped >> 2);
                const uint32_t denom = static_cast<uint32_t>(a) * 4u;
                const uint32_t v = (clamped * 255u + denom / 2u) / denom;
                return static_cast<uint8_t>((std::min<uint32_t>)(255u, v));
            };
            for (uint32_t y = 0; y < h; ++y) {
                const auto* src_row = static_cast<const uint16_t*>(output_buffer.GetRow(y));
                auto* dst_row = img.ptr<cv::Vec4b>(static_cast<int>(y));
                for (uint32_t x = 0; x < w; ++x) {
                    const uint8_t A = static_cast<uint8_t>((std::min<uint16_t>)(src_row[0], 255u));
                    const uint8_t R = unpremul10To8(src_row[1], A);
                    const uint8_t G = unpremul10To8(src_row[2], A);
                    const uint8_t B = unpremul10To8(src_row[3], A);
                    dst_row[x] = cv::Vec4b(B, G, R, A);
                    src_row += 4;
                }
            }
        } break;

        default:
            break;
        }

        if (!img.empty()) {
            totalBytes += static_cast<uint64_t>(img.total()) * img.elemSize();
            imageAsset.frames.emplace_back(std::move(img));
            imageAsset.frameDurations.emplace_back(duration_ms);
        }
    }

#ifndef NDEBUG
    auto status = decoder.GetStatus();
    if (status != WP2_STATUS_OK) {
        JARK_LOG("ERROR: {}\n{}", jarkUtils::wstringToUtf8(path), statusExplain(status));
    }
#endif

    if (imageAsset.frames.empty()) {
        imageAsset.format = ImageFormat::None;
    }
    else if (imageAsset.frames.size() == 1) {
        imageAsset.format = ImageFormat::Still;
        imageAsset.primaryFrame = std::move(imageAsset.frames[0]);
        imageAsset.frames.clear();
        imageAsset.frameDurations.clear();
    }
    else {
        imageAsset.format = ImageFormat::Animated;
    }
    return imageAsset;
}


// https://github.com/strukturag/libheif
// vcpkg install libheif:x64-windows-static
// vcpkg install libheif[hevc]:x64-windows-static
ImageAsset ImageDatabase::loadHeic(wstring_view path, std::span<const uint8_t> buf) {
    if (buf.size() < 12)
        return {};

    auto filetype_check = heif_check_filetype(buf.data(), 12);
    if (filetype_check == heif_filetype_no) {
        JARK_LOG("Input file is not an HEIF file: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    if (filetype_check == heif_filetype_yes_unsupported) {
        JARK_LOG("Input file is an unsupported HEIF file type: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    HeifContextPtr ctx(heif_context_alloc());
    if (!ctx) {
        JARK_LOG("heif_context_alloc failed: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    auto err = heif_context_read_from_memory_without_copy(ctx.get(), buf.data(), buf.size(), nullptr);
    if (err.code) {
        JARK_LOG("heif_context_read_from_memory_without_copy error: {} {}", jarkUtils::wstringToUtf8(path), err.message);
        return {};
    }

    // get a handle to the primary image
    heif_image_handle* rawHandle = nullptr;
    err = heif_context_get_primary_image_handle(ctx.get(), &rawHandle);
    if (err.code) {
        JARK_LOG("heif_context_get_primary_image_handle error: {} {}", jarkUtils::wstringToUtf8(path), err.message);
        return {};
    }
    HeifImageHandlePtr handle(rawHandle);

    auto icc = readHeifIccProfile(handle.get());
    const auto colorMatrix = [&icc](heif_color_profile_nclx* rawColor) {
        const std::unique_ptr<heif_color_profile_nclx, decltype(&heif_nclx_color_profile_free)>
            color(rawColor, heif_nclx_color_profile_free);
        return jark::pqColorMatrix(color ? color->color_primaries : 2,
            color ? color->transfer_characteristics : 2, icc);
    };
    heif_color_profile_nclx* nclx = nullptr;
    heif_image_handle_get_nclx_color_profile(handle.get(), &nclx);
    auto pqMatrix = colorMatrix(nclx);
    const auto decode = [&](heif_chroma chroma) {
        heif_image* image = nullptr;
        const auto result = heif_decode_image(handle.get(), &image, heif_colorspace_RGB, chroma, nullptr);
        HeifImagePtr decoded(image);
        if (result.code) {
            JARK_LOG("heif_decode_image error: {} {}", jarkUtils::wstringToUtf8(path), result.message);
            return HeifImagePtr{};
        }
        return decoded;
    };
    const auto copyPlane = [](const heif_image* image, int type) {
        if (!image)
            return cv::Mat{};
        int stride = 0;
        const auto* pixels = heif_image_get_plane_readonly(image, heif_channel_interleaved, &stride);
        const int width = heif_image_get_width(image, heif_channel_interleaved);
        const int height = heif_image_get_height(image, heif_channel_interleaved);
        if (!pixels || width <= 0 || height <= 0 || stride <= 0 ||
            static_cast<size_t>(stride) < static_cast<size_t>(width) * CV_ELEM_SIZE(type))
            return cv::Mat{};
        cv::Mat bgr;
        cv::cvtColor(cv::Mat(height, width, type, const_cast<uint8_t*>(pixels), stride),
            bgr, CV_MAT_CN(type) == 4 ? cv::COLOR_RGBA2BGRA : cv::COLOR_RGB2BGR);
        return bgr;
    };

    HeifImagePtr sdr;
    if (!pqMatrix) {
        sdr = decode(heif_chroma_interleaved_RGBA);
        if (!sdr)
            return {};
        // 容器没有 nclx 时，解码器仍可能从 HEVC 码流取到色彩标记。
        nclx = nullptr;
        heif_image_get_nclx_color_profile(sdr.get(), &nclx);
        if (nclx)
            pqMatrix = colorMatrix(nclx);
    }
    if (pqMatrix) {
        const bool alpha = heif_image_handle_has_alpha_channel(handle.get()) != 0;
        const auto image = decode(alpha ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RRGGBB_LE);
        if (image) {
            const int bits = heif_image_get_bits_per_pixel_range(image.get(), heif_channel_interleaved);
            if (bits > 0 && bits <= 16) {
                const auto encoded = copyPlane(image.get(), alpha ? CV_16UC4 : CV_16UC3);
                if (auto hdr = jark::tryBuildPqHdr(encoded, *pqMatrix, (1u << bits) - 1)) {
                    ImageAsset asset{ ImageFormat::Still };
                    setHdrImage(asset, std::move(hdr));
                    return asset;
                }
            }
        }
    }
    if (!sdr)
        sdr = decode(heif_chroma_interleaved_RGBA);
    auto bgr = copyPlane(sdr.get(), CV_8UC4);
    if (bgr.empty())
        return {};
    ImageAsset asset{ ImageFormat::Still, std::move(bgr) };
    asset.iccProfile = std::move(icc);
    return asset;
}


// vcpkg install libavif[core,aom,dav1d]:x64-windows-static
// https://github.com/AOMediaCodec/libavif/issues/1451#issuecomment-1606903425
// TODO 部分图像仍不能正常解码
ImageAsset ImageDatabase::loadAvif(wstring_view path, std::span<const uint8_t> fileBuf, bool* appliedContainerOrientation) {
    ImageAsset imageAsset;
    if (appliedContainerOrientation)
        *appliedContainerOrientation = false;

    if (fileBuf.empty()) {
        JARK_LOG("Empty input buffer");
        return imageAsset;
    }

    avifDecoder* decoder = avifDecoderCreate();
    if (!decoder) {
        JARK_LOG("Failed to create AVIF decoder");
        return imageAsset;
    }

    // 使用RAII管理解码器
    auto decoderGuard = std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)>(
        decoder, avifDecoderDestroy);

    // 配置解码器
    decoder->ignoreExif = AVIF_TRUE;
    decoder->ignoreXMP = AVIF_TRUE;
    decoder->strictFlags = AVIF_STRICT_DISABLED;
    decoder->imageSizeLimit = AVIF_DEFAULT_IMAGE_SIZE_LIMIT;
    decoder->imageDimensionLimit = AVIF_DEFAULT_IMAGE_DIMENSION_LIMIT;

    avifResult result = avifDecoderSetIOMemory(decoder, fileBuf.data(), fileBuf.size());
    if (result != AVIF_RESULT_OK) {
        JARK_LOG("Failed to set IO memory: {}",avifResultToString(result));
        return imageAsset;
    }

    result = avifDecoderParse(decoder);
    if (result != AVIF_RESULT_OK) {
        JARK_LOG("Failed to parse AVIF: {}", avifResultToString(result));
        return imageAsset;
    }

    constexpr uint32_t kMaxAvifEdge = 65536;
    constexpr uint64_t kMaxAvifPixels = 256ULL * 1024ULL * 1024ULL;
    constexpr size_t kMaxAvifFrames = 4096;
    constexpr uint64_t kMaxAvifAnimBytes = 512ULL << 20;
    constexpr size_t kMaxAvifIccBytes = 16ULL << 20;

    if (decoder->imageCount > 0) {
        const size_t initialReserve = (std::min<size_t>)(static_cast<size_t>(decoder->imageCount), 256u);
        imageAsset.frames.reserve(initialReserve);
        imageAsset.frameDurations.reserve(initialReserve);
    }

    std::optional<std::array<float, 9>> pqMatrix;
    uint64_t totalDecodedBytes = 0;

    while (avifDecoderNextImage(decoder) == AVIF_RESULT_OK) {
        const auto* img = decoder->image;
        if (!img || img->width == 0 || img->height == 0 ||
            img->width > kMaxAvifEdge || img->height > kMaxAvifEdge ||
            static_cast<uint64_t>(img->width) * static_cast<uint64_t>(img->height) > kMaxAvifPixels) {
            break;
        }

        const auto icc = (img->icc.data && img->icc.size <= kMaxAvifIccBytes)
            ? std::span<const uint8_t>(img->icc.data, img->icc.size)
            : std::span<const uint8_t>{};
        if (decoder->imageCount == 1)
            pqMatrix = jark::pqColorMatrix(img->colorPrimaries, img->transferCharacteristics, icc);
        if (GlobalVar::settingParameter.enableColorManagement &&
            imageAsset.iccProfile.empty() && !icc.empty()) {
            imageAsset.iccProfile.assign(icc.begin(), icc.end());
        }

        bool hasAlpha = img->alphaPlane != nullptr && img->alphaRowBytes > 0;
        const int channels = hasAlpha ? 4 : 3;
        const int depth = pqMatrix ? CV_16U : CV_8U;
        const uint64_t frameBytes = static_cast<uint64_t>(img->width) * static_cast<uint64_t>(img->height) *
            static_cast<uint64_t>(channels) * CV_ELEM_SIZE1(depth);
        if (imageAsset.frames.size() >= kMaxAvifFrames ||
            (!imageAsset.frames.empty() &&
             (frameBytes > kMaxAvifAnimBytes || totalDecodedBytes > kMaxAvifAnimBytes - frameBytes))) {
            JARK_LOG("AVIF animation frame/memory budget exceeded: frames={}, bytes={}",
                imageAsset.frames.size(), totalDecodedBytes);
            break;
        }

        // 每帧单独按当前 img 尺寸初始化 avifRGBImage，避免动图帧尺寸变化导致 avifImageYUVToRGB 堆溢出。
        avifRGBImage rgb;
        avifRGBImageSetDefaults(&rgb, img);
        rgb.depth = pqMatrix ? 16 : 8;
        rgb.format = hasAlpha ? AVIF_RGB_FORMAT_BGRA : AVIF_RGB_FORMAT_BGR;
        rgb.chromaUpsampling = AVIF_CHROMA_UPSAMPLING_BEST_QUALITY;
        rgb.avoidLibYUV = AVIF_FALSE;  // 使用libyuv加速（如果可用）

        cv::Mat frame(static_cast<int>(img->height), static_cast<int>(img->width), CV_MAKETYPE(depth, channels));
        if (frame.step > (std::numeric_limits<uint32_t>::max)())
            break;
        rgb.pixels = frame.data;
        rgb.rowBytes = static_cast<uint32_t>(frame.step);

        result = avifImageYUVToRGB(img, &rgb);
        if (result != AVIF_RESULT_OK) {
            JARK_LOG("Failed to convert YUV to RGB: {}", avifResultToString(result));
            break;
        }

        // 按 ISO/IEC 23008-12（MIAF）规范顺序依次应用容器级变换：clap -> irot -> imir。
        if (img->transformFlags & AVIF_TRANSFORM_CLAP) {
            avifCropRect crop{};
            avifDiagnostics diag{};
            if (avifCropRectFromCleanApertureBox(&crop, &img->clap, img->width, img->height, &diag) &&
                crop.width > 0 && crop.height > 0 &&
                crop.x <= img->width && crop.y <= img->height &&
                crop.width <= img->width - crop.x && crop.height <= img->height - crop.y) {
                frame = frame(cv::Rect(static_cast<int>(crop.x), static_cast<int>(crop.y),
                    static_cast<int>(crop.width), static_cast<int>(crop.height))).clone();
            }
        }
        if (img->transformFlags & AVIF_TRANSFORM_IROT) {
            if (appliedContainerOrientation)
                *appliedContainerOrientation = true;
            switch (img->irot.angle & 3u) {
            case 1: cv::rotate(frame, frame, cv::ROTATE_90_COUNTERCLOCKWISE); break;
            case 2: cv::rotate(frame, frame, cv::ROTATE_180); break;
            case 3: cv::rotate(frame, frame, cv::ROTATE_90_CLOCKWISE); break;
            default: break;
            }
        }
        if (img->transformFlags & AVIF_TRANSFORM_IMIR) {
            if (appliedContainerOrientation)
                *appliedContainerOrientation = true;
            // ISO/IEC 23008-12: axis == 0 上下翻转，axis == 1 左右翻转。
            cv::flip(frame, frame, img->imir.axis == 0 ? 0 : 1);
        }

        totalDecodedBytes += static_cast<uint64_t>(frame.total()) * frame.elemSize();
        imageAsset.frames.emplace_back(std::move(frame));

        // 计算帧时长
        if (decoder->imageCount > 1) {
            const double msD = decoder->imageTiming.duration * 1000.0 + 0.5;
            const int durationMs = std::isfinite(msD)
                ? static_cast<int>(std::clamp(msD, 16.0, 3600000.0))
                : 33;
            imageAsset.frameDurations.emplace_back(durationMs);  // 至少16ms
        }
        else {
            imageAsset.frameDurations.emplace_back(33);  // 静态图像
        }
    }

    if (imageAsset.frames.empty()) {
        imageAsset.format = ImageFormat::None;
    }
    else if (imageAsset.frames.size() == 1) {
        imageAsset.format = ImageFormat::Still;
        imageAsset.primaryFrame = std::move(imageAsset.frames[0]);
        imageAsset.frames.clear();
        imageAsset.frameDurations.clear();
        if (pqMatrix)
            setPqImage(imageAsset, *pqMatrix);
    }
    else {
        imageAsset.format = ImageFormat::Animated;
    }

    return imageAsset;
}


cv::Mat ImageDatabase::loadRaw(wstring_view path, std::span<const uint8_t> buf) {
    if (buf.empty()) {
        JARK_LOG("Buf is empty: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    auto rawProcessor = std::make_unique<LibRaw>();

    int ret = rawProcessor->open_buffer(buf.data(), buf.size());
    if (ret != LIBRAW_SUCCESS) {
        JARK_LOG("Cannot open RAW file: {} {}", jarkUtils::wstringToUtf8(path), libraw_strerror(ret));
        return {};
    }

    ret = rawProcessor->unpack();
    if (ret != LIBRAW_SUCCESS) {
        JARK_LOG("Cannot unpack RAW file: {} {}", jarkUtils::wstringToUtf8(path), libraw_strerror(ret));
        return {};
    }

    ret = rawProcessor->dcraw_process();
    if (ret != LIBRAW_SUCCESS) {
        JARK_LOG("Cannot process RAW file: {} {}", jarkUtils::wstringToUtf8(path), libraw_strerror(ret));
        return {};
    }

    std::unique_ptr<libraw_processed_image_t, decltype(&LibRaw::dcraw_clear_mem)> image(
        rawProcessor->dcraw_make_mem_image(&ret), LibRaw::dcraw_clear_mem);
    if (!image) {
        JARK_LOG("Cannot make image from RAW data: {} {}", jarkUtils::wstringToUtf8(path), libraw_strerror(ret));
        return {};
    }

    constexpr uint64_t kMaxRawBytes = 512ULL << 20;
    if (image->type != LIBRAW_IMAGE_BITMAP ||
        image->width == 0 || image->height == 0 ||
        image->width > 65536 || image->height > 65536 ||
        (image->bits != 8 && image->bits != 16) ||
        (image->colors != 1 && image->colors != 3 && image->colors != 4)) {
        JARK_LOG("Unsupported RAW bitmap layout: {} type={} bits={} colors={} {}x{}",
            jarkUtils::wstringToUtf8(path), static_cast<int>(image->type),
            image->bits, image->colors, image->width, image->height);
        return {};
    }

    const uint64_t bytesPerChannel = static_cast<uint64_t>(image->bits) / 8ULL;
    const uint64_t requiredBytes = static_cast<uint64_t>(image->width) * static_cast<uint64_t>(image->height) *
        static_cast<uint64_t>(image->colors) * bytesPerChannel;
    if (requiredBytes == 0 || requiredBytes > kMaxRawBytes || image->data_size < requiredBytes) {
        JARK_LOG("RAW bitmap data_size mismatch: {} have={} need={}",
            jarkUtils::wstringToUtf8(path), image->data_size, requiredBytes);
        return {};
    }

    cv::Mat src(image->height, image->width,
        CV_MAKETYPE(image->bits == 16 ? CV_16U : CV_8U, image->colors), image->data);
    cv::Mat src8;
    if (image->bits == 16) {
        src.convertTo(src8, CV_8U, 1.0 / 257.0);
    }
    else {
        src8 = src;
    }

    cv::Mat retImg;
    if (image->colors == 1) {
        cv::cvtColor(src8, retImg, cv::COLOR_GRAY2BGRA);
    }
    else if (image->colors == 3) {
        cv::cvtColor(src8, retImg, cv::COLOR_RGB2BGRA);
    }
    else {
        cv::cvtColor(src8, retImg, cv::COLOR_RGBA2BGRA);
    }

    rawProcessor->recycle();
    return retImg;
}


ImageAsset ImageDatabase::loadLEP(wstring_view path, std::span<const uint8_t> buf) {
    uint8_t* jpeg_data = nullptr;
    int jpeg_size = 0;

    bool ok = decode_lepton(buf.data(), buf.size(), &jpeg_data, &jpeg_size);
    struct LeptonBufferGuard {
        uint8_t* ptr = nullptr;
        int size = 0;
        ~LeptonBufferGuard() {
            if (ptr)
                free_lepton_buffer(ptr, size);
        }
    } guard{ jpeg_data, jpeg_size };

    if (!ok || !jpeg_data || jpeg_size <= 0) {
        JARK_LOG("Failed to decode LEP file: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    auto image = cv::imdecode(cv::Mat(1, jpeg_size, CV_8UC1, jpeg_data), cv::IMREAD_UNCHANGED);

    if (image.empty()) {
        JARK_LOG("Failed to decode JPEG data from LEP file: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    ImageAsset imageAsset;
    imageAsset.format = ImageFormat::Still;
    imageAsset.primaryFrame = std::move(image);
    const auto exifDetail = ExifParse::getExifDetail(path, jpeg_data, static_cast<size_t>(jpeg_size));
    imageAsset.exifInfo = ExifParse::getSimpleInfo(
        path,
        imageAsset.primaryFrame.cols,
        imageAsset.primaryFrame.rows,
        buf.data(),
        buf.size()) +
        exifDetail.text;
    imageAsset.orientation = exifDetail.orientation;

    if (GlobalVar::settingParameter.enableColorManagement) {
        imageAsset.iccProfile = ColorManager::readEmbeddedIccProfile(
            path,
            std::span<const uint8_t>(jpeg_data, static_cast<size_t>(jpeg_size)));
    }

    handleExifOrientation(imageAsset.orientation, imageAsset.primaryFrame);

    return imageAsset;
}


// DDS (DirectXTex)
static cv::Mat directXTexImageToMat(const DirectX::Image& img) {
    constexpr size_t kMaxDdsEdge = 65536;
    constexpr uint64_t kMaxDdsPixels = 256ULL * 1024ULL * 1024ULL;
    if (!img.pixels || img.width == 0 || img.height == 0 ||
        img.width > kMaxDdsEdge || img.height > kMaxDdsEdge ||
        static_cast<uint64_t>(img.width) * static_cast<uint64_t>(img.height) > kMaxDdsPixels)
        return {};

    const size_t rowBytes = img.width * 4ULL;
    if (img.rowPitch < rowBytes)
        return {};

    const int w = static_cast<int>(img.width);
    const int h = static_cast<int>(img.height);
    cv::Mat mat(h, w, CV_8UC4);

    if (img.rowPitch == rowBytes && mat.isContinuous()) {
        std::memcpy(mat.data, img.pixels, rowBytes * img.height);
    }
    else {
        for (size_t y = 0; y < img.height; ++y) {
            std::memcpy(mat.ptr(static_cast<int>(y)), img.pixels + y * img.rowPitch, rowBytes);
        }
    }

    return mat;
}

// 横向拼接：返回宽 = sum(cols)，高 = max(rows)，多余区域透明。
static cv::Mat ddsStitchHorizontal(const std::vector<cv::Mat>& imgs) {
    constexpr int64_t kMaxStitchedEdge = 65536;
    constexpr uint64_t kMaxStitchedPixels = 256ULL * 1024ULL * 1024ULL;
    int64_t totalWidth = 0;
    int64_t maxHeight = 0;
    for (const auto& m : imgs) {
        if (m.empty()) continue;
        if (m.cols <= 0 || m.rows <= 0) return {};
        if (totalWidth > kMaxStitchedEdge - m.cols) return {};
        totalWidth += m.cols;
        maxHeight = (std::max<int64_t>)(maxHeight, m.rows);
    }
    if (totalWidth <= 0 || maxHeight <= 0 || totalWidth > kMaxStitchedEdge || maxHeight > kMaxStitchedEdge ||
        static_cast<uint64_t>(totalWidth) * static_cast<uint64_t>(maxHeight) > kMaxStitchedPixels)
        return {};

    cv::Mat canvas(static_cast<int>(maxHeight), static_cast<int>(totalWidth), CV_8UC4, cv::Scalar(0, 0, 0, 0));
    int x = 0;
    for (const auto& m : imgs) {
        if (m.empty()) continue;
        m.copyTo(canvas(cv::Rect(x, 0, m.cols, m.rows)));
        x += m.cols;
    }
    return canvas;
}

// Cubemap 4×3 横十字：
//   .   +Y  .   .
//  -X   +Z  +X  -Z
//   .   -Y  .   .
// faces 数组按 DirectXTex face 顺序 +X, -X, +Y, -Y, +Z, -Z
static cv::Mat ddsBuildCubemapCross(const std::array<cv::Mat, 6>& faces, int faceW, int faceH) {
    constexpr int64_t kMaxCrossEdge = 65536;
    constexpr uint64_t kMaxCrossPixels = 256ULL * 1024ULL * 1024ULL;
    if (faceW <= 0 || faceH <= 0) return {};
    const int64_t canvasW = static_cast<int64_t>(faceW) * 4;
    const int64_t canvasH = static_cast<int64_t>(faceH) * 3;
    if (canvasW > kMaxCrossEdge || canvasH > kMaxCrossEdge ||
        static_cast<uint64_t>(canvasW) * static_cast<uint64_t>(canvasH) > kMaxCrossPixels)
        return {};

    cv::Mat canvas(static_cast<int>(canvasH), static_cast<int>(canvasW), CV_8UC4, cv::Scalar(0, 0, 0, 0));
    // {col, row} for +X, -X, +Y, -Y, +Z, -Z
    constexpr int kPlacements[6][2] = {
        {2, 1}, // +X
        {0, 1}, // -X
        {1, 0}, // +Y
        {1, 2}, // -Y
        {1, 1}, // +Z
        {3, 1}, // -Z
    };
    for (int i = 0; i < 6; ++i) {
        const cv::Mat& face = faces[i];
        if (face.empty()) continue;
        // 保险：若个别面尺寸异常，仅取交集区域
        const int w = std::min(face.cols, faceW);
        const int h = std::min(face.rows, faceH);
        face(cv::Rect(0, 0, w, h)).copyTo(
            canvas(cv::Rect(kPlacements[i][0] * faceW, kPlacements[i][1] * faceH, w, h)));
    }
    return canvas;
}

ImageAsset ImageDatabase::loadDDS(wstring_view path, std::span<const uint8_t> buf) {
    using namespace DirectX;

    auto makeError = []() -> ImageAsset {
        return {};
    };

    if (buf.empty()) {
        JARK_LOG("Empty input buffer for DDS: {}", jarkUtils::wstringToUtf8(path));
        return makeError();
    }

    TexMetadata metadata{};
    ScratchImage scratchImage;
    HRESULT hr = LoadFromDDSMemory(buf.data(), buf.size(), DDS_FLAGS_NONE, &metadata, scratchImage);
    if (FAILED(hr)) {
        JARK_LOG("LoadFromDDSMemory failed: {:08X} for {}", static_cast<unsigned>(hr), jarkUtils::wstringToUtf8(path));
        return makeError();
    }

    // 解压/转换前先核算全部子资源的总像素与字节预算，防止压缩 3D/Array 纹理放大导致 OOM。
    constexpr size_t kMaxDdsSubresources = 4096;
    constexpr size_t kMaxDdsEdge = 65536;
    constexpr uint64_t kMaxDdsTotalBgraBytes = 512ULL << 20;
    const size_t imageCount = scratchImage.GetImageCount();
    const Image* images = scratchImage.GetImages();
    if (!images || imageCount == 0 || imageCount > kMaxDdsSubresources ||
        metadata.width == 0 || metadata.height == 0 ||
        metadata.width > kMaxDdsEdge || metadata.height > kMaxDdsEdge ||
        metadata.depth > kMaxDdsSubresources || metadata.arraySize > kMaxDdsSubresources) {
        JARK_LOG("Rejected DDS dimensions/subresources: {} ({}x{}x{}, array={}, imgs={})",
            jarkUtils::wstringToUtf8(path), metadata.width, metadata.height,
            metadata.depth, metadata.arraySize, imageCount);
        return makeError();
    }
    uint64_t totalBgraBytes = 0;
    for (size_t i = 0; i < imageCount; ++i) {
        const size_t iw = images[i].width;
        const size_t ih = images[i].height;
        if (iw == 0 || ih == 0 || iw > kMaxDdsEdge || ih > kMaxDdsEdge)
            return makeError();
        const uint64_t subBytes = static_cast<uint64_t>(iw) * static_cast<uint64_t>(ih) * 4ULL;
        if (subBytes > kMaxDdsTotalBgraBytes || totalBgraBytes > kMaxDdsTotalBgraBytes - subBytes) {
            JARK_LOG("DDS total decompressed budget exceeded: {} (> {} bytes)",
                jarkUtils::wstringToUtf8(path), kMaxDdsTotalBgraBytes);
            return makeError();
        }
        totalBgraBytes += subBytes;
    }

    // 一次性把所有 mip/array/slice 转成 BGRA8。
    // 失败回退到 R8G8B8A8 通道交换路径，与原实现保持一致。
    ScratchImage workspace;
    ScratchImage converted;
    // 画布把 BGRA8 当显示编码；sRGB 输入不能在线性 UNORM 目标中变成更暗的数值。
    const DXGI_FORMAT displayFormat = IsSRGB(metadata.format) ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
    const ScratchImage* finalScratch = &scratchImage;
    bool needChannelSwap = false;

    if (IsCompressed(metadata.format)) {
        // BC1 解压默认保留单比特 alpha。对显式不透明的 BC1，BGRX 保留黑色并补齐不透明度。
        DXGI_FORMAT decompressedFormat = DXGI_FORMAT_UNKNOWN;
        if (metadata.GetAlphaMode() == TEX_ALPHA_MODE_OPAQUE &&
            (metadata.format == DXGI_FORMAT_BC1_UNORM || metadata.format == DXGI_FORMAT_BC1_UNORM_SRGB)) {
            decompressedFormat = IsSRGB(metadata.format) ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM;
        }
        hr = Decompress(scratchImage.GetImages(), scratchImage.GetImageCount(), metadata,
                        decompressedFormat, workspace);
        if (FAILED(hr)) {
            JARK_LOG("DDS Decompress(all) failed: {:08X}", static_cast<unsigned>(hr));
            return makeError();
        }
        finalScratch = &workspace;
        // BC6H 先解为浮点，再转显示像素；直接要求解压到 BGRA8 会拒绝合法 HDR 块。
        if (workspace.GetMetadata().format != displayFormat) {
            ScopedComApartment com;
            hr = Convert(workspace.GetImages(), workspace.GetImageCount(), workspace.GetMetadata(),
                displayFormat, TEX_FILTER_DEFAULT, 0.f, converted);
            if (FAILED(hr)) return makeError();
            finalScratch = &converted;
        }
    }
    else if (metadata.format != displayFormat) {
        // 基于 WIC 的 Convert 需要调用线程已初始化 COM
        ScopedComApartment com;
        hr = Convert(scratchImage.GetImages(), scratchImage.GetImageCount(), metadata,
                     displayFormat, TEX_FILTER_DEFAULT, 0.f, workspace);
        if (SUCCEEDED(hr)) {
            finalScratch = &workspace;
        }
        else if (metadata.format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                 metadata.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
            needChannelSwap = true; // 走 OpenCV 通道交换
        }
        else {
            JARK_LOG("DDS Convert(all) failed: {:08X} for format {}",
                     static_cast<unsigned>(hr), static_cast<int>(metadata.format));
            return makeError();
        }
    }

    // 单帧提取：(mip, item, slice) → BGRA cv::Mat
    auto getMat = [&](size_t mip, size_t item, size_t slice) -> cv::Mat {
        const Image* img = finalScratch->GetImage(mip, item, slice);
        if (!img || !img->pixels) return {};
        cv::Mat mat = directXTexImageToMat(*img);
        if (needChannelSwap && !mat.empty()) {
            cv::cvtColor(mat, mat, cv::COLOR_RGBA2BGRA);
        }
        return mat;
    };

    ImageAsset asset;
    std::string typeDesc;

    const bool is3D = (metadata.dimension == TEX_DIMENSION_TEXTURE3D);
    const bool is1D = (metadata.dimension == TEX_DIMENSION_TEXTURE1D);
    const bool isCube = metadata.IsCubemap();

    if (is3D && metadata.depth > 1) {
        // Volume Texture：每个 z 切片作一帧，1 FPS 动图，丢弃 mip > 0
        asset.format = ImageFormat::Animated;
        asset.frames.reserve(metadata.depth);
        asset.frameDurations.reserve(metadata.depth);
        for (size_t z = 0; z < metadata.depth; ++z) {
            auto m = getMat(0, 0, z);
            if (m.empty()) continue;
            asset.frames.push_back(std::move(m));
            asset.frameDurations.push_back(1000);
        }
        typeDesc = std::format("Volume Texture: {}x{}x{}",
                               metadata.width, metadata.height, metadata.depth);
    }
    else if (isCube) {
        const size_t nCubes = metadata.arraySize / 6;
        const int faceW = static_cast<int>(metadata.width);
        const int faceH = static_cast<int>(metadata.height);

        auto buildOne = [&](size_t cubeIdx) -> cv::Mat {
            std::array<cv::Mat, 6> faces{};
            for (int f = 0; f < 6; ++f) {
                faces[f] = getMat(0, cubeIdx * 6 + f, 0);
            }
            return ddsBuildCubemapCross(faces, faceW, faceH);
        };

        if (nCubes <= 1) {
            // 单 Cubemap：横十字静态图
            asset.format = ImageFormat::Still;
            asset.primaryFrame = buildOne(0);
            typeDesc = std::format("Cubemap (6 faces, {}x{})", faceW, faceH);
        }
        else {
            // Cubemap Array：每个 cube 一帧，1 FPS 动图
            asset.format = ImageFormat::Animated;
            asset.frames.reserve(nCubes);
            asset.frameDurations.reserve(nCubes);
            for (size_t c = 0; c < nCubes; ++c) {
                auto cross = buildOne(c);
                if (cross.empty()) continue;
                asset.frames.push_back(std::move(cross));
                asset.frameDurations.push_back(1000);
            }
            typeDesc = std::format("Cubemap Array: {} cubes ({}x{})", nCubes, faceW, faceH);
        }
    }
    else if (metadata.arraySize > 1) {
        // Texture Array（1D/2D 非 cubemap）：array 元素横向拼接，丢弃 mip > 0
        std::vector<cv::Mat> elements;
        elements.reserve(metadata.arraySize);
        for (size_t i = 0; i < metadata.arraySize; ++i) {
            auto m = getMat(0, i, 0);
            if (!m.empty()) elements.push_back(std::move(m));
        }
        asset.format = ImageFormat::Still;
        asset.primaryFrame = ddsStitchHorizontal(elements);
        typeDesc = std::format("{} Texture Array: {} elements ({}x{})",
                               is1D ? "1D" : "2D", metadata.arraySize,
                               metadata.width, metadata.height);
    }
    else if (metadata.mipLevels > 1) {
        // 单图 + mipmap 链：横向拼接 mip 链
        std::vector<cv::Mat> mips;
        mips.reserve(metadata.mipLevels);
        for (size_t m = 0; m < metadata.mipLevels; ++m) {
            auto mat = getMat(m, 0, 0);
            if (!mat.empty()) mips.push_back(std::move(mat));
        }
        asset.format = ImageFormat::Still;
        asset.primaryFrame = ddsStitchHorizontal(mips);
        typeDesc = std::format("{} Texture with {} mipmap levels ({}x{})",
                               is1D ? "1D" : "2D", metadata.mipLevels,
                               metadata.width, metadata.height);
    }
    else {
        // 单图：直接取 mip 0
        asset.format = ImageFormat::Still;
        asset.primaryFrame = getMat(0, 0, 0);
        typeDesc = std::format("{} Texture ({}x{})",
                               is1D ? "1D" : "2D", metadata.width, metadata.height);
    }

    // 多帧路径 / array / cubemap 丢弃了下层 mip 链，附加说明
    const bool droppedMips = metadata.mipLevels > 1 &&
                             (is3D || isCube || metadata.arraySize > 1);
    if (droppedMips) {
        typeDesc += std::format(" (mip levels: {}, only level 0 shown)", metadata.mipLevels);
    }

    // 任一路径都没产出 → 返回错误
    if (asset.primaryFrame.empty() && asset.frames.empty()) {
        JARK_LOG("DDS: no decodable image extracted from {}", jarkUtils::wstringToUtf8(path));
        return makeError();
    }

    const cv::Mat& ref = asset.primaryFrame.empty() ? asset.frames.front() : asset.primaryFrame;
    asset.exifInfo = ExifParse::getSimpleInfo(path, ref.cols, ref.rows, buf.data(), buf.size())
                     + "\n" + typeDesc;
    return asset;
}


static int getTrailingZeros(uint32_t value) {
    unsigned long index = 0;
    return _BitScanForward(&index, value) ? static_cast<int>(index) : 0;
}

cv::Mat ImageDatabase::readDibFromMemory(const uint8_t* dibData, size_t dibSize, const IconDirEntry& entry) {
    if (!dibData || dibSize < 4) return cv::Mat();

    const uint32_t headerSize = *reinterpret_cast<const uint32_t*>(dibData);
    // 头部声明长度必须落在条目实际数据内：损坏或被构造的 ICO 不能让解析器跟着
    // 头里的数字去读数据之外（调色板/掩码/像素行同理，两处都不能只信文件内记录）
    if (headerSize < 12 || headerSize > 124 || headerSize > dibSize) {
        JARK_LOG("Invalid DIB header size: {}", headerSize);
        return cv::Mat();
    }

    // 基础字段
    int32_t dibWidth = 0, dibHeight = 0;
    uint16_t bitCount = 0;
    uint32_t compression = 0, imageSize = 0, clrUsed = 0;
    uint32_t redMask = 0, greenMask = 0, blueMask = 0, alphaMask = 0;
    bool isTopDown = false;

    if (headerSize == 12) {
        // BITMAPCOREHEADER
        struct CoreHeader {
            uint32_t size;
            uint16_t width;
            uint16_t height;
            uint16_t planes;
            uint16_t bitCount;
        };
        const CoreHeader* core = reinterpret_cast<const CoreHeader*>(dibData);
        dibWidth = core->width;
        dibHeight = core->height;
        bitCount = core->bitCount;
        compression = 0; // BI_RGB
        imageSize = 0;
        clrUsed = 0;
    }
    else {
        // BITMAPINFOHEADER 及更大版本
        struct FullHeader {
            uint32_t size;
            int32_t width;
            int32_t height;
            uint16_t planes;
            uint16_t bitCount;
            uint32_t compression;
            uint32_t imageSize;
            int32_t xPelsPerMeter;
            int32_t yPelsPerMeter;
            uint32_t clrUsed;
            uint32_t clrImportant;
        };
        if (dibSize < 40) { // FullHeader 的前 40 字节必须可用
            JARK_LOG("DIB data smaller than BITMAPINFOHEADER");
            return cv::Mat();
        }
        const FullHeader* full = reinterpret_cast<const FullHeader*>(dibData);
        dibWidth = full->width;
        dibHeight = full->height;
        bitCount = full->bitCount;
        compression = full->compression;
        imageSize = full->imageSize;
        clrUsed = full->clrUsed;
        if (dibHeight == INT32_MIN) // 取负会溢出
            return cv::Mat();
        isTopDown = (dibHeight < 0);
        if (isTopDown) dibHeight = -dibHeight;

        // 读取位域掩码：V2(52) 起含 RGB 掩码，V3(56)/V4(108)/V5(124) 含 Alpha 掩码
        if (headerSize >= 52) {
            std::memcpy(&redMask, dibData + 40, sizeof(uint32_t));
            std::memcpy(&greenMask, dibData + 44, sizeof(uint32_t));
            std::memcpy(&blueMask, dibData + 48, sizeof(uint32_t));
            if (headerSize >= 56) {
                std::memcpy(&alphaMask, dibData + 52, sizeof(uint32_t));
            }
        }
    }

    // BI_BITFIELDS 且 40 字节头时 3 个 DWORD 掩码（12 字节）紧跟头部之后，读取前确认在数据内
    size_t bitfieldMaskBytes = 0;
    if (compression == 3 && headerSize == 40) {
        if (headerSize + 12 > dibSize) {
            JARK_LOG("Invalid DIB bitfield masks");
            return cv::Mat();
        }
        std::memcpy(&redMask, dibData + headerSize, sizeof(uint32_t));
        std::memcpy(&greenMask, dibData + headerSize + 4, sizeof(uint32_t));
        std::memcpy(&blueMask, dibData + headerSize + 8, sizeof(uint32_t));
        alphaMask = 0;
        bitfieldMaskBytes = 12;
    }

    if (bitCount != 1 && bitCount != 4 && bitCount != 8 && bitCount != 16 && bitCount != 24 && bitCount != 32) {
        JARK_LOG("Unsupported ICO DIB bitCount: {}", bitCount);
        return cv::Mat();
    }

    if (compression == 3 && (bitCount == 16 || bitCount == 32) &&
        redMask == 0 && greenMask == 0 && blueMask == 0) {
        JARK_LOG("Invalid zero DIB bitfield masks");
        return cv::Mat();
    }

    // 使用目录条目中的实际尺寸
    // 注意：entry.width/height 是 uint8_t，0 表示 256，但对于更大的尺寸（如 512），
    // 必须从 DIB 头部读取实际尺寸
    int32_t absDibHeight = std::abs(dibHeight);
    int32_t realWidth, realHeight;
    bool hasAndMaskInImageData;

    // 如果 entry.width/height 为 0，说明尺寸 >= 256，必须从 DIB 头部读取
    if (entry.width == 0 || entry.height == 0) {
        // ICO 的 DIB 可能将 AND 掩码包含在高度中（高度 = 像素高度 * 2）
        // 判断方法：如果 dibHeight 是偶数且 dibWidth 看起来合理，尝试除以 2
        if (absDibHeight % 2 == 0 && dibWidth > 0) {
            // 假设包含 AND 掩码
            realWidth = dibWidth;
            realHeight = absDibHeight / 2;
            hasAndMaskInImageData = true;
        } else if (dibWidth > 0) {
            // 不包含 AND 掩码
            realWidth = dibWidth;
            realHeight = absDibHeight;
            hasAndMaskInImageData = false;
        } else {
            // dibWidth 为 0 是异常情况，回退到 256
            JARK_LOG("Warning: dibWidth is 0, falling back to 256");
            realWidth = 256;
            realHeight = (absDibHeight % 2 == 0) ? (absDibHeight / 2) : absDibHeight;
            hasAndMaskInImageData = (absDibHeight % 2 == 0);
        }
    } else {
        // entry 中有明确尺寸，使用它
        realWidth = entry.width;
        realHeight = entry.height;
        hasAndMaskInImageData = (absDibHeight == 2 * realHeight);
    }

    int32_t pixelRows = hasAndMaskInImageData ? realHeight : absDibHeight;

    // 尺寸上限与行数边界：防止伪造尺寸或 entry 与 DIB 高度失配导致 bgra 堆缓冲区越界写
    if (realWidth <= 0 || realWidth > 8192 || realHeight <= 0 || realHeight > 8192 ||
        pixelRows <= 0 || pixelRows > realHeight) {
        JARK_LOG("ICO DIB size out of range: {}x{} (pixelRows={})", realWidth, realHeight, pixelRows);
        return cv::Mat();
    }

    // 调色板：保持无符号 size_t，防止恶意大 clrUsed 转为负 int 绕过夹取并回绕 paletteOffset + paletteSize
    size_t numColors = 0;
    if (bitCount <= 8) {
        numColors = (clrUsed == 0) ? (size_t(1) << bitCount) : static_cast<size_t>(clrUsed);
    }
    const size_t paletteOffset = static_cast<size_t>(headerSize) + bitfieldMaskBytes;
    const size_t paletteEntrySize = (headerSize == 12) ? 3u : 4u;
    if (paletteOffset > dibSize) {
        JARK_LOG("ICO DIB palette offset out of range");
        return cv::Mat();
    }
    const uint8_t* paletteData = dibData + paletteOffset;
    if (numColors > 0) {
        // clrUsed 来自文件、不信任：声明的调色板超出实际数据时按可读部分夹取
        const size_t maxColors = (dibSize - paletteOffset) / paletteEntrySize;
        if (numColors > maxColors)
            numColors = maxColors;
    }
    const size_t paletteSize = numColors * paletteEntrySize;

    // 像素数据位置：像素行按行布局必须有完整数据（不信任 imageSize 字段）
    const size_t pixelRowBytes = ((static_cast<size_t>(realWidth) * bitCount + 31u) / 32u) * 4u;
    const size_t requiredPixelBytes = static_cast<size_t>(pixelRows) * pixelRowBytes;
    if (paletteSize > dibSize - paletteOffset ||
        requiredPixelBytes > dibSize - paletteOffset - paletteSize) {
        JARK_LOG("ICO DIB pixel data out of range");
        return cv::Mat();
    }
    const uint8_t* pixelData = dibData + paletteOffset + paletteSize;
    size_t pixelDataSize = (imageSize == 0) ? requiredPixelBytes : imageSize;

    // 解码调色板：解码下标由位深决定（可达 1<<bitCount），分配要盖住整个下标范围，
    // 文件声明的项数不足时缺项保持默认值，不能按 numColors 缩小分配
    std::vector<cv::Vec4b> palette(bitCount <= 8 ? (std::max)(numColors, size_t(1) << bitCount) : numColors);
    if (numColors > 0) {
        if (headerSize == 12) {
            // 3字节 RGB，转换为 BGRA
            for (size_t i = 0; i < numColors; ++i) {
                uint8_t r = paletteData[i * 3 + 0];
                uint8_t g = paletteData[i * 3 + 1];
                uint8_t b = paletteData[i * 3 + 2];
                palette[i] = cv::Vec4b(b, g, r, 255);
            }
        }
        else {
            // 4字节 BGRA 或 BGRX
            for (size_t i = 0; i < numColors; ++i) {
                palette[i] = cv::Vec4b(paletteData[i * 4 + 0], paletteData[i * 4 + 1], paletteData[i * 4 + 2], 255);
            }
        }
    }

    // 创建 BGRA 图像
    cv::Mat bgra(realHeight, realWidth, CV_8UC4, cv::Scalar(0, 0, 0, 0));

    const auto extractChannel = [](uint32_t val, uint32_t mask, uint32_t shift, uint32_t maxVal, uint8_t zeroDefault) -> uint8_t {
        if (mask == 0 || maxVal == 0)
            return zeroDefault;
        const uint64_t raw = (val & mask) >> shift;
        return static_cast<uint8_t>((std::min<uint64_t>)(255ULL, (raw * 255ULL) / maxVal));
    };

    // 解码行函数
    auto decodeRow = [&](int y, const uint8_t* src) {
        if (y < 0 || y >= realHeight)
            return;
        uint8_t* dst = bgra.ptr<uint8_t>(y);
        if (bitCount == 1) {
            for (int x = 0; x < realWidth; ++x) {
                int byte = x / 8;
                int bit = 7 - (x % 8);
                int idx = (src[byte] >> bit) & 1;
                dst[x * 4 + 0] = palette[idx][0];
                dst[x * 4 + 1] = palette[idx][1];
                dst[x * 4 + 2] = palette[idx][2];
                dst[x * 4 + 3] = 255;
            }
        }
        else if (bitCount == 4) {
            for (int x = 0; x < realWidth; ++x) {
                int byte = x / 2;
                int nibble = (x % 2) ? (src[byte] & 0x0F) : (src[byte] >> 4);
                dst[x * 4 + 0] = palette[nibble][0];
                dst[x * 4 + 1] = palette[nibble][1];
                dst[x * 4 + 2] = palette[nibble][2];
                dst[x * 4 + 3] = 255;
            }
        }
        else if (bitCount == 8) {
            for (int x = 0; x < realWidth; ++x) {
                int idx = src[x];
                dst[x * 4 + 0] = palette[idx][0];
                dst[x * 4 + 1] = palette[idx][1];
                dst[x * 4 + 2] = palette[idx][2];
                dst[x * 4 + 3] = 255;
            }
        }
        else if (bitCount == 16) {
            const uint32_t rM = (compression == 3) ? (redMask & 0xFFFFu) : (redMask ? (redMask & 0xFFFFu) : 0x7C00u);
            const uint32_t gM = (compression == 3) ? (greenMask & 0xFFFFu) : (greenMask ? (greenMask & 0xFFFFu) : 0x03E0u);
            const uint32_t bM = (compression == 3) ? (blueMask & 0xFFFFu) : (blueMask ? (blueMask & 0xFFFFu) : 0x001Fu);
            const uint32_t rShift = rM ? static_cast<uint32_t>(getTrailingZeros(rM)) : 0u;
            const uint32_t rMax = rM ? (rM >> rShift) : 0u;
            const uint32_t gShift = gM ? static_cast<uint32_t>(getTrailingZeros(gM)) : 0u;
            const uint32_t gMax = gM ? (gM >> gShift) : 0u;
            const uint32_t bShift = bM ? static_cast<uint32_t>(getTrailingZeros(bM)) : 0u;
            const uint32_t bMax = bM ? (bM >> bShift) : 0u;
            for (int x = 0; x < realWidth; ++x) {
                uint16_t val = 0;
                std::memcpy(&val, src + static_cast<size_t>(x) * 2u, sizeof(val));
                dst[x * 4 + 0] = extractChannel(val, bM, bShift, bMax, 0);
                dst[x * 4 + 1] = extractChannel(val, gM, gShift, gMax, 0);
                dst[x * 4 + 2] = extractChannel(val, rM, rShift, rMax, 0);
                dst[x * 4 + 3] = 255;
            }
        }
        else if (bitCount == 24) {
            for (int x = 0; x < realWidth; ++x) {
                dst[x * 4 + 0] = src[x * 3 + 0]; // B
                dst[x * 4 + 1] = src[x * 3 + 1]; // G
                dst[x * 4 + 2] = src[x * 3 + 2]; // R
                dst[x * 4 + 3] = 255;
            }
        }
        else if (bitCount == 32) {
            if (compression == 0) { // BI_RGB
                for (int x = 0; x < realWidth; ++x) {
                    dst[x * 4 + 0] = src[x * 4 + 0];
                    dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 2];
                    dst[x * 4 + 3] = src[x * 4 + 3];
                }
            }
            else if (compression == 3) { // BI_BITFIELDS
                const uint32_t rM = redMask, gM = greenMask, bM = blueMask, aM = alphaMask;
                const uint32_t rShift = rM ? static_cast<uint32_t>(getTrailingZeros(rM)) : 0u;
                const uint32_t rMax = rM ? (rM >> rShift) : 0u;
                const uint32_t gShift = gM ? static_cast<uint32_t>(getTrailingZeros(gM)) : 0u;
                const uint32_t gMax = gM ? (gM >> gShift) : 0u;
                const uint32_t bShift = bM ? static_cast<uint32_t>(getTrailingZeros(bM)) : 0u;
                const uint32_t bMax = bM ? (bM >> bShift) : 0u;
                const uint32_t aShift = aM ? static_cast<uint32_t>(getTrailingZeros(aM)) : 0u;
                const uint32_t aMax = aM ? (aM >> aShift) : 0u;
                for (int x = 0; x < realWidth; ++x) {
                    uint32_t val = 0;
                    std::memcpy(&val, src + static_cast<size_t>(x) * 4u, sizeof(val));
                    dst[x * 4 + 0] = extractChannel(val, bM, bShift, bMax, 0);
                    dst[x * 4 + 1] = extractChannel(val, gM, gShift, gMax, 0);
                    dst[x * 4 + 2] = extractChannel(val, rM, rShift, rMax, 0);
                    dst[x * 4 + 3] = extractChannel(val, aM, aShift, aMax, 255);
                }
            }
        }
        };

    // 解码像素行（方向处理）
    if (isTopDown) {
        for (int y = 0; y < pixelRows; ++y) {
            decodeRow(y, pixelData + static_cast<size_t>(y) * pixelRowBytes);
        }
    }
    else {
        for (int y = 0; y < pixelRows; ++y) {
            decodeRow(pixelRows - 1 - y, pixelData + static_cast<size_t>(y) * pixelRowBytes);
        }
    }

    // AND 掩码处理：内嵌（紧跟像素行数据）与独立（位于像素数据段之后）两种布局，
    // 使用前都先确认整段掩码落在条目数据内，越界就当作没有掩码
    const size_t andRowBytes = ((static_cast<size_t>(realWidth) + 31u) / 32u) * 4u;
    const size_t andSize = andRowBytes * static_cast<size_t>(realHeight);
    const size_t pixelAreaSize = dibSize - paletteOffset - paletteSize;
    const uint8_t* andData = nullptr;
    {
        const size_t andOffset = hasAndMaskInImageData ? requiredPixelBytes : pixelDataSize;
        if (andOffset <= pixelAreaSize && andSize <= pixelAreaSize - andOffset)
            andData = pixelData + andOffset;
    }

    if (andData) {
        for (int y = 0; y < realHeight; ++y) {
            const uint8_t* rowAnd = andData + static_cast<size_t>(y) * andRowBytes;
            uint8_t* rowBgra = bgra.ptr<uint8_t>(isTopDown ? y : (realHeight - 1 - y));
            for (int x = 0; x < realWidth; ++x) {
                int byte = x / 8;
                int bit = 7 - (x % 8);
                if ((rowAnd[byte] >> bit) & 1) {
                    rowBgra[x * 4 + 3] = 0;
                }
                else if (bitCount != 32) {
                    rowBgra[x * 4 + 3] = 255;
                }
            }
        }
    }
    else {
        // 无 AND 掩码，确保不透明
        for (int y = 0; y < realHeight; ++y) {
            uint8_t* rowBgra = bgra.ptr<uint8_t>(isTopDown ? y : (realHeight - 1 - y));
            for (int x = 0; x < realWidth; ++x) {
                if (rowBgra[x * 4 + 3] == 0) rowBgra[x * 4 + 3] = 255;
            }
        }
    }

    return bgra;
}


// https://github.com/corkami/pics/blob/master/binary/ico_bmp.png
std::tuple<cv::Mat, string> ImageDatabase::loadICO(wstring_view path, std::span<const uint8_t> buf) {
    if (buf.size() < 6 || buf[0] || buf[1] || (buf[2] != 1 && buf[2] != 2) || buf[3]) {
        JARK_LOG("Invalid ICO file: {}", jarkUtils::wstringToUtf8(path));
        return { cv::Mat(),"" };
    }

    uint16_t numImages = *reinterpret_cast<const uint16_t*>(&buf[4]);
    std::vector<IconDirEntry> entries;

    if (numImages > 255) {
        JARK_LOG("numImages Error: {} {}", jarkUtils::wstringToUtf8(path), numImages);
        return { cv::Mat(),"" };
    }

    size_t offset = 6;
    for (int i = 0; i < numImages; ++i) {
        if (offset + sizeof(IconDirEntry) > buf.size()) {
            JARK_LOG("Invalid ICO file structure: {}", jarkUtils::wstringToUtf8(path));
            return { cv::Mat(),"" };
        }

        IconDirEntry entry{};
        memcpy(&entry, buf.data() + offset, sizeof(entry));
        // CUR 的这两个字段是热点坐标，DIB 位深必须取自身头部。
        if (buf[2] == 2) { entry.planes = 1; entry.bitsPerPixel = 0; }
        entries.push_back(entry);
        offset += sizeof(IconDirEntry);
    }

    vector<cv::Mat> imgs;
    for (const auto& entry : entries) {
        int width = entry.width == 0 ? 256 : entry.width;
        int height = entry.height == 0 ? 256 : entry.height;

        const size_t endOffset = size_t(entry.dataOffset) + entry.dataSize;
        if (endOffset > buf.size()) {
            JARK_LOG("Invalid image data offset or size: {}", jarkUtils::wstringToUtf8(path));
            JARK_LOG("endOffset {} fileBuf.size(): {}", endOffset, buf.size());
            JARK_LOG("entry.dataOffset {}", entry.dataOffset);
            JARK_LOG("entry.dataSize: {}", entry.dataSize);
            continue;
        }

        if (entry.dataSize < 4 || entry.dataSize > static_cast<uint32_t>(INT32_MAX)) {
            JARK_LOG("Invalid ICO entry data size: {}", entry.dataSize);
            continue;
        }
        cv::Mat rawData(1, entry.dataSize, CV_8UC1, (uint8_t*)(buf.data() + entry.dataOffset));

        // PNG BMP
        if (memcmp(rawData.ptr(), "\x89PNG", 4) == 0 || memcmp(rawData.ptr(), "BM", 2) == 0) {
            try {
                cv::Mat decoded = cv::imdecode(rawData, cv::IMREAD_UNCHANGED);
                if (!decoded.empty())
                    imgs.emplace_back(std::move(decoded));
            }
            catch (const std::exception& e) {
                JARK_LOG("ICO embedded image decode failed: {}", e.what());
            }
            continue;
        }
        else {
            cv::Mat img = readDibFromMemory(buf.data() + entry.dataOffset, entry.dataSize, entry);
            if (!img.empty()) {
                imgs.emplace_back(std::move(img));
                continue;
            }
            JARK_LOG("Unrecognized image format at offset {}", entry.dataOffset);
        }
    }

    // 首循环统一转为 CV_8UC4 并剔除无效帧，同时限制水平拼接总像素预算（<= 256 MiB），
    // 确保两次循环遍历同一组有效帧且 16-bit PNG 子图不会因 copyTo 类型不匹配脱离 ROI 留白。
    constexpr int kMaxIcoCompositeWidth = 65536;
    constexpr uint64_t kMaxIcoCompositeBytes = 256ULL << 20;
    vector<cv::Mat> validImgs;
    validImgs.reserve(imgs.size());
    int64_t totalWidth64 = 0;
    int maxHeight = 0;
    for (auto& img : imgs) {
        if (img.empty() || img.rows <= 0 || img.cols <= 0 || img.rows > 8192 || img.cols > 8192)
            continue;

        if (img.depth() != CV_8U)
            convertMatToCV_8U(img);

        if (img.channels() == 1) {
            cv::cvtColor(img, img, cv::COLOR_GRAY2BGRA);
        }
        else if (img.channels() == 3) {
            cv::cvtColor(img, img, cv::COLOR_BGR2BGRA);
        }
        else if (img.channels() == 4) {
            // Already BGRA
        }
        else {
            JARK_LOG("Unsupported ICO image channel count: {}", img.channels());
            continue;
        }

        const int64_t nextTotalWidth = totalWidth64 + img.cols;
        const int nextMaxHeight = (std::max)(maxHeight, img.rows);
        if (nextTotalWidth > kMaxIcoCompositeWidth ||
            static_cast<uint64_t>(nextTotalWidth) * static_cast<uint64_t>(nextMaxHeight) * 4ULL > kMaxIcoCompositeBytes) {
            JARK_LOG("ICO composite size budget exceeded at {}x{}", nextTotalWidth, nextMaxHeight);
            break;
        }
        totalWidth64 = nextTotalWidth;
        maxHeight = nextMaxHeight;
        validImgs.emplace_back(std::move(img));
    }

    if (validImgs.empty() || totalWidth64 <= 0 || maxHeight <= 0)
        return { cv::Mat(),"" };

    cv::Mat result(maxHeight, static_cast<int>(totalWidth64), CV_8UC4, cv::Scalar(0, 0, 0, 0));

    string resolutionStr = std::format("\n{}:", getUIString(UIStringId::Resolution));
    int imageCnt = 0;
    int currentX = 0;
    for (const auto& img : validImgs) {
        img.copyTo(result(cv::Rect(currentX, 0, img.cols, img.rows)));
        currentX += img.cols;

        resolutionStr += std::format(" {}x{}", img.cols, img.rows);
        imageCnt++;
    }
    resolutionStr += std::format("\n{}: {}", getUIString(UIStringId::NumberOfSubimage), imageCnt);

    return { result,ExifParse::getSimpleInfo(path, result.cols, result.rows, buf.data(), buf.size()) + resolutionStr };
}


// https://github.com/MolecularMatters/psd_sdk
cv::Mat ImageDatabase::loadPSD(wstring_view path, std::span<const uint8_t> buf) {
    cv::Mat img;

    psd::MallocAllocator allocator;
    psd::NativeFile file(&allocator);

    const std::wstring pathStr(path); // wstring_view 的 data() 不保证有结尾零，交给 Win32 前先成串
    if (!file.OpenRead(pathStr.c_str())) {
        JARK_LOG("Cannot open file {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    psd::Document* document = CreateDocument(&file, &allocator);
    if (!document) {
        JARK_LOG("Cannot create document {}", jarkUtils::wstringToUtf8(path));
        file.Close();
        return {};
    }

    // the sample only supports RGB colormode
    constexpr uint32_t kMaxPsdEdge = 65536u;
    constexpr uint64_t kMaxPsdPixels = 256ULL * 1024ULL * 1024ULL;
    const uint64_t canvasPixels = static_cast<uint64_t>(document->width) * static_cast<uint64_t>(document->height);
    if (document->colorMode != psd::colorMode::RGB ||
        document->width == 0 || document->height == 0 ||
        document->width > kMaxPsdEdge || document->height > kMaxPsdEdge ||
        canvasPixels > kMaxPsdPixels ||
        (document->bitsPerChannel != 8 && document->bitsPerChannel != 16 && document->bitsPerChannel != 32))
    {
        JARK_LOG("Document unsupported or out of range ({}x{}, {}bpp, mode={}) {}",
            document->width, document->height, document->bitsPerChannel, document->colorMode,
            jarkUtils::wstringToUtf8(path));
        DestroyDocument(document, &allocator);
        file.Close();
        return {};
    }

    // 仅读取是否含透明蒙版标记；避免展开未使用的各图层整画布像素导致大量内存泄漏。
    bool hasTransparencyMask = false;
    psd::LayerMaskSection* layerMaskSection = ParseLayerMaskSection(document, &file, &allocator);
    if (layerMaskSection)
    {
        hasTransparencyMask = layerMaskSection->hasTransparencyMask;
        DestroyLayerMaskSection(layerMaskSection, &allocator);
    }

    // extract the image data section, if available. the image data section stores the final, merged image, as well as additional
    // alpha channels. this is only available when saving the document with "Maximize Compatibility" turned on.
    if (document->imageDataSection.length != 0)
    {
        psd::ImageDataSection* imageData = ParseImageDataSection(document, &file, &allocator);
        if (imageData)
        {
            const unsigned int imageCount = imageData->imageCount;
            const bool isRgb = (imageCount == 3) || (imageCount >= 4 && !hasTransparencyMask);
            const unsigned int requiredChannels = isRgb ? 3u : 4u;

            bool channelsValid = imageData->images != nullptr && imageCount >= requiredChannels;
            for (unsigned int c = 0; channelsValid && c < requiredChannels; ++c) {
                if (!imageData->images[c].data)
                    channelsValid = false;
            }

            if (channelsValid)
            {
                uint8_t* image8 = nullptr;
                uint16_t* image16 = nullptr;
                float32_t* image32 = nullptr;
                if (isRgb)
                {
                    if (document->bitsPerChannel == 8)
                        image8 = CreateInterleavedImage<uint8_t>(&allocator, imageData->images[0].data, imageData->images[1].data, imageData->images[2].data, document->width, document->height);
                    else if (document->bitsPerChannel == 16)
                        image16 = CreateInterleavedImage<uint16_t>(&allocator, imageData->images[0].data, imageData->images[1].data, imageData->images[2].data, document->width, document->height);
                    else if (document->bitsPerChannel == 32)
                        image32 = CreateInterleavedImage<float32_t>(&allocator, imageData->images[0].data, imageData->images[1].data, imageData->images[2].data, document->width, document->height);
                }
                else
                {
                    if (document->bitsPerChannel == 8)
                        image8 = CreateInterleavedImage<uint8_t>(&allocator, imageData->images[0].data, imageData->images[1].data, imageData->images[2].data, imageData->images[3].data, document->width, document->height);
                    else if (document->bitsPerChannel == 16)
                        image16 = CreateInterleavedImage<uint16_t>(&allocator, imageData->images[0].data, imageData->images[1].data, imageData->images[2].data, imageData->images[3].data, document->width, document->height);
                    else if (document->bitsPerChannel == 32)
                        image32 = CreateInterleavedImage<float32_t>(&allocator, imageData->images[0].data, imageData->images[1].data, imageData->images[2].data, imageData->images[3].data, document->width, document->height);
                }

                if (document->bitsPerChannel == 8 && image8) {
                    img = cv::Mat(static_cast<int>(document->height), static_cast<int>(document->width), CV_8UC4, image8).clone();
                }
                else if (document->bitsPerChannel == 16 && image16) {
                    cv::Mat(static_cast<int>(document->height), static_cast<int>(document->width), CV_16UC4, image16).convertTo(img, CV_8UC4, 255.0 / 65535.0);
                }
                else if (document->bitsPerChannel == 32 && image32) {
                    cv::Mat(static_cast<int>(document->height), static_cast<int>(document->width), CV_32FC4, image32).convertTo(img, CV_8UC4, 255.0);
                }

                allocator.Free(image8);
                allocator.Free(image16);
                allocator.Free(image32);
            }

            DestroyImageDataSection(imageData, &allocator);
        }
    }

    // don't forget to destroy the document, and close the file.
    DestroyDocument(document, &allocator);
    file.Close();

    return img;
}


cv::Mat ImageDatabase::loadSTB(wstring_view path, std::span<const uint8_t> buf) {
    int width = 0, height = 0, originalChannels = 0;

    if (buf.empty()) {
        JARK_LOG("Empty image buffer: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }
    if (buf.size() > INT_MAX) {
        JARK_LOG("Image buffer too large: {}, size: {}", jarkUtils::wstringToUtf8(path), buf.size());
        return {};
    }

    constexpr int kMaxStbEdge = 65536;
    constexpr uint64_t kMaxStbPixels = 256ULL * 1024ULL * 1024ULL;
    int infoWidth = 0, infoHeight = 0, infoChannels = 0;
    if (!stbi_info_from_memory(buf.data(), static_cast<int>(buf.size()), &infoWidth, &infoHeight, &infoChannels) ||
        infoWidth <= 0 || infoHeight <= 0 || infoWidth > kMaxStbEdge || infoHeight > kMaxStbEdge ||
        static_cast<uint64_t>(infoWidth) * static_cast<uint64_t>(infoHeight) > kMaxStbPixels) {
        JARK_LOG("Rejected STB image dimensions: {}, {}x{}", jarkUtils::wstringToUtf8(path), infoWidth, infoHeight);
        return {};
    }

    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pxData{
        stbi_load_from_memory(buf.data(), (int)buf.size(), &width, &height, &originalChannels, STBI_rgb_alpha),
        stbi_image_free
    };

    if (!pxData || width <= 0 || height <= 0 || width > kMaxStbEdge || height > kMaxStbEdge ||
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) > kMaxStbPixels) {
        JARK_LOG("Failed to load image: {}, reason: {}", jarkUtils::wstringToUtf8(path), stbi_failure_reason());
        return {};
    }

    try {
        cv::Mat rgba(height, width, CV_8UC4, pxData.get(), width * 4ULL);
        cv::Mat bgra;
        cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
        return bgra;
    }
    catch ([[maybe_unused]] const std::exception& e) {
        JARK_LOG("Exception while processing image {}: {}", jarkUtils::wstringToUtf8(path), e.what());
    }

    return {};
}


ImageAsset ImageDatabase::loadSVG(wstring_view path, std::span<const uint8_t> buf) {
    // lunasvg 没有内置字体，<text> 要先注册系统字体（见 jark::ensureVectorFonts）；
    // 函数内静态惰性初始化，缩略图服务的兜底解码线程也会解码 SVG，天然线程安全
    const bool hasFont = jark::ensureVectorFonts();
    (void)hasFont;

    SVGPreprocessor preprocessor;
    auto SVGData = preprocessor.preprocessSVG((const char*)buf.data(), buf.size());

    auto dataPtr = SVGData.empty() ? (const char*)buf.data() : SVGData.data();
    size_t dataBytes = SVGData.empty() ? buf.size() : SVGData.length();

    auto document = lunasvg::Document::loadFromData(dataPtr, dataBytes);
    if (!document) {
        JARK_LOG("Failed to load SVG data {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    const double documentWidth = document->width();
    const double documentHeight = document->height();
    if (!std::isfinite(documentWidth) || !std::isfinite(documentHeight) ||
        documentWidth < 1.0 || documentHeight < 1.0) {
        JARK_LOG("Failed to load SVG: invalid size {}x{} {}",
            documentWidth, documentHeight, jarkUtils::wstringToUtf8(path));
        return {};
    }

    // 保留矢量文档：位图按当前缩放需要的光栅尺寸按需生成（见 VectorImage.h）
    auto vectorImage = std::make_shared<jark::VectorImage>();
    vectorImage->document = std::move(document);
    // 先在 double 域夹取再转 int，避免超大 SVG 宽高（如 1e12）转 32 位 int 溢出成负数后被夹成 1px。
    const double maxIntrinsicEdge = static_cast<double>(jark::VECTOR_RASTER_MAX_EDGE * 4);
    vectorImage->intrinsicWidth = static_cast<int>(std::llround(std::clamp(documentWidth, 1.0, maxIntrinsicEdge)));
    vectorImage->intrinsicHeight = static_cast<int>(std::llround(std::clamp(documentHeight, 1.0, maxIntrinsicEdge)));

    // 首帧先渲染较小的位图，空闲后会按实际缩放升级到需要的分辨率
    auto raster = jark::renderVectorImageAtEdge(*vectorImage, jark::initialVectorRasterEdge(*vectorImage));
    if (raster.empty()) {
        JARK_LOG("Failed to render SVG to bitmap {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    vectorImage->rasterWidth = raster.cols;
    vectorImage->rasterHeight = raster.rows;

    ImageAsset imageAsset{ ImageFormat::Still, std::move(raster) };
    imageAsset.vectorSource = std::move(vectorImage);
    return imageAsset;
}


cv::Mat ImageDatabase::loadImageWinCOM(wstring_view path, std::span<const uint8_t> buf) {
    if (buf.empty()) {
        JARK_LOG("WIC buffer is empty: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    if (buf.size() > std::numeric_limits<DWORD>::max()) {
        JARK_LOG("WIC buffer is too large: {} bytes {}", buf.size(), jarkUtils::wstringToUtf8(path));
        return {};
    }

    ScopedComApartment com;
    if (!com.isUsable()) {
        JARK_LOG("Failed to initialize COM library for WIC: 0x{:X}", static_cast<unsigned long>(com.result()));
        return {};
    }

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.put()));
    if (FAILED(hr)) {
        JARK_LOG("Failed to create WIC Imaging Factory: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(stream.put());
    if (FAILED(hr)) {
        JARK_LOG("Failed to create WIC stream: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    hr = stream->InitializeFromMemory(
        const_cast<BYTE*>(buf.data()),
        static_cast<DWORD>(buf.size()));
    if (FAILED(hr)) {
        JARK_LOG("Failed to initialize WIC memory stream: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put());
    if (FAILED(hr)) {
        JARK_LOG("Failed to create WIC decoder from stream: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.put());
    if (FAILED(hr)) {
        JARK_LOG("Failed to get WIC frame: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    UINT width = 0;
    UINT height = 0;
    hr = frame->GetSize(&width, &height);
    if (FAILED(hr)) {
        JARK_LOG("Failed to get WIC image size: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }
    if (width == 0 || height == 0 ||
        width > static_cast<UINT>(std::numeric_limits<int>::max()) ||
        height > static_cast<UINT>(std::numeric_limits<int>::max())) {
        JARK_LOG("Invalid WIC image size: {}x{} {}", width, height, jarkUtils::wstringToUtf8(path));
        return {};
    }

    constexpr size_t bytesPerPixel = 4;
    const size_t widthBytes = static_cast<size_t>(width) * bytesPerPixel;
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (widthBytes > std::numeric_limits<UINT>::max() ||
        pixelCount > std::numeric_limits<size_t>::max() / bytesPerPixel) {
        JARK_LOG("WIC image size overflows: {}x{} {}", width, height, jarkUtils::wstringToUtf8(path));
        return {};
    }

    const size_t bufferBytes = pixelCount * bytesPerPixel;
    if (bufferBytes > std::numeric_limits<UINT>::max()) {
        JARK_LOG("WIC pixel buffer is too large: {} bytes {}", bufferBytes, jarkUtils::wstringToUtf8(path));
        return {};
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.put());
    if (FAILED(hr)) {
        JARK_LOG("Failed to create WIC format converter: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    hr = converter->Initialize(
        frame.get(),
        GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        JARK_LOG("Failed to initialize WIC format converter: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    cv::Mat mat;
    try {
        mat = cv::Mat(static_cast<int>(height), static_cast<int>(width), CV_8UC4);
    }
    catch ([[maybe_unused]] const std::exception& e) {
        JARK_LOG("Failed to allocate WIC image buffer: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
        return {};
    }

    hr = converter->CopyPixels(
        nullptr,
        static_cast<UINT>(widthBytes),
        static_cast<UINT>(bufferBytes),
        mat.data);
    if (FAILED(hr)) {
        JARK_LOG("Failed to copy WIC pixels: 0x{:X}", static_cast<unsigned long>(hr));
        return {};
    }

    return mat;
}

static std::string parseImageAssetInfo(wstring_view path, ImageAsset& imageAsset) {
    std::ostringstream oss;
    oss << "图像信息：" << jarkUtils::wstringToUtf8(path) << '\n';

    auto& image = imageAsset.primaryFrame;

    if (image.empty() && imageAsset.frames.empty() && !imageAsset.packedImage && imageAsset.exifInfo.empty()) {
        oss << "图像为空，无法解析信息";
        return oss.str();
    }

    if (!image.empty()) {
        oss << "====== 主图信息 ======\n";

        oss << "宽度：" << image.cols << '\n';
        oss << "高度：" << image.rows << '\n';

        int channels = image.channels();
        oss << "通道：" << channels << '\n';

        int depth = image.depth();
        std::string depthStr;
        switch (depth) {
        case CV_8U:  depthStr = "8U (8位无符号)"; break;
        case CV_8S:  depthStr = "8S (8位有符号)"; break;
        case CV_16U: depthStr = "16U (16位无符号)"; break;
        case CV_16S: depthStr = "16S (16位有符号)"; break;
        case CV_32S: depthStr = "32S (32位有符号整数)"; break;
        case CV_32F: depthStr = "32F (32位浮点)"; break;
        case CV_64F: depthStr = "64F (64位浮点)"; break;
        default:     depthStr = "未知类型 (" + std::to_string(depth) + ")"; break;
        }
        oss << "位深度：" << depthStr << '\n';

        int type = image.type();
        oss << "数据类型：" << type << " (CV_"
            << ((depth == CV_8U) ? "8U" :
                (depth == CV_8S) ? "8S" :
                (depth == CV_16U) ? "16U" :
                (depth == CV_16S) ? "16S" :
                (depth == CV_32S) ? "32S" :
                (depth == CV_32F) ? "32F" :
                (depth == CV_64F) ? "64F" : "UNKNOWN")
            << "C" << channels << ")\n";

        oss << "总像素数：" << (static_cast<int64_t>(image.rows) * image.cols) << '\n';
        oss << "总字节数：" << image.total() * image.elemSize() << '\n';
        oss << "每像素字节数：" << image.elemSize() << '\n';
        oss << "每通道字节数：" << image.elemSize1() << '\n';
        oss << "内存连续：" << (image.isContinuous() ? "是" : "否") << '\n';
        oss << "步长(行距)：" << image.step << " 字节\n";

        if (channels == 1) {
            oss << "色彩空间：灰度图\n";
        }
        else if (channels == 3) {
            oss << "色彩空间：RGB/BGR（需根据读取方式确认）\n";
        }
        else if (channels == 4) {
            oss << "色彩空间：RGBA/BGRA（含Alpha通道）\n";
        }
        else {
            oss << "色彩空间：多通道(" << channels << "通道)\n";
        }

        if (depth == CV_8U) {
            oss << "注：通常由 imread 读取的图像为8位无符号整数\n";
        }
    }
    else if (imageAsset.packedImage) {
        const cv::Size size = imageAsset.imageSize();
        oss << "====== 主图信息 ======\n";
        oss << "宽度：" << size.width << '\n';
        oss << "高度：" << size.height << '\n';
        oss << "通道：3（无损分块压缩）\n";
        oss << "位深度：8U (8位无符号)\n";
        oss << "总像素数：" << (static_cast<int64_t>(size.height) * size.width) << '\n';
        oss << "压缩图像内存：" << imageAsset.packedImage->storageBytes() << " 字节\n";
    }

    if (!imageAsset.frames.empty()) {
        oss << "====== 动态帧信息 ======\n";

        oss << "首帧宽度：" << imageAsset.frames[0].cols << '\n';
        oss << "首帧高度：" << imageAsset.frames[0].rows << '\n';
        oss << "帧数量：" << imageAsset.frames.size() << '\n';
        oss << "各帧时长(ms): ";
        int idx = 0;
        for (const auto& duration : imageAsset.frameDurations) {
            oss << std::format("[{}]{}, ", idx++, duration);
        }
        oss << '\n';
    }

    if (!imageAsset.exifInfo.empty()) {
        oss << imageAsset.exifInfo;
    }

    return oss.str();
}

// 只接受 8 位通道；按行扫描有限极值以兼容非连续 ROI 并防止 NaN/±Inf 导致全图变黑。
void ImageDatabase::convertMatToCV_8U(cv::Mat& mat) {
    if (mat.empty() || mat.depth() == CV_8U)
        return;

    auto convertFloatTo8U = [&](auto tag) {
        using ScalarT = decltype(tag);
        const int channels = mat.channels();
        double minVal = (std::numeric_limits<double>::infinity)();
        double maxVal = -(std::numeric_limits<double>::infinity)();
        for (int y = 0; y < mat.rows; ++y) {
            const ScalarT* row = mat.ptr<ScalarT>(y);
            const size_t count = static_cast<size_t>(mat.cols) * channels;
            for (size_t i = 0; i < count; ++i) {
                const double v = static_cast<double>(row[i]);
                if (std::isfinite(v)) {
                    if (v < minVal) minVal = v;
                    if (v > maxVal) maxVal = v;
                }
            }
        }
        cv::Mat dst(mat.rows, mat.cols, CV_MAKETYPE(CV_8U, channels));
        const bool hasFinite = std::isfinite(minVal) && std::isfinite(maxVal);
        const bool unitRange = hasFinite && minVal >= 0.0 && maxVal <= 1.0;
        const bool constantRange = hasFinite && minVal == maxVal;
        const double invSpan = (hasFinite && !unitRange && !constantRange && std::isfinite(maxVal - minVal) && (maxVal - minVal) > 0.0)
            ? (255.0 / (maxVal - minVal)) : 0.0;
        for (int y = 0; y < mat.rows; ++y) {
            const ScalarT* src = mat.ptr<ScalarT>(y);
            uint8_t* out = dst.ptr<uint8_t>(y);
            const size_t count = static_cast<size_t>(mat.cols) * channels;
            for (size_t i = 0; i < count; ++i) {
                const double v = static_cast<double>(src[i]);
                if (!std::isfinite(v)) {
                    out[i] = (std::isinf(v) && v > 0.0) ? 255 : 0;
                }
                else if (unitRange) {
                    out[i] = cv::saturate_cast<uint8_t>(v * 255.0);
                }
                else if (constantRange) {
                    out[i] = 128;
                }
                else if (invSpan > 0.0) {
                    out[i] = cv::saturate_cast<uint8_t>((v - minVal) * invSpan);
                }
                else {
                    out[i] = 0;
                }
            }
        }
        mat = std::move(dst);
    };

    switch (mat.depth()) {
    case CV_16U:
        mat.convertTo(mat, CV_8U, 255.0 / 65535.0);
        break;
    case CV_32F:
        convertFloatTo8U(float{});
        break;
    case CV_64F:
        convertFloatTo8U(double{});
        break;
    default: {
        cv::Mat floatTmp;
        mat.convertTo(floatTmp, CV_64F);
        mat = std::move(floatTmp);
        convertFloatTo8U(double{});
        break;
    }
    }
}

static void convertImageAssetToCV_8U(ImageAsset& imageAsset) {
    ImageDatabase::convertMatToCV_8U(imageAsset.primaryFrame);
    for (auto& frame : imageAsset.frames) {
        ImageDatabase::convertMatToCV_8U(frame);
    }
}

// 已支持 gif apng png webp 动图
ImageAsset ImageDatabase::loadAnimation(wstring_view path, std::span<const uint8_t> buf) {
    cv::Animation animation;
    ImageAsset imageAsset;

    if (buf.empty() || buf.size() > static_cast<size_t>(INT_MAX))
        return imageAsset;

    bool success = false;
    try {
        success = cv::imdecodeanimation(
            cv::Mat(1, static_cast<int>(buf.size()), CV_8UC1, const_cast<uint8_t*>(buf.data())),
            animation);
    }
    catch (const std::exception& e) {
        JARK_LOG("cv::imdecodeanimation exception: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
        return imageAsset;
    }

    if (!success || animation.frames.empty())
        return imageAsset; // 解码失败（format 保持 None），交由 myLoader 继续尝试后续路由
    if (animation.frames.size() == 1) {
        imageAsset.format = ImageFormat::Still;
        imageAsset.primaryFrame = std::move(animation.frames[0]);
    }
    else {
        constexpr size_t kMaxAnimFrames = 4096;
        constexpr uint64_t kMaxAnimBytes = 512ULL << 20;
        uint64_t totalBytes = 0;
        const size_t limit = (std::min)(animation.frames.size(), kMaxAnimFrames);
        imageAsset.frames.reserve(limit);
        imageAsset.frameDurations.reserve(limit);
        for (size_t i = 0; i < limit; ++i) {
            auto& frame = animation.frames[i];
            if (frame.empty())
                continue;
            const uint64_t bytes = static_cast<uint64_t>(frame.total()) * frame.elemSize();
            if (!imageAsset.frames.empty() &&
                (bytes > kMaxAnimBytes || totalBytes > kMaxAnimBytes - bytes)) {
                JARK_LOG("Animation memory budget exceeded at frame {}: {}", i, jarkUtils::wstringToUtf8(path));
                break;
            }
            totalBytes += bytes;
            imageAsset.frames.emplace_back(std::move(frame));
            int duration = i < animation.durations.size() ? animation.durations[i] : 16;
            if (duration <= 0)
                duration = 16;
            imageAsset.frameDurations.emplace_back(duration);
        }
        if (imageAsset.frames.empty())
            return imageAsset;
        if (imageAsset.frames.size() == 1) {
            imageAsset.format = ImageFormat::Still;
            imageAsset.primaryFrame = std::move(imageAsset.frames[0]);
            imageAsset.frames.clear();
            imageAsset.frameDurations.clear();
        }
        else {
            imageAsset.format = ImageFormat::Animated;
        }
    }
    return imageAsset;
}

// tiff 多页图片
ImageAsset ImageDatabase::loadTiff(wstring_view path, std::span<const uint8_t> buf) {
    ImageAsset imageAsset;

    if (buf.empty() || buf.size() > static_cast<size_t>(INT_MAX)) {
        JARK_LOG("TIFF buffer empty or > INT_MAX: {}", jarkUtils::wstringToUtf8(path));
        imageAsset.format = ImageFormat::None;
        return imageAsset;
    }

    vector<cv::Mat> frames;
    bool multiPageSuccess = false;

    try {
        multiPageSuccess = cv::imdecodemulti(
            cv::Mat(1, static_cast<int>(buf.size()), CV_8UC1, const_cast<uint8_t*>(buf.data())), 
            cv::IMREAD_UNCHANGED, frames);
    }
    catch ([[maybe_unused]] const std::exception& e) {
        JARK_LOG("cv::imdecodemulti exception: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
        multiPageSuccess = false;
    }

    if (!multiPageSuccess || frames.empty()) {
        JARK_LOG("cv::imdecodemulti failed, fallback to cv::imdecode: {}", jarkUtils::wstringToUtf8(path));
        cv::Mat singleFrame;
        try {
            singleFrame = cv::imdecode(cv::Mat(1, static_cast<int>(buf.size()), CV_8UC1, const_cast<uint8_t*>(buf.data())), 
                cv::IMREAD_UNCHANGED);
        }
        catch ([[maybe_unused]] const std::exception& e) {
            JARK_LOG("cv::imdecode exception: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
            imageAsset.format = ImageFormat::None;
            return imageAsset;
        }

        if (singleFrame.empty()) {
            JARK_LOG("cv::imdecode failed: {}", jarkUtils::wstringToUtf8(path));
            imageAsset.format = ImageFormat::None;
            return imageAsset;
        }

        frames.push_back(std::move(singleFrame));
    }

    constexpr size_t kMaxTiffPages = 4096;
    constexpr uint64_t kMaxTiffAnimBytes = 512ULL << 20;
    uint64_t totalBytes = 0;
    vector<cv::Mat> validFrames;
    validFrames.reserve((std::min)(frames.size(), kMaxTiffPages));

    for (auto& frame : frames) {
        if (frame.empty()) {
            JARK_LOG("TIFF frame is empty: {}", jarkUtils::wstringToUtf8(path));
            imageAsset.format = ImageFormat::None;
            return imageAsset;
        }

        if (frame.channels() == 1)
            cv::cvtColor(frame, frame, cv::COLOR_GRAY2BGR);

        if (frame.channels() != 3 && frame.channels() != 4) {
            JARK_LOG("TIFF unsupport channel: {}", frame.channels());
            imageAsset.format = ImageFormat::None;
            return imageAsset;
        }

        const uint64_t frameBytes = static_cast<uint64_t>(frame.total()) * frame.elemSize();
        if (validFrames.size() >= kMaxTiffPages ||
            (!validFrames.empty() && (frameBytes > kMaxTiffAnimBytes || totalBytes > kMaxTiffAnimBytes - frameBytes))) {
            break;
        }
        totalBytes += frameBytes;
        validFrames.emplace_back(std::move(frame));
    }

    if (validFrames.size() == 1) {
        imageAsset.format = ImageFormat::Still;
        imageAsset.primaryFrame = std::move(validFrames[0]);
    }
    else {
        imageAsset.format = ImageFormat::Animated;
        imageAsset.frames = std::move(validFrames);
        imageAsset.frameDurations.resize(imageAsset.frames.size(), 1000);
    }

    if (imageAsset.format == ImageFormat::Still) {
        auto icc = ColorManager::readEmbeddedIccProfile(path, buf);
        if (auto color = jark::pqColorMatrix(2, 2, icc))
            setPqImage(imageAsset, *color);
        else if (GlobalVar::settingParameter.enableColorManagement)
            imageAsset.iccProfile = std::move(icc);
    }
    // 静态 32-bit 浮点 TIFF 延后至 loader() 先识别线性 HDR 再降位，保留真实 HDR 动态范围。
    if (imageAsset.format != ImageFormat::Still || imageAsset.primaryFrame.depth() != CV_32F)
        convertImageAssetToCV_8U(imageAsset);
    return imageAsset;
}

cv::Mat ImageDatabase::loadImageOpenCV(wstring_view path, std::span<const uint8_t> buf, bool keepDepth) {
    if (buf.empty() || buf.size() > INT_MAX)
        return {};
    cv::Mat img;
    try {
        img = cv::imdecode(
            cv::Mat(1, static_cast<int>(buf.size()), CV_8UC1, const_cast<uint8_t*>(buf.data())), 
            cv::IMREAD_UNCHANGED);
    }
    catch ([[maybe_unused]] const cv::Exception& e) {
        JARK_LOG("cvMat cannot decode: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
        return {};
    }

    if (img.empty()) {
        JARK_LOG("cvMat cannot decode: {}", jarkUtils::wstringToUtf8(path));
        return {};
    }

    if (img.channels() == 1)
        cv::cvtColor(img, img, cv::COLOR_GRAY2BGR);

    if (img.channels() != 3 && img.channels() != 4) {
        JARK_LOG("cvMat unsupport channel: {}", img.channels());
        return {};
    }

    if (!keepDepth)
        convertMatToCV_8U(img);

    return img;
}


// 辅助函数，用于从 PFM 头信息中提取尺寸和比例因子
static bool parsePFMHeader(std::span<const uint8_t> buf, int& width, int& height, float& scaleFactor, bool& isColor, size_t& dataOffset) {
    // 最小头部需要至少 "PF\n1 1\n1\n" = 10 字节
    if (buf.size() < 10) {
        JARK_LOG("PFM buffer too small!");
        return false;
    }

    string header(reinterpret_cast<const char*>(buf.data()), 2);

    // 判断是否是RGB（PF）或灰度（Pf）
    if (header == "PF") {
        isColor = true;
    }
    else if (header == "Pf") {
        isColor = false;
    }
    else {
        JARK_LOG("Invalid PFM format!");
        return false;
    }

    // 查找下一行的宽度和高度
    size_t maxOffset = buf.size() > 100 ? 100 : buf.size();
    size_t offset = 2;

    // 先检查边界再访问
    while (offset < maxOffset && (buf[offset] == '\n' || buf[offset] == '\r' ||
        buf[offset] == ' ' || buf[offset] == '\t')) offset++;
    if (offset >= maxOffset) {
        JARK_LOG("PFM header truncated at dimension line!");
        return false;
    }

    string dimLine;
    while (offset < maxOffset && buf[offset] != '\n') dimLine += buf[offset++];
    if (offset >= maxOffset) {
        JARK_LOG("PFM header truncated in dimension line!");
        return false;
    }

    switch (sscanf(dimLine.c_str(), "%d %d", &width, &height)) {
    case 1: {
        offset++;
        if (offset >= maxOffset) {
            JARK_LOG("PFM header truncated after first dimension!");
            return false;
        }
        string dimLine2;
        while (offset < maxOffset && buf[offset] != '\n') dimLine2 += buf[offset++];
        if (offset >= maxOffset) {
            JARK_LOG("PFM header truncated in second dimension!");
            return false;
        }
        if (sscanf(dimLine2.c_str(), "%d", &height) != 1) {
            JARK_LOG("parsePFMHeader fail to parse height!");
            return false;
        }
    }break;

    case 2:break;

    default: {
        JARK_LOG("parsePFMHeader fail to parse dimensions!");
        return false;
    }
    }

    // 查找比例因子
    offset++;
    if (offset >= maxOffset) {
        JARK_LOG("PFM header truncated before scale factor!");
        return false;
    }

    string scaleLine;
    while (offset < maxOffset && buf[offset] != '\n') scaleLine += buf[offset++];
    if (offset >= maxOffset) {
        JARK_LOG("PFM header truncated in scale factor!");
        return false;
    }

    // 捕获 std::stof 异常
    try {
        scaleFactor = std::stof(scaleLine);
    }
    catch (const std::invalid_argument&) {
        JARK_LOG("Invalid scale factor format!");
        return false;
    }
    catch (const std::out_of_range&) {
        JARK_LOG("Scale factor out of range!");
        return false;
    }

    dataOffset = offset + 1;

    return true;
}


cv::Mat ImageDatabase::loadPFM(wstring_view path, std::span<const uint8_t> buf) {
    int width, height;
    float scaleFactor;
    bool isColor;
    size_t dataOffset;

    // 解析 PFM 头信息
    if (!parsePFMHeader(buf, width, height, scaleFactor, isColor, dataOffset)) {
        JARK_LOG("Failed to parse PFM header!");
        return {};
    }

    // 校验宽高为正数
    if (width <= 0 || height <= 0) {
        JARK_LOG("Invalid PFM dimensions: width={}, height={}", width, height);
        return {};
    }

    // 校验比例因子：必须为有限非零值，避免除零与 NaN 污染
    if (!std::isfinite(scaleFactor) || scaleFactor == 0.0f) {
        JARK_LOG("Invalid PFM scale factor!");
        return {};
    }

    // 校验尺寸上限（防止过大分配）
    constexpr int MAX_DIMENSION = 65536;  // 64K 像素
    constexpr uint64_t kMaxPfmPixels = 256ULL * 1024ULL * 1024ULL;
    if (width > MAX_DIMENSION || height > MAX_DIMENSION ||
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) > kMaxPfmPixels) {
        JARK_LOG("PFM dimensions too large: {}x{} (max {})", width, height, MAX_DIMENSION);
        return {};
    }

    // 校验 dataOffset 在 buf 范围内
    if (dataOffset > buf.size()) {
        JARK_LOG("PFM dataOffset {} exceeds buffer size {}", dataOffset, buf.size());
        return {};
    }

    // 计算所需像素数据大小，使用溢出安全检查
    const int channels = isColor ? 3 : 1;
    const size_t bytesPerPixel = sizeof(float) * channels;
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (pixelCount > SIZE_MAX / bytesPerPixel) {
        JARK_LOG("PFM data size overflow");
        return {};
    }
    const size_t requiredDataSize = pixelCount * bytesPerPixel;

    // 检查 dataOffset + requiredDataSize 是否溢出或超出 buf
    if (requiredDataSize > buf.size() - dataOffset) {
        JARK_LOG("PFM data size {} exceeds available buffer {}", requiredDataSize, buf.size() - dataOffset);
        return {};
    }

    // PFM 规范：扫描线恒为自底向上存储；scaleFactor > 0 表示大端浮点，< 0 表示小端浮点。
    const bool bigEndian = scaleFactor > 0.0f;
    const float invScale = 255.0f / std::fabs(scaleFactor);
    const uint8_t* srcBytes = buf.data() + dataOffset;
    const size_t rowFloats = static_cast<size_t>(width) * static_cast<size_t>(channels);
    const size_t rowBytes = rowFloats * sizeof(float);

    cv::Mat out(height, width, CV_8UC3);
    auto readFloat = [bigEndian](const uint8_t* p) noexcept -> float {
        uint32_t raw = 0;
        std::memcpy(&raw, p, sizeof(raw));
        if (bigEndian) {
            raw = (raw >> 24) | ((raw >> 8) & 0x0000FF00u) | ((raw << 8) & 0x00FF0000u) | (raw << 24);
        }
        float v = 0.0f;
        std::memcpy(&v, &raw, sizeof(v));
        return v;
    };
    auto toByte = [invScale](float v) noexcept -> uint8_t {
        if (!std::isfinite(v)) return 0;
        const float scaled = v * invScale;
        if (!std::isfinite(scaled)) return scaled > 0.0f ? 255 : 0;
        return static_cast<uint8_t>(std::clamp(scaled, 0.0f, 255.0f));
    };

    for (int y = 0; y < height; ++y) {
        const uint8_t* srcRow = srcBytes + static_cast<size_t>(height - 1 - y) * rowBytes;
        auto* dstRow = out.ptr<cv::Vec3b>(y);
        if (isColor) {
            for (int x = 0; x < width; ++x) {
                const uint8_t* px = srcRow + static_cast<size_t>(x) * 3u * sizeof(float);
                const uint8_t r = toByte(readFloat(px + 0));
                const uint8_t g = toByte(readFloat(px + 4));
                const uint8_t b = toByte(readFloat(px + 8));
                dstRow[x] = cv::Vec3b(b, g, r);
            }
        }
        else {
            for (int x = 0; x < width; ++x) {
                const uint8_t g = toByte(readFloat(srcRow + static_cast<size_t>(x) * sizeof(float)));
                dstRow[x] = cv::Vec3b(g, g, g);
            }
        }
    }

    return out;
}


cv::Mat ImageDatabase::loadQOI(wstring_view path, std::span<const uint8_t> buf) {
    if (buf.size() < 14 || buf.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
        return {};
    if (buf[0] != 'q' || buf[1] != 'o' || buf[2] != 'i' || buf[3] != 'f')
        return {};

    // 解码前先校验 QOI 14 字节头尺寸，避免大尺寸头部触发数百 MB~1.6 GiB 分配。
    const uint32_t headerW = (uint32_t(buf[4]) << 24) | (uint32_t(buf[5]) << 16) |
        (uint32_t(buf[6]) << 8) | uint32_t(buf[7]);
    const uint32_t headerH = (uint32_t(buf[8]) << 24) | (uint32_t(buf[9]) << 16) |
        (uint32_t(buf[10]) << 8) | uint32_t(buf[11]);
    constexpr uint32_t kMaxQoiEdge = 65536;
    constexpr uint64_t kMaxQoiPixels = 256ULL * 1024ULL * 1024ULL;
    if (headerW == 0 || headerH == 0 || headerW > kMaxQoiEdge || headerH > kMaxQoiEdge ||
        static_cast<uint64_t>(headerW) * static_cast<uint64_t>(headerH) > kMaxQoiPixels)
        return {};

    qoi_desc desc{};
    std::unique_ptr<void, decltype(&free)> pixels(
        qoi_decode(buf.data(), static_cast<int>(buf.size()), &desc, 0), free);
    if (!pixels || desc.width == 0 || desc.height == 0 ||
        desc.width > kMaxQoiEdge || desc.height > kMaxQoiEdge)
        return {};

    cv::Mat dst;
    switch (desc.channels) {
    case 3: { // RGB
        cv::Mat src(static_cast<int>(desc.height), static_cast<int>(desc.width), CV_8UC3, pixels.get());
        cv::cvtColor(src, dst, cv::COLOR_RGB2BGR);
        break;
    }
    case 4: { // RGBA
        cv::Mat src(static_cast<int>(desc.height), static_cast<int>(desc.width), CV_8UC4, pixels.get());
        cv::cvtColor(src, dst, cv::COLOR_RGBA2BGRA);
        break;
    }
    default:
        break;
    }
    return dst;
}

// PCX文件头结构
#pragma pack(push, 1)
struct PCXHeader {
    uint8_t manufacturer;      // 固定为0x0A
    uint8_t version;           // 版本号
    uint8_t encoding;          // 编码方式(1=RLE)
    uint8_t bitsPerPixel;      // 每像素位数
    uint16_t xMin, yMin;       // 图像左上角坐标
    uint16_t xMax, yMax;       // 图像右下角坐标
    uint16_t hDpi, vDpi;       // 水平和垂直DPI
    uint8_t colormap[48];      // 16色调色板
    uint8_t reserved;          // 保留字节
    uint8_t numPlanes;         // 颜色平面数
    uint16_t bytesPerLine;     // 每行字节数
    uint16_t paletteInfo;      // 调色板类型
    uint16_t hScreenSize;      // 水平屏幕尺寸
    uint16_t vScreenSize;      // 垂直屏幕尺寸
    uint8_t filler[54];        // 填充到128字节
};
#pragma pack(pop)

// RLE解码函数
static std::vector<uint8_t> decodeRLE(const uint8_t* data, size_t dataSize, size_t expectedSize) {
    std::vector<uint8_t> decoded;
    decoded.reserve(expectedSize);

    size_t pos = 0;
    while (pos < dataSize && decoded.size() < expectedSize) {
        uint8_t byte = data[pos++];

        // 如果高2位为11，表示是RLE编码
        if ((byte & 0xC0) == 0xC0) {
            uint8_t count = byte & 0x3F;  // 重复次数
            if (pos >= dataSize) break;
            uint8_t value = data[pos++];   // 要重复的值

            for (int i = 0; i < count && decoded.size() < expectedSize; i++) {
                decoded.push_back(value);
            }
        }
        else {
            decoded.push_back(byte);
        }
    }

    return decoded;
}

cv::Mat ImageDatabase::loadPCX(wstring_view path, std::span<const uint8_t> buf) {
    if (buf.size() < sizeof(PCXHeader)) {
        JARK_LOG("文件太小，不是有效的PCX文件");
        return cv::Mat();
    }

    PCXHeader header;
    std::memcpy(&header, buf.data(), sizeof(PCXHeader));

    // 验证
    if (header.manufacturer != 0x0A) {
        JARK_LOG("无效的PCX文件标识");
        return cv::Mat();
    }

    int width = header.xMax - header.xMin + 1;
    int height = header.yMax - header.yMin + 1;

    if (width <= 0 || height <= 0) {
        JARK_LOG("无效的图像尺寸 {} x {}", width, height);
        return cv::Mat();
    }

    // 先验证支持的位深/平面数与行跨度，再限制总解码预算，避免 bytesPerLine 越界与超大预分配 OOM
    size_t minBytesPerLine = 0;
    if (header.bitsPerPixel == 8 && (header.numPlanes == 1 || header.numPlanes == 3 || header.numPlanes == 4)) {
        minBytesPerLine = static_cast<size_t>(width);
    }
    else if (header.bitsPerPixel == 1 && header.numPlanes == 1) {
        minBytesPerLine = (static_cast<size_t>(width) + 7u) / 8u;
    }
    else {
        JARK_LOG("不支持的PCX格式: {} bpp, {} planes", (int)header.bitsPerPixel, (int)header.numPlanes);
        return cv::Mat();
    }

    if (header.bytesPerLine == 0 || static_cast<size_t>(header.bytesPerLine) < minBytesPerLine) {
        JARK_LOG("无效的PCX行字节数: bytesPerLine={}, min={}", header.bytesPerLine, minBytesPerLine);
        return cv::Mat();
    }

    // 解码图像数据
    const uint8_t* imageData = buf.data() + sizeof(PCXHeader);
    size_t imageDataSize = buf.size() - sizeof(PCXHeader);

    // 处理256色调色板(如果存在)：必须基于 imageDataSize 判断，避免 769..896 字节文件造成无符号下溢
    std::vector<cv::Vec3b> palette;
    if (header.bitsPerPixel == 8 && header.numPlanes == 1) {
        if (imageDataSize >= 769 && buf[buf.size() - 769] == 0x0C) {
            imageDataSize -= 769;
            const uint8_t* paletteData = buf.data() + buf.size() - 768;

            for (int i = 0; i < 256; i++) {
                uint8_t r = paletteData[i * 3];
                uint8_t g = paletteData[i * 3 + 1];
                uint8_t b = paletteData[i * 3 + 2];
                palette.push_back(cv::Vec3b(b, g, r));  // OpenCV使用BGR
            }
        }
    }

    // 计算每行总字节数并校验上限与 RLE 理论最大膨胀比（每 2 字节最多展开 63 字节）
    constexpr uint64_t kMaxPcxDecodedBytes = 256ULL * 1024ULL * 1024ULL;
    const size_t bytesPerLine = static_cast<size_t>(header.bytesPerLine);
    const size_t bytesPerScanline = bytesPerLine * static_cast<size_t>(header.numPlanes);
    const uint64_t expectedSize64 = static_cast<uint64_t>(bytesPerScanline) * static_cast<uint64_t>(height);
    if (expectedSize64 == 0 || expectedSize64 > kMaxPcxDecodedBytes ||
        imageDataSize == 0 || (expectedSize64 + 62ULL) / 63ULL > imageDataSize) {
        JARK_LOG("PCX解码尺寸超限或数据不足: {}x{}, expected={}, input={}",
            width, height, expectedSize64, imageDataSize);
        return cv::Mat();
    }
    const size_t expectedSize = static_cast<size_t>(expectedSize64);

    // RLE解码
    std::vector<uint8_t> decoded = decodeRLE(imageData, imageDataSize, expectedSize);

    if (decoded.size() < expectedSize) {
        JARK_LOG("解码数据不完整");
        return cv::Mat();
    }

    cv::Mat result;

    // 根据位深度和平面数处理图像
    if (header.bitsPerPixel == 8 && header.numPlanes == 1) {
        // 256色索引图像
        result = cv::Mat(height, width, CV_8UC3);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerLine;
            for (int x = 0; x < width; x++) {
                uint8_t index = decoded[rowOffset + static_cast<size_t>(x)];
                if (!palette.empty()) {
                    result.at<cv::Vec3b>(y, x) = palette[index];
                }
                else {
                    result.at<cv::Vec3b>(y, x) = cv::Vec3b(index, index, index);
                }
            }
        }
    }
    else if (header.bitsPerPixel == 8 && header.numPlanes == 3) {
        // 24位RGB图像(平面格式)
        result = cv::Mat(height, width, CV_8UC3);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerScanline;
            for (int x = 0; x < width; x++) {
                const size_t ux = static_cast<size_t>(x);
                uint8_t r = decoded[rowOffset + ux];
                uint8_t g = decoded[rowOffset + bytesPerLine + ux];
                uint8_t b = decoded[rowOffset + bytesPerLine * 2u + ux];
                result.at<cv::Vec3b>(y, x) = cv::Vec3b(b, g, r);
            }
        }
    }
    else if (header.bitsPerPixel == 8 && header.numPlanes == 4) {
        // 32位RGBA图像(平面格式)
        result = cv::Mat(height, width, CV_8UC4);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerScanline;
            for (int x = 0; x < width; x++) {
                const size_t ux = static_cast<size_t>(x);
                uint8_t r = decoded[rowOffset + ux];
                uint8_t g = decoded[rowOffset + bytesPerLine + ux];
                uint8_t b = decoded[rowOffset + bytesPerLine * 2u + ux];
                uint8_t a = decoded[rowOffset + bytesPerLine * 3u + ux];
                result.at<cv::Vec4b>(y, x) = cv::Vec4b(b, g, r, a);
            }
        }
    }
    else if (header.bitsPerPixel == 1 && header.numPlanes == 1) {
        // 单色图像
        result = cv::Mat(height, width, CV_8UC1);

        for (int y = 0; y < height; y++) {
            const size_t rowOffset = static_cast<size_t>(y) * bytesPerLine;
            for (int x = 0; x < width; x++) {
                const size_t byteIdx = rowOffset + static_cast<size_t>(x / 8);
                int bitIdx = 7 - (x % 8);
                uint8_t pixel = (decoded[byteIdx] >> bitIdx) & 1;
                result.at<uint8_t>(y, x) = pixel ? 255 : 0;
            }
        }
    }

    return result;
}

cv::Mat ImageDatabase::loadBLP(std::wstring_view path, std::span<const uint8_t> buf) {
    if (buf.size() < 4) {
        JARK_LOG("[ERROR] BLP: buffer too small to contain magic ({} bytes)", buf.size());
        return {};
    }

    uint32_t magic = 0;
    std::memcpy(&magic, buf.data(), sizeof(magic));

    const blpDecoder::BufView view{ buf.data(), buf.size() };

    if (magic == blpDecoder::kMagicBLP1) return decodeBLP1(view);
    if (magic == blpDecoder::kMagicBLP2) return decodeBLP2(view);

    JARK_LOG("[ERROR] BLP: unrecognised magic 0x{:08X}", magic);
    return {};
}

static std::tuple<std::vector<uint8_t>, std::vector<uint8_t>, std::string, std::string> unzipLivp(std::span<const uint8_t> livpFileBuff) {
    zlib_filefunc64_def memory_filefunc{};

    struct membuf {
        std::span<const uint8_t> buffer;
        size_t position = 0;
    } mem = { livpFileBuff, 0 };

    memory_filefunc.opaque = static_cast<voidpf>(&mem);

    memory_filefunc.zopen64_file = [](voidpf opaque, const void*, int) -> voidpf {
        return opaque;
    };

    memory_filefunc.zread_file = [](voidpf opaque, voidpf, void* buf, uLong size) -> uLong {
        auto* m = static_cast<membuf*>(opaque);
        if (!m || m->position > m->buffer.size()) return 0;
        const size_t remaining = m->buffer.size() - m->position;
        const size_t to_read = (std::min)(static_cast<size_t>(size), remaining);
        if (to_read > 0) {
            std::memcpy(buf, m->buffer.data() + m->position, to_read);
            m->position += to_read;
        }
        return static_cast<uLong>(to_read);
    };

    memory_filefunc.zwrite_file = [](voidpf, voidpf, const void*, uLong) -> uLong {
        return 0;
    };

    memory_filefunc.ztell64_file = [](voidpf opaque, voidpf) -> ZPOS64_T {
        auto* m = static_cast<membuf*>(opaque);
        return m ? static_cast<ZPOS64_T>(m->position) : 0;
    };

    memory_filefunc.zseek64_file = [](voidpf opaque, voidpf, ZPOS64_T offset, int origin) -> long {
        auto* m = static_cast<membuf*>(opaque);
        if (!m) return -1;
        const uint64_t size64 = static_cast<uint64_t>(m->buffer.size());
        const uint64_t cur64 = static_cast<uint64_t>(m->position);
        uint64_t target64 = 0;
        switch (origin) {
        case ZLIB_FILEFUNC_SEEK_CUR:
            if (static_cast<int64_t>(offset) < 0) {
                const uint64_t delta = static_cast<uint64_t>(-static_cast<int64_t>(offset));
                if (delta > cur64) return -1;
                target64 = cur64 - delta;
            }
            else {
                if (offset > size64 - cur64) return -1;
                target64 = cur64 + offset;
            }
            break;
        case ZLIB_FILEFUNC_SEEK_END:
            if (static_cast<int64_t>(offset) < 0) {
                const uint64_t delta = static_cast<uint64_t>(-static_cast<int64_t>(offset));
                if (delta > size64) return -1;
                target64 = size64 - delta;
            }
            else {
                if (offset != 0) return -1;
                target64 = size64;
            }
            break;
        case ZLIB_FILEFUNC_SEEK_SET:
            target64 = offset;
            break;
        default:
            return -1;
        }
        if (target64 > size64) return -1;
        m->position = static_cast<size_t>(target64);
        return 0;
    };

    memory_filefunc.zclose_file = [](voidpf, voidpf) -> int { return 0; };
    memory_filefunc.zerror_file = [](voidpf, voidpf) -> int { return 0; };

    unzFile zipfile = unzOpen2_64("__memory__", &memory_filefunc);
    if (!zipfile) {
        return {};
    }
    struct UnzGuard {
        unzFile handle = nullptr;
        ~UnzGuard() {
            if (handle) unzClose(handle);
        }
    } zipGuard{ zipfile };

    if (unzGoToFirstFile(zipfile) != UNZ_OK) {
        return {};
    }

    constexpr uint64_t kMaxLivpImageBytes = 256ULL << 20;
    constexpr uint64_t kMaxLivpVideoBytes = MAX_PLAYABLE_VIDEO_BYTES;

    auto readCurrentEntry = [zipfile](uint64_t expectedSize, uint64_t maxBytes, std::vector<uint8_t>& out) -> bool {
        out.clear();
        if (expectedSize == 0 || expectedSize > maxBytes ||
            expectedSize > static_cast<uint64_t>((std::numeric_limits<int>::max)())) {
            return false;
        }
        if (unzOpenCurrentFile(zipfile) != UNZ_OK) {
            return false;
        }
        struct EntryGuard {
            unzFile handle;
            ~EntryGuard() { unzCloseCurrentFile(handle); }
        } entryGuard{ zipfile };

        out.reserve(static_cast<size_t>((std::min<uint64_t>)(expectedSize, 1ULL << 20)));
        std::array<uint8_t, 65536> chunk{};
        while (true) {
            const int n = unzReadCurrentFile(zipfile, chunk.data(), static_cast<unsigned>(chunk.size()));
            if (n < 0) {
                out.clear();
                return false;
            }
            if (n == 0)
                break;
            if (out.size() + static_cast<size_t>(n) > static_cast<size_t>(maxBytes)) {
                out.clear();
                return false;
            }
            out.insert(out.end(), chunk.data(), chunk.data() + n);
        }
        if (out.size() != static_cast<size_t>(expectedSize)) {
            out.clear();
            return false;
        }
        return true;
    };

    std::vector<uint8_t> image_data;
    std::vector<uint8_t> video_data;
    std::string imgExt;
    std::string videoExt;

    do {
        unz_file_info64 file_info{};
        char filename[256] = { 0 };

        if (unzGetCurrentFileInfo64(zipfile, &file_info, filename, sizeof(filename) - 1, nullptr, 0, nullptr, 0) != UNZ_OK) {
            continue;
        }
        filename[sizeof(filename) - 1] = '\0';
        if (file_info.size_filename >= sizeof(filename)) {
            continue; // 条目名被截断，避免用截断后的后缀误判格式
        }

        std::string file_name(filename);
        if (file_name.length() < 4)
            continue;

        const size_t tailStart = file_name.length() > 5 ? file_name.length() - 5 : 0;
        for (size_t i = tailStart; i < file_name.length(); ++i)
            file_name[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(file_name[i])));

        if (file_name.ends_with(".jpg") || file_name.ends_with(".jpeg") ||
            file_name.ends_with(".heic") || file_name.ends_with(".heif")) {
            std::vector<uint8_t> candidate;
            if (readCurrentEntry(file_info.uncompressed_size, kMaxLivpImageBytes, candidate)) {
                image_data = std::move(candidate);
                imgExt = (file_name.ends_with(".heic") || file_name.ends_with(".heif")) ? "heic" : "jpg";
            }
        }
        else if (file_name.ends_with(".mov") || file_name.ends_with(".mp4")) {
            std::vector<uint8_t> candidate;
            if (readCurrentEntry(file_info.uncompressed_size, kMaxLivpVideoBytes, candidate)) {
                video_data = std::move(candidate);
                videoExt = file_name.ends_with(".mov") ? "mov" : "mp4";
            }
        }
    } while (unzGoToNextFile(zipfile) == UNZ_OK);

    return { std::move(image_data), std::move(video_data), std::move(imgExt), std::move(videoExt) };
}


void ImageDatabase::handleExifOrientation(int orientation, cv::Mat& img) {
    // 与 Ultra HDR GainMap 共用同一标准 EXIF 方向变换（修复旧版将方向 5/7 翻转对调的问题）。
    jark::applyExifOrientation(orientation, img);
}

// 苹果实况照片
ImageAsset ImageDatabase::loadLivp(wstring_view path, std::span<const uint8_t> fileBuf) {
    auto [imageFileData, videoFileData, imageExt, videoExt] = unzipLivp(fileBuf);
    if (imageFileData.empty()) {
        auto exifInfo = ExifParse::getSimpleInfo(path, 0, 0, fileBuf.data(), fileBuf.size());
        return { ImageFormat::None, {}, {}, {}, exifInfo };
    }

    // 部分设备将 HEIC 条目命名为 .jpg；解码、方向和 ICC 必须依据内容保持一致。
    const auto imageFormat = jark::sniffFileFormat(imageFileData);
    const bool isHeif = imageFormat == jark::FileFormat::Heif ||
        (imageFormat == jark::FileFormat::Unknown && (imageExt == "heic" || imageExt == "heif"));
    ImageAsset imageAsset = isHeif ? loadHeic(path, imageFileData)
        : ImageAsset{ ImageFormat::Still, loadImageOpenCV(path, imageFileData) };
    auto& img = imageAsset.primaryFrame;

    const auto exifDetail = ExifParse::getExifDetail(path, imageFileData.data(), imageFileData.size());
    if (!isHeif) { // HEIC 已经在解码过程应用了裁剪/旋转/镜像等操作
        handleExifOrientation(exifDetail.orientation, img);
    }
    const int imageOrientation = exifDetail.orientation;
    imageAsset.exifInfo = ExifParse::getSimpleInfo(path, img.cols, img.rows, fileBuf.data(), fileBuf.size()) + exifDetail.text;

    // 视频交给实时播放器播放（带声音），静态图作为首帧展示；
    // 不再预解码成帧序列——一段短视频解成上百帧动辄上百 MB 内存。
    imageAsset.orientation = imageOrientation;
    if (!videoFileData.empty()) {
        auto videoSource = std::make_shared<jark::VideoSource>();
        videoSource->data = std::move(videoFileData);
        videoSource->extension = jarkUtils::utf8ToWstring(videoExt); // zip 里的条目名，导出时保持原样
        imageAsset.videoSource = std::move(videoSource);
    }

    if (GlobalVar::settingParameter.enableColorManagement && !isHeif)
        imageAsset.iccProfile = ColorManager::readEmbeddedIccProfile(path, imageFileData);
    return imageAsset;
}

// 从xmp获取视频数据大小  https://developer.android.com/media/platform/motion-photo-format?hl=zh-cn
// 旧标准（MicroVideo）    Xmp.GCamera.MicroVideoOffset: xxxx
// 新标准（MotionPhoto）   Xmp.Container.Directory[xxx]/Item:Length: xxxx
static size_t getVideoSize(string_view exifStr) {
    constexpr std::string_view targetKey1 = "Xmp.GCamera.MicroVideoOffset: ";
    constexpr size_t targetKey1Len = targetKey1.length();

    size_t valueStart = 0;
    size_t pos = exifStr.find(targetKey1);
    if (pos != std::string::npos) {
        valueStart = pos + targetKey1Len;
    }
    else {
        pos = exifStr.find("Item:Semantic: MotionPhoto");
        if (pos == std::string::npos) {
            return 0;
        }
        constexpr std::string_view targetKey2 = "Item:Length: ";
        constexpr size_t targetKey2Len = targetKey2.length();
        pos = exifStr.find(targetKey2, pos);
        if (pos == std::string::npos) {
            return 0;
        }
        valueStart = pos + targetKey2Len;
    }

    size_t valueEnd = valueStart;
    while (valueEnd < exifStr.length() && '0' <= exifStr[valueEnd] && exifStr[valueEnd] <= '9')
        valueEnd++;

    if (valueEnd <= valueStart) {
        return 0;
    }

    uint64_t value = 0;
    const auto [endPtr, ec] = std::from_chars(exifStr.data() + valueStart, exifStr.data() + valueEnd, value);
    if (ec != std::errc{} || endPtr != exifStr.data() + valueEnd) {
        return 0;
    }
    return static_cast<size_t>(value);
}

static std::vector<std::wstring> getVideoCandidatePaths(std::wstring_view imagePath) {
    const std::wstring fullPath(imagePath);
    const auto lastDot = fullPath.find_last_of(L'.');
    const bool hasExtension = (lastDot != std::wstring::npos) && (lastDot + 1 < fullPath.size());
    const std::wstring pathWithoutExtension = hasExtension ? fullPath.substr(0, lastDot) : fullPath;

    return {
        pathWithoutExtension + L".mov",
        pathWithoutExtension + L".mp4",
    };
}

// 同目录同名侧车视频（苹果/VIVO 等）
struct SidecarVideo {
    std::vector<uint8_t> data;
    std::wstring extension;
};

// 苹果/VIVO 等把视频放在同目录同名文件里：读取其字节交给播放器
static SidecarVideo readMotionPhotoSidecarVideo(wstring_view path) {
    for (const auto& videoPath : getVideoCandidatePaths(path)) {
        auto fileReader = jark::MappedFileReader(videoPath);
        if (fileReader.isEmpty())
            continue;

        const auto videoBuf = fileReader.view();
        if (videoBuf.size() >= MIN_VIDEO_BUFF_SIZE && videoBuf.size() <= MAX_PLAYABLE_VIDEO_BYTES) {
            SidecarVideo sidecar;
            sidecar.data.assign(videoBuf.begin(), videoBuf.end());
            sidecar.extension = videoPath.substr(videoPath.find_last_of(L'.') + 1);
            return sidecar;
        }
    }

    return {};
}

// 少数厂商导出（如 DJI）会在视频数据之后附加一小段尾部数据，视频因而不恰好结束于文件末尾：
// 按「文件大小 - videoSize」反推会把起点挪进视频内部，MP4 里的采样偏移随之整体错位，
// 表现为能识别出视频轨但解码全是乱码（Invalid NAL unit size）。
// MP4 起始盒判定：'ftyp' + 长度字段合理（8~4096）且不越界
static bool isFtypBoxAt(std::span<const uint8_t> fileBuf, size_t pos) {
    if (pos + 8 > fileBuf.size())
        return false;
    const uint8_t* p = fileBuf.data() + pos;
    if (p[4] != 'f' || p[5] != 't' || p[6] != 'y' || p[7] != 'p')
        return false;
    const uint32_t boxSize =
        (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    return boxSize >= 8 && boxSize <= 4096 && pos + boxSize <= fileBuf.size();
}

// 在 [begin, end) 里找一段字节串，找不到返回 nullptr
static const uint8_t* findBytes(const uint8_t* begin, const uint8_t* end, std::string_view needle) {
    if (needle.empty() || static_cast<size_t>(end - begin) < needle.size())
        return nullptr;

    const uint8_t first = static_cast<uint8_t>(needle.front());
    for (const uint8_t* pos = begin; static_cast<size_t>(end - pos) >= needle.size();) {
        const uint8_t* hit = static_cast<const uint8_t*>(
            memchr(pos, first, static_cast<size_t>(end - pos)));
        if (!hit || static_cast<size_t>(end - hit) < needle.size())
            return nullptr;
        if (memcmp(hit, needle.data(), needle.size()) == 0)
            return hit;
        pos = hit + 1;
    }
    return nullptr;
}

// 正文里有没有实况照片标记。没有标记的文件不该走"尾部找视频"这条兜底路
// （普通 HEIC 的盒结构本身就长得像 MP4，误判会把图像数据当成视频切出去）。
static bool hasMotionPhotoMarker(std::span<const uint8_t> fileBuf) {
    const uint8_t* begin = fileBuf.data();
    const uint8_t* end = begin + fileBuf.size();
    return findBytes(begin, end, "MotionPhoto_Data") != nullptr ||         // Samsung SEFT 尾部标记
        findBytes(begin, end, "Item:Semantic=\"MotionPhoto\"") != nullptr || // Android/Samsung XMP
        findBytes(begin, end, "GCamera:MotionPhoto=\"1\"") != nullptr || // Android/Samsung XMP
        findBytes(begin, end, "MicroVideoOffset") != nullptr ||
        findBytes(begin, end, "GCamera:MicroVideo=\"1\"") != nullptr;
}

// 尾部那段 MP4 是否真的成立：从候选起点按盒长一路走到（接近）文件尾，途中必须见到 moov
// （索引不在就等于放不了），主体长度要够，末尾允许留一小段厂商尾块（如 Samsung SEFT）。
static bool isTrailerMp4At(std::span<const uint8_t> fileBuf, size_t pos) {
    const uint8_t* data = fileBuf.data();
    const size_t fileSize = fileBuf.size();

    const auto be32At = [&](size_t at) -> uint64_t {
        return (uint64_t(data[at]) << 24) | (uint64_t(data[at + 1]) << 16) |
            (uint64_t(data[at + 2]) << 8) | uint64_t(data[at + 3]);
        };

    size_t walk = pos;
    bool hasMoov = false;
    while (walk + 8 <= fileSize) {
        uint64_t boxSize = be32At(walk);
        if (boxSize == 0) { // 最后一个盒一直延伸到文件尾
            walk = fileSize;
            break;
        }
        if (boxSize == 1) { // 64 位长度
            if (walk + 16 > fileSize)
                break;
            boxSize = (be32At(walk + 8) << 32) | be32At(walk + 12);
        }
        if (boxSize < 8 || boxSize > fileSize - walk)
            break; // 盒越界：当成 MP4 到此结束，后面的厂商尾块不算
        if (memcmp(data + walk + 4, "moov", 4) == 0)
            hasMoov = true;
        walk += static_cast<size_t>(boxSize);
    }

    constexpr size_t trailerSlack = 4096; // 允许的厂商尾块大小
    return hasMoov && walk >= pos + MIN_VIDEO_BUFF_SIZE && fileSize - walk <= trailerSlack;
}

// XMP 里的视频长度缺失或明显不当（实测 Samsung "mpv2 trailer" 型写成 68）时，改用"从尾部找 MP4"：
// 扫描合法的 ftyp 盒，挑一个后面带 moov、主体走到文件尾的。找不到返回 0。
static size_t locateTrailerMp4Start(std::span<const uint8_t> fileBuf) {
    if (fileBuf.size() < MIN_VIDEO_BUFF_SIZE || !hasMotionPhotoMarker(fileBuf))
        return 0;

    for (size_t pos = 0; pos + 8 <= fileBuf.size(); ++pos) {
        if (fileBuf.size() - pos < MIN_VIDEO_BUFF_SIZE)
            break; // 剩余空间已不够装视频，往后更不够

        if (!isFtypBoxAt(fileBuf, pos) || pos + 12 > fileBuf.size())
            continue;

        // HEIF/AVIF 自己的 ftyp 盒也满足上面的形状，按品牌排除掉
        static constexpr std::string_view heifBrands[] = {
            "heic", "heix", "heim", "heis", "hevc", "hevx", "mif1", "msf1", "avif", "avis" };
        const std::string_view brand(reinterpret_cast<const char*>(fileBuf.data() + pos + 8), 4);
        if (std::ranges::find(heifBrands, brand) != std::end(heifBrands))
            continue;

        if (!isTrailerMp4At(fileBuf, pos))
            continue;

        JARK_LOG("MotionPhoto: trailer MP4 located at {} (size {})", pos, fileBuf.size() - pos);
        return pos;
    }
    return 0;
}

// 在期望起点附近搜索合法的 MP4 首个 ftyp 盒定位真实起点，
// 多个候选取离期望起点最近者；找不到时保持原起点（常规 Android 实况照片本就对齐）。
static size_t locateMotionPhotoVideoStart(std::span<const uint8_t> fileBuf, size_t videoSize) {
    const size_t expectedStart = fileBuf.size() - videoSize;

    if (isFtypBoxAt(fileBuf, expectedStart))
        return expectedStart;

    constexpr size_t searchRange = 8192;
    const size_t searchBegin = expectedStart > searchRange ? expectedStart - searchRange : 0;
    const size_t searchEnd = (std::min)(expectedStart + searchRange, fileBuf.size() - 8);

    size_t bestStart = std::numeric_limits<size_t>::max();
    size_t bestDistance = std::numeric_limits<size_t>::max();
    for (size_t pos = searchBegin; pos <= searchEnd; pos++) {
        if (!isFtypBoxAt(fileBuf, pos))
            continue;
        const size_t distance = pos > expectedStart ? pos - expectedStart : expectedStart - pos;
        if (distance < bestDistance) {
            bestDistance = distance;
            bestStart = pos;
        }
    }

    if (bestStart == std::numeric_limits<size_t>::max()) {
        JARK_LOG("MotionPhoto: no MP4 ftyp box near expected start {}, keep size-based slice", expectedStart);
        return expectedStart;
    }

    JARK_LOG("MotionPhoto: video start adjusted from {} to {} (videoSize: {})", expectedStart, bestStart, videoSize);
    return bestStart;
}

// Android 实况照片 jpg/jpeg/heic/heif
ImageAsset ImageDatabase::loadMotionPhoto(wstring_view path, std::span<const uint8_t> fileBuf, bool isJPG = false) {
    ImageAsset imageAsset = isJPG ? ImageAsset{ ImageFormat::Still, loadImageOpenCV(path, fileBuf) }
        : loadHeic(path, fileBuf);
    auto& img = imageAsset.primaryFrame;
    if (img.empty())
        img = loadImageWinCOM(path, fileBuf);

    if (img.empty()) {
        auto exifInfo = ExifParse::getSimpleInfo(path, 0, 0, fileBuf.data(), fileBuf.size());
        return { ImageFormat::None, {}, {}, {}, exifInfo };
    }

    const auto exifDetail = ExifParse::getExifDetail(path, fileBuf.data(), fileBuf.size());
    imageAsset.exifInfo = ExifParse::getSimpleInfo(path, img.cols, img.rows, fileBuf.data(), fileBuf.size()) +
        exifDetail.text;

    if (isJPG || isSimpleExifStill(fileBuf)) {
        // JPEG stores display orientation in EXIF. For eligible HEIF, there are no irot/imir/clap
        // properties, so EXIF Orientation is the only geometric transform to apply.
        handleExifOrientation(exifDetail.orientation, img);
        if (imageAsset.hdrImage && !imageAsset.hdrImage->baseImage.empty())
            handleExifOrientation(exifDetail.orientation, imageAsset.hdrImage->baseImage);
    }

    // 视频源：Android 动态照片的尾部视频，或同目录下的同名视频文件
    imageAsset.format = ImageFormat::Still;
    imageAsset.orientation = exifDetail.orientation;

    const size_t videoSize = getVideoSize(imageAsset.exifInfo);
    auto videoSource = std::make_shared<jark::VideoSource>();
    if (videoSize >= MIN_VIDEO_BUFF_SIZE && videoSize < fileBuf.size()) {
        // 尾部视频不一定贴着文件末尾（DJI 等导出带尾块），先定位真实起点再切片
        const size_t videoStart = locateMotionPhotoVideoStart(fileBuf, videoSize);
        const size_t videoLength = (std::min)(videoSize, fileBuf.size() - videoStart);
        videoSource->data.assign(fileBuf.data() + videoStart, fileBuf.data() + videoStart + videoLength);
        videoSource->extension = L"mp4";
    }
    else if (auto sidecar = readMotionPhotoSidecarVideo(path); !sidecar.data.empty()) {
        videoSource->data = std::move(sidecar.data);
        videoSource->extension = std::move(sidecar.extension);
    }
    else if (const size_t trailerStart = locateTrailerMp4Start(fileBuf); trailerStart != 0) {
        // 长度字段缺失或明显不当（Samsung "versionless / mpv2 trailer" 型）：
        // 视频明明挂在文件尾部却整段用不上，实况照片会退化成静态图。
        videoSource->data.assign(fileBuf.data() + trailerStart, fileBuf.data() + fileBuf.size());
        videoSource->extension = L"mp4";
    }

    if (!videoSource->data.empty())
        imageAsset.videoSource = std::move(videoSource);

    if (isJPG && (findBytes(fileBuf.data(), fileBuf.data() + fileBuf.size(), "GainMap") != nullptr ||
        findBytes(fileBuf.data(), fileBuf.data() + fileBuf.size(), "MPF") != nullptr)) {
        auto embeddedIcc = ColorManager::readEmbeddedIccProfile(path, fileBuf);
        if (auto hdr = jark::tryExtractJpegUltraHdr(fileBuf, imageAsset.primaryFrame, exifDetail.orientation, embeddedIcc)) {
            if (!imageAsset.exifInfo.empty() && imageAsset.exifInfo.back() != '\n')
                imageAsset.exifInfo += '\n';
            imageAsset.exifInfo += std::format("HDR: {}\n", hdr->description);
            imageAsset.hdrImage = std::move(hdr);
        }
        if (GlobalVar::settingParameter.enableColorManagement && imageAsset.iccProfile.empty() && !embeddedIcc.empty())
            imageAsset.iccProfile = std::move(embeddedIcc);
    }
    return imageAsset;
}

namespace {
    // 取小写扩展名（不含点）。只看文件名部分，避免目录名中的点造成误判。
    wstring lowerExtension(const wstring& path) {
        const auto slashPos = path.find_last_of(L"\\/");
        const auto dotPos = path.rfind(L'.');
        if (dotPos == std::wstring::npos || (slashPos != std::wstring::npos && dotPos < slashPos))
            return {};

        auto ext = path.substr(dotPos + 1);
        for (auto& c : ext)
            c = static_cast<wchar_t>(std::towlower(c));
        return ext;
    }

}

bool ImageDatabase::isDecodeFailed(const ImageAsset& imageAsset) noexcept {
    return imageAsset.format == ImageFormat::None ||
        (imageAsset.primaryFrame.empty() && imageAsset.frames.empty() && !imageAsset.packedImage);
}

void ImageDatabase::applyExifInfo(ImageAsset& imageAsset, const wstring& path, std::span<const uint8_t> buf, ExifPolicy policy) {
    if (policy == ExifPolicy::None)
        return;

    const cv::Size size = imageAsset.imageSize();
    const int width = size.width;
    const int height = size.height;

    imageAsset.exifInfo = ExifParse::getSimpleInfo(path, width, height, buf.data(), buf.size());

    if (policy == ExifPolicy::SimpleOnly)
        return;

    const auto exifDetail = ExifParse::getExifDetail(path, buf.data(), buf.size());
    imageAsset.exifInfo += exifDetail.text;
    imageAsset.orientation = exifDetail.orientation;

    if (policy != ExifPolicy::FullWithOrientation || imageAsset.primaryFrame.empty())
        return;

    // RAW 解码过程已应用裁剪/旋转/镜像，不再重复处理
    if (supportRaw.contains(lowerExtension(path)))
        return;

    handleExifOrientation(exifDetail.orientation, imageAsset.primaryFrame);
    if (imageAsset.hdrImage)
        handleExifOrientation(exifDetail.orientation, imageAsset.hdrImage->baseImage);
}

int ImageDatabase::composeExifOrientation(int sourceOrientation, int viewRotation) noexcept {
    // EXIF 的八种方向包含旋转和镜像；查看器只增加直角旋转，用小表合成避免像素变换计算。
    static constexpr int composed[8][4] = {
        { 1, 8, 3, 6 },
        { 2, 5, 4, 7 },
        { 3, 6, 1, 8 },
        { 4, 7, 2, 5 },
        { 5, 4, 7, 2 },
        { 6, 1, 8, 3 },
        { 7, 2, 5, 4 },
        { 8, 3, 6, 1 },
    };
    if (sourceOrientation < 1 || sourceOrientation > 8)
        sourceOrientation = 1;
    return composed[sourceOrientation - 1][viewRotation & 3];
}

static bool hasHeifContainerTransform(std::span<const uint8_t> encoded) {
    if (encoded.size() < 12)
        return true;

    HeifContextPtr context(heif_context_alloc());
    if (!context)
        return true;
    if (heif_context_read_from_memory_without_copy(context.get(), encoded.data(), encoded.size(), nullptr).code)
        return true;
    if (heif_context_get_number_of_top_level_images(context.get()) != 1)
        return true;

    heif_item_id primaryId = 0;
    if (heif_context_get_primary_image_ID(context.get(), &primaryId).code)
        return true;
    heif_image_handle* rawHandle = nullptr;
    if (heif_context_get_image_handle(context.get(), primaryId, &rawHandle).code)
        return true;
    HeifImageHandlePtr handle(rawHandle);
    if (heif_image_handle_get_number_of_auxiliary_images(handle.get(), 0) != 0)
        return true; // 首版不触碰增益图等附属图像。

    const int propertyCount = heif_item_get_transformation_properties(context.get(), primaryId, nullptr, 0);
    if (propertyCount < 0)
        return true;
    std::vector<heif_property_id> properties(static_cast<size_t>(propertyCount));
    if (propertyCount > 0 && heif_item_get_transformation_properties(context.get(), primaryId,
        properties.data(), propertyCount) != propertyCount)
        return true;

    for (const heif_property_id property : properties) {
        switch (heif_item_get_property_type(context.get(), primaryId, property)) {
        case heif_item_property_type_transform_rotation:
        case heif_item_property_type_transform_mirror:
            return true;
        case heif_item_property_type_transform_crop: {
            const int width = heif_image_handle_get_ispe_width(handle.get());
            const int height = heif_image_handle_get_ispe_height(handle.get());
            if (width <= 0 || height <= 0)
                return true;
            int left = 0, top = 0, right = 0, bottom = 0;
            heif_item_get_property_transform_crop_borders(context.get(), primaryId, property,
                width, height, &left, &top, &right, &bottom);
            if (left || top || right || bottom)
                return true;
            break; // identity clap is emitted by some encoders and does not change pixels.
        }
        default:
            return true;
        }
    }
    return false;
}

static bool locateHeifExifOrientation(std::span<const uint8_t> encoded, size_t& fileOffset,
    int& orientation, bool& littleEndian) {
    if (encoded.size() < 12)
        return false;

    HeifContextPtr context(heif_context_alloc());
    if (!context || heif_context_read_from_memory_without_copy(
        context.get(), encoded.data(), encoded.size(), nullptr).code)
        return false;

    heif_image_handle* rawHandle = nullptr;
    if (heif_context_get_primary_image_handle(context.get(), &rawHandle).code)
        return false;
    HeifImageHandlePtr handle(rawHandle);
    if (heif_image_handle_get_number_of_metadata_blocks(handle.get(), "Exif") != 1)
        return false;

    heif_item_id metadataId = 0;
    if (heif_image_handle_get_list_of_metadata_block_IDs(handle.get(), "Exif", &metadataId, 1) != 1)
        return false;
    const char* metaType = heif_image_handle_get_metadata_type(handle.get(), metadataId);
    if (!metaType || std::string_view(metaType) != "Exif")
        return false;

    const size_t metadataSize = heif_image_handle_get_metadata_size(handle.get(), metadataId);
    if (metadataSize < 18 || metadataSize > (32u << 20))
        return false;
    std::vector<uint8_t> metadata(metadataSize);
    if (heif_image_handle_get_metadata(handle.get(), metadataId, metadata.data()).code)
        return false;

    const auto read16 = [](const uint8_t* bytes, bool little) {
        return little ? uint16_t(bytes[0] | (uint16_t(bytes[1]) << 8))
            : uint16_t((uint16_t(bytes[0]) << 8) | bytes[1]);
    };
    const auto read32 = [](const uint8_t* bytes, bool little) {
        return little ? uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
                (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24)
            : (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
                (uint32_t(bytes[2]) << 8) | uint32_t(bytes[3]);
    };

    // HEIF Exif items start with an offset to the TIFF header. Require a standard IFD0
    // Orientation SHORT with one inline value so updating it cannot resize or relocate data.
    const size_t tiffStart = size_t(4) + read32(metadata.data(), false);
    if (tiffStart > metadata.size() || metadata.size() - tiffStart < 8)
        return false;
    if (metadata[tiffStart] == 'I' && metadata[tiffStart + 1] == 'I')
        littleEndian = true;
    else if (metadata[tiffStart] == 'M' && metadata[tiffStart + 1] == 'M')
        littleEndian = false;
    else
        return false;
    if (read16(metadata.data() + tiffStart + 2, littleEndian) != 42)
        return false;

    const uint32_t ifdOffset = read32(metadata.data() + tiffStart + 4, littleEndian);
    if (ifdOffset > metadata.size() - tiffStart || metadata.size() - tiffStart - ifdOffset < 2)
        return false;
    const size_t ifdStart = tiffStart + ifdOffset;
    const uint16_t entryCount = read16(metadata.data() + ifdStart, littleEndian);
    const uint64_t ifdEnd = uint64_t(ifdStart) + 2 + uint64_t(entryCount) * 12 + 4;
    if (ifdEnd > metadata.size())
        return false;

    size_t orientationValueOffset = SIZE_MAX;
    for (uint16_t i = 0; i < entryCount; ++i) {
        const size_t entry = ifdStart + 2 + size_t(i) * 12;
        if (read16(metadata.data() + entry, littleEndian) != 0x0112)
            continue;
        if (orientationValueOffset != SIZE_MAX ||
            read16(metadata.data() + entry + 2, littleEndian) != 3 ||
            read32(metadata.data() + entry + 4, littleEndian) != 1)
            return false;
        orientationValueOffset = entry + 8;
    }
    if (orientationValueOffset == SIZE_MAX)
        return false;

    const uint16_t value = read16(metadata.data() + orientationValueOffset, littleEndian);
    if (value < 1 || value > 8)
        return false;

    // 使用线性时间 KMP 查找元数据片段，避免恶意重复字节使 std::search 退化为 O(N*M)。
    auto kmpFind = [](std::span<const uint8_t> haystack, std::span<const uint8_t> needle, size_t start) -> size_t {
        if (needle.empty() || start > haystack.size() || needle.size() > haystack.size() - start)
            return SIZE_MAX;
        std::vector<size_t> lps(needle.size(), 0);
        for (size_t i = 1, len = 0; i < needle.size();) {
            if (needle[i] == needle[len]) lps[i++] = ++len;
            else if (len > 0) len = lps[len - 1];
            else lps[i++] = 0;
        }
        for (size_t i = start, j = 0; i < haystack.size();) {
            if (haystack[i] == needle[j]) {
                ++i;
                ++j;
                if (j == needle.size())
                    return i - j;
            }
            else if (j > 0) {
                j = lps[j - 1];
            }
            else {
                ++i;
            }
        }
        return SIZE_MAX;
    };

    const size_t occurrenceOffset = kmpFind(encoded, metadata, 0);
    if (occurrenceOffset == SIZE_MAX)
        return false;
    if (kmpFind(encoded, metadata, occurrenceOffset + 1) != SIZE_MAX)
        return false; // The metadata extent must occur once, contiguously, in the input file.

    fileOffset = occurrenceOffset + orientationValueOffset;
    if (fileOffset + 2 > encoded.size())
        return false;
    orientation = value;
    return true;
}

bool ImageDatabase::isSimpleExifStill(std::span<const uint8_t> encoded) {
    const auto format = jark::sniffFileFormat(encoded);
    if (format == jark::FileFormat::Jpeg) {
        // 追加视频、MPF 多图（包括 Ultra HDR）需要维护偏移，首版不改写这些容器。
        return encoded.size() >= 4 && encoded[encoded.size() - 2] == 0xff && encoded.back() == 0xd9 &&
            !findBytes(encoded.data(), encoded.data() + encoded.size(), std::string_view("MPF\0", 4)) &&
            !findBytes(encoded.data(), encoded.data() + encoded.size(), "GainMap") &&
            !hasMotionPhotoMarker(encoded);
    }
    if (format == jark::FileFormat::Heif) {
        size_t orientationOffset = 0;
        int orientation = 1;
        bool littleEndian = true;
        return !hasMotionPhotoMarker(encoded) && !hasHeifContainerTransform(encoded) &&
            locateHeifExifOrientation(encoded, orientationOffset, orientation, littleEndian);
    }
    if (format != jark::FileFormat::Png && format != jark::FileFormat::WebP)
        return false;

    const bool png = format == jark::FileFormat::Png;
    size_t offset = png ? 8 : 12;
    while (offset < encoded.size()) {
        const size_t overhead = png ? 12 : 8;
        if (encoded.size() - offset < overhead)
            return false;
        const auto* chunk = encoded.data() + offset;
        uint32_t length = 0;
        for (int i = 0; i < 4; ++i)
            length |= uint32_t(chunk[png ? i : i + 4]) << (png ? 24 - i * 8 : i * 8);
        const std::string_view tag(reinterpret_cast<const char*>(chunk + (png ? 4 : 0)), 4);
        if ((png && tag == "acTL") || (!png && (tag == "ANIM" || tag == "ANMF")))
            return false; // 单帧 APNG / WebP 动画也不能当普通静态容器改写。
        const uint64_t total = uint64_t(length) + overhead + (!png && (length & 1));
        if (total > encoded.size() - offset)
            return false;
        if (!png && tag == "VP8X" && length >= 1 && (chunk[8] & 0x02))
            return false;
        offset += static_cast<size_t>(total);
    }
    return offset == encoded.size();
}

bool ImageDatabase::rewriteExifOrientation(std::span<const uint8_t> encoded, int viewRotation,
    std::vector<uint8_t>& rewritten) {
    rewritten.clear();
    if (encoded.empty() || (viewRotation & 3) == 0 || !isSimpleExifStill(encoded))
        return false;

    if (jark::sniffFileFormat(encoded) == jark::FileFormat::Heif) {
        size_t orientationOffset = 0;
        int sourceOrientation = 1;
        bool littleEndian = true;
        if (!locateHeifExifOrientation(encoded, orientationOffset, sourceOrientation, littleEndian))
            return false;
        rewritten.assign(encoded.begin(), encoded.end());
        const uint16_t orientation = static_cast<uint16_t>(composeExifOrientation(sourceOrientation, viewRotation));
        if (littleEndian) {
            rewritten[orientationOffset] = static_cast<uint8_t>(orientation & 0xff);
            rewritten[orientationOffset + 1] = static_cast<uint8_t>(orientation >> 8);
        }
        else {
            rewritten[orientationOffset] = static_cast<uint8_t>(orientation >> 8);
            rewritten[orientationOffset + 1] = static_cast<uint8_t>(orientation & 0xff);
        }
        return true;
    }

    try {
        auto io = std::make_unique<Exiv2::MemIo>(encoded.data(), encoded.size());
        auto image = Exiv2::ImageFactory::open(std::move(io));
        if (!image)
            return false;

        // 首版仅允许常见静态容器的成熟 EXIF 写入器；HEIF/AVIF 另有容器方向变换。
        switch (image->imageType()) {
        case Exiv2::ImageType::jpeg:
        case Exiv2::ImageType::png:
        case Exiv2::ImageType::webp:
        case Exiv2::ImageType::bmff:
            break;
        default:
            return false;
        }
        if (image->checkMode(Exiv2::mdExif) != Exiv2::amReadWrite)
            return false;

        image->readMetadata();
        int sourceOrientation = 1;
        if (const auto it = image->exifData().findKey(Exiv2::ExifKey("Exif.Image.Orientation"));
            it != image->exifData().end()) {
            try {
                const int64_t value = it->toInt64();
                if (value >= 1 && value <= 8)
                    sourceOrientation = static_cast<int>(value);
            }
            catch (const std::exception&) {
                return false;
            }
        }
        const int orientation = composeExifOrientation(sourceOrientation, viewRotation);
        image->exifData()["Exif.Image.Orientation"] = static_cast<uint16_t>(orientation);
        image->writeMetadata();

        Exiv2::BasicIo& output = image->io();
        const size_t outputSize = output.size();
        if (outputSize == 0 || outputSize == SIZE_MAX)
            return false;
        Exiv2::byte* bytes = output.mmap();
        if (!bytes)
            return false;

        rewritten.assign(bytes, bytes + outputSize);
        if (output.munmap() != 0) {
            rewritten.clear();
            return false;
        }
        return !rewritten.empty();
    }
    catch (const Exiv2::Error& error) {
        JARK_LOG("EXIF 方向写入失败: {}", error.what());
    }
    catch (const std::exception& error) {
        JARK_LOG("EXIF 方向写入失败: {}", error.what());
    }
    catch (...) {
        JARK_LOG("EXIF 方向写入失败: 未知错误");
    }
    rewritten.clear();
    return false;
}

// 仅扫描 IDAT 前的色彩与动画标记，SDR/APNG 仍走原来的解码器。
static std::optional<std::array<float, 9>> pngPqMatrix(
    std::wstring_view path, std::span<const uint8_t> bytes, std::vector<uint8_t>& icc) {
    constexpr std::array<uint8_t, 8> signature{ 137, 'P', 'N', 'G', 13, 10, 26, 10 };
    if (bytes.size() < signature.size() || !std::equal(signature.begin(), signature.end(), bytes.begin()))
        return std::nullopt;
    int primaries = 2, transfer = 2;
    bool hasIcc = false;
    for (size_t offset = signature.size(); bytes.size() - offset >= 12;) {
        const auto* chunk = bytes.data() + offset;
        const auto length = (uint32_t(chunk[0]) << 24) | (uint32_t(chunk[1]) << 16) |
            (uint32_t(chunk[2]) << 8) | chunk[3];
        if (length > bytes.size() - offset - 12)
            return std::nullopt;
        const std::string_view type(reinterpret_cast<const char*>(chunk + 4), 4);
        if (type == "acTL")
            return std::nullopt;
        if (type == "IDAT")
            break;
        if (type == "cICP" && length == 4 && chunk[10] == 0 && chunk[11] == 1) {
            primaries = chunk[8];
            transfer = chunk[9];
        }
        if (type == "iCCP")
            hasIcc = true;
        offset += size_t(length) + 12;
    }
    if (auto color = jark::pqColorMatrix(primaries, transfer))
        return color;
    if (hasIcc)
        icc = ColorManager::readEmbeddedIccProfile(path, bytes);
    return jark::pqColorMatrix(primaries, transfer, icc);
}

// 按格式分派到具体解码器。解码失败统一返回 format == ImageFormat::None（不带错误提示图），
// 以便 myLoader 继续尝试后续路由。
ImageAsset ImageDatabase::decodeByFormat(jark::FileFormat format, const wstring& path, std::span<const uint8_t> buf) {
    switch (format) {
    case jark::FileFormat::Gzip: {
        std::vector<uint8_t> decoded;
        if (!jark::formats::inflateGzip(buf, decoded)) return {};
        auto inner = jark::sniffFileFormat(decoded);
        if (inner != jark::FileFormat::Svg && inner != jark::FileFormat::Metafile) return {};
        return decodeByFormat(inner, path, decoded);
    }
    case jark::FileFormat::PaintZip: {
        std::vector<uint8_t> png;
        if (!jark::formats::extractPaintComposite(buf, png)) return {};
        auto image = loadImageOpenCV(path, png); if (image.empty()) return {};
        ImageAsset asset{ ImageFormat::Still, std::move(image) };
        applyExifInfo(asset, path, png, ExifPolicy::FullWithOrientation);
        return asset;
    }
    case jark::FileFormat::Xcf:
    case jark::FileFormat::Metafile: {
        jark::formats::Bitmap bitmap;
        bool ok = format == jark::FileFormat::Xcf ? jark::formats::decodeXcf(buf, bitmap) : jark::formats::decodeMetafile(buf, bitmap, jark::VECTOR_RASTER_INITIAL_EDGE);
        if (!ok) return {};
        ImageAsset asset{ ImageFormat::Still, cv::Mat(bitmap.height, bitmap.width, CV_8UC4, bitmap.bgra.data()).clone() };
        asset.iccProfile = std::move(bitmap.iccProfile);
        if (format == jark::FileFormat::Metafile) {
            auto vector = std::make_shared<jark::VectorImage>();
            vector->metafileData.assign(buf.begin(), buf.end());
            vector->intrinsicWidth = bitmap.intrinsicWidth; vector->intrinsicHeight = bitmap.intrinsicHeight;
            vector->rasterWidth = bitmap.width; vector->rasterHeight = bitmap.height;
            asset.vectorSource = std::move(vector);
        }
        applyExifInfo(asset, path, buf, ExifPolicy::SimpleOnly);
        return asset;
    }
    case jark::FileFormat::Aseprite: {
        jark::formats::Animation animation;
        if (!jark::formats::decodeAseprite(buf, animation)) return {};
        ImageAsset asset;
        asset.iccProfile = std::move(animation.frames.front().iccProfile);
        if (animation.frames.size() == 1) {
            asset.format = ImageFormat::Still;
            auto& frame = animation.frames.front(); asset.primaryFrame = cv::Mat(frame.height, frame.width, CV_8UC4, frame.bgra.data()).clone();
        }
        else {
            asset.format = ImageFormat::Animated;
            for (auto& frame : animation.frames) asset.frames.push_back(cv::Mat(frame.height, frame.width, CV_8UC4, frame.bgra.data()).clone());
            asset.frameDurations = std::move(animation.durations);
        }
        applyExifInfo(asset, path, buf, ExifPolicy::SimpleOnly);
        return asset;
    }
    case jark::FileFormat::Ktx:
    case jark::FileFormat::Vtf: {
        std::vector<uint8_t> dds;
        if (!jark::formats::textureToDds(buf, dds)) return {};
        return loadDDS(path, dds);
    }
    case jark::FileFormat::Video: {
        // 视频按实时播放处理：首帧作静态图，视频字节交给 MediaPlayer（含声音）
        if (buf.size() <= MAX_PLAYABLE_VIDEO_BYTES) {
            auto decoder = jark::MediaDecoder::open(buf);
            if (decoder && decoder->info().hasVideo) {
                jark::MediaDecoder::Chunk chunk;
                cv::Mat firstFrame;
                while (firstFrame.empty() && decoder->readNext(chunk)) {
                    if (chunk.type == jark::MediaDecoder::Chunk::Type::Video && !chunk.video.empty())
                        firstFrame = std::move(chunk.video);
                }

                if (!firstFrame.empty()) {
                    ImageAsset imageAsset{ ImageFormat::Still, std::move(firstFrame) };
                    auto videoSource = std::make_shared<jark::VideoSource>();
                    videoSource->data.assign(buf.begin(), buf.end());
                    videoSource->extension = lowerExtension(path); // 导出时保持原扩展名
                    imageAsset.videoSource = std::move(videoSource);
                    applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
                    return imageAsset;
                }
            }
        }

        // 兜底（视频过大或无法实时播放时）：预解码若干帧当动图播放
        auto frames = DecodeVideoFrames(buf.data(), buf.size(), MAX_VIDEO_FRAMES);
        if (frames.empty()) {
            auto img = loadImageWinCOM(path, buf);
            if (img.empty())
                return {};

            ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
            applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
            return imageAsset;
        }

        ImageAsset imageAsset;
        if (frames.size() == 1) {
            imageAsset.format = ImageFormat::Still;
            imageAsset.primaryFrame = std::move(frames[0]);
        }
        else {
            imageAsset.format = ImageFormat::Animated;
            imageAsset.frames = std::move(frames);
            imageAsset.frameDurations.assign(imageAsset.frames.size(), 33);
        }
        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Png:
    case jark::FileFormat::Gif:
    case jark::FileFormat::WebP: {
        std::vector<uint8_t> icc;
        if (format == jark::FileFormat::Png) {
            if (const auto color = pngPqMatrix(path, buf, icc)) {
                auto img = loadImageOpenCV(path, buf, true);
                if (!img.empty()) {
                    ImageAsset asset{ ImageFormat::Still, std::move(img) };
                    applyExifInfo(asset, path, buf, ExifPolicy::FullWithOrientation);
                    setPqImage(asset, *color);
                    return asset;
                }
            }
        }
        // OpenCV 支持 gif/png(apng)/webp 动图
        auto imageAsset = loadAnimation(path, buf);
        if (isDecodeFailed(imageAsset))
            return {};

        imageAsset.iccProfile = std::move(icc);
        const ExifPolicy policy = format == jark::FileFormat::Gif ? ExifPolicy::SimpleOnly
            : imageAsset.format == ImageFormat::Still ? ExifPolicy::FullWithOrientation : ExifPolicy::Full;
        applyExifInfo(imageAsset, path, buf, policy);
        return imageAsset;
    }

    case jark::FileFormat::Jpeg: {
        // 可能是 Android 动态照片（MotionPhoto）
        auto imageAsset = loadMotionPhoto(path, buf, true);
        imageAsset.jpegQuality = ExifParse::jpegQualityFromBytes(buf);
        return imageAsset;
    }

    case jark::FileFormat::Heif:
        return loadMotionPhoto(path, buf, false);

    case jark::FileFormat::Avif: {
        bool appliedContainerOrientation = false;
        auto imageAsset = loadAvif(path, buf, &appliedContainerOrientation);
        if (isDecodeFailed(imageAsset)) {
            appliedContainerOrientation = false;
            auto img = loadImageWinCOM(path, buf);
            if (img.empty())
                return {};
            imageAsset = ImageAsset{ ImageFormat::Still, std::move(img) };
        }

        // 若 AVIF 容器已携带 irot/imir，按 MIAF 规范不再重复叠加 EXIF Orientation。
        applyExifInfo(imageAsset, path, buf,
            appliedContainerOrientation ? ExifPolicy::Full : ExifPolicy::FullWithOrientation);
        return imageAsset;
    }

    case jark::FileFormat::Jxl: {
        auto imageAsset = loadJXL(path, buf);
        if (isDecodeFailed(imageAsset)) {
            auto img = loadImageWinCOM(path, buf);
            if (img.empty())
                return {};
            imageAsset = ImageAsset{ ImageFormat::Still, std::move(img) };
        }

        applyExifInfo(imageAsset, path, buf, ExifPolicy::Full);
        return imageAsset;
    }

    case jark::FileFormat::Wp2: {
        auto imageAsset = loadWP2(path, buf);
        if (isDecodeFailed(imageAsset))
            return {};

        applyExifInfo(imageAsset, path, buf, ExifPolicy::Full);
        return imageAsset;
    }

    case jark::FileFormat::Tiff: {
        // 多页 TIFF；失败时退化为 WIC
        auto imageAsset = loadTiff(path, buf);
        if (isDecodeFailed(imageAsset)) {
            auto img = loadImageWinCOM(path, buf);
            if (img.empty())
                return {};
            imageAsset = ImageAsset{ ImageFormat::Still, std::move(img) };
        }

        applyExifInfo(imageAsset, path, buf, ExifPolicy::Full);
        return imageAsset;
    }

    case jark::FileFormat::Raw: {
        auto img = loadRaw(path, buf);
        if (img.empty())
            img = loadImageWinCOM(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::Full); // RAW 不重复应用方向
        return imageAsset;
    }

    case jark::FileFormat::Psd: {
        jark::PsdBitmap bitmap;
        if (jark::decodePsdComposite(buf, bitmap)) {
            ImageAsset asset{ ImageFormat::Still,
                cv::Mat(bitmap.height, bitmap.width, CV_8UC4, bitmap.bgra.data()).clone() };
            asset.iccProfile = std::move(bitmap.iccProfile);
            applyExifInfo(asset, path, buf, ExifPolicy::FullWithOrientation);
            return asset;
        }
        // 8/16 位失败不能回退去读“未保存合成图”的白色占位；旧 RGB 路径仅兜底其它位深。
        if (buf.size() >= 26 && buf[22] == 0 && (buf[23] == 8 || buf[23] == 16))
            return {};
        // psd_sdk 必须在 stb 前：stb 的 16 位 RLE 会静默解出错误透明度。
        auto img = loadPSD(path, buf);
        if (img.empty())
            img = loadSTB(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::FullWithOrientation);
        return imageAsset;
    }

    case jark::FileFormat::Ani: {
        jark::icons::Ani ani;
        if (!jark::icons::parseAni(buf, ani)) return {};
        std::vector<cv::Mat> decoded;
        int width = 0, height = 0;
        size_t bytes = 0;
        for (auto icon : ani.icons) {
            auto single = jark::icons::largestIcon(icon);
            auto [img, info] = loadICO(path, single);
            if (img.empty()) return {};
            bytes += img.total() * img.elemSize();
            if (bytes > (512ull << 20)) return {};
            width = (std::max)(width, img.cols); height = (std::max)(height, img.rows);
            decoded.push_back(std::move(img));
        }
        if (uint64_t(width) * height * 4 * decoded.size() > (512ull << 20)) return {};
        // 不同帧的目录可能列出不同尺寸，统一透明画布保持播放几何稳定。
        for (auto& img : decoded) {
            cv::Mat canvas(height, width, CV_8UC4, cv::Scalar(0, 0, 0, 0));
            img.copyTo(canvas(cv::Rect(0, 0, img.cols, img.rows)));
            img = std::move(canvas);
        }
        ImageAsset asset;
        asset.format = ani.sequence.size() > 1 ? ImageFormat::Animated : ImageFormat::Still;
        if (asset.format == ImageFormat::Still) asset.primaryFrame = decoded[ani.sequence[0]];
        else {
            for (auto index : ani.sequence) asset.frames.push_back(decoded[index]);
            asset.frameDurations = std::move(ani.durations);
        }
        applyExifInfo(asset, path, buf, ExifPolicy::SimpleOnly);
        return asset;
    }
    case jark::FileFormat::Icns: {
        auto images = jark::icons::decodeIcns(buf, [&](auto data, jark::icons::Bitmap& out) {
            auto img = loadImageOpenCV(path, data);
            if (img.empty()) img = loadImageWinCOM(path, data);
            if (img.empty() || img.depth() != CV_8U || img.cols > 1024 || img.rows > 1024) return false;
            if (img.channels() == 3) cv::cvtColor(img, img, cv::COLOR_BGR2BGRA);
            else if (img.channels() == 1) cv::cvtColor(img, img, cv::COLOR_GRAY2BGRA);
            if (img.channels() != 4) return false;
            out.width = img.cols; out.height = img.rows;
            out.bgra.assign(img.data, img.data + img.total() * 4);
            return true;
        });
        if (images.empty()) return {};
        int width = 0, height = 0;
        for (const auto& img : images) { width += img.width; height = (std::max)(height, img.height); }
        if (uint64_t(width) * height * 4 > (512ull << 20)) return {};
        cv::Mat canvas(height, width, CV_8UC4, cv::Scalar(0, 0, 0, 0));
        int x = 0;
        for (auto& img : images) {
            cv::Mat(img.height, img.width, CV_8UC4, img.bgra.data()).copyTo(canvas(cv::Rect(x, 0, img.width, img.height)));
            x += img.width;
        }
        ImageAsset asset{ ImageFormat::Still, std::move(canvas) };
        applyExifInfo(asset, path, buf, ExifPolicy::SimpleOnly);
        return asset;
    }
    case jark::FileFormat::Cur:
    case jark::FileFormat::Ico: {
        auto [img, exifInfo] = loadICO(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        imageAsset.exifInfo = std::move(exifInfo);
        if (imageAsset.exifInfo.empty())
            applyExifInfo(imageAsset, path, buf, ExifPolicy::FullWithOrientation);
        return imageAsset;
    }

    case jark::FileFormat::Exr: {
        std::array<float, 9> toRec709{};
        auto img = jark::decodeOpenExr(buf, toRec709);
        if (img.empty())
            return {};
        ImageAsset asset{ ImageFormat::Still, std::move(img) };
        if (auto hdr = jark::tryBuildLinearHdr(asset.primaryFrame)) {
            hdr->baseToRec709 = toRec709;
            setHdrImage(asset, std::move(hdr));
        }
        else {
            asset.primaryFrame = jark::encodeLinearSdr(asset.primaryFrame, toRec709);
            asset.iccProfile = jark::hdrFallbackSrgbProfile();
        }
        applyExifInfo(asset, path, buf, ExifPolicy::SimpleOnly);
        return asset;
    }
    case jark::FileFormat::Hdr: {
        auto img = loadImageOpenCV(path, buf, true);
        if (auto hdr = jark::tryBuildLinearHdr(img)) {
            ImageAsset asset{ ImageFormat::Still };
            setHdrImage(asset, std::move(hdr));
            applyExifInfo(asset, path, buf, ExifPolicy::SimpleOnly);
            return asset;
        }
        [[fallthrough]];
    }
    case jark::FileFormat::Tga:
    case jark::FileFormat::Pic: {
        auto img = loadSTB(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Svg: {
        auto imageAsset = loadSVG(path, buf);
        if (isDecodeFailed(imageAsset))
            return {};

        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Qoi: {
        auto img = loadQOI(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Pcx: {
        auto img = loadPCX(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Blp: {
        auto img = loadBLP(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Pfm: {
        auto img = loadPFM(path, buf);
        if (img.empty())
            return {};

        ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
        applyExifInfo(imageAsset, path, buf, ExifPolicy::SimpleOnly);
        return imageAsset;
    }

    case jark::FileFormat::Dds:
        return loadDDS(path, buf); // 自带 exifInfo

    case jark::FileFormat::Lep:
        return loadLEP(path, buf); // 自带 exifInfo 与方向处理

    case jark::FileFormat::Livp:
        return loadLivp(path, buf);

    // 音频在这一层没有帧可解（它由独立播放器播，见 jark::isPlayerFile）：返回空资源，
    // 由 myLoader 按"不支持的格式"落占位——那是"请用播放器打开"，不是图片损坏
    case jark::FileFormat::Audio:
        return {};

    // 以下格式交给通用兜底（OpenCV → WIC）
    case jark::FileFormat::Bmp:
    case jark::FileFormat::Jxr:
    case jark::FileFormat::Jp2:
    case jark::FileFormat::Pnm:
    case jark::FileFormat::Ras:
    case jark::FileFormat::Unknown:
    default:
        return {};
    }
}

// 通用兜底解码：OpenCV → WIC
ImageAsset ImageDatabase::decodeFallback(const wstring& path, std::span<const uint8_t> buf) {
    auto img = loadImageOpenCV(path, buf);
    if (img.empty())
        img = loadImageWinCOM(path, buf);
    if (img.empty())
        return {};

    ImageAsset imageAsset{ ImageFormat::Still, std::move(img) };
    applyExifInfo(imageAsset, path, buf, ExifPolicy::FullWithOrientation);
    return imageAsset;
}

ImageAsset ImageDatabase::myLoader(const wstring& path) try {
    FunctionTimeCount FunctionTimeCount(__func__);
    JARK_LOG("loading: {}", jarkUtils::wstringToUtf8(path));

    // 解码失败的占位资源：只记录类型与路径，画面由界面层的 InfoScreen 按当前语言与主题实时绘制
    const auto failedAsset = [&path](PlaceholderKind kind) {
        ImageAsset asset;
        asset.format = ImageFormat::Still;
        asset.placeholder = kind;
        asset.placeholderDetail = path;
        return asset;
    };

    auto fileReader = jark::MappedFileReader(path);
    if (fileReader.isEmpty()) {
        JARK_LOG("File is empty: {}", jarkUtils::wstringToUtf8(path));
        return failedAsset(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES
            ? PlaceholderKind::FileMissing : PlaceholderKind::DecodeFailed);
    }

    auto fileBuf = fileReader.view();
    const auto ext = lowerExtension(path);

    // 路由依据：优先文件头（内容即真相），扩展名仅用于文件头无法表达的情况
    const auto sniffedFormat = jark::sniffFileFormat(fileBuf);
    auto extFormat = jark::fileFormatFromExtension(ext);
    if (extFormat == jark::FileFormat::Unknown && supportRaw.contains(ext))
        extFormat = jark::FileFormat::Raw;

    JARK_LOG("route: sniff={} ext={} ({})",
        jark::fileFormatName(sniffedFormat),
        jark::fileFormatName(extFormat),
        jarkUtils::wstringToUtf8(path));

    jark::FileFormat candidates[2] = {};
    size_t candidateCount = 0;
    const auto pushCandidate = [&](jark::FileFormat format) {
        if (format == jark::FileFormat::Unknown)
            return;
        for (size_t i = 0; i < candidateCount; ++i) {
            if (candidates[i] == format)
                return;
        }
        if (candidateCount < std::size(candidates))
            candidates[candidateCount++] = format;
    };

    // RAW / 视频 / 实况等格式的扩展名携带文件头无法表达的信息，优先按扩展名路由
    if (jark::isExtensionAuthoritative(extFormat))
        pushCandidate(extFormat);
    // KRA/ORA 必须取其合成图；失败后不能被通用 ZIP→LIVP 路由误取包内的其它图片。
    if (sniffedFormat == jark::FileFormat::PaintZip ||
        (sniffedFormat == jark::FileFormat::Livp && extFormat == jark::FileFormat::PaintZip)) {
        auto asset = decodeByFormat(jark::FileFormat::PaintZip, path, fileBuf);
        return isDecodeFailed(asset) ? failedAsset(PlaceholderKind::DecodeFailed) : asset;
    }
    // PFM 的有限 scale、尺寸与数据长度由专用解码器校验；通用兜底会重新接受非法 scale。
    if (sniffedFormat == jark::FileFormat::Pfm) {
        auto asset = decodeByFormat(sniffedFormat, path, fileBuf);
        return isDecodeFailed(asset) ? failedAsset(PlaceholderKind::DecodeFailed) : asset;
    }
    pushCandidate(sniffedFormat);
    pushCandidate(extFormat);

    string failedExifInfo;
    for (size_t i = 0; i < candidateCount; ++i) {
        auto imageAsset = decodeByFormat(candidates[i], path, fileBuf);
        if (!isDecodeFailed(imageAsset)) {
            // 解码器未提供 EXIF 时按通用策略补齐
            if (imageAsset.exifInfo.empty())
                applyExifInfo(imageAsset, path, fileBuf, ExifPolicy::FullWithOrientation);
            return imageAsset;
        }

        JARK_LOG("decode failed by {}: {}",
            jark::fileFormatName(candidates[i]), jarkUtils::wstringToUtf8(path));
        if (failedExifInfo.empty())
            failedExifInfo = std::move(imageAsset.exifInfo);
    }

    auto imageAsset = decodeFallback(path, fileBuf);
    if (!isDecodeFailed(imageAsset))
        return imageAsset;

    if (imageAsset.exifInfo.empty())
        imageAsset.exifInfo = std::move(failedExifInfo);
    if (imageAsset.exifInfo.empty())
        imageAsset.exifInfo = ExifParse::getSimpleInfo(path, 0, 0, fileBuf.data(), fileBuf.size());

    imageAsset.format = ImageFormat::Still;
    // 文件头与扩展名都识别不出 → 不是支持的格式；否则是已知格式但解码失败。
    // 音频单独归到"不支持的格式"：它由独立播放器播（见 jark::isPlayerFile），
    // 走到这里说明扩展名没认出来（比如改了名的 mp3），对看图来说是"这不是图片"，
    // 不是"这张图片坏了"
    const bool audioMedia = sniffedFormat == jark::FileFormat::Audio || extFormat == jark::FileFormat::Audio;
    imageAsset.placeholder = (audioMedia ||
        (sniffedFormat == jark::FileFormat::Unknown && extFormat == jark::FileFormat::Unknown))
        ? PlaceholderKind::UnsupportedFormat : PlaceholderKind::DecodeFailed;
    imageAsset.placeholderDetail = path;
    return imageAsset;
}
catch (const std::exception& error) {
    // 解码在预读/缩略图线程里执行；损坏输入抛出的异常不能越过线程入口终止整个进程。
    JARK_LOG("decode exception: {} [{}]", jarkUtils::wstringToUtf8(path), error.what());
    ImageAsset imageAsset;
    imageAsset.format = ImageFormat::Still;
    imageAsset.placeholder = PlaceholderKind::DecodeFailed;
    imageAsset.placeholderDetail = path;
    return imageAsset;
}


std::vector<uint8_t> ImageDatabase::readIccProfile(const std::wstring& path) {
    auto fileReader = jark::MappedFileReader(path);
    if (fileReader.isEmpty())
        return {};

    return ColorManager::readEmbeddedIccProfile(path, fileReader.view());
}

ImageAsset ImageDatabase::loader(const wstring& path) try {
    auto imageAsset = myLoader(path);

    if (imageAsset.format == ImageFormat::Still && !imageAsset.primaryFrame.empty() &&
        imageAsset.frames.empty() && !imageAsset.videoSource && !imageAsset.hdrImage &&
        !imageAsset.vectorSource && imageAsset.placeholder == PlaceholderKind::None) {
        std::wstring extension = std::filesystem::path(path).extension().wstring();
        std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
        if (extension == L".jpg" || extension == L".jpeg" || extension == L".jpe" ||
            extension == L".jfif" || extension == L".png" || extension == L".webp" ||
            extension == L".heic" || extension == L".heif") {
            // 不在解码时扫描整份文件；用户选择应用旋转时再详细检查容器结构。
            std::error_code error;
            const auto size = std::filesystem::file_size(path, error);
            if (!error) {
                const auto writeTime = std::filesystem::last_write_time(path, error);
                if (!error) {
                    imageAsset.canSaveExifRotation = true;
                    imageAsset.exifRotationFileSize = size;
                    imageAsset.exifRotationWriteTime = writeTime.time_since_epoch().count();
                }
            }
        }
    }

    if (!imageAsset.hdrImage && imageAsset.primaryFrame.depth() == CV_32F)
        setHdrImage(imageAsset, jark::tryBuildLinearHdr(imageAsset.primaryFrame));
    if (imageAsset.hdrImage)
        imageAsset.canSaveExifRotation = false;
    if (imageAsset.hdrImage && imageAsset.hdrImage->kind != jark::HdrKind::GainMap) {
        if (!imageAsset.exifInfo.empty() && imageAsset.exifInfo.back() != '\n')
            imageAsset.exifInfo += '\n';
        imageAsset.exifInfo += std::format("HDR: {}\n", imageAsset.hdrImage->description);
        imageAsset.hdrImage->displayPyramid = jark::buildDisplayPyramid(imageAsset.hdrImage->baseImage, 8192);
    }
    convertImageAssetToCV_8U(imageAsset);

    if (GlobalVar::settingParameter.enableColorManagement) {
        if (imageAsset.iccProfile.empty())
            imageAsset.iccProfile = readIccProfile(path);
        colorManager.applyToImageAsset(imageAsset);
    }

    // 解码线程在发布 asset 前准备显示层级；UI 只选择/裁剪，缩放和平移不再扫描十几亿像素。
    // 放在 ICC 后，所有层级保持同一目标色彩；编辑、打印及导出仍取 primaryFrame。
    if (imageAsset.format == ImageFormat::Still && !imageAsset.vectorSource && !imageAsset.videoSource) {
        const auto begin = std::chrono::steady_clock::now();
        imageAsset.displayPyramid = jark::buildDisplayPyramid(imageAsset.primaryFrame);
        if (!imageAsset.displayPyramid.empty())
            JARK_LOG("巨幅显示层级：{} 层，准备 {} ms", imageAsset.displayPyramid.size(),
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
    }

    // ICC 转换和显示层级准备完成后再无损压缩，视口和全图操作都使用同一份像素。
    if (imageAsset.format == ImageFormat::Still && imageAsset.frames.empty() &&
        imageAsset.primaryFrame.type() == CV_8UC3 && !imageAsset.displayPyramid.empty() &&
        !imageAsset.vectorSource && !imageAsset.videoSource && !imageAsset.hdrImage &&
        imageAsset.placeholder == PlaceholderKind::None &&
        imageAsset.primaryFrame.total() >= (size_t(64) << 20)) {
        const cv::Size size = imageAsset.primaryFrame.size();
        const auto begin = std::chrono::steady_clock::now();
        try {
            imageAsset.packedImage = jark::PackedImage::compress(imageAsset.primaryFrame);
        }
        catch (const cv::Exception& error) {
            JARK_LOG("巨幅图内存压缩失败，保留解码像素：{}", error.what());
        }
        catch (const std::bad_alloc&) {
            JARK_LOG("巨幅图内存压缩内存不足，保留解码像素");
        }
        if (imageAsset.packedImage) {
            imageAsset.primaryFrame.release();
            JARK_LOG("巨幅位图：无损内存压缩 {}x{}，{} MiB，耗时 {} ms",
                size.width, size.height, imageAsset.packedImage->storageBytes() / (1024 * 1024),
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - begin).count());
        }
        else {
            JARK_LOG("巨幅位图：无损压缩收益不足或失败，保留解码像素 {}x{}", size.width, size.height);
        }
    }

    JARK_LOG("{}", parseImageAssetInfo(path, imageAsset));

    return imageAsset;
}
catch (const std::exception& error) {
    // 兜底保护：HDR/ICC/金字塔/信息格式化阶段抛出 bad_alloc 或 cv::Exception 时不能逃逸出预读线程终止进程。
    JARK_LOG("loader post-process exception: {} [{}]", jarkUtils::wstringToUtf8(path), error.what());
    ImageAsset fallback;
    fallback.format = ImageFormat::Still;
    fallback.placeholder = PlaceholderKind::DecodeFailed;
    fallback.placeholderDetail = path;
    return fallback;
}
catch (...) {
    JARK_LOG("loader unknown exception: {}", jarkUtils::wstringToUtf8(path));
    ImageAsset fallback;
    fallback.format = ImageFormat::Still;
    fallback.placeholder = PlaceholderKind::DecodeFailed;
    fallback.placeholderDetail = path;
    return fallback;
}
