#include "gtest/gtest.h"
#include "coroutine.h"
#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <thread>
using namespace co;

// 回归: 线程持续繁忙(总有被唤醒的协程)时, 新创建的协程也要能及时执行
TEST(NewTaskStarvation, BusyThread)
{
    for (int threads = 1; threads <= 4; threads += 3) {
        Scheduler* sched = Scheduler::Create();
        std::thread([=] { sched->Start(threads, threads); }).detach();

        auto stop = std::make_shared<std::atomic<bool>>(false);
        auto alive = std::make_shared<std::atomic<int>>(0);
        // 成对的协程不断互相唤醒, 使可运行队列始终非空
        for (int i = 0; i < 4 * threads; ++i) {
            co_chan<int> a(1), b(1);
            *alive += 2;
            go co_scheduler(sched) [=] {
                int v = 0;
                try {
                    while (!*stop) {
                        a << v;
                        b >> v;
                    }
                } catch (std::exception&) {
                    // 对方已关闭channel
                }
                a.Close();
                b.Close();
                --*alive;
            };
            go co_scheduler(sched) [=] {
                int v = 0;
                try {
                    while (!*stop) {
                        a >> v;
                        b << v;
                    }
                } catch (std::exception&) {
                    // 对方已关闭channel
                }
                a.Close();
                b.Close();
                --*alive;
            };
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        long maxMs = 0;
        for (int i = 0; i < 20; ++i) {
            auto ran = std::make_shared<std::atomic<bool>>(false);
            auto begin = std::chrono::steady_clock::now();
            go co_scheduler(sched) [ran] { *ran = true; };
            long ms = 0;
            while (!*ran && ms < 2000) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - begin).count();
            }
            if (ms > maxMs) maxMs = ms;
            if (ms >= 2000) break;
        }
        printf("threads: %d, max start delay: %ld ms\n", threads, maxMs);
        EXPECT_LT(maxMs, 1000);
        *stop = true;
        for (int i = 0; i < 5000 && *alive > 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        EXPECT_EQ(0, alive->load());
        sched->Stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

namespace {

// 每个协程结束前创建下一个
void Chain(Scheduler* sched, std::shared_ptr<std::atomic<bool>> stop,
           std::shared_ptr<std::atomic<int>> alive) {
    auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(20);
    while (std::chrono::steady_clock::now() < until) {
    }
    if (*stop) {
        --*alive;
        return;
    }
    go co_scheduler(sched) [=] { Chain(sched, stop, alive); };
}

// 不内联: 避免编译器跨挂起点缓存线程局部变量的地址
__attribute__((noinline)) void Yield() { co_yield; }

}  // namespace

// 持续创建新协程, 或持续有协程被唤醒时, 主动让出的协程也要能继续执行
TEST(NewTaskStarvation, YieldingTasksKeepRunning)
{
    for (int kind = 0; kind < 2; ++kind) {
        Scheduler* sched = Scheduler::Create();
        std::thread([=] { sched->Start(1, 1); }).detach();
        auto stop = std::make_shared<std::atomic<bool>>(false);
        auto alive = std::make_shared<std::atomic<int>>(0);
        auto yields = std::make_shared<std::atomic<long>>(0);
        for (int i = 0; i < 4; ++i) {
            ++*alive;
            go co_scheduler(sched) [=] {
                while (!*stop) {
                    ++*yields;
                    Yield();
                }
                --*alive;
            };
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (kind == 0) {
            for (int i = 0; i < 200; ++i) {
                ++*alive;
                go co_scheduler(sched) [=] { Chain(sched, stop, alive); };
            }
        } else {
            co_chan<int> a(1), b(1);
            *alive += 2;
            go co_scheduler(sched) [=] {
                for (int v = 0; v >= 0; b >> v) a << (*stop ? -1 : v);
                --*alive;
            };
            go co_scheduler(sched) [=] {
                int v = 0;
                while (v >= 0) {
                    a >> v;
                    b << v;
                }
                --*alive;
            };
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        long before = *yields;
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        long count = *yields - before;
        printf("kind: %d, yields: %ld\n", kind, count);
        EXPECT_GT(count, 10);
        *stop = true;
        for (int i = 0; i < 5000 && *alive > 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        EXPECT_EQ(0, alive->load());
        sched->Stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
