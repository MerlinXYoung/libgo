#include "gtest/gtest.h"
#include "coroutine.h"
#include "gtest_exit.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <stdlib.h>
#include <thread>
#include <vector>
using namespace co;
using std::chrono::microseconds;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

namespace {

// 压测时长(毫秒), 长稳测试时用环境变量加长
int StressMs() {
    const char* v = getenv("LIBGO_RUTEX_STRESS_MS");
    return v ? atoi(v) : 10000;
}

struct State {
    std::atomic<long> waits{0};
    std::atomic<long> popped{0};
    std::atomic<int> alive{0};
    std::atomic<bool> stop{false};
};

// 不内联: 避免编译器跨挂起点缓存线程局部变量的地址
__attribute__((noinline)) void Yield() { co_yield; }

// 等待方限时3ms取值, 另一方把投递时刻控制在截止时间附近
void WaiterLoop(std::shared_ptr<State> st, unsigned seed) {
    while (!st->stop) {
        co_chan<int> ch(1);
        auto due = steady_clock::now() + microseconds(2900 + rand_r(&seed) % 500);
        std::shared_ptr<std::atomic<bool>> done(new std::atomic<bool>(false));
        go [ch, due, done] {
            while (steady_clock::now() < due) Yield();
            ch.TryPush(1);
            *done = true;
        };
        int v = 0;
        if (ch.TimedPop(v, milliseconds(3))) ++st->popped;
        ++st->waits;
        while (!*done) Yield();
    }
    --st->alive;
}

} // namespace

// 回归: 超时与唤醒同时发生时, 定时器和notify都以为对方负责唤醒,
// 等待者既不超时也不被唤醒, 永久挂起.
TEST(RutexTimeout, TimeoutVsNotify)
{
    auto st = std::make_shared<State>();
    const int c = 32;
    st->alive = c;
    for (int i = 0; i < c; ++i) go [st, i] { WaiterLoop(st, i + 1); };
    std::this_thread::sleep_for(milliseconds(StressMs()));
    st->stop = true;
    for (int i = 0; i < 3000 && st->alive > 0; ++i)
        std::this_thread::sleep_for(milliseconds(1));
    printf("waits: %ld, popped: %ld\n", st->waits.load(), st->popped.load());
    EXPECT_EQ(0, st->alive.load());
    // 两种结局都要出现过, 否则没有覆盖到竞争窗口
    EXPECT_GT(st->popped.load(), 0);
    EXPECT_LT(st->popped.load(), st->waits.load());
}
