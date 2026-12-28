#include "gtest/gtest.h"
#include "coroutine.h"
#include "../gtest_exit.h"
#include <atomic>
#include <chrono>
#include <errno.h>
#include <memory>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using namespace co;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

// 回归: poll超时后fd仍登记在epoll中. 若数据恰在此时到达, 事件被reactor线程取走, 而协程已经读完
// 数据并开始下一次等待, 这个旧事件会使poll在没有数据时返回可读, 随后的阻塞read会无限期等待.
//
// 每个fd只有一个读者, 因此poll报告可读之后一定能读到数据.
TEST(PollSpurious, ReadyMeansReadable)
{
    const int kPairs = 100;
    const int kTimeoutMs = 2;   // 与数据的间隔相近, 使超时与数据到达频繁相遇
    const int kRunMs = 6000;
    // 协程可能在测试失败后仍存活, 状态不能放在栈上
    struct State {
        std::atomic<long> ready{0}, timeouts{0}, spurious{0}, early{0}, errors{0};
        std::atomic<int> alive{0};
        std::atomic<bool> stop{false};
    };
    auto st = std::make_shared<State>();
#if defined(LIBGO_SYS_Linux)
    const int untracked = syscall(SYS_eventfd2, 0, 0);   // 绕过hook创建
    ASSERT_GE(untracked, 0);
#else
    const int untracked = -1;
#endif

    for (int i = 0; i < kPairs; ++i) {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        const int rfd = fds[0], wfd = fds[1];
        st->alive += 2;
        go [st, rfd, untracked, i] {
            char buf[4096];
            while (!st->stop) {
                // 部分读者附带一个libgo无法等待的fd, 它总是报告POLLNVAL, 不应影响对另一个的判断
                struct pollfd pfd[2] = {{rfd, POLLIN, 0}, {untracked, POLLIN, 0}};
                const int nfds = i % 4 == 0 ? 2 : 1;
                const auto start = steady_clock::now();
                const int n = poll(pfd, nfds, kTimeoutMs);
                if (n < 0) {
                    ++st->errors;
                } else if (n == 0) {
                    ++st->timeouts;
                    if (steady_clock::now() - start < milliseconds(kTimeoutMs - 1)) ++st->early;
                } else if (pfd[0].revents & POLLIN) {
                    ++st->ready;
                    if (recv(rfd, buf, sizeof(buf), MSG_DONTWAIT) < 0 &&
                        (errno == EAGAIN || errno == EWOULDBLOCK))
                        ++st->spurious;
                }
            }
            close(rfd);
            --st->alive;
        };
        go [st, wfd, i] {
            unsigned r = i * 7919 + 1;
            const char data[8] = {};
            while (!st->stop) {
                // 读者可能已先退出
                if (send(wfd, data, sizeof(data), MSG_NOSIGNAL) < 0) break;
                r = r * 1103515245 + 12345;
                if ((r >> 16) & 3)
                    co_yield;
                else
                    co_sleep(1 + (r >> 18) % 5);
            }
            close(wfd);
            --st->alive;
        };
    }

    std::this_thread::sleep_for(milliseconds(kRunMs));
    st->stop = true;
    for (int i = 0; i < 10000 && st->alive != 0; ++i)
        std::this_thread::sleep_for(milliseconds(1));

    printf("ready=%ld timeouts=%ld spurious=%ld\n", st->ready.load(), st->timeouts.load(),
           st->spurious.load());
    EXPECT_EQ(0, st->alive.load());
    EXPECT_EQ(0, st->spurious.load());
    EXPECT_EQ(0, st->early.load());
    EXPECT_EQ(0, st->errors.load());
    // 两种结果都要出现, 否则没有覆盖到目标场景. 超时次数因机器而异, 只要求少量
    EXPECT_GT(st->ready.load(), 1000);
    EXPECT_GT(st->timeouts.load(), 10);
}

// fd就绪后, 等待者恢复执行之前, fd被关闭且编号被新的fd复用: 应报告POLLNVAL, 不能转而等待新的fd.
TEST(PollSpurious, ClosedAndReused)
{
    struct State {
        std::atomic<int> n{-2}, revents{0}, reused{-1};
        std::atomic<bool> done{false};
    };
    auto st = std::make_shared<State>();
    // 只用一个线程: 关闭并复用fd期间等待者无法运行
    Scheduler* sched = Scheduler::Create();
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    const int rfd = fds[0], wfd = fds[1];
    std::thread runner([sched] { sched->Start(1, 1); });
    go co_scheduler(sched) [st, rfd] {
        struct pollfd pfd = {rfd, POLLIN, 0};
        st->n = poll(&pfd, 1, 3000);
        st->revents = pfd.revents;
        st->done = true;
    };
    go co_scheduler(sched) [st, rfd, wfd] {
        co_sleep(50);
        ASSERT_EQ(1, send(wfd, "x", 1, MSG_NOSIGNAL));
        const auto until = steady_clock::now() + milliseconds(50);   // 等reactor唤醒对方, 不让出
        while (steady_clock::now() < until) {}
        close(rfd);
        int other[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, other));
        st->reused = other[0] == rfd || other[1] == rfd;
    };
    const auto start = steady_clock::now();
    while (!st->done && steady_clock::now() - start < milliseconds(6000))
        std::this_thread::sleep_for(milliseconds(1));
    const auto elapsed = steady_clock::now() - start;
    // 进程退出时会释放调度器, 须先让它的线程结束
    sched->Stop();
    runner.join();

    EXPECT_TRUE(st->done.load());
    EXPECT_EQ(1, st->reused.load());
    EXPECT_EQ(1, st->n.load());
    EXPECT_EQ(POLLNVAL, st->revents.load());
    EXPECT_LT(std::chrono::duration_cast<milliseconds>(elapsed).count(), 2000);
}
