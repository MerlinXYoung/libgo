#include "gtest/gtest.h"
#include "coroutine.h"
#include "../gtest_exit.h"
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// 回归: 进程退出阶段(静态对象析构之后)仍会有动态库调用hook函数, 不能访问已销毁的状态.
// 失败表现为进程在用例通过后崩溃, 或ASan报告heap-use-after-free.
namespace {

const int kPairs = 200;
int g_fds[kPairs * 2];

void IoAfterStaticDestruction() {
    for (int fd : g_fds) close(fd);
    for (int i = 0; i < kPairs; ++i) {
        int fds[2];
        char c = 0;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) abort();
        if (write(fds[0], "x", 1) != 1 || read(fds[1], &c, 1) != 1 || c != 'x') abort();
        close(fds[0]);
        close(fds[1]);
    }
}

}  // namespace

TEST(ExitOrder, IoAfterStaticDestruction)
{
    // atexit后注册的先执行: 必须在第一次使用hook之前注册
    ASSERT_EQ(0, atexit(&IoAfterStaticDestruction));
    for (int i = 0; i < kPairs; ++i)
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, &g_fds[i * 2]));
}
