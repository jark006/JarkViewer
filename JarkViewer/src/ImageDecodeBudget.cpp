#include "../include/ImageDecodeBudget.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <mutex>

namespace jark {
namespace {
    constexpr uint64_t kMiB = uint64_t(1) << 20;
    constexpr uint64_t kHeavyBytes = 256 * kMiB;
    constexpr uint64_t kMargin = 64 * kMiB;
    std::mutex reservationMutex;
    std::mutex heavyMutex;
    uint64_t reservedBytes = 0;
    thread_local void* currentState = nullptr;

    bool reserveOpenCv(void*, uint64_t bytes) {
        return ImageDecodeScope::reserve(bytes);
    }
}

struct ImageDecodeScope::State {
    uint64_t budget = 0;
    uint64_t maxPixels = 0;
    uint64_t reserved = 0;
    std::unique_lock<std::mutex> heavy{ heavyMutex, std::defer_lock };
    cv::JarkDecodeLimits previous;
};

uint64_t ImageDecodeScope::defaultBudgetBytes() noexcept {
    MEMORYSTATUSEX memory{ sizeof(memory) };
    uint64_t budget = GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys / 2 : 2ULL << 30;
    budget = (std::max)(budget, 512 * kMiB);
    // 稳定的进程级覆盖，不依赖瞬时空闲物理内存；允许大内存机器继续提高预算。
    wchar_t value[32]{};
    const DWORD length = GetEnvironmentVariableW(L"JARKVIEWER_DECODE_BUDGET_MIB", value, 32);
    if (length > 0 && length < 32) {
        uint64_t mib = 0;
        bool valid = true;
        for (DWORD i = 0; i < length; ++i) {
            if (value[i] < L'0' || value[i] > L'9' || mib > (UINT64_MAX - 9) / 10) {
                valid = false;
                break;
            }
            mib = mib * 10 + (value[i] - L'0');
        }
        if (valid && mib >= 512 && mib <= (uint64_t(1) << 20))
            budget = mib * kMiB;
    }
    return budget;
}

ImageDecodeScope::ImageDecodeScope(DecodePurpose purpose) {
    if (currentState)
        return;
    state_ = std::make_unique<State>();
    state_->budget = purpose == DecodePurpose::Thumbnail ? 1088 * kMiB : defaultBudgetBytes();
    cv::JarkDecodeLimits limits;
    limits.maxBytes = (state_->budget - kMargin) / 2;
    limits.maxPixels = purpose == DecodePurpose::Thumbnail ? uint64_t(128) << 20 : uint64_t(16) << 30;
    state_->maxPixels = limits.maxPixels;
    limits.reserve = reserveOpenCv;
    state_->previous = cv::setJarkDecodeLimits(limits);
    currentState = state_.get();
}

ImageDecodeScope::~ImageDecodeScope() {
    if (!state_)
        return;
    cv::setJarkDecodeLimits(state_->previous);
    currentState = nullptr;
    std::lock_guard lock(reservationMutex);
    reservedBytes -= state_->reserved;
}

uint64_t ImageDecodeScope::currentByteLimit() noexcept {
    const auto* state = static_cast<const State*>(currentState);
    return state ? (state->budget - kMargin) / 2 : (defaultBudgetBytes() - kMargin) / 2;
}

bool ImageDecodeScope::reserve(uint64_t decodedBytes) {
    auto* state = static_cast<State*>(currentState);
    if (!state)
        return decodedBytes <= currentByteLimit();
    if (decodedBytes > (state->budget - kMargin) / 2)
        return false;
    const uint64_t peak = decodedBytes * 2 + kMargin;
    if (peak <= state->reserved)
        return true;
    // 在后台入口等待；锁不进入绘制路径，也不在持有缓存锁时获取。
    if (peak > kHeavyBytes && !state->heavy.owns_lock())
        state->heavy.lock();
    std::lock_guard lock(reservationMutex);
    const uint64_t extra = peak - state->reserved;
    if (reservedBytes > state->budget - extra)
        return false;
    MEMORYSTATUSEX memory{ sizeof(memory) };
    if (GlobalMemoryStatusEx(&memory) && memory.ullAvailPageFile < extra + kMargin)
        return false;
    reservedBytes += extra;
    state->reserved = peak;
    return true;
}

bool ImageDecodeScope::check(uint64_t width, uint64_t height, uint64_t bytesPerPixel) {
    if (!width || !height || width > (uint64_t(1) << 20) || height > (uint64_t(1) << 20) ||
        !bytesPerPixel || width > UINT64_MAX / height)
        return false;
    const uint64_t pixels = width * height;
    const auto* state = static_cast<const State*>(currentState);
    return pixels <= (state ? state->maxPixels : uint64_t(16) << 30) && pixels <= UINT64_MAX / bytesPerPixel &&
        reserve(pixels * bytesPerPixel);
}

} // namespace jark
