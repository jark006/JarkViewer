#include "ColorManager.h"
#include "HdrImage.h"
#include "exifParse.h"
#include "lcms2.h"

#include <atomic>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace {

std::atomic<uint64_t> g_monitorIccCacheEpoch{ 1 };

class CmsProfile {
public:
    explicit CmsProfile(cmsHPROFILE profile = nullptr) : profile(profile) {}

    ~CmsProfile() {
        if (profile)
            cmsCloseProfile(profile);
    }

    CmsProfile(const CmsProfile&) = delete;
    CmsProfile& operator=(const CmsProfile&) = delete;

    void reset(cmsHPROFILE newProfile = nullptr) {
        if (profile)
            cmsCloseProfile(profile);
        profile = newProfile;
    }

    operator cmsHPROFILE() const {
        return profile;
    }

private:
    cmsHPROFILE profile = nullptr;
};

class CmsTransform {
public:
    explicit CmsTransform(cmsHTRANSFORM transform = nullptr) : transform(transform) {}

    ~CmsTransform() {
        if (transform)
            cmsDeleteTransform(transform);
    }

    CmsTransform(const CmsTransform&) = delete;
    CmsTransform& operator=(const CmsTransform&) = delete;

    operator cmsHTRANSFORM() const {
        return transform;
    }

private:
    cmsHTRANSFORM transform = nullptr;
};

// profile 的自述名（"Display P3"、"sRGB IEC61966-2.1"…），只能拿句柄问
std::string profileName(cmsHPROFILE profile) {
    if (!profile)
        return "?";

    char buffer[256] = {};
    if (cmsGetProfileInfoASCII(profile, cmsInfoDescription, "en", "US", buffer, sizeof(buffer)) > 0)
        return buffer;

    return "?";
}

std::vector<uint8_t> readFileBytes(const std::wstring& path) {
    std::ifstream file(std::filesystem::path(path), std::ios::binary);
    if (!file)
        return {};

    file.seekg(0, std::ios::end);
    const auto size = file.tellg();
    if (size <= 0)
        return {};

    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!file)
        return {};

    return bytes;
}

}

void ColorManager::setWindow(HWND window) {
    hwnd.store(window, std::memory_order_release);
}

void ColorManager::invalidateMonitorIccCache() {
    g_monitorIccCacheEpoch.fetch_add(1, std::memory_order_acq_rel);
}

std::vector<uint8_t> ColorManager::readEmbeddedIccProfile(std::wstring_view path, std::span<const uint8_t> buf) {
    if (buf.empty())
        return {};

    try {
        auto image = Exiv2::ImageFactory::open(buf.data(), buf.size());
        if (!image)
            return {};

        image->readMetadata();
        if (!image->iccProfileDefined())
            return {};

        const auto& profile = image->iccProfile();
        if (profile.empty())
            return {};

        return { profile.c_data(), profile.c_data() + profile.size() };
    }
    catch ([[maybe_unused]] const Exiv2::Error& e) {
        JARK_LOG("Read ICC failed: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
    }
    catch ([[maybe_unused]] const std::exception& e) {
        JARK_LOG("Read ICC failed: {} [{}]", jarkUtils::wstringToUtf8(path), e.what());
    }

    return {};
}

std::vector<uint8_t> ColorManager::readMonitorIccProfileForDevice(const std::wstring& deviceName) {
    if (deviceName.empty())
        return {};

    HDC hdc = CreateDCW(L"DISPLAY", deviceName.c_str(), nullptr, nullptr);
    if (!hdc)
        return {};

    DWORD pathLen = MAX_PATH;
    std::wstring profilePath(pathLen, L'\0');
    bool ok = GetICMProfileW(hdc, &pathLen, profilePath.data());
    if (!ok && pathLen > MAX_PATH) {
        profilePath.assign(pathLen, L'\0');
        ok = GetICMProfileW(hdc, &pathLen, profilePath.data());
    }
    DeleteDC(hdc);

    if (!ok)
        return {};

    profilePath.resize(pathLen);
    if (!profilePath.empty() && profilePath.back() == L'\0')
        profilePath.pop_back();

    return readFileBytes(profilePath);
}

std::string ColorManager::profileDescription(const std::vector<uint8_t>& icc) {
    if (icc.empty() || icc.size() > (std::numeric_limits<cmsUInt32Number>::max)())
        return {};

    cmsHPROFILE profile = cmsOpenProfileFromMem(icc.data(), static_cast<cmsUInt32Number>(icc.size()));
    if (!profile)
        return {};

    char buffer[256] = {};
    std::string name;
    if (cmsGetProfileInfoASCII(profile, cmsInfoDescription, "en", "US", buffer, sizeof(buffer)) > 0)
        name = buffer;
    cmsCloseProfile(profile);
    return name;
}

std::shared_ptr<const std::vector<uint8_t>> ColorManager::readMonitorIccProfileCached() const {
    static const auto kEmptyProfile = std::make_shared<const std::vector<uint8_t>>();

    const HWND target = hwnd.load(std::memory_order_acquire);
    if (!target)
        return kEmptyProfile;

    HMONITOR monitor = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
    if (!monitor)
        return kEmptyProfile;

    MONITORINFOEXW monitorInfo{};
    monitorInfo.cbSize = sizeof(MONITORINFOEXW);
    if (!GetMonitorInfoW(monitor, &monitorInfo))
        return kEmptyProfile;

    const std::wstring deviceName(monitorInfo.szDevice);
    if (deviceName.empty())
        return kEmptyProfile;

    static std::mutex mutex;
    static uint64_t cachedEpoch = 0;
    static std::unordered_map<std::wstring, std::shared_ptr<const std::vector<uint8_t>>> byDevice;

    const uint64_t currentEpoch = g_monitorIccCacheEpoch.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (cachedEpoch != currentEpoch) {
            byDevice.clear();
            cachedEpoch = currentEpoch;
        }
        if (const auto it = byDevice.find(deviceName); it != byDevice.end()) {
            return it->second;
        }
    }

    // 在锁外执行 GDI 与磁盘读取，避免跨线程阻塞；按值返回只读 shared_ptr 消除解锁后的悬空引用与数据竞争。
    auto bytes = readMonitorIccProfileForDevice(deviceName);
    auto profile = bytes.empty()
        ? kEmptyProfile
        : std::make_shared<const std::vector<uint8_t>>(std::move(bytes));

    {
        std::lock_guard<std::mutex> lock(mutex);
        if (g_monitorIccCacheEpoch.load(std::memory_order_acquire) == currentEpoch &&
            cachedEpoch == currentEpoch) {
            byDevice[deviceName] = profile;
        }
    }
    return profile;
}

bool ColorManager::applyToMat(cv::Mat& mat, const std::vector<uint8_t>& sourceIcc, const std::vector<uint8_t>& monitorIcc) {
    if (mat.empty())
        return false;

    const bool isGray = mat.type() == CV_8UC1;
    const uint32_t pixelType = isGray ? TYPE_GRAY_8 :
        mat.type() == CV_8UC3 ? TYPE_BGR_8 :
        mat.type() == CV_8UC4 ? TYPE_BGRA_8 : 0;
    if (pixelType == 0)
        return false;

    // 源和目标同一色彩空间时变换是恒等的，跑一遍只把每个像素原样写回去（还带舍入）。
    // 最常见的情况：文件没嵌 profile（按 sRGB 处理）且显示器没设 profile（也按 sRGB 处理）。
    // 一亿像素白跑一趟要两三百毫秒，而这步紧跟在解码之后、直接顶在出图时间上。
    if (sourceIcc.empty() && monitorIcc.empty())
        return false; // 恒等：无需变换
    if (!sourceIcc.empty() && sourceIcc == monitorIcc)
        return false; // 恒等：图文 profile 与显示器 profile 逐字节相同
    if (sourceIcc.size() > (std::numeric_limits<cmsUInt32Number>::max)() ||
        monitorIcc.size() > (std::numeric_limits<cmsUInt32Number>::max)())
        return false;

    CmsProfile sourceProfile(sourceIcc.empty() ?
        cmsCreate_sRGBProfile() :
        cmsOpenProfileFromMem(sourceIcc.data(), static_cast<cmsUInt32Number>(sourceIcc.size())));
    if (!sourceProfile)
        sourceProfile.reset(cmsCreate_sRGBProfile());
    if (!sourceProfile)
        return false;

    CmsProfile outputProfile(monitorIcc.empty() ?
        cmsCreate_sRGBProfile() :
        cmsOpenProfileFromMem(monitorIcc.data(), static_cast<cmsUInt32Number>(monitorIcc.size())));
    if (!outputProfile)
        outputProfile.reset(cmsCreate_sRGBProfile());
    if (!outputProfile)
        return false;

    uint32_t inputType = pixelType;
    uint32_t outputType = pixelType;
    if (isGray) {
        if (cmsGetColorSpace(sourceProfile) != cmsSigGrayData) {
            // 灰度图携带 RGB profile 或无 profile 时先扩为 3 通道再按 RGB 色彩管理
            cv::cvtColor(mat, mat, cv::COLOR_GRAY2BGR);
            inputType = TYPE_BGR_8;
            outputType = TYPE_BGR_8;
        }
        else if (cmsGetColorSpace(outputProfile) != cmsSigGrayData) {
            outputType = TYPE_BGR_8;
        }
    }

    // 多线程 parallel_for 共享同一 cmsHTRANSFORM，必须启用 cmsFLAGS_NOCACHE 避免 1-pixel 缓存锁争用/数据竞争。
    CmsTransform transform(cmsCreateTransform(
        sourceProfile,
        inputType,
        outputProfile,
        outputType,
        INTENT_PERCEPTUAL,
        cmsFLAGS_NOCACHE | (mat.channels() == 4 ? cmsFLAGS_COPY_ALPHA : 0)));
    if (!transform)
        return false;

    // 换了哪两套色彩空间、转的是什么尺寸的图——"颜色不对"的报告全靠这一行判断是
    // 色彩管理在按配置文件干活（超色域的颜色转窄色域会被剪裁，看起来像串色），
    // 还是根本没生效。没开日志时实参不会求值。
    JARK_LOG("色彩管理: {} → {} ({}x{} {}ch)",
        profileName(sourceProfile), profileName(outputProfile),
        mat.cols, mat.rows, mat.channels());

    const bool outputIsDifferentFormat = (inputType == TYPE_GRAY_8 && outputType == TYPE_BGR_8);
    cv::Mat outMat = outputIsDifferentFormat ? cv::Mat(mat.rows, mat.cols, CV_8UC3) : mat;

    // 大图按行分块并行：lcms2 的 transform 句柄可被多线程共用（只读），各线程处理
    // 互不重叠的行，结果与单线程逐行调用逐字节相同。小图不分线程（调度开销更大）。
    constexpr size_t parallelPixelThreshold = 2u << 20; // 约 200 万像素
    if (mat.total() < parallelPixelThreshold) {
        if (mat.isContinuous() && outMat.isContinuous()) {
            cmsDoTransform(transform, mat.ptr(), outMat.ptr(), static_cast<cmsUInt32Number>(mat.total()));
        }
        else {
            for (int y = 0; y < mat.rows; ++y)
                cmsDoTransform(transform, mat.ptr(y), outMat.ptr(y), static_cast<cmsUInt32Number>(mat.cols));
        }
        if (outputIsDifferentFormat)
            mat = std::move(outMat);
        return true;
    }

    const int rowsPerBlock = (std::max)(1, mat.rows / 64);
    const int blockCount = (mat.rows + rowsPerBlock - 1) / rowsPerBlock;
    const cmsHTRANSFORM rawTransform = transform;
    cv::parallel_for_(cv::Range(0, blockCount), [&](const cv::Range& range) {
        for (int block = range.start; block < range.end; ++block) {
            const int firstRow = block * rowsPerBlock;
            const int lastRow = (std::min)(firstRow + rowsPerBlock, mat.rows);
            for (int y = firstRow; y < lastRow; ++y) {
                cmsDoTransform(rawTransform, mat.ptr(y), outMat.ptr(y), static_cast<cmsUInt32Number>(mat.cols));
            }
        }
    });
    if (outputIsDifferentFormat)
        mat = std::move(outMat);
    return true;
}

void ColorManager::applyToImageAsset(ImageAsset& imageAsset) {
    if (!GlobalVar::settingParameter.enableColorManagement)
        return;

    // 若 HDR 基础图与 primaryFrame 共享像素，先分离副本，避免显示器 SDR ICC 裁切原广色域基础图。
    if (imageAsset.hdrImage && !imageAsset.hdrImage->baseImage.empty() &&
        imageAsset.hdrImage->baseImage.data == imageAsset.primaryFrame.data) {
        imageAsset.primaryFrame = imageAsset.primaryFrame.clone();
    }

    const auto monitorIcc = readMonitorIccProfileCached();
    applyToMat(imageAsset.primaryFrame, imageAsset.iccProfile, *monitorIcc);
}
