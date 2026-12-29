// windows.h 的 min/max 宏会破坏 exiv2 等第三方头文件（ImageDatabase 依赖），
// 本编译单元先关掉它们，自身的 std::min/std::max 也因此不受宏影响。
#define NOMINMAX 1

#include "BatchProcessor.h"

#include "ImageAdjust.h"
#include "ImageDatabase.h"
#include "MediaPlayer.h"
#include "PackedImage.h"
#include "jarkUtils.h"
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>

namespace jark {
namespace {

    // 批量解码复用一个解码器；线程局部，避免与界面线程的缓存/预读互相干扰
    ImageDatabase& batchDecoder() {
        // myLoader 同步解码，不需要缓存预读线程。MSVC 的 TLS 析构发生在 loader lock 内，
        // 此时 join 子线程会等它退出，而子线程退出也要 loader lock，必然互相等待。
        static thread_local ImageDatabase database(false);
        return database;
    }

    // Windows 路径不区分大小写，比较/去重前统一转小写
    std::wstring pathKey(const std::filesystem::path& path) {
        std::error_code error;
        auto normalized = std::filesystem::weakly_canonical(path, error);
        std::filesystem::path resolved;
        if (error) {
            std::error_code absError;
            resolved = std::filesystem::absolute(path, absError);
            if (absError)
                resolved = path;
            resolved = resolved.lexically_normal();
        }
        else {
            resolved = std::move(normalized);
        }
        std::wstring key = resolved.wstring();
        std::transform(key.begin(), key.end(), key.begin(), ::towlower);
        return key;
    }

    std::wstring lowerExtension(const std::filesystem::path& path) {
        std::wstring extension = path.extension().wstring();
        if (!extension.empty() && extension.front() == L'.')
            extension.erase(extension.begin());
        std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
        return extension;
    }

    bool writeEncoded(const cv::Mat& image, const std::wstring& targetPath,
        const std::wstring& extension, int quality, bool overwrite, std::wstring& error) {
        if (image.empty()) {
            error = getUIStringW(UIStringWideId::BatchImageEmpty).str();
            return false;
        }

        std::vector<int> encodeParams;
        if (extension == L"jpg" || extension == L"jpeg") {
            encodeParams = { cv::IMWRITE_JPEG_QUALITY, std::clamp(quality, 1, 100) };
        }
        else if (extension == L"webp") {
            encodeParams = { cv::IMWRITE_WEBP_QUALITY, std::clamp(quality, 1, 100) };
        }

        const std::string encodeExtension = "." + jarkUtils::wstringToUtf8(extension);
        std::vector<uchar> encoded;
        try {
            if (!cv::imencode(encodeExtension, image, encoded, encodeParams)) {
                error = formatUIStringW(UIStringWideId::BatchEncodingFailed, extension);
                return false;
            }
        }
        catch (const cv::Exception& exception) {
            error = formatUIStringW(UIStringWideId::BatchEncodingException, jarkUtils::utf8ToWstring(exception.what()));
            return false;
        }

        if (!jarkUtils::writeFileAtomically(targetPath, encoded, overwrite)) {
            error = formatUIStringW(UIStringWideId::BatchFileWriteFailed, GetLastError());
            return false;
        }

        return true;
    }

    constexpr uint64_t kMaxBatchOutputPixels = 256ULL * 1024ULL * 1024ULL;
    constexpr int kMaxBatchOutputEdge = 65535;

    bool isReservedWindowsDeviceName(std::wstring_view name) {
        if (const size_t dot = name.find(L'.'); dot != std::wstring_view::npos)
            name = name.substr(0, dot);
        while (!name.empty() && name.back() == L' ')
            name.remove_suffix(1);
        if (name.empty())
            return false;
        std::wstring upper;
        upper.reserve(name.size());
        for (wchar_t c : name)
            upper.push_back(static_cast<wchar_t>(std::towupper(c)));
        static constexpr std::wstring_view kReserved[] = {
            L"CON", L"PRN", L"AUX", L"NUL",
            L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
            L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"
        };
        for (auto item : kReserved) {
            if (upper == item)
                return true;
        }
        return false;
    }

    // 读取图像：走工程内解码器，因此 HEIC / AVIF / JXL / RAW 等也能参与批量处理
    cv::Mat loadImage(const std::wstring& path, bool enableColorManagement, std::wstring& error) {
        auto imageAsset = batchDecoder().myLoader(path);
        if (ImageDatabase::isDecodeFailed(imageAsset)) {
            error = getUIStringW(UIStringWideId::BatchCannotDecode).str();
            return {};
        }

        cv::Mat materialized;
        cv::Mat* source = nullptr;
        if (!imageAsset.primaryFrame.empty()) {
            source = &imageAsset.primaryFrame;
        }
        else if (imageAsset.packedImage && !imageAsset.packedImage->size().empty()) {
            const cv::Size packedSize = imageAsset.packedImage->size();
            if (packedSize.width <= 0 || packedSize.height <= 0 ||
                static_cast<uint64_t>(packedSize.width) * static_cast<uint64_t>(packedSize.height) > kMaxBatchOutputPixels) {
                error = getUIStringW(UIStringWideId::BatchCannotDecode).str();
                return {};
            }
            materialized = imageAsset.materializePrimaryFrame();
            if (!materialized.empty())
                source = &materialized;
        }
        else if (!imageAsset.frames.empty()) {
            source = &imageAsset.frames.front(); // 动图取首帧
        }

        if (!source || source->empty()) {
            error = getUIStringW(UIStringWideId::BatchCannotDecode).str();
            return {};
        }

        // myLoader 保留原位深，颜色变换与白底合成都按 8 位通道取样；必须与查看器 loader
        // 一样先归一化，否则 16 位 RGBA PNG 的 alpha 字节被错读，批量输出可能整张变白。
        ImageDatabase::convertMatToCV_8U(*source);

        // 色彩管理：**落盘的文件带不上 profile**（OpenCV 写不了 ICC），所以统一转到 sRGB——
        // 否则 P3/AdobeRGB 的原始数值被去掉标签后会被当成 sRGB 读，颜色悄悄变了。
        // 这里的目标固定 sRGB，不是显示器 profile：结果是要给别人看的文件，
        // 跟转换时这台机器接的是什么显示器无关（查看器那条路才按显示器 profile 转）。
        // myLoader 只在部分格式里填了 iccProfile，其余格式在这里补读。
        if (enableColorManagement) {
            if (imageAsset.iccProfile.empty())
                imageAsset.iccProfile = ImageDatabase::readIccProfile(path);
            ColorManager::applyToMat(*source, imageAsset.iccProfile, {});
        }

        cv::Mat bgr = toBgrImage(*source);
        if (bgr.empty())
            error = getUIStringW(UIStringWideId::BatchUnsupportedChannels).str();

        return bgr;
    }

    // 插值方式 → OpenCV 标志；Auto 按缩放方向选：缩小时用面积平均（抗锯齿最干净），
    // 放大时用 Lanczos（比双三次锐利，且不会像 INTER_AREA 放大那样退化成最近邻）
    int resolveInterpolation(ImageSize target, ImageSize source, ScaleAlgorithm algorithm) {
        switch (algorithm) {
        case ScaleAlgorithm::Nearest: return cv::INTER_NEAREST;
        case ScaleAlgorithm::Linear: return cv::INTER_LINEAR;
        case ScaleAlgorithm::Area: return cv::INTER_AREA;
        case ScaleAlgorithm::Cubic: return cv::INTER_CUBIC;
        case ScaleAlgorithm::Lanczos: return cv::INTER_LANCZOS4;
        default:
            return (static_cast<int64_t>(target.width) * target.height <
                static_cast<int64_t>(source.width) * source.height) ? cv::INTER_AREA : cv::INTER_LANCZOS4;
        }
    }

} // namespace

ImageSize scaledSize(ImageSize source, const BatchOptions& options) {
    if (source.empty())
        return source;

    const auto scaled = [](double value) {
        return static_cast<int>(std::llround(std::clamp(value, 1.0, static_cast<double>(INT_MAX))));
        };

    switch (options.scaleMode) {
    case ScaleMode::Percent: {
        const double factor = std::clamp(options.scalePercent, 1, 1000) / 100.0;
        return { scaled(source.width * factor), scaled(source.height * factor) };
    }
    case ScaleMode::Width: {
        const int width = (std::max)(1, options.scaleWidth);
        return { width, scaled(static_cast<double>(source.height) * width / source.width) };
    }
    case ScaleMode::Height: {
        const int height = (std::max)(1, options.scaleHeight);
        return { scaled(static_cast<double>(source.width) * height / source.height), height };
    }
    case ScaleMode::Stretch:
        return { (std::max)(1, options.scaleWidth), (std::max)(1, options.scaleHeight) };
    case ScaleMode::LongEdge: {
        const int limit = (std::max)(1, options.scaleMaxEdge);
        const int longEdge = (std::max)(source.width, source.height);
        if (longEdge <= limit)
            return source; // 只缩不放
        const double factor = static_cast<double>(limit) / longEdge;
        return { scaled(source.width * factor), scaled(source.height * factor) };
    }
    }

    return source;
}

bool processImageFile(const std::wstring& sourcePath, const std::wstring& targetPath,
    const BatchOptions& options, std::wstring& errorMessage) try {
    errorMessage.clear();

    cv::Mat image = loadImage(sourcePath, options.enableColorManagement, errorMessage);
    if (image.empty())
        return false;

    // 缩放
    if (options.task == BatchTask::Scale) {
        const ImageSize source{ image.cols, image.rows };
        const ImageSize target = scaledSize(source, options);
        const uint64_t targetPixels = static_cast<uint64_t>((std::max)(0, target.width)) *
            static_cast<uint64_t>((std::max)(0, target.height));
        if (target.width <= 0 || target.height <= 0 ||
            target.width > kMaxBatchOutputEdge || target.height > kMaxBatchOutputEdge ||
            targetPixels > kMaxBatchOutputPixels) {
            errorMessage = formatUIStringW(UIStringWideId::BatchProcessingFailed,
                std::format(L"output size {}x{} exceeds limit", target.width, target.height));
            return false;
        }
        if (target != source) {
            cv::Mat resized;
            cv::resize(image, resized, cv::Size(target.width, target.height), 0.0, 0.0,
                resolveInterpolation(target, source, options.scaleAlgorithm));
            image = std::move(resized);
        }
    }

    // 图像调整（与打印/编辑页同一套参数与实现）：仅作用于转换任务，避免跨任务字段污染
    if (options.task == BatchTask::Convert && options.applyAdjustments) {
        applyImageAdjustments(image, options.brightness, options.contrast,
            options.colorMode, options.invertColors);
    }

    // 旋转与翻转：仅作用于旋转任务，避免切换标签页后意外混入旋转/翻转
    if (options.task == BatchTask::Rotate) {
        if (options.rotationDegrees == 90)
            cv::rotate(image, image, cv::ROTATE_90_CLOCKWISE);
        else if (options.rotationDegrees == 180)
            cv::rotate(image, image, cv::ROTATE_180);
        else if (options.rotationDegrees == 270)
            cv::rotate(image, image, cv::ROTATE_90_COUNTERCLOCKWISE);

        if (options.flipHorizontal)
            cv::flip(image, image, 1);
        if (options.flipVertical)
            cv::flip(image, image, 0);
    }

    // 输出目录与扩展名
    const std::filesystem::path target(targetPath);
    if (target.has_parent_path()) {
        std::error_code errorCode;
        std::filesystem::create_directories(target.parent_path(), errorCode);
        if (errorCode) {
            errorMessage = getUIStringW(UIStringWideId::BatchCreateDirectoryFailed).str();
            return false;
        }
    }

    std::wstring extension = lowerExtension(target);
    if (extension.empty())
        extension = options.outputExtension;

    const bool inPlaceRotation = options.task == BatchTask::Rotate && options.outputDirectory.empty();
    return writeEncoded(image, targetPath, extension, options.jpegQuality,
        options.overwrite || inPlaceRotation, errorMessage);
}
catch (const std::exception& exception) {
    errorMessage = formatUIStringW(UIStringWideId::BatchProcessingFailed, jarkUtils::utf8ToWstring(exception.what()));
    return false;
}

BatchResult runBatch(const std::vector<std::wstring>& files, const BatchOptions& options,
    const BatchProgress& progress) {
    BatchResult result;

    if (files.empty())
        return result;

    // 本次运行已产出的输出路径（小写），用于避免同名互相覆盖
    std::set<std::wstring> producedTargets;
    // 即使允许覆盖输出，也不能毁掉同批次的另一个输入（例如 a.jpg + a.png → PNG）。
    std::set<std::wstring> sourceKeys;
    for (const auto& file : files) {
        sourceKeys.insert(pathKey(file));
        if (options.task == BatchTask::ExportVideo) {
            // 同名侧车也是输入；另一张同名实况的输出不能在轮到它之前改写视频。
            for (const auto* extension : { L".mov", L".mp4" }) {
                auto sidecar = std::filesystem::path(file);
                sidecar.replace_extension(extension);
                std::error_code error;
                if (std::filesystem::exists(sidecar, error))
                    sourceKeys.insert(pathKey(sidecar));
            }
        }
    }

    size_t index = 0;
    for (const auto& sourcePath : files) {
        ++index;
        if (progress && !progress(index, files.size(), sourcePath))
            break; // 用户取消

        std::error_code errorCode;
        const std::filesystem::path source(sourcePath);

        if (!std::filesystem::exists(source, errorCode)) {
            ++result.skipped;
            result.messages.push_back(formatUIStringW(UIStringWideId::BatchFileMissing, sourcePath));
            continue;
        }

        // —— 重命名 ——
        if (options.task == BatchTask::Rename) {
            const bool hasControlChar = std::any_of(options.renamePrefix.begin(), options.renamePrefix.end(),
                [](wchar_t ch) { return ch < 0x20; });
            if (options.renamePrefix.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || hasControlChar) {
                ++result.failed;
                result.messages.push_back(getUIStringW(UIStringWideId::BatchRenamePrefixInvalid).str());
                continue;
            }
            const std::wstring number = std::format(L"{:0{}}",
                static_cast<int64_t>(options.renameStart) + static_cast<int64_t>(index) - 1,
                std::clamp(options.renameDigits, 1, 8));
            const std::wstring stem = options.renamePrefix + number;
            if (stem.empty() || stem.back() == L'.' || stem.back() == L' ' || isReservedWindowsDeviceName(stem)) {
                ++result.failed;
                result.messages.push_back(getUIStringW(UIStringWideId::BatchRenamePrefixInvalid).str());
                continue;
            }
            const std::filesystem::path target = source.parent_path() /
                (stem + source.extension().wstring());

            if (target.wstring() == source.wstring()) {
                ++result.skipped;
                continue;
            }
            const std::wstring sourceKey = pathKey(source);
            const std::wstring targetKey = pathKey(target);
            // Windows 路径大小写不敏感，仅大小写变化（a.jpg -> A.jpg）指向同一文件，应放行而非误判为同名冲突。
            const bool caseOnlyRename = (targetKey == sourceKey);
            if ((!caseOnlyRename && (sourceKeys.contains(targetKey) ||
                (!options.overwrite && std::filesystem::exists(target, errorCode)))) ||
                producedTargets.contains(targetKey)) {
                ++result.skipped;
                result.messages.push_back(formatUIStringW(UIStringWideId::BatchTargetExistsSkipped, target.wstring()));
                continue;
            }

            std::filesystem::rename(source, target, errorCode);
            if (errorCode) {
                ++result.failed;
                result.messages.push_back(formatUIStringW(UIStringWideId::BatchRenameFailed, sourcePath));
            }
            else {
                producedTargets.insert(targetKey);
                ++result.succeeded;
            }
            continue;
        }

        // 视频与单张导出共用解码路由，保留完整容器，不能经过图像调整或重新编码。
        std::shared_ptr<VideoSource> video;
        if (options.task == BatchTask::ExportVideo) {
            auto asset = batchDecoder().myLoader(sourcePath);
            if (ImageDatabase::isDecodeFailed(asset) ||
                (asset.primaryFrame.empty() && asset.frames.empty() && !asset.packedImage)) {
                ++result.failed;
                result.messages.push_back(formatUIStringW(UIStringWideId::BatchDecodeFileFailed, sourcePath));
                continue;
            }
            video = std::move(asset.videoSource);
            if (!video || video->data.empty()) {
                ++result.skipped;
                result.messages.push_back(formatUIStringW(UIStringWideId::BatchNoLiveVideoSkipped, sourcePath));
                continue;
            }
        }

        // —— 转换 / 缩放 / 旋转 / 视频导出 ——
        const bool inPlace = options.task == BatchTask::Rotate && options.outputDirectory.empty();

        std::filesystem::path target;
        if (inPlace) {
            target = source; // 就地旋转（界面会提示）
        }
        else {
            const std::wstring extension = video ? (video->extension.empty() ? L"mp4" : video->extension) :
                (options.outputExtension.empty() ? lowerExtension(source) : options.outputExtension);
            const auto directory = options.outputDirectory.empty() ?
                source.parent_path() : std::filesystem::path(options.outputDirectory);
            target = directory / (source.stem().wstring() + L"." + extension);

            // 本次运行里已经有别的源文件产出同名结果（例如 a.png 与 a.jpg 都转成 a.png）：
            // 自动加序号，避免后者覆盖前者
            const std::wstring stem = target.stem().wstring();
            const std::wstring targetExtension = target.extension().wstring();
            const std::wstring sourceKey = pathKey(source);
            for (int suffix = 1; producedTargets.contains(pathKey(target)) ||
                ((video || pathKey(target) != sourceKey) && sourceKeys.contains(pathKey(target))); ++suffix)
                target = directory / (stem + L"_" + std::to_wstring(suffix) + targetExtension);
        }

        if (!inPlace && !options.overwrite &&
            std::filesystem::exists(target, errorCode)) {
            ++result.skipped;
            result.messages.push_back(formatUIStringW(UIStringWideId::BatchTargetExistsSkipped, target.wstring()));
            continue;
        }

        std::wstring error;
        bool succeeded = false;
        if (video) {
            if (target.has_parent_path())
                std::filesystem::create_directories(target.parent_path(), errorCode);
            if (errorCode)
                error = getUIStringW(UIStringWideId::BatchCreateDirectoryFailed).str();
            else if (!jarkUtils::writeFileAtomically(target.wstring(), video->data, options.overwrite))
                error = formatUIStringW(UIStringWideId::BatchFileWriteFailed, GetLastError());
            else
                succeeded = true;
        }
        else {
            succeeded = processImageFile(sourcePath, target.wstring(), options, error);
        }
        if (succeeded) {
            ++result.succeeded;
            if (!inPlace)
                producedTargets.insert(pathKey(target));
        }
        else {
            ++result.failed;
            result.messages.push_back(std::format(L"{}: {}", source.filename().wstring(), error));
        }
    }

    return result;
}

bool loadImageSize(const std::wstring& path, ImageSize& size) {
    // WIC 只读取容器与帧元数据，不做 ICC、位深转换或整图复制；专有格式沿用原解码路由。
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct Apartment { HRESULT result; ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); } } apartment{ initialized };
    if (SUCCEEDED(initialized) || initialized == RPC_E_CHANGED_MODE) {
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame))) {
            GUID container{};
            const bool simpleRaster = SUCCEEDED(decoder->GetContainerFormat(&container)) &&
                (container == GUID_ContainerFormatJpeg || container == GUID_ContainerFormatPng ||
                    container == GUID_ContainerFormatBmp || container == GUID_ContainerFormatTiff);
            UINT width = 0, height = 0;
            if (simpleRaster && SUCCEEDED(frame->GetSize(&width, &height)) && width && height && width <= INT_MAX && height <= INT_MAX) {
                Microsoft::WRL::ComPtr<IWICMetadataQueryReader> metadata;
                if (SUCCEEDED(frame->GetMetadataQueryReader(&metadata))) {
                    for (const wchar_t* query : { L"/app1/ifd/{ushort=274}", L"/ifd/{ushort=274}", L"/eXIf/ifd/{ushort=274}" }) {
                        PROPVARIANT value{};
                        const HRESULT found = metadata->GetMetadataByName(query, &value);
                        const unsigned orientation = value.vt == VT_UI2 ? value.uiVal : value.vt == VT_UI4 ? value.ulVal : 1;
                        PropVariantClear(&value);
                        if (SUCCEEDED(found)) {
                            if (orientation >= 5 && orientation <= 8) std::swap(width, height);
                            break;
                        }
                    }
                }
                size = { static_cast<int>(width), static_cast<int>(height) };
                return true;
            }
        }
    }
    auto imageAsset = batchDecoder().myLoader(path);
    if (ImageDatabase::isDecodeFailed(imageAsset))
        return false;
    const cv::Size decodedSize = imageAsset.imageSize();
    if (decodedSize.width <= 0 || decodedSize.height <= 0)
        return false;
    size = { decodedSize.width, decodedSize.height };
    return true;
}

} // namespace jark
