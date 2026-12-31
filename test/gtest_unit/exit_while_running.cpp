#include "gtest/gtest.h"
#include "coroutine.h"
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
using namespace co;

// 本文件不包含gtest_exit.h: 父进程不能启动调度器, 否则fork出的子进程状态不完整.
namespace {

// 不内联: 避免编译器跨挂起点缓存线程局部变量的地址
__attribute__((noinline)) void Yield() { co_yield; }

void SpinUs(unsigned us) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) {
    }
}

// 子进程: 启动调度器, 稍后直接退出
void Child(int kind, unsigned delayUs) {
    if (kind != 0) {
        for (int i = 0; i < 8; ++i) {
            go [i] {
                int fds[2];
                if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return;
                for (;;) {
                    struct pollfd pfd = {fds[0], POLLIN, 0};
                    if (i % 4 == 0) poll(&pfd, 1, 1);
                    if (i % 4 == 1) co_sleep(1);
                    if (i % 4 == 2) go [] {};
                    Yield();
                }
            };
        }
    }
    if (kind == 2) {
        Scheduler* sched = Scheduler::Create();
        sched->goStart(2, 4);
    }
    std::thread([] { co_sched.Start(4, 4); }).detach();
    SpinUs(delayUs);
    if (kind == 3) co_sched.Stop();
    exit(0);
}

}  // namespace

// 回归: 主线程退出时调度线程正在启动或仍在运行, 不能因为调度器等静态对象已析构而崩溃.
TEST(ExitWhileRunning, NoCrash)
{
    const int kRuns = 4000;
    // 慢机器上不必跑满
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(40);
    int failed = 0;
    int i = 0;
    for (; i < kRuns && failed == 0 && std::chrono::steady_clock::now() < deadline; ++i) {
        const int kind = i % 4;
        // 前200微秒是线程的启动阶段, 最容易出错
        const unsigned delayUs = (i * 37) % (i % 3 == 0 ? 3000 : 200);
        const pid_t pid = fork();
        ASSERT_GE(pid, 0);
        if (pid == 0) {
            alarm(20);   // 卡住时由信号结束, 计为失败
            Child(kind, delayUs);
        }
        int status = 0;
        ASSERT_EQ(pid, waitpid(pid, &status, 0));
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            ++failed;
            printf("run=%d kind=%d delay=%uus signal=%d exit=%d\n", i, kind, delayUs,
                   WIFSIGNALED(status) ? WTERMSIG(status) : 0,
                   WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        }
    }
    printf("runs: %d\n", i);
    EXPECT_EQ(0, failed);
}
