#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace jark {

// 输入可立即处理，但不能让高轮询鼠标绕过显示器的呈现节拍。
class FramePacer {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    using Interval = std::chrono::nanoseconds;

    static Interval fromRefreshRate(uint32_t numerator, uint32_t denominator) {
        if (!numerator || !denominator)
            return Interval::zero();
        return Interval((std::max)(int64_t{ 1 },
            (int64_t{ 1000000000 } * denominator + numerator / 2) / numerator));
    }

    bool setInterval(Interval interval, Time now) {
        if (interval == interval_)
            return false;
        interval_ = interval;
        next_ = now; // 新显示模式重新对齐，不沿用旧屏幕的期限。
        return true;
    }

    Interval interval() const { return interval_; }
    bool due(Time now) const { return now >= next_; }

    void advance(Time started, Time finished) {
        // 保持相位，不把绘制耗时反复加到周期上；性能不足时立即准备下一帧。
        // 空闲很久后的首帧重新起算，不能因期限过期连续补出两帧。
        const Time phase = started > next_ + interval_ ? started : next_;
        next_ = (std::max)(phase + interval_, finished);
    }

    Interval wait(Time now, uint32_t idleMilliseconds) const {
        if (next_ > now)
            return std::chrono::duration_cast<Interval>(next_ - now);
        if (idleMilliseconds)
            return std::chrono::milliseconds(idleMilliseconds);
        // 查询失败时不假定60Hz；没有新内容的业务轮询仍需避免空转。
        return interval_ == Interval::zero() ? std::chrono::milliseconds(1) : Interval::zero();
    }

private:
    Interval interval_{};
    Time next_{};
};

} // namespace jark
