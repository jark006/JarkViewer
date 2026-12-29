#include <barrier>
#include <thread>

// 故意不加锁的对照：检测器必须报告这次竞态，不能把未生效的检测器计为通过。
int value = 0;
int main() {
    std::barrier start(3);
    std::thread first([&] { start.arrive_and_wait(); for (int i = 0; i < 10000; ++i) ++value; });
    std::thread second([&] { start.arrive_and_wait(); for (int i = 0; i < 10000; ++i) ++value; });
    start.arrive_and_wait();
    first.join();
    second.join();
}
