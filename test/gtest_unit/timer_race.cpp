#include "gtest/gtest.h"
#include "coroutine.h"
#include "gtest_exit.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <stdlib.h>
#include <vector>
using namespace co;
using std::chrono::milliseconds;

namespace {

// 压测时长(毫秒), 长稳测试时用环境变量加长
int StressMs() {
    const char* v = getenv("LIBGO_TIMER_STRESS_MS");
    return v ? atoi(v) : 5000;
}

// 等待cond成立, 用真实睡眠, 避免依赖被测的调度器
template <typename F>
bool WaitFor(F const& cond, int ms) {
    for (int i = 0; i < ms; ++i) {
        if (cond()) return true;
        std::this_thread::sleep_for(milliseconds(1));
    }
    return cond();
}

struct Tracker {
    explicit Tracker(std::atomic<int>& live) : live_(live) { ++live_; }
    ~Tracker() { --live_; }
    std::atomic<int>& live_;
};

} // namespace

#if !defined(LIBGO_SYS_Windows)
// 回归: poll超时与fd就绪同时发生时, 定时器线程与reactor线程按相反顺序
// 获取"等待队列锁"和"定时器回调锁", 造成所有等待fd的协程永久卡死.
TEST(TimerRace, PollTimeoutVsReady)
{
    const int kPairs = 200;
    // 协程可能在测试失败(卡死)后仍存活, 状态不能放在栈上
    struct State {
        std::atomic<long> events{0};
        std::atomic<int> alive{0};
        std::atomic<bool> stop{false};
    };
    auto st = std::make_shared<State>();

    for (int i = 0; i < kPairs; ++i) {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        int rfd = fds[0], wfd = fds[1];
        st->alive += 2;
        go [st, rfd] {
            char buf[64];
            while (!st->stop) {
                struct pollfd pfd = {rfd, POLLIN, 0};
                if (poll(&pfd, 1, 1) > 0 && read(rfd, buf, sizeof(buf)) <= 0) break;
                ++st->events;
            }
            close(rfd);
            --st->alive;
        };
        go [st, wfd, i] {
            unsigned seed = i + 1;
            while (!st->stop) {
                // 让写入时刻落在对端1ms超时的附近
                usleep(800 + rand_r(&seed) % 400);
                if (send(wfd, "x", 1, MSG_NOSIGNAL) != 1) break;
            }
            close(wfd);
            --st->alive;
        };
    }

    long last = 0;
    for (int elapsed = 0; elapsed < StressMs(); elapsed += 1000) {
        std::this_thread::sleep_for(milliseconds(1000));
        long now = st->events;
        ASSERT_GT(now, last) << "scheduler stalled after " << now << " events";
        last = now;
    }
    st->stop = true;
    ASSERT_TRUE(WaitFor([&] { return st->alive == 0; }, 10000));
    printf("events: %ld\n", last);
}
#endif

// 回归: 每次ExpireAt都会因节点自引用而永久泄漏
TEST(TimerLeak, ReleasedAfterFire)
{
    std::atomic<int> live{0}, fired{0};
    co_timer timer;
    const int c = 1000;
    for (int i = 0; i < c; ++i) {
        auto t = std::make_shared<Tracker>(live);
        timer.ExpireAt(milliseconds(1 + i % 10), [t, &fired] { ++fired; });
    }
    EXPECT_TRUE(WaitFor([&] { return fired == c && live == 0; }, 5000));
    EXPECT_EQ(c, fired.load());
    EXPECT_EQ(0, live.load());
}

TEST(TimerLeak, ReleasedAfterFireWhileIdHeld)
{
    std::atomic<int> live{0}, fired{0};
    co_timer timer;
    auto t = std::make_shared<Tracker>(live);
    co_timer_id id = timer.ExpireAt(milliseconds(1), [t, &fired] { ++fired; });
    t.reset();
    EXPECT_TRUE(WaitFor([&] { return fired == 1 && live == 0; }, 5000));
    id.StopTimer(); // 触发之后再取消仍然安全
    EXPECT_EQ(0, live.load());
}

TEST(TimerLeak, ReleasedAfterStop)
{
    std::atomic<int> live{0}, fired{0};
    co_timer timer;
    auto t = std::make_shared<Tracker>(live);
    co_timer_id id = timer.ExpireAt(std::chrono::seconds(60), [t, &fired] { ++fired; });
    t.reset();
    EXPECT_EQ(1, live.load());
    EXPECT_FALSE(id.StopTimer());
    EXPECT_EQ(0, live.load());
    EXPECT_FALSE(id.StopTimer());
    EXPECT_EQ(0, fired.load());
}

// 闭包持有TimerId自身: 取消时会连带析构正在使用的TimerId
TEST(TimerLeak, ClosureOwnsItsTimerId)
{
    std::atomic<int> live{0};
    co_timer timer;
    struct Holder {
        explicit Holder(std::atomic<int>& live) : t(live) {}
        Tracker t;
        co_timer_id id;
    };
    Holder* raw;
    {
        auto h = std::make_shared<Holder>(live);
        h->id = timer.ExpireAt(std::chrono::seconds(60), [h] {});
        raw = h.get();
    }
    EXPECT_EQ(1, live.load());
    raw->id.StopTimer();
    EXPECT_EQ(0, live.load());
}

TEST(TimerLeak, PendingReleasedWithTimer)
{
    std::atomic<int> live{0};
    {
        co_timer timer;
        for (int i = 0; i < 100; ++i) {
            auto t = std::make_shared<Tracker>(live);
            timer.ExpireAt(std::chrono::seconds(60), [t] {});
        }
        EXPECT_EQ(100, live.load());
    }
    EXPECT_TRUE(WaitFor([&] { return live == 0; }, 5000));
}

// 在回调中重新挂载并丢弃旧TimerId(周期定时器的常见写法), 同时被其他线程取消
TEST(TimerLeak, RearmAndCancelRace)
{
    std::atomic<int> live{0};
    std::atomic<long> fired{0};
    struct Periodic : public std::enable_shared_from_this<Periodic> {
        Periodic(co_timer& timer, std::atomic<int>& live, std::atomic<long>& fired)
            : timer(timer), live(live), fired(fired) {}
        void Arm() {
            auto t = std::make_shared<Tracker>(live);
            auto self = shared_from_this();
            id = timer.ExpireAt(std::chrono::microseconds(200), [self, t] {
                ++self->fired;
                std::unique_lock<std::mutex> lock(self->mtx);
                if (!self->stop) self->Arm();
            });
        }
        void Stop() {
            co_timer_id cur;
            {
                std::unique_lock<std::mutex> lock(mtx);
                stop = true;
                cur = id;
            }
            cur.StopTimer();
        }
        co_timer& timer;
        std::atomic<int>& live;
        std::atomic<long>& fired;
        std::mutex mtx;
        bool stop = false;
        co_timer_id id;
    };

    co_timer timer;
    for (int round = 0; round < 50; ++round) {
        std::vector<std::shared_ptr<Periodic>> all;
        for (int i = 0; i < 50; ++i) {
            all.push_back(std::make_shared<Periodic>(timer, live, fired));
            std::unique_lock<std::mutex> lock(all.back()->mtx);
            all.back()->Arm();
        }
        std::this_thread::sleep_for(milliseconds(5));
        for (auto& p : all) p->Stop();
    }
    EXPECT_GT(fired.load(), 0);
    EXPECT_TRUE(WaitFor([&] { return live == 0; }, 5000));
    EXPECT_EQ(0, live.load());
}

// 闭包析构必须先于 ~CoTimer 返回: 闭包可能引用先于定时器构造的对象
TEST(TimerLeak, PendingReleasedBeforeTimerDtorReturns)
{
    for (int round = 0; round < 200; ++round) {
        std::atomic<int> live{0};
        {
            co_timer timer;
            for (int i = 0; i < 20; ++i) {
                auto t = std::make_shared<Tracker>(live);
                timer.ExpireAt(std::chrono::seconds(60), [t] {});
            }
        }
        ASSERT_EQ(0, live.load());
    }
}

// StopTimer返回时, 已触发的闭包必须已经析构完成
TEST(TimerLeak, StopWaitsForClosureDtor)
{
    struct SlowTracker {
        explicit SlowTracker(std::atomic<int>& live) : live_(live) { ++live_; }
        ~SlowTracker() {
            std::this_thread::sleep_for(milliseconds(5));
            --live_;
        }
        std::atomic<int>& live_;
    };
    co_timer timer;
    for (int round = 0; round < 50; ++round) {
        std::atomic<int> live{0};
        std::atomic<bool> entered{false};
        auto t = std::make_shared<SlowTracker>(live);
        co_timer_id id = timer.ExpireAt(milliseconds(1), [t, &entered] {
            entered = true;
            std::this_thread::sleep_for(milliseconds(2));
        });
        t.reset();
        while (!entered) std::this_thread::yield();
        EXPECT_TRUE(id.StopTimer());
        ASSERT_EQ(0, live.load());
    }
}

// 在自身回调和自身闭包的析构函数中取消自己, 不能自锁
TEST(TimerLeak, StopSelfInsideCallbackAndDtor)
{
    struct Self {
        explicit Self(std::atomic<int>& done) : done_(done) {}
        ~Self() {
            id.StopTimer();
            ++done_;
        }
        std::atomic<int>& done_;
        co_timer_id id;
        std::mutex mtx;
    };
    std::atomic<int> done{0};
    co_timer timer;
    const int c = 100;
    for (int i = 0; i < c; ++i) {
        auto s = std::make_shared<Self>(done);
        std::unique_lock<std::mutex> lock(s->mtx);
        s->id = timer.ExpireAt(milliseconds(1), [s] {
            std::unique_lock<std::mutex> lock(s->mtx);
            s->id.StopTimer();
        });
    }
    EXPECT_TRUE(WaitFor([&] { return done == c; }, 5000));
    EXPECT_EQ(c, done.load());
}
