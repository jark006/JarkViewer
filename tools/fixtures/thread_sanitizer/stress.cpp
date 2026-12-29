#include "ImageAssetCache.h"
#include "AudioSpectrumAnalyzer.h"
#include "Localization.h"

#include <barrier>
#include <cmath>
#include <iostream>
#include <stdexcept>

class Cache final : public ImageAssetCache {
public:
    ~Cache() override { stopPreloadWorker(); }
    ImageAsset loader(const std::wstring&) override {
        ImageAsset asset;
        asset.primaryFrame = cv::Mat(4, 8, CV_8UC1, cv::Scalar(42));
        std::this_thread::yield();
        return asset;
    }
};

int main() {
    cv::setNumThreads(1);
    std::atomic<bool> valid{true};
    for (int round = 0; round < 12; ++round) {
        Cache cache;
        std::barrier start(7);
        std::vector<std::jthread> jobs;
        for (int worker = 0; worker < 6; ++worker) {
            jobs.emplace_back([&, worker] {
                start.arrive_and_wait();
                for (int i = 0; i < 1000; ++i) {
                    const auto key = std::to_wstring((i + worker) % 24);
                    switch (worker) {
                    case 0: cache.put(key, cache.loader(key)); break;
                    case 1: cache.requestPreloadBatch({key, key + L"-next"}); break;
                    case 2: {
                        auto asset = cache.getSafePtr(key);
                        if (asset && (asset->primaryFrame.empty() || asset->primaryFrame.at<uint8_t>(0, 0) != 42))
                            valid = false;
                        break;
                    }
                    case 3: cache.renameKey(key, key + L"-rename"); break;
                    case 4: cache.clear(); break;
                    case 5:
                        cache.setCapacity(3 + i % 24);
                        cache.setByteBudget((i % 8 + 1) * 1024);
                        cache.refreshBytes(key);
                        cache.stats();
                        break;
                    }
                }
            });
        }
        start.arrive_and_wait();
        jobs.clear();
        cache.stopPreloadWorker();
        cache.clear();
        if (cache.size() != 0 || cache.bytes() != 0) valid = false;
    }
    std::cout << "PASS cache: 72000 concurrent operations and 12 worker shutdowns\n";

    {
        jark::AudioSpectrumAnalyzer spectrum(48000);
        std::barrier start(5);
        std::vector<std::jthread> jobs;
        for (int worker = 0; worker < 4; ++worker) {
            jobs.emplace_back([&, worker] {
                start.arrive_and_wait();
                std::vector<int16_t> samples(2048, 4000);
                std::vector<float> values(spectrum.bandCount());
                for (int i = 0; i < 4000; ++i) {
                    if (worker == 0) spectrum.push(samples, i * 21);
                    else if (worker == 1) spectrum.reset();
                    else if (spectrum.readAt(i * 21, values)) {
                        for (const float value : values)
                            if (!std::isfinite(value) || value < 0 || value > 1) valid = false;
                    }
                }
            });
        }
        start.arrive_and_wait();
        jobs.clear();
    }
    std::cout << "PASS spectrum: 16000 producer/reset/history operations\n";

    {
        std::barrier start(7);
        std::vector<std::jthread> jobs;
        for (int worker = 0; worker < 6; ++worker) {
            jobs.emplace_back([&, worker] {
                start.arrive_and_wait();
                for (int i = 0; i < 100000; ++i) {
                    if (worker < 2)
                        jark::setCurrentLanguage(static_cast<jark::Language>((i + worker) % static_cast<int>(jark::Language::Count)));
                    else {
                        const auto language = jark::currentLanguage();
                        if (static_cast<int>(language) >= static_cast<int>(jark::Language::Count) ||
                            jark::languageDisplayName(language).empty()) valid = false;
                    }
                }
            });
        }
        start.arrive_and_wait();
        jobs.clear();
    }
    std::cout << "PASS localization: 600000 concurrent snapshot operations\n";
    if (!valid) throw std::runtime_error("shared-state value invariant failed");
}
