#include "gtest/gtest.h"
#include "coroutine.h"
#include "gtest_exit.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
using namespace co;

// 回归: co_yield内联在循环中时, 编译器会把线程局部变量的地址提到循环之外.
// 协程被其他线程偷走后, 会跳到原线程的调度器栈上而崩溃.
TEST(YieldMigrate, YieldInLoop)
{
    const int c = 200;
    auto alive = std::make_shared<std::atomic<int>>(c);
    for (int i = 0; i < c; ++i) go [alive] {
        for (int k = 0; k < 20000; ++k) co_yield;
        --*alive;
    };
    for (int i = 0; i < 60000 && *alive > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_EQ(0, alive->load());
}
