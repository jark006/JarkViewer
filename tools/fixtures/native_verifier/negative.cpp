#include <windows.h>
#include <cstring>
#include <cstdio>
#include <malloc.h>
#include <atomic>
#include <thread>
#include <vector>

// Each fault must be caught by the real verifier/debugger chain, not a text-only mock.
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    if (std::strcmp(argv[1], "handles") == 0) {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return 3;
        CloseHandle(event);
        CloseHandle(event);
    }
    else if (std::strcmp(argv[1], "locks") == 0) {
        CRITICAL_SECTION lock;
        InitializeCriticalSection(&lock);
        LeaveCriticalSection(&lock);
        DeleteCriticalSection(&lock);
    }
    else if (std::strcmp(argv[1], "heaps") == 0) {
        auto* data = static_cast<volatile char*>(HeapAlloc(GetProcessHeap(), 0, 16));
        if (!data) return 3;
        HeapFree(GetProcessHeap(), 0, const_cast<char*>(data));
        data[0] = 42;
    }
    else if (std::strcmp(argv[1], "zero") == 0) {
        std::atomic<bool> valid{ true };
        const auto zero = [&] {
            for (int round = 0; round < 500; ++round) {
                const size_t bytes = round % 2 ? 65537 : 0xd0a0;
                auto* data = static_cast<unsigned char*>(_aligned_malloc(bytes, 64));
                if (!data) { valid = false; return; }
                std::memset(data, 0, bytes);
                for (size_t i = 0; i < bytes; ++i) {
                    if (data[i] != 0) {
                        std::printf("FAIL CRT zero size=%zu offset=%zu value=%u\n", bytes, i, data[i]);
                        valid = false;
                        _aligned_free(data);
                        return;
                    }
                }
                _aligned_free(data);
            }
        };
        // Debugger thread events must preserve SIMD state while CRT memset is running.
        std::vector<std::thread> workers;
        for (int i = 0; i < 4; ++i) workers.emplace_back(zero);
        for (int i = 0; i < 300; ++i) {
            std::thread eventThread([] {});
            eventThread.join();
        }
        for (auto& worker : workers) worker.join();
        return valid ? 0 : 4;
    }
    else return 2;
    return 0;
}
