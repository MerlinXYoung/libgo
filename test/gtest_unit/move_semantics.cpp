#include "gtest/gtest.h"
#include "coroutine.h"
#include "gtest_exit.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using namespace co;
using std::chrono::milliseconds;

namespace {

// 统计拷贝次数
struct Counted {
    static std::atomic<int> copies;
    int value = 0;

    Counted() {}
    explicit Counted(int v) : value(v) {}
    Counted(Counted const& o) : value(o.value) { ++copies; }
    Counted(Counted&& o) noexcept : value(o.value) { o.value = -1; }
    Counted& operator=(Counted const& o) {
        value = o.value;
        ++copies;
        return *this;
    }
    Counted& operator=(Counted&& o) noexcept {
        value = o.value;
        o.value = -1;
        return *this;
    }
};
std::atomic<int> Counted::copies{0};

void RunInCoroutine(std::function<void()> const& fn) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    go [=] {
        fn();
        *done = true;
    };
    for (int i = 0; i < 5000 && !*done; ++i) std::this_thread::sleep_for(milliseconds(1));
    ASSERT_TRUE(*done);
}

std::atomic<int> g_called{0};
void PlainFunction() { ++g_called; }

}  // namespace

// 启动协程时, 临时闭包只移动不拷贝
TEST(MoveSemantics, GoMovesClosure)
{
    auto sum = std::make_shared<std::atomic<int>>(0);
    Counted c(7);
    Counted::copies = 0;
    go [c, sum] { *sum += c.value; };                    // 捕获时拷贝1次
    go co_stack(65536) [c, sum] { *sum += c.value; };    // 带选项时相同
    go co_scheduler(g_Scheduler) co_stack(65536) [c, sum] { *sum += c.value; };
    for (int i = 0; i < 5000 && *sum < 21; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(21, sum->load());
    EXPECT_EQ(3, Counted::copies.load());
}

// 传入具名的可调用对象时必须拷贝, 不能移走调用者的对象
TEST(MoveSemantics, GoKeepsNamedCallable)
{
    auto sum = std::make_shared<std::atomic<int>>(0);
    std::function<void()> fn = [sum] { ++*sum; };
    const std::function<void()> cfn = fn;
    auto lambda = [sum] { ++*sum; };
    g_called = 0;
    for (int i = 0; i < 3; ++i) {
        go fn;
        go cfn;
        go lambda;
        go PlainFunction;
        go &PlainFunction;
    }
    for (int i = 0; i < 5000 && (*sum < 9 || g_called < 6); ++i)
        std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(9, sum->load());
    EXPECT_EQ(6, g_called.load());
    ASSERT_TRUE(!!fn);
    fn();
    EXPECT_EQ(10, sum->load());
}

namespace {

// 带有未约束的转发构造函数: 用非const左值拷贝时会误选该构造函数
struct ForwardingJob {
    std::function<void()> fn;
    template <typename F>
    explicit ForwardingJob(F&& f) : fn(std::forward<F>(f)) {}
    void operator()() const { fn(); }
};

}  // namespace

TEST(MoveSemantics, GoNamedForwardingCallable)
{
    auto sum = std::make_shared<std::atomic<int>>(0);
    ForwardingJob job([sum] { ++*sum; });
    go job;
    for (int i = 0; i < 5000 && *sum < 1; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(1, sum->load());
}

TEST(MoveSemantics, ChannelCopies)
{
    for (int cap = 0; cap < 2; ++cap) {
        for (int popFirst = 0; popFirst < 2; ++popFirst) {
            for (int rvalue = 0; rvalue < 2; ++rvalue) {
                SCOPED_TRACE(testing::Message() << "cap=" << cap << " popFirst=" << popFirst
                                                << " rvalue=" << rvalue);
                RunInCoroutine([=] {
                    co_chan<Counted> ch(cap);
                    co_chan<int> got(1);
                    auto pop = [=] {
                        Counted out;
                        ch >> out;
                        got << out.value;
                    };
                    Counted::copies = 0;
                    if (popFirst) {
                        go pop;
                        co_sleep(5);
                    } else {
                        go [=] {
                            co_sleep(5);
                            pop();
                        };
                    }
                    Counted in(42);
                    if (rvalue)
                        ch << std::move(in);
                    else
                        ch << in;
                    int v = 0;
                    got >> v;
                    EXPECT_EQ(42, v);
                    EXPECT_EQ(rvalue ? -1 : 42, in.value);
                    EXPECT_EQ(rvalue ? 0 : 1, Counted::copies.load());
                });
            }
        }
    }
}

// 写入失败时, 右值参数必须保持不变, 调用者可以重试
TEST(MoveSemantics, FailedPushKeepsValue)
{
    RunInCoroutine([] {
        for (int cap = 0; cap < 2; ++cap) {
            co_chan<std::unique_ptr<int>> ch(cap);
            if (cap) {
                EXPECT_TRUE(ch.TryPush(std::unique_ptr<int>(new int(1))));
            }
            std::unique_ptr<int> p(new int(5));
            EXPECT_FALSE(ch.TryPush(std::move(p)));
            EXPECT_TRUE(!!p);
            EXPECT_FALSE(ch.TimedPush(std::move(p), milliseconds(5)));
            EXPECT_TRUE(!!p);
            ch.Close();
            EXPECT_FALSE(ch.TryPush(std::move(p)));
            ASSERT_TRUE(!!p);
            EXPECT_EQ(5, *p);
        }
    });
}

// 只能移动的类型
TEST(MoveSemantics, MoveOnlyChannel)
{
    for (int cap = 0; cap < 3; ++cap) {
        RunInCoroutine([=] {
            typedef std::vector<std::unique_ptr<int>> Item;
            co_chan<Item> ch(cap);
            const int c = 200;
            go [=] {
                for (int i = 0; i < c; ++i) {
                    Item item;
                    item.emplace_back(new int(i));
                    ch << std::move(item);
                    if (i % 7 == 0) co_sleep(1);
                }
            };
            for (int i = 0; i < c; ++i) {
                Item item;
                ch >> item;
                ASSERT_EQ(1u, item.size());
                EXPECT_EQ(i, *item[0]);
                if (i % 11 == 0) co_sleep(1);
            }
        });
    }
}

// 关闭与匹配同时发生时, 每个等待者要得到自己的结果: push返回true当且仅当数据被取走,
// 返回false时右值参数保持不变
TEST(UnbufferedChannel, CloseRace)
{
    int matched = 0;
    for (int round = 0; round < 3000; ++round) {
        co_chan<std::shared_ptr<int>> ch;
        bool ok[2] = {false, false};
        std::shared_ptr<int> value[2];
        std::vector<std::thread> threads;
        for (int i = 0; i < 2; ++i) {
            value[i] = std::make_shared<int>(i);
            threads.emplace_back([&, i] { ok[i] = ch.push(std::move(value[i])); });
        }
        std::shared_ptr<int> out;
        bool popped = ch.TimedPop(out, milliseconds(1000));
        ch.Close();
        for (auto& t : threads) t.join();
        ASSERT_TRUE(popped);
        ASSERT_TRUE(!!out);
        ++matched;
        for (int i = 0; i < 2; ++i) {
            ASSERT_EQ(*out == i, ok[i]);
            ASSERT_EQ(ok[i], !value[i]);
        }
    }
    EXPECT_EQ(3000, matched);

    // 对称方向: 两个pop等待, 写入成功后立即关闭, 数据不能丢失
    for (int round = 0; round < 3000; ++round) {
        co_chan<int> ch;
        bool ok[2] = {false, false};
        int got[2] = {0, 0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 2; ++i) threads.emplace_back([&, i] { ok[i] = ch.pop(got[i]); });
        bool pushed = ch.TimedPush(7, milliseconds(1000));
        ch.Close();
        for (auto& t : threads) t.join();
        ASSERT_TRUE(pushed);
        ASSERT_EQ(1, (int)ok[0] + (int)ok[1]);
        ASSERT_EQ(7, ok[0] ? got[0] : got[1]);
    }
}

// 等待匹配的一方超时后, 排队者要能接替它
TEST(UnbufferedChannel, QueuedWaiterTakesOverAfterTimeout)
{
    for (int isPush = 0; isPush < 2; ++isPush) {
        RunInCoroutine([=] {
            co_chan<int> ch, result(1);
            go [=] {
                int v = 1;
                isPush ? ch.TimedPush(v, milliseconds(50)) : ch.TimedPop(v, milliseconds(50));
            };
            co_sleep(10);
            go [=] {
                int v = 2;
                bool ok = isPush ? ch.push(v) : ch.pop(v);
                result << (ok ? v : -1);
            };
            co_sleep(100);
            int v = 2;
            EXPECT_TRUE(isPush ? ch.TimedPop(v, milliseconds(1000))
                               : ch.TimedPush(v, milliseconds(1000)));
            EXPECT_EQ(2, v);
            int r = 0;
            EXPECT_TRUE(result.TimedPop(r, milliseconds(1000)));
            EXPECT_EQ(2, r);
        });
    }
}

// 关闭时所有等待者和排队者都要返回, 重复关闭不能崩溃
TEST(UnbufferedChannel, CloseWakesAllAndIsIdempotent)
{
    for (int isPush = 0; isPush < 2; ++isPush) {
        RunInCoroutine([=] {
            co_chan<int> ch;
            auto returned = std::make_shared<std::atomic<int>>(0);
            for (int i = 0; i < 5; ++i) go [=] {
                int v = 0;
                if (!(isPush ? ch.push(v) : ch.pop(v))) ++*returned;
            };
            co_sleep(20);
            ch.Close();
            ch.Close();
            for (int i = 0; i < 1000 && *returned < 5; ++i) co_sleep(1);
            EXPECT_EQ(5, returned->load());
            ch.Close();
            int v = 0;
            EXPECT_FALSE(ch.TryPush(v));
            EXPECT_FALSE(ch.TryPop(v));
        });
    }
}

namespace {

struct ThrowOnCopy {
    int value = 0;
    bool bad = false;
    ThrowOnCopy() {}
    ThrowOnCopy(int v, bool b) : value(v), bad(b) {}
    ThrowOnCopy(ThrowOnCopy const&) = default;
    ThrowOnCopy& operator=(ThrowOnCopy const& o) {
        if (o.bad) throw std::runtime_error("copy");
        value = o.value;
        return *this;
    }
};

}  // namespace

// 排队者在交接数据时抛异常, 其后的排队者仍要能继续
TEST(UnbufferedChannel, ThrowingCopyDoesNotStallQueue)
{
    RunInCoroutine([] {
        co_chan<ThrowOnCopy> ch;
        auto thrown = std::make_shared<std::atomic<int>>(0);
        for (int i = 0; i < 3; ++i) {
            go [=] {
                ThrowOnCopy item(i, i == 1);
                try {
                    ch.push(item);
                } catch (std::runtime_error&) {
                    ++*thrown;
                }
            };
            co_sleep(5);
        }
        int got = 0;
        for (int i = 0; i < 3 && got < 2; ++i) {
            ThrowOnCopy out;
            try {
                if (ch.TimedPop(out, milliseconds(1000))) ++got;
            } catch (std::runtime_error&) {
                ++*thrown;
            }
        }
        EXPECT_EQ(2, got);
        EXPECT_EQ(1, thrown->load());
        ch.Close();
    });
}
