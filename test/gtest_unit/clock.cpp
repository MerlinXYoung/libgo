#include "gtest/gtest.h"
#include "common/clock.h"
#include "coroutine.h"
#include "gtest_exit.h"
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
using std::chrono::steady_clock;

// 回归: 线程数远多于CPU时(读取时钟的线程随时可能被挂起几十毫秒), now()也必须准确.
// 旧实现以rdtsc加检查点推算, 检查点被后台线程改写后会得到相差几百年的时间, 使休眠和
// 超时永远不触发.
TEST(FastSteadyClock, AccurateUnderOversubscription)
{
    co_sched; // 启动调度器(见gtest_exit.h), 旧实现由它启动时钟的后台线程
    const int c = std::thread::hardware_concurrency() * 12;
    const auto stop = steady_clock::now() + std::chrono::seconds(5);
    std::atomic<long> calls{0}, wrong{0}, maxErrorNs{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < c; ++i) threads.emplace_back([&] {
        long n = 0;
        for (;;) {
            auto before = steady_clock::now();
            auto now = co::FastSteadyClock::now();
            auto after = steady_clock::now();
            ++n;
            // 允许1ms误差
            const std::chrono::milliseconds tolerance(1);
            if (now < before - tolerance || now > after + tolerance) {
                ++wrong;
                long err = (now < before ? before - now : now - after).count();
                if (err > maxErrorNs) maxErrorNs = err;
            }
            if (before > stop) break;
        }
        calls += n;
    });
    for (auto& t : threads) t.join();
    printf("calls: %ld, wrong: %ld, max error: %ld ns\n", calls.load(), wrong.load(),
           maxErrorNs.load());
    EXPECT_EQ(0, wrong.load());
}

TEST(FastSteadyClock, Cost)
{
    const int c = 5000000;
    auto begin = steady_clock::now();
    for (int i = 0; i < c; ++i) (void)co::FastSteadyClock::now();
    double ns = std::chrono::duration<double, std::nano>(steady_clock::now() - begin).count() / c;
    printf("now(): %.1f ns\n", ns);
}
