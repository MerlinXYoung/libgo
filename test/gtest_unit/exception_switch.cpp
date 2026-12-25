#include "gtest/gtest.h"
#include "coroutine.h"
#include "gtest_exit.h"
#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
using namespace co;

// 回归: C++异常状态是按线程保存的, 切换协程时必须随协程保存和恢复.
namespace {

struct State {
    std::atomic<int> alive{0};
    std::atomic<int> bad{0};
};

bool WaitDone(std::shared_ptr<State> const& st) {
    for (int i = 0; i < 20000 && st->alive > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return st->alive == 0;
}

struct YieldInDtor {
    explicit YieldInDtor(State& st) : st_(st) {}
    ~YieldInDtor() {
        if (!std::uncaught_exception()) ++st_.bad;
        usleep(1000);
        if (!std::uncaught_exception()) ++st_.bad;
    }
    State& st_;
};

}  // namespace

// 在catch块中挂起后, 当前异常和重抛的异常仍是自己的
TEST(ExceptionSwitch, SuspendInCatch)
{
    auto st = std::make_shared<State>();
    const int c = 200;
    st->alive = c;
    for (int i = 0; i < c; ++i) go [st, i] {
        const std::string id = "exception of coroutine " + std::to_string(i);
        for (int k = 0; k < 20; ++k) {
            try {
                try {
                    throw std::runtime_error(id);
                } catch (std::exception& e) {
                    usleep(1000 + i % 7 * 100);
                    if (id != e.what()) ++st->bad;
                    usleep(500);
                    throw;
                }
            } catch (std::exception& e) {
                if (id != e.what()) ++st->bad;
            }
            if (std::uncaught_exception() || std::current_exception()) ++st->bad;
        }
        --st->alive;
    };
    ASSERT_TRUE(WaitDone(st));
    EXPECT_EQ(0, st->bad.load());
}

// 栈展开期间在析构函数中挂起, 不影响其他协程看到的状态
TEST(ExceptionSwitch, SuspendDuringUnwinding)
{
    auto st = std::make_shared<State>();
    const int c = 100;
    st->alive = 2 * c;
    for (int i = 0; i < c; ++i) {
        go [st, i] {
            for (int k = 0; k < 20; ++k) {
                try {
                    YieldInDtor guard(*st);
                    throw i;
                } catch (int v) {
                    if (v != i) ++st->bad;
                }
            }
            --st->alive;
        };
        go [st] {
            for (int k = 0; k < 40; ++k) {
                if (std::uncaught_exception() || std::current_exception()) ++st->bad;
                usleep(700);
            }
            --st->alive;
        };
    }
    ASSERT_TRUE(WaitDone(st));
    EXPECT_EQ(0, st->bad.load());
}
