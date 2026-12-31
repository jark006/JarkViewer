#include <atomic>
#include <cstdio>
#include <string_view>
#include <thread>
#include <vector>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
}

// Exercise the same prebuilt libraries as the viewer, without Win32 adapters or codec rewrites.
int main(int argc, char** argv) {
    const bool memoryOnly = argc == 2 && std::string_view(argv[1]) == "memory";
    const bool opencvOnly = argc == 2 && std::string_view(argv[1]) == "opencv";
    cv::setNumThreads(4);
    std::atomic<bool> valid{ true };
    std::vector<std::jthread> workers;
    for (int worker = 0; worker < 4; ++worker) {
        workers.emplace_back([&] {
            for (int round = 0; round < 32; ++round) {
                if (!opencvOnly) {
                    for (size_t bytes : { 1, 15, 16, 17, 31, 32, 33, 127, 128, 129, 0xd0a0, 65537 }) {
                        auto* memory = static_cast<unsigned char*>(av_mallocz(bytes));
                        if (!memory) { valid = false; return; }
                        for (size_t i = 0; i < bytes; ++i) {
                            if (memory[i] != 0) {
                                std::printf("FAIL av_mallocz size=%zu offset=%zu value=%u\n", bytes, i, memory[i]);
                                std::fflush(stdout);
                                valid = false;
                                av_free(memory);
                                return;
                            }
                        }
                        av_free(memory);
                    }
                }
                if (memoryOnly) continue;
                if (!opencvOnly) {
                    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
                    AVCodecContext* decoder = avcodec_alloc_context3(codec);
                    if (!decoder) { valid = false; return; }
                    decoder->thread_count = 8;
                    if (avcodec_open2(decoder, codec, nullptr) < 0) valid = false;
                    avcodec_flush_buffers(decoder);
                    avcodec_free_context(&decoder);
                }
                cv::Mat source(257, 513, CV_8UC3, cv::Scalar(20, 80, 140));
                std::vector<unsigned char> encoded;
                if (!cv::imencode(".png", source, encoded)) { valid = false; return; }
                cv::Mat decoded = cv::imdecode(encoded, cv::IMREAD_UNCHANGED);
                if (decoded.size() != source.size() || cv::norm(decoded, source, cv::NORM_INF) != 0) valid = false;
                cv::Mat resized;
                cv::resize(decoded, resized, cv::Size(171, 85), 0, 0, cv::INTER_AREA);
                cv::Mat expected(resized.size(), resized.type(), cv::Scalar(20, 80, 140));
                if (cv::norm(resized, expected, cv::NORM_INF) > 1) valid = false;
            }
        });
    }
    for (auto& worker : workers) worker.join();
    std::puts(valid ? "PASS library contexts, allocation and OpenCV pixels" : "FAIL library stress");
    return valid ? 0 : 1;
}
