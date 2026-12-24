#include "gtest/gtest.h"
#include "coroutine.h"
#include "../gtest_exit.h"
#include "netio/unix/hook.h"
#include <atomic>
#include <chrono>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <netinet/in.h>
#include <string.h>
#include <string>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <thread>
#include <vector>
using namespace co;
using std::chrono::milliseconds;

// 阻塞fd上的IO只能挂起协程, 不能阻塞调度线程.
// 每个用例都在独立的单线程调度器中执行, 线程一旦被内核卡住, 心跳就会停止.
namespace {

// 已知问题H-12: 进程退出时会析构仍在运行的调度器. 用例失败时线程可能卡在内核中,
// 无法正常停止, 因此跳过静态析构直接退出. (atexit后注册的先执行)
void ExitWithoutDestroyingSchedulers() {
    fflush(stdout);
    _exit(::testing::UnitTest::GetInstance()->Passed() ? 0 : 1);
}

struct Env {
    explicit Env(int threads = 1) : sched(Scheduler::Create()) {
        static int once = atexit(&ExitWithoutDestroyingSchedulers);
        (void)once;
        std::thread([this, threads] { sched->Start(threads, threads); }).detach();
        std::atomic<long>* b = beat;
        go co_scheduler(sched) [b] {
            for (;;) {
                usleep(1000);
                ++*b;
            }
        };
    }

    // 执行fn并等待完成. 失败(超时)后协程仍存活, 因此状态由shared_ptr持有
    bool Run(std::function<void()> const& fn, int ms = 5000) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        go co_scheduler(sched) [fn, done] {
            fn();
            *done = true;
        };
        for (int i = 0; i < ms && !*done; ++i) std::this_thread::sleep_for(milliseconds(1));
        return *done;
    }

    void Go(std::function<void()> const& fn) { go co_scheduler(sched) fn; }

    bool Alive() {
        long b = *beat;
        std::this_thread::sleep_for(milliseconds(300));
        return *beat > b;
    }

    Scheduler* sched;
    std::atomic<long>* beat = new std::atomic<long>(0);
};

struct Pair {
    int a, b;
    explicit Pair(int type = SOCK_STREAM, int sndbuf = 32768) {
        int fds[2] = {-1, -1};
        if (socketpair(AF_UNIX, type, 0, fds) != 0) abort();
        a = fds[0];
        b = fds[1];
        setsockopt(a, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    }
};

std::string Pattern(size_t n) {
    std::string s(n, 0);
    for (size_t i = 0; i < n; ++i) s[i] = (char)(i * 131 + (i >> 8));
    return s;
}

typedef std::function<ssize_t(int, std::string const&)> Writer;

std::vector<std::pair<const char*, Writer>> SocketWriters() {
    auto iov3 = [](std::string const& s, iovec* v) {
        size_t k = s.size() / 3;
        char* p = const_cast<char*>(s.data());
        v[0] = iovec{p, k};
        v[1] = iovec{p + k, k + 1};
        v[2] = iovec{p + 2 * k + 1, s.size() - 2 * k - 1};
    };
    return {
        {"write", [](int fd, std::string const& s) { return write(fd, s.data(), s.size()); }},
        {"send", [](int fd, std::string const& s) { return send(fd, s.data(), s.size(), 0); }},
        {"sendto",
         [](int fd, std::string const& s) {
             return sendto(fd, s.data(), s.size(), 0, nullptr, 0);
         }},
        {"writev",
         [iov3](int fd, std::string const& s) {
             iovec v[3];
             iov3(s, v);
             return writev(fd, v, 3);
         }},
        {"sendmsg",
         [iov3](int fd, std::string const& s) {
             iovec v[3];
             iov3(s, v);
             msghdr m;
             memset(&m, 0, sizeof(m));
             m.msg_iov = v;
             m.msg_iovlen = 3;
             ssize_t n = sendmsg(fd, &m, MSG_NOSIGNAL);
             // 不得改动调用者的数组
             if (v[0].iov_base != s.data() || v[0].iov_len != s.size() / 3) return (ssize_t)-2;
             return n;
         }},
    };
}

} // namespace

// 对端不读时, 大块写只挂起协程; 对端开始读之后写完全部数据
TEST(BlockingIO, LargeWriteDoesNotFreezeThread)
{
    for (auto& w : SocketWriters()) {
        SCOPED_TRACE(w.first);
        Env env;
        Pair p;
        auto data = std::make_shared<std::string>(Pattern(1 << 20));
        auto sent = std::make_shared<std::atomic<long>>(-100);
        Writer fn = w.second;
        int fd = p.a;
        env.Go([=] { *sent = fn(fd, *data); });
        std::this_thread::sleep_for(milliseconds(50));
        ASSERT_TRUE(env.Alive());
        EXPECT_EQ(-100, sent->load());

        std::string got;
        std::vector<char> buf(65536);
        while (got.size() < data->size()) {
            ssize_t n = recv(p.b, buf.data(), buf.size(), 0);
            ASSERT_GT(n, 0);
            got.append(buf.data(), n);
        }
        EXPECT_TRUE(got == *data);
        for (int i = 0; i < 2000 && *sent == -100; ++i)
            std::this_thread::sleep_for(milliseconds(1));
        EXPECT_EQ((long)data->size(), sent->load());
        close(p.a);
        close(p.b);
    }
}

TEST(BlockingIO, LargePipeWriteDoesNotFreezeThread)
{
    for (int useIov = 0; useIov < 2; ++useIov) {
        Env env;
        int fds[2];
        ASSERT_EQ(0, pipe(fds));
        auto data = std::make_shared<std::string>(Pattern(300001));
        auto sent = std::make_shared<std::atomic<long>>(-100);
        int wfd = fds[1];
        env.Go([=] {
            if (!useIov) {
                *sent = write(wfd, data->data(), data->size());
                return;
            }
            char* d = const_cast<char*>(data->data());
            iovec v[3] = {{d, 1}, {d + 1, 0}, {d + 1, data->size() - 1}};
            *sent = writev(wfd, v, 3);
        });
        std::this_thread::sleep_for(milliseconds(50));
        ASSERT_TRUE(env.Alive());
        std::string got;
        std::vector<char> buf(65536);
        while (got.size() < data->size()) {
            ssize_t n = read(fds[0], buf.data(), buf.size());
            ASSERT_GT(n, 0);
            got.append(buf.data(), n);
        }
        EXPECT_TRUE(got == *data);
        for (int i = 0; i < 2000 && *sent == -100; ++i)
            std::this_thread::sleep_for(milliseconds(1));
        EXPECT_EQ((long)data->size(), sent->load());
        close(fds[0]);
        close(fds[1]);
    }
}

// 写到一半对端关闭: 返回已写字节数, 且不触发SIGPIPE; 下一次写才报错
TEST(BlockingIO, PartialWriteThenPeerClosed)
{
    Env env;
    Pair p;
    int a = p.a;
    auto n1 = std::make_shared<std::atomic<long>>(-100);
    auto n2 = std::make_shared<std::atomic<long>>(-100);
    env.Go([=] {
        std::string s(1 << 20, 'x');
        *n1 = send(a, s.data(), s.size(), 0);
        *n2 = send(a, s.data(), s.size(), MSG_NOSIGNAL);
    });
    std::this_thread::sleep_for(milliseconds(100));
    ASSERT_TRUE(env.Alive());
    close(p.b);
    for (int i = 0; i < 2000 && *n2 == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_GT(n1->load(), 0);
    EXPECT_LT(n1->load(), 1 << 20);
    EXPECT_EQ(-1, n2->load());
    close(p.a);
}

TEST(BlockingIO, SendTimeout)
{
    Env env;
    Pair p;
    timeval tv = {0, 200000};
    ASSERT_EQ(0, setsockopt(p.a, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)));
    int a = p.a;
    auto r = std::make_shared<std::vector<long>>();
    ASSERT_TRUE(env.Run([=] {
        std::string s(1 << 20, 'x');
        r->push_back(send(a, s.data(), s.size(), 0)); // 写入一部分后超时
        errno = 0;
        r->push_back(send(a, s.data(), s.size(), 0)); // 一个字节都写不进
        r->push_back(errno);
    }));
    EXPECT_GT((*r)[0], 0);
    EXPECT_LT((*r)[0], 1 << 20);
    EXPECT_EQ(-1, (*r)[1]);
    EXPECT_EQ(EAGAIN, (*r)[2]);
    EXPECT_TRUE(env.Alive());
}

// 随其他数据分批写出时, 控制消息(传递的fd)只能发送一次
TEST(BlockingIO, SendmsgControlSentOnce)
{
    Env env;
    Pair p;
    int pipefd[2];
    ASSERT_EQ(0, pipe(pipefd));
    int a = p.a, passed = pipefd[0];
    const size_t total = 400000;
    env.Go([=] {
        std::string s(total, 'x');
        iovec v = {&s[0], s.size()};
        char ctl[CMSG_SPACE(sizeof(int))];
        memset(ctl, 0, sizeof(ctl));
        msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &v;
        m.msg_iovlen = 1;
        m.msg_control = ctl;
        m.msg_controllen = sizeof(ctl);
        cmsghdr* c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &passed, sizeof(int));
        sendmsg(a, &m, 0);
    });
    size_t got = 0;
    int fdCount = 0;
    std::vector<char> buf(65536);
    while (got < total) {
        iovec v = {buf.data(), buf.size()};
        char ctl[CMSG_SPACE(sizeof(int) * 4)];
        msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &v;
        m.msg_iovlen = 1;
        m.msg_control = ctl;
        m.msg_controllen = sizeof(ctl);
        ssize_t n = recvmsg(p.b, &m, 0);
        ASSERT_GT(n, 0);
        got += n;
        for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) ++fdCount;
    }
    EXPECT_EQ(total, got);
    EXPECT_EQ(1, fdCount);
}

// 数据报保持消息边界, 对端队列满时挂起协程而不是线程
TEST(BlockingIO, DatagramKeepsBoundaries)
{
    int types[] = {SOCK_DGRAM, SOCK_SEQPACKET};
    for (int type : types) {
        Env env;
        Pair p(type, 212992);
        int a = p.a;
        const int c = 2000;
        env.Go([=] {
            for (int i = 0; i < c; ++i) {
                std::string s(100 + i % 50, 'x');
                if (write(a, s.data(), s.size()) != (ssize_t)s.size()) return;
            }
        });
        std::this_thread::sleep_for(milliseconds(50));
        ASSERT_TRUE(env.Alive());
        char buf[1024];
        for (int i = 0; i < c; ++i) ASSERT_EQ(100 + i % 50, (int)recv(p.b, buf, sizeof(buf), 0));
    }
}

// 两个协程等待同一个fd, 只来一份数据: 后醒者继续等待, 不能卡住线程
TEST(BlockingIO, TwoReadersOneByte)
{
    for (int kind = 0; kind < 2; ++kind) {
        Env env;
        int fds[2];
        ASSERT_EQ(0, kind == 0 ? socketpair(AF_UNIX, SOCK_STREAM, 0, fds) : pipe(fds));
        auto count = std::make_shared<std::atomic<int>>(0);
        int r = fds[0];
        for (int i = 0; i < 2; ++i) env.Go([=] {
            char ch;
            if (read(r, &ch, 1) == 1) ++*count;
        });
        std::this_thread::sleep_for(milliseconds(50));
        ASSERT_EQ(1, write(fds[1], "a", 1));
        ASSERT_TRUE(env.Alive());
        EXPECT_EQ(1, count->load());
        ASSERT_EQ(1, write(fds[1], "b", 1));
        for (int i = 0; i < 2000 && *count < 2; ++i) std::this_thread::sleep_for(milliseconds(1));
        EXPECT_EQ(2, count->load());
    }
}

TEST(BlockingIO, TwoAcceptorsOneConnection)
{
    Env env;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, bind(lfd, (sockaddr*)&addr, sizeof(addr)));
    ASSERT_EQ(0, listen(lfd, 16));
    socklen_t len = sizeof(addr);
    ASSERT_EQ(0, getsockname(lfd, (sockaddr*)&addr, &len));
    auto count = std::make_shared<std::atomic<int>>(0);
    for (int i = 0; i < 2; ++i) env.Go([=] {
        if (accept(lfd, nullptr, nullptr) >= 0) ++*count;
    });
    std::this_thread::sleep_for(milliseconds(50));
    for (int i = 1; i <= 2; ++i) {
        int c = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_EQ(0, connect(c, (sockaddr*)&addr, sizeof(addr)));
        ASSERT_TRUE(env.Alive());
        EXPECT_EQ(i, count->load());
    }
}

TEST(BlockingIO, RecvWaitAll)
{
    Env env;
    Pair p;
    int b = p.b;
    auto out = std::make_shared<std::string>();
    auto n = std::make_shared<std::atomic<long>>(-100);
    env.Go([=] {
        out->resize(300);
        *n = recv(b, &(*out)[0], 300, MSG_WAITALL);
    });
    std::string data = Pattern(300);
    for (int i = 0; i < 3; ++i) {
        std::this_thread::sleep_for(milliseconds(20));
        EXPECT_EQ(-100, n->load());
        ASSERT_EQ(100, send(p.a, data.data() + i * 100, 100, 0));
        if (i == 0) ASSERT_TRUE(env.Alive());
    }
    for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(300, n->load());
    EXPECT_TRUE(*out == data);
}

// 以SOCK_NONBLOCK创建的socket必须立即返回EAGAIN (libpq 16以这种方式建连)
TEST(BlockingIO, SockNonblockFlag)
{
#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    Env env;
    auto err = std::make_shared<std::vector<int>>();
    ASSERT_TRUE(env.Run([=] {
        char c;
        int fds[2];
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds);
        err->push_back(recv(fds[0], &c, 1, 0) == -1 ? errno : 0);
        int u = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        bind(u, (sockaddr*)&addr, sizeof(addr));
        err->push_back(recv(u, &c, 1, 0) == -1 ? errno : 0);
    }));
    EXPECT_EQ(EAGAIN, (*err)[0]);
    EXPECT_EQ(EAGAIN, (*err)[1]);
#endif
}

TEST(BlockingIO, DontwaitFlag)
{
    Env env;
    Pair p;
    int a = p.a;
    auto err = std::make_shared<std::vector<int>>();
    ASSERT_TRUE(env.Run([=] {
        char c;
        err->push_back(recv(a, &c, 1, MSG_DONTWAIT | MSG_PEEK) == -1 ? errno : 0);
        std::string s(1 << 20, 'x');
        ssize_t n;
        while ((n = send(a, s.data(), s.size(), MSG_DONTWAIT)) > 0) {
        }
        err->push_back(errno);
    }));
    EXPECT_EQ(EAGAIN, (*err)[0]);
    EXPECT_EQ(EAGAIN, (*err)[1]);
}

// 等待期间fd被关闭并复用: 旧协程得到EBADF, 不能读写新连接
TEST(BlockingIO, FdReusedWhileWaiting)
{
    for (int isWrite = 0; isWrite < 2; ++isWrite) {
        Env env;
        auto n = std::make_shared<std::atomic<long>>(-100);
        auto e = std::make_shared<std::atomic<int>>(0);
        auto leaked = std::make_shared<std::atomic<long>>(-100);
        ASSERT_TRUE(env.Run([=] {
            Pair p;
            int fd = p.a;
            go [=] {
                std::string s(1 << 20, 'x');
                *n = isWrite ? send(fd, s.data(), s.size(), MSG_NOSIGNAL)
                             : recv(fd, &s[0], s.size(), 0);
                *e = errno;
            };
            usleep(20000);
            close(fd);
            Pair q; // 复用同一个fd号
            if (q.a != fd) return;
            send(q.b, "SECRET", 6, 0);
            usleep(100000);
            char buf[64];
            *leaked = recv(isWrite ? q.b : q.a, buf, sizeof(buf), MSG_DONTWAIT);
        }));
        ASSERT_TRUE(env.Alive());
        if (isWrite) {
            EXPECT_GT(n->load(), 0); // 关闭前已写入的部分
            EXPECT_EQ(-1, leaked->load());
        } else {
            EXPECT_EQ(-1, n->load());
            EXPECT_EQ(EBADF, e->load());
            EXPECT_EQ(6, leaked->load());
        }
    }
}

namespace {

// 建立一对TCP连接
void TcpPair(int fds[2], int sndbuf = 0) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (bind(lfd, (sockaddr*)&addr, sizeof(addr)) || listen(lfd, 1) ||
        getsockname(lfd, (sockaddr*)&addr, &len))
        abort();
    fds[0] = socket(AF_INET, SOCK_STREAM, 0);
    if (sndbuf) setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    if (connect(fds[0], (sockaddr*)&addr, sizeof(addr))) abort();
    fds[1] = accept(lfd, nullptr, nullptr);
    close(lfd);
}

void Reset(int fd) {
    linger lg = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(fd);
}

} // namespace

// 传输一部分后连接被重置: 本次返回已传输的字节数, 错误由下一次调用返回,
// 不能变成EOF或SIGPIPE
TEST(BlockingIO, ResetAfterPartialTransfer)
{
    for (int isWrite = 0; isWrite < 2; ++isWrite) {
        Env env;
        int fds[2];
        TcpPair(fds);
        int a = fds[0];
        auto r = std::make_shared<std::vector<long>>();
        auto done = std::make_shared<std::atomic<bool>>(false);
        if (!isWrite) ASSERT_EQ(10, send(fds[1], "0123456789", 10, 0));
        env.Go([=] {
            std::string s(64 << 20, 'x');
            r->push_back(isWrite ? write(a, s.data(), s.size()) : recv(a, &s[0], 100, MSG_WAITALL));
            r->push_back(isWrite ? write(a, s.data(), s.size()) : recv(a, &s[0], 100, 0));
            r->push_back(errno);
            *done = true;
        });
        std::this_thread::sleep_for(milliseconds(100));
        ASSERT_TRUE(env.Alive());
        Reset(fds[1]);
        ASSERT_TRUE([&] {
            for (int i = 0; i < 3000 && !*done; ++i) std::this_thread::sleep_for(milliseconds(1));
            return done->load();
        }());
        EXPECT_GT((*r)[0], 0);
        EXPECT_EQ(-1, (*r)[1]);
        EXPECT_EQ(ECONNRESET, (*r)[2]);
        close(a);
    }
}

// 两个协程同时写同一个连接, 每次send的数据保持完整
TEST(BlockingIO, ConcurrentSendsDoNotInterleave)
{
    Env env;
    int fds[2];
    TcpPair(fds, 16384);
    int a = fds[0];
    const int frame = 6000, count = 500;
    for (char c = 'a'; c < 'c'; ++c) env.Go([=] {
        std::string s(frame, c);
        for (int i = 0; i < count; ++i) {
            if (send(a, s.data(), s.size(), 0) != frame) return;
        }
    });
    std::string buf(frame, 0);
    int torn = 0;
    for (int i = 0; i < 2 * count; ++i) {
        ASSERT_EQ(frame, recv(fds[1], &buf[0], frame, MSG_WAITALL));
        if (buf.find_first_not_of(buf[0]) != std::string::npos) ++torn;
        if (i % 8 == 0) std::this_thread::sleep_for(milliseconds(1));
    }
    EXPECT_EQ(0, torn);
}

// fd号上残留socket的context时, 普通文件的读写不受影响
TEST(BlockingIO, FileOnReusedSocketFd)
{
    Env env;
    auto r = std::make_shared<std::vector<long>>();
    ASSERT_TRUE(env.Run([=] {
        for (int i = 0; i < 2; ++i) {
            Pair p;
            char path[] = "/tmp/libgo_blocking_io_XXXXXX";
            int f = mkstemp(path);
            unlink(path);
            int fd = p.a;
            if (i == 0) {
                dup2(f, fd);
            } else {
#if defined(SYS_close)
                syscall(SYS_close, fd);
                if (fcntl(f, F_DUPFD, fd) != fd) return;
#endif
            }
            r->push_back(write(fd, "hello", 5));
            lseek(fd, 0, SEEK_SET);
            char buf[8];
            r->push_back(read(fd, buf, sizeof(buf)));
            close(fd);
            close(f);
        }
    }));
    EXPECT_EQ((std::vector<long>{5, 5, 5, 5}), *r);
}

// 带控制缓冲区但没有控制消息时, MSG_WAITALL仍要收满
TEST(BlockingIO, RecvmsgWaitAllWithControlBuffer)
{
    Env env;
    Pair p;
    int b = p.b;
    auto n = std::make_shared<std::atomic<long>>(-100);
    auto ctlLen = std::make_shared<std::atomic<long>>(-100);
    env.Go([=] {
        char buf[100], ctl[64];
        iovec v = {buf, sizeof(buf)};
        msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &v;
        m.msg_iovlen = 1;
        m.msg_control = ctl;
        m.msg_controllen = sizeof(ctl);
        *n = recvmsg(b, &m, MSG_WAITALL);
        *ctlLen = m.msg_controllen;
    });
    std::string s(90, 'x');
    ASSERT_EQ(10, send(p.a, s.data(), 10, 0));
    std::this_thread::sleep_for(milliseconds(100));
    EXPECT_EQ(-100, n->load());
    ASSERT_EQ(90, send(p.a, s.data(), 90, 0));
    for (int i = 0; i < 2000 && *ctlLen == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(100, n->load());
    EXPECT_EQ(0, ctlLen->load());
}

TEST(BlockingIO, RecvLowat)
{
    Env env;
    int fds[2], low = 100;
    TcpPair(fds);
    int b = fds[1];
    ASSERT_EQ(0, setsockopt(b, SOL_SOCKET, SO_RCVLOWAT, &low, sizeof(low)));
    auto n = std::make_shared<std::atomic<long>>(-100);
    env.Go([=] {
        char buf[200];
        *n = recv(b, buf, sizeof(buf), 0);
    });
    std::string s(90, 'x');
    ASSERT_EQ(10, send(fds[0], s.data(), 10, 0));
    std::this_thread::sleep_for(milliseconds(100));
    EXPECT_EQ(-100, n->load());
    ASSERT_EQ(90, send(fds[0], s.data(), 90, 0));
    for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(100, n->load());
}

// 大块写入途中, fd被其他线程关闭并立即复用: 剩余数据不能写入新连接.
// (校验与系统调用之间仍有极小的窗口, 因此不要求绝对为0)
TEST(BlockingIO, FdReusedDuringLargeWrite)
{
    long leaked = 0;
    const int rounds = 300;
    Env env;
    for (int i = 0; i < rounds; ++i) {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        int a = fds[0], b = fds[1];
        std::atomic<bool> stop{false}, started{false};
        std::thread drain([&] {
            std::vector<char> buf(65536);
            while (!stop) {
                if (recv(b, buf.data(), buf.size(), MSG_DONTWAIT) <= 0)
                    std::this_thread::yield();
                else
                    started = true;
            }
        });
        auto done = std::make_shared<std::atomic<bool>>(false);
        env.Go([=] {
            static std::string s(4 << 20, 'x');
            send(a, s.data(), s.size(), MSG_NOSIGNAL);
            *done = true;
        });
        // 必须等写入真正开始, 否则send会直接作用于复用后的fd
        while (!started) std::this_thread::yield();
        auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(i);
        while (std::chrono::steady_clock::now() < until) {
        }
        close(a);
        int q[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, q));
        for (int k = 0; k < 3000 && !*done; ++k) std::this_thread::sleep_for(milliseconds(1));
        stop = true;
        drain.join();
        char c;
        if (recv(q[1], &c, 1, MSG_DONTWAIT) > 0) ++leaked;
        ASSERT_TRUE(*done) << "writer hangs on the new connection, round " << i;
        close(b);
        close(q[0]);
        close(q[1]);
    }
    printf("leaked: %ld/%d\n", leaked, rounds);
    EXPECT_LE(leaked, 1);
}

// 持续写入大量数据的协程不能饿死同一连接上的其他发送者
TEST(BlockingIO, BulkSenderDoesNotStarveOthers)
{
    for (int threads = 1; threads <= 4; threads += 3) {
        Env env(threads);
        Pair p;
        int a = p.a;
        auto stop = std::make_shared<std::atomic<bool>>(false);
        auto small = std::make_shared<std::atomic<long>>(0);
        env.Go([=] {
            std::string s(1 << 20, 'x');
            while (!*stop && send(a, s.data(), s.size(), MSG_NOSIGNAL) > 0) {
            }
        });
        auto maxMs = std::make_shared<std::atomic<long>>(0);
        env.Go([=] {
            while (!*stop) {
                auto begin = std::chrono::steady_clock::now();
                if (send(a, "heartbeat", 9, MSG_NOSIGNAL) != 9) return;
                long ms = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() -
                                                                   begin).count();
                if (ms > *maxMs) *maxMs = ms;
                ++*small;
            }
        });
        std::vector<char> buf(65536);
        auto until = std::chrono::steady_clock::now() + milliseconds(1000);
        while (std::chrono::steady_clock::now() < until) recv(p.b, buf.data(), buf.size(), MSG_DONTWAIT);
        *stop = true;
        close(p.b);
        EXPECT_GT(small->load(), 10);
        EXPECT_LT(maxMs->load(), 500);
    }
}

// 数据报socket被shutdown后, 接收返回0
TEST(BlockingIO, ShutdownEndsDatagramRecv)
{
    for (int isUdp = 0; isUdp < 2; ++isUdp) {
        Env env;
        int fd;
        if (isUdp) {
            fd = socket(AF_INET, SOCK_DGRAM, 0);
            sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            ASSERT_EQ(0, bind(fd, (sockaddr*)&addr, sizeof(addr)));
        } else {
            fd = Pair(SOCK_DGRAM).a;
        }
        auto n = std::make_shared<std::atomic<long>>(-100);
        env.Go([=] {
            char buf[16];
            *n = recv(fd, buf, sizeof(buf), 0);
        });
        std::this_thread::sleep_for(milliseconds(50));
        EXPECT_EQ(-100, n->load());
        shutdown(fd, SHUT_RDWR); // 未连接的UDP返回ENOTCONN, 但仍会唤醒接收者
        for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
        EXPECT_EQ(0, n->load());
        close(fd);
    }
}

// 写到一半时对端先回复再重置连接: 先读到回复, 再得到错误, SO_ERROR也能查到
TEST(BlockingIO, ReplyBeforeReset)
{
    for (int query = 0; query < 2; ++query) {
        Env env;
        int fds[2];
        TcpPair(fds);
        int a = fds[0];
        auto r = std::make_shared<std::vector<long>>();
        auto done = std::make_shared<std::atomic<bool>>(false);
        env.Go([=] {
            std::string s(64 << 20, 'x');
            r->push_back(write(a, s.data(), s.size()));
            if (query) {
                int e = 0;
                socklen_t len = sizeof(e);
                getsockopt(a, SOL_SOCKET, SO_ERROR, &e, &len);
                r->push_back(e);
            } else {
                r->push_back(read(a, &s[0], 100));
                r->push_back(read(a, &s[0], 100));
                r->push_back(errno);
            }
            *done = true;
        });
        std::this_thread::sleep_for(milliseconds(100));
        ASSERT_EQ(5, send(fds[1], "reply", 5, 0));
        close(fds[1]); // 仍有未读数据, 内核会发送RST
        for (int i = 0; i < 3000 && !*done; ++i) std::this_thread::sleep_for(milliseconds(1));
        ASSERT_TRUE(*done);
        EXPECT_GT((*r)[0], 0);
        if (query) {
            EXPECT_EQ(ECONNRESET, (*r)[1]);
        } else {
            EXPECT_EQ(5, (*r)[1]);
            EXPECT_EQ(-1, (*r)[2]);
            EXPECT_EQ(ECONNRESET, (*r)[3]);
        }
        close(a);
    }
}

// unix socket的shutdown不产生就绪事件, 挂起的写入仍要能结束, 排队的写入也一样
TEST(BlockingIO, ShutdownEndsBlockedUnixWrite)
{
    for (int peer = 0; peer < 2; ++peer) {
        Env env;
        Pair p;
        int a = p.a;
        auto n1 = std::make_shared<std::atomic<long>>(-100);
        auto n2 = std::make_shared<std::atomic<long>>(-100);
        env.Go([=] {
            std::string s(1 << 20, 'x');
            *n1 = send(a, s.data(), s.size(), MSG_NOSIGNAL);
        });
        std::this_thread::sleep_for(milliseconds(50));
        env.Go([=] { *n2 = send(a, "x", 1, MSG_NOSIGNAL); });
        std::this_thread::sleep_for(milliseconds(50));
        if (peer)
            shutdown(p.b, SHUT_RD);
        else
            shutdown(a, SHUT_WR);
        for (int i = 0; i < 3000 && (*n1 == -100 || *n2 == -100); ++i)
            std::this_thread::sleep_for(milliseconds(1));
        EXPECT_GT(n1->load(), 0);
        EXPECT_EQ(-1, n2->load());
    }
}

// 排队等待写入的协程, 在自己的fd被关闭后要返回EBADF
TEST(BlockingIO, CloseWakesQueuedWriter)
{
    Env env;
    Pair p;
    int a = p.a, a2 = dup(p.a);
    auto n = std::make_shared<std::atomic<long>>(-100);
    auto e = std::make_shared<std::atomic<int>>(0);
    env.Go([=] {
        std::string s(1 << 20, 'x');
        send(a2, s.data(), s.size(), MSG_NOSIGNAL);
    });
    std::this_thread::sleep_for(milliseconds(50));
    env.Go([=] {
        ssize_t r = send(a, "x", 1, MSG_NOSIGNAL);
        *e = errno;
        *n = r;
    });
    std::this_thread::sleep_for(milliseconds(50));
    close(a);
    for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(-1, n->load());
    EXPECT_EQ(EBADF, e->load());
    close(p.b);
}

// 凭据等附加信息不影响MSG_WAITALL收满; SO_RCVTIMEO对整次调用累计
TEST(BlockingIO, RecvWaitAllDetails)
{
    Env env;
#if defined(SO_PASSCRED)
    for (int ctlSize = 0; ctlSize <= 64; ctlSize += 64) {
        Pair p;
        int b = p.b, on = 1;
        ASSERT_EQ(0, setsockopt(b, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)));
        auto n = std::make_shared<std::atomic<long>>(-100);
        env.Go([=] {
            char buf[16], ctl[64];
            iovec v = {buf, sizeof(buf)};
            msghdr m;
            memset(&m, 0, sizeof(m));
            m.msg_iov = &v;
            m.msg_iovlen = 1;
            m.msg_control = ctlSize ? ctl : nullptr;
            m.msg_controllen = ctlSize;
            *n = recvmsg(b, &m, MSG_WAITALL);
        });
        for (int i = 0; i < 4; ++i) {
            std::this_thread::sleep_for(milliseconds(20));
            ASSERT_EQ(4, send(p.a, "abcd", 4, 0));
        }
        for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
        EXPECT_EQ(16, n->load());
    }
#endif
    Pair p;
    int b = p.b;
    timeval tv = {0, 300000};
    ASSERT_EQ(0, setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    auto n = std::make_shared<std::atomic<long>>(-100);
    env.Go([=] {
        char buf[64];
        *n = recv(b, buf, sizeof(buf), MSG_WAITALL);
    });
    int sent = 0;
    for (; sent < 30 && *n == -100; ++sent) {
        send(p.a, "x", 1, 0);
        std::this_thread::sleep_for(milliseconds(100));
    }
    EXPECT_GT(n->load(), 0);
    EXPECT_LT(sent, 15);
}

// 替换失败时原fd保持有效, 其上的IO仍由协程等待
TEST(BlockingIO, FailedDup3KeepsContext)
{
#if defined(LIBGO_SYS_Linux)
    Env env;
    Pair p;
    int a = p.a;
    ASSERT_EQ(-1, dup3(0, a, 0x1234));
    auto n = std::make_shared<std::atomic<long>>(-100);
    env.Go([=] {
        char c;
        *n = read(a, &c, 1);
    });
    std::this_thread::sleep_for(milliseconds(50));
    ASSERT_TRUE(env.Alive());
    ASSERT_EQ(1, send(p.b, "x", 1, 0));
    for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(1, n->load());
#endif
}

// 很长的超时、accept继承的超时、dup共用的超时都要与内核一致
TEST(BlockingIO, SocketTimeoutMatchesKernel)
{
    Env env;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    timeval tv = {0, 200000};
    ASSERT_EQ(0, setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    ASSERT_EQ(0, bind(lfd, (sockaddr*)&addr, sizeof(addr)));
    ASSERT_EQ(0, listen(lfd, 1));
    ASSERT_EQ(0, getsockname(lfd, (sockaddr*)&addr, &len));
    int c = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(0, connect(c, (sockaddr*)&addr, sizeof(addr)));
    int s = accept(lfd, nullptr, nullptr);
    ASSERT_GE(s, 0);
    auto r = std::make_shared<std::vector<long>>();
    EXPECT_TRUE(env.Run([=] {
        char ch;
        r->push_back(recv(s, &ch, 1, 0)); // 继承自监听socket
        r->push_back(errno);
    }, 2000));
    EXPECT_EQ((std::vector<long>{-1, EAGAIN}), *r);

    Pair p;
    int d = dup(p.a);
    ASSERT_EQ(0, setsockopt(p.a, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    r->clear();
    EXPECT_TRUE(env.Run([=] {
        char ch;
        r->push_back(recv(d, &ch, 1, 0));
        r->push_back(errno);
    }, 2000));
    EXPECT_EQ((std::vector<long>{-1, EAGAIN}), *r);

    tv.tv_sec = 3600;
    tv.tv_usec = 0;
    ASSERT_EQ(0, setsockopt(p.b, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    auto n = std::make_shared<std::atomic<long>>(-100);
    int b = p.b;
    env.Go([=] {
        char ch;
        *n = recv(b, &ch, 1, 0);
    });
    std::this_thread::sleep_for(milliseconds(100));
    EXPECT_EQ(-100, n->load());
    ASSERT_EQ(1, send(p.a, "x", 1, 0));
    for (int i = 0; i < 2000 && *n == -100; ++i) std::this_thread::sleep_for(milliseconds(1));
    EXPECT_EQ(1, n->load());
}

// 等待后成功返回时不能残留EAGAIN, 否则OpenSSL会把EOF当作可重试
TEST(BlockingIO, ErrnoKeptOnSuccess)
{
    Env env;
    Pair p;
    int a = p.a, b = p.b;
    auto r = std::make_shared<std::vector<long>>();
    auto done = std::make_shared<std::atomic<bool>>(false);
    env.Go([=] {
        char buf[8];
        errno = 0;
        r->push_back(recv(a, buf, sizeof(buf), 0));
        r->push_back(errno);
        r->push_back(recv(a, buf, 4, MSG_WAITALL));
        r->push_back(errno);
        r->push_back(read(a, buf, sizeof(buf)));
        r->push_back(errno);
        *done = true;
    });
    for (int i = 0; i < 3; ++i) {
        std::this_thread::sleep_for(milliseconds(50));
        ASSERT_EQ(2, send(b, "xy", 2, 0));
    }
    std::this_thread::sleep_for(milliseconds(50));
    close(b);
    for (int i = 0; i < 2000 && !*done; ++i) std::this_thread::sleep_for(milliseconds(1));
    ASSERT_TRUE(*done);
    EXPECT_EQ((std::vector<long>{2, 0, 4, 0, 0, 0}), *r);
}

// 动态库(libpq/hiredis等)中的调用必须绑定到hook函数.
// libstdc++.so引用了read/write/poll, 因此它们会进入可执行文件的动态符号表,
// 除非库以-fvisibility=hidden编译.
TEST(BlockingIO, HookVisibleToSharedLibraries)
{
#if defined(LIBGO_SYS_Linux)
    initHook();
    EXPECT_EQ((void*)&::read, dlsym(RTLD_DEFAULT, "read"));
    EXPECT_NE((void*)read_f, dlsym(RTLD_DEFAULT, "read"));
#endif
}
