#include "../JarkViewer/include/FramePacer.h"

#include <cassert>
#include <chrono>
#include <iostream>

int main() {
    using namespace std::chrono_literals;
    using Pacer = jark::FramePacer;
    const Pacer::Time zero{};
    assert(Pacer::fromRefreshRate(60, 1) == 16666667ns);
    assert(Pacer::fromRefreshRate(320, 1) == 3125000ns);
    assert(Pacer::fromRefreshRate(60000, 1001) == 16683333ns);
    assert(Pacer::fromRefreshRate(0, 1) == 0ns);

    // 高频输入即使100微秒检查一次，也只允许按显示周期呈现。
    for (const unsigned hz : { 60u, 100u, 120u, 144u, 160u, 320u }) {
        Pacer pacer;
        pacer.setInterval(Pacer::fromRefreshRate(hz, 1), zero);
        unsigned frames = 0;
        for (auto elapsed = 0us; elapsed < 1s; elapsed += 100us) {
            const auto now = zero + elapsed;
            if (pacer.due(now)) {
                ++frames;
                pacer.advance(now, now + 10us);
            }
        }
        assert(frames == hz);
    }

    Pacer pacer;
    pacer.setInterval(Pacer::fromRefreshRate(60, 1), zero);
    pacer.advance(zero, zero + 1ms);
    assert(!pacer.due(zero + 2ms));
    assert(pacer.wait(zero + 2ms, 50) == 14666667ns); // 消息处理不改变期限
    pacer.advance(zero + 1s, zero + 1001ms);
    assert(!pacer.due(zero + 1002ms)); // 空闲恢复没有补帧突发
    pacer.setInterval(Pacer::fromRefreshRate(320, 1), zero + 2s);
    pacer.advance(zero + 2s, zero + 2001ms);
    assert(pacer.wait(zero + 2001ms, 0) == 2125000ns);
    pacer.advance(zero + 3s, zero + 3008ms);
    assert(pacer.due(zero + 3008ms)); // 8ms绘制成本时尽力运行，不再额外睡3.125ms
    assert(pacer.wait(zero + 3008ms, 50) == 50ms); // 无变化时仍休眠，输入可唤醒
    std::cout << "frame pacing: refresh ratios, high-rate input, idle, mode switch and slow frames passed\n";
}
