#include "hook.h"
#include "../../cls/co_local_storage.h"
#include "../../scheduler/processer.h"
#include "../../sync/co_mutex.h"
#include "hook_helper.h"
#include "reactor.h"
#include <algorithm>
#include <arpa/inet.h>
#include <assert.h>
#include <chrono>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <map>
#include <netdb.h>
#include <poll.h>
#include <vector>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#if defined(LIBGO_SYS_Linux)
#include <sys/epoll.h>
#elif defined(LIBGO_SYS_FreeBSD)
#include <sys/event.h>
#include <sys/time.h>
#endif
using namespace co;

// 设置阻塞式connect超时时间(-1无限时)
static thread_local CoMutex g_dns_mtx;

namespace co {
void initHook();

bool setTcpConnectTimeout(int fd, int milliseconds) {
  FdContextPtr ctx = HookHelper::getInstance().GetFdContext(fd);
  if (!ctx)
    return false;

  ctx->SetTcpConnectTimeout(milliseconds);
  return true;
}

// defined below (needs the reactor/poll plumbing); forward-declared here so
// libgo_epoll_wait can yield through it. 默认参数在此声明, 所有平台都需要.
inline int libgo_poll(struct pollfd *fds, nfds_t nfds, int timeout,
                      bool nonblocking_check, bool recheck = true);

#if defined(LIBGO_SYS_Linux)

// Coroutine-friendly epoll_wait.
//
// M-15 (fixed): the previous implementation first did a non-blocking
// epoll_wait(timeout=0) and, when nothing was ready, polled the epoll fd and
// then returned `epoll_wait_f(..., 0)` unconditionally -- the caller's
// `timeout` was silently dropped (a 1000ms request returned 0 in 0ms, i.e. a
// busy-returning API).  It also registered POLLOUT on the epoll fd, which is
// meaningless for an epoll descriptor.
//
// Contract now:
//   * not in a coroutine, timeout == 0, or the epoll fd carries no FdContext
//     (libgo only tracks fds created through hooked constructors): perform the
//     real blocking epoll_wait() and pass `timeout` through, so the call
//     honours the timeout instead of spinning.
//   * in a coroutine AND the epoll fd is tracked by libgo (it owns an
//     FdContext, e.g. an epoll fd created through a hooked epoll_create): wait
//     for POLLIN on the epoll fd through the reactor (yielding instead of
//     blocking the scheduler thread) and re-check epoll_wait(0).  The timeout
//     is passed to libgo_poll, so it is honoured here as well.
int libgo_epoll_wait(int epfd, struct epoll_event *events, int maxevents,
                     int timeout) {
  if (!epoll_wait_f) initHook();

  Task *tk = Processer::GetCurrentTask();
  if (tk) {
    DebugPrint(dbg_hook, "task(%s) call libgo_epoll_wait. %s coroutine.",
               tk->DebugInfo(), Processer::IsCoroutine() ? "In" : "Not in");
  }

  if (!tk || timeout == 0)
    return epoll_wait_f(epfd, events, maxevents, timeout);

  // Fast path: events already queued, or the epoll fd itself is invalid.
  int res = epoll_wait_f(epfd, events, maxevents, 0);
  if (res != 0) return res;

  FdContextPtr ctx = HookHelper::getInstance().GetFdContext(epfd);
  if (!ctx) {
    // libgo cannot yield on a descriptor it does not track (the reactor only
    // accepts fds that own an FdContext), so fall back to the real blocking
    // syscall with the caller's timeout.  NOTE: this blocks the current
    // scheduler thread for up to `timeout` ms; documented limitation.
    return epoll_wait_f(epfd, events, maxevents, timeout);
  }

  struct pollfd pfd;
  pfd.fd = epfd;
  pfd.events = POLLIN;  // POLLOUT is meaningless on an epoll fd
  pfd.revents = 0;
  int triggers = libgo_poll(&pfd, 1, timeout, false);
  if (triggers < 0) return -1;
  if (triggers == 0) return 0;  // timed out, exactly like epoll_wait

  return epoll_wait_f(epfd, events, maxevents, 0);
}
#elif defined(LIBGO_SYS_FreeBSD)
#endif

// @recheck: 被唤醒后重新确认就绪状态.
//
// 等待超时后fd仍登记在epoll中. reactor线程取到事件后, 数据可能已被读走, 而本次等待在其后才
// 加入并被这个旧事件唤醒. 若照样返回就绪, 调用者随后的阻塞read会无限期等待, poll的超时失去
// 作用. 自身会以不阻塞的方式重试的调用者(IoWaiter)不需要确认.
inline int libgo_poll(struct pollfd *fds, nfds_t nfds, int timeout,
                      bool nonblocking_check, bool recheck) {
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook,
             "task(%s) hook libgo_poll(first-fd=%d, nfds=%d, timeout=%d, "
             "nonblocking=%d). %s coroutine.",
             tk->DebugInfo(), nfds > 0 ? fds[0].fd : -1, (int)nfds, timeout,
             nonblocking_check, Processer::IsCoroutine() ? "In" : "Not in");

  if (!tk)
    return poll_f(fds, nfds, timeout);

  if (timeout == 0)
    return poll_f(fds, nfds, timeout);

  // M-14: POSIX requires poll() *not* to modify errno when it succeeds.  The
  // coroutine path below runs scheduler/reactor code (Suspend, Wakeup,
  // epoll_ctl, ...) which may clobber errno, so remember the caller's value
  // and restore it on every successful return instead of forcing errno = 0.
  int callerErrno = errno;

  // --------------------------------
  // 全部是负数fd时, 等价于sleep
  nfds_t negative_fd_n = 0;
  for (nfds_t i = 0; i < nfds; ++i)
    if (fds[i].fd < 0)
      ++negative_fd_n;

  if (nfds == negative_fd_n) {
    // co sleep
    if (timeout > 0) {
      Processer::Suspend(std::chrono::milliseconds(timeout));
      Processer::StaticCoYield();
    }
    errno = callerErrno;  // M-14: poll() succeeded, keep the caller's errno
    return 0;
  }
  // --------------------------------

  if (nonblocking_check) {
    // 执行一次非阻塞的poll, 检测异常或无效fd.
    int res = poll_f(fds, nfds, 0);
    if (res > 0) {
      DebugPrint(dbg_hook, "poll returns %d immediately.", res);
      errno = callerErrno;  // M-14: poll() succeeded, keep the caller's errno
      return res;
    }
    if (res < 0) return res;
  }

  // 确认之前fd可能已被其他协程关闭, 编号又被新的fd复用. 记下原来的context用于识别.
  std::vector<FdContextPtr> ctxs;
  auto isReplaced = [&](nfds_t i) {
    return HookHelper::getInstance().GetFdContext(fds[i].fd) != ctxs[i];
  };
  typedef std::chrono::steady_clock Clock;
  Clock::time_point deadline;
  if (recheck) {
    ctxs.resize(nfds);
    for (nfds_t i = 0; i < nfds; ++i)
      if (fds[i].fd >= 0)
        ctxs[i] = HookHelper::getInstance().GetFdContext(fds[i].fd);
    if (timeout > 0)
      deadline = Clock::now() + std::chrono::milliseconds(timeout);
  }

  for (;;) {
    short int *arrRevents = new short int[nfds];
    memset(arrRevents, 0, sizeof(short int) * nfds);
    std::shared_ptr<short int> revents(arrRevents,
                                       [](short int *p) { delete[] p; });

    Processer::SuspendEntry entry;
    if (timeout > 0)
      entry = Processer::Suspend(std::chrono::milliseconds(timeout));
    else
      entry = Processer::Suspend();

    // add file descriptor into epoll or poll.
    bool added = false;
    bool replaced = false;
    for (nfds_t i = 0; i < nfds; ++i) {
      pollfd &pfd = fds[i];
      pfd.revents = 0; // clear revents
      if (pfd.fd < 0)
        continue;

      if (!Reactor::Select(pfd.fd).Add(pfd.fd, pfd.events,
                                       Reactor::Entry(entry, revents, i))) {
        // bad file descriptor
        arrRevents[i] = POLLNVAL;
        continue;
      }

      added = true;
      // 加入之后再比较: 若此时未变, 则加入的是原来的context, 以后关闭时会被唤醒
      if (recheck && isReplaced(i))
        replaced = true;
    }

    // 全部fd都无法加入epoll, 或已不是原来的fd: 不等待
    if (!added || replaced)
      Processer::Wakeup(entry);

    Processer::StaticCoYield();

    // M-14 (fixed): POSIX says an invalid descriptor is *counted* in the
    // return value and gets POLLNVAL in revents, while descriptors with a
    // negative fd are ignored (revents = 0).  Count the fds that actually have
    // revents and leave errno untouched on success.
    int n = 0;
    for (nfds_t i = 0; i < nfds; ++i) {
      fds[i].revents = arrRevents[i];
      if (fds[i].revents)
        ++n;
    }

    if (added && recheck && (n > 0 || replaced)) {
      // 无效的和已被替换的fd不能再查
      std::vector<pollfd> actual(fds, fds + nfds);
      for (nfds_t i = 0; i < nfds; ++i) {
        if (fds[i].fd < 0)
          continue;
        if (!(fds[i].revents & POLLNVAL) && isReplaced(i))
          fds[i].revents = POLLNVAL;
        if (fds[i].revents & POLLNVAL)
          actual[i].fd = -1;
      }
      if (CallWithoutINTR<int>(poll_f, actual.data(), nfds, 0) < 0)
        return -1;

      n = 0;
      for (nfds_t i = 0; i < nfds; ++i) {
        if (actual[i].fd >= 0)
          fds[i].revents = actual[i].revents;
        if (fds[i].revents)
          ++n;
      }

      if (n == 0) {
        if (timeout > 0) {
          const auto left = std::chrono::duration_cast<std::chrono::microseconds>(
              deadline - Clock::now()).count();
          if (left > 0) {
            timeout = static_cast<int>((left + 999) / 1000);
            continue;
          }
        } else {
          continue;
        }
      }
    }

    errno = callerErrno;  // M-14: poll() succeeded, keep the caller's errno
    return n;
  }
}
} // namespace co

// ---------------------------------------------------------------------------
// 阻塞fd上的IO
//
// 内核fd始终保持用户设置的阻塞模式(普通线程和共享该fd的进程依赖它), 因此在协程中
// 不能"等到就绪后直接调用": POLLOUT只表示有部分空间, 就绪事件也可能已被其他协程消费,
// 直接调用会把整个调度线程阻塞在内核中.
// 这里每次都以不阻塞的方式尝试, 得到EAGAIN时才挂起协程, 被唤醒后重试:
//   * socket: 使用MSG_DONTWAIT
//   * accept和管道: 没有对应的标志, 在ctx的锁内先poll(0)再调用
//
// 少数用法无法在用户态准确重现内核的语义, 仍使用"等到就绪后调用内核的阻塞操作"的方式,
// 此时若不能立即完成, 会阻塞调度线程(见CoKernelIo):
//   * 设置了SO_RCVLOWAT的流式socket的接收
//   * MSG_WAITALL与MSG_PEEK、控制消息缓冲区或SO_PASSCRED同时使用
//   * 流式发送时附带SCM_RIGHTS以外的控制消息, 或使用MSG_ZEROCOPY
namespace {

inline bool IsWouldBlock(int err) { return err == EAGAIN || err == EWOULDBLOCK; }

// 等待fd就绪, 并维护一次IO调用的总超时时间(SO_RCVTIMEO/SO_SNDTIMEO)
class IoWaiter {
public:
  IoWaiter(FdContextPtr const &ctx, int fd, short int event, int timeout_so)
      : ctx_(ctx), fd_(fd), event_(event) {
    int64_t us = ctx->GetSocketTimeoutMicroSeconds(timeout_so);
    if (us != 0) {
      timeout_ = std::chrono::microseconds(us < 1000 ? 1000 : us);
      deadline_ = std::chrono::steady_clock::now() + timeout_;
    }

    // unix socket的缓冲区已满时, 任一端shutdown都不会产生就绪事件, 需要定期重试
    needRetry_ = event == POLLOUT && IsUnixSocket();
  }

  // 等待其他协程写完
  bool LockWrite(WriteLock &lock) {
    if (lock.TryLock())
      return true;
    bool locked = lock.Lock([this]() -> int {
      // 排队期间fd可能已关闭
      if (!CheckFd())
        return 0;
      int timeout = kRetryIntervalMs;
      return LimitByDeadline(timeout) ? timeout : 0;
    });
    if (locked && !CheckFd()) {
      lock.Unlock();
      errno = EBADF;
      return false;
    }
    return locked;
  }

  // @return: true表示应当重试; false表示放弃, 已设置errno
  bool Wait() {
    if (!CheckFd())
      return false;

    int timeout = needRetry_ ? kRetryIntervalMs : -1;
    if (!LimitByDeadline(timeout))
      return false;

    // 连续多次"就绪"却仍然EAGAIN (如多个协程竞争同一个fd, 或未连接的unix数据报
    // 对端队列已满), 稍作休眠以避免空转.
    if (++fruitless_ > 3) {
      fruitless_ = 0;
      Pause();
    } else {
      struct pollfd pfd;
      pfd.fd = fd_;
      pfd.events = event_;
      pfd.revents = 0;
      int n = libgo_poll(&pfd, 1, timeout, false, false);
      if (n < 0)
        return false;
      // 等待超时后由LimitByDeadline判断是否已到截止时间
      if (n == 0 && !needRetry_ && !LimitByDeadline(timeout))
        return false;
      // fd没有关闭但无法加入reactor
      if ((pfd.revents & POLLNVAL) && IsSameFd())
        Pause();
    }

    return CheckFd();
  }

  // 传输了一部分数据, 准备继续. 返回false表示fd已关闭, 不能继续
  bool OnProgress() {
    fruitless_ = 0;
    // 内核对unix socket写入时的每次等待单独计时, 其他情况则累计
    if (HasDeadline() && event_ == POLLOUT && IsUnixSocket())
      deadline_ = std::chrono::steady_clock::now() + timeout_;
    return CheckFd();
  }

  // 一次IO分为多次系统调用时, 其间fd可能被关闭并被新的连接复用, 因此每次继续之前
  // 都要确认, 否则会读写到别人的数据. (close在系统调用之前就会移除context)
  bool CheckFd() {
    if (IsSameFd())
      return true;
    errno = EBADF;
    return false;
  }

  // 已传输一部分数据后, 连接是否已经出错. 此时应直接返回已传输的字节数, 把错误留在内核中,
  // 使后续的读写、poll和SO_ERROR都能得到它.
  // 只有POLLERR时可能是错误队列中有通知(如发送时间戳), 连接仍然正常.
  bool IsBroken() {
    struct pollfd pfd;
    pfd.fd = fd_;
    pfd.events = event_;
    pfd.revents = 0;
    if (CallWithoutINTR<int>(poll_f, &pfd, 1, 0) <= 0)
      return false;
    if (!(pfd.revents & POLLERR) || !(pfd.revents & POLLHUP))
      return false;
    int unread = 0;
    if (event_ == POLLIN && ioctl_f(fd_, FIONREAD, &unread) == 0 && unread > 0)
      return false;
    return true;
  }

private:
  static const int kRetryIntervalMs = 100;

  bool HasDeadline() const { return timeout_.count() != 0; }

  // 把timeout(毫秒, -1表示无限)限制在剩余时间之内. 已到截止时间则返回false
  bool LimitByDeadline(int &timeout) {
    if (!HasDeadline())
      return true;
    auto left = std::chrono::duration_cast<std::chrono::microseconds>(
                    deadline_ - std::chrono::steady_clock::now())
                    .count();
    if (left <= 0) {
      errno = EAGAIN;
      return false;
    }
    long long ms = (left + 999) / 1000;
    if (timeout < 0 || ms < timeout)
      timeout = ms > INT_MAX ? INT_MAX : (int)ms;
    return true;
  }

  bool IsUnixSocket() const {
    return ctx_->GetSocketAttribute().domain_ == AF_UNIX;
  }

  bool IsSameFd() {
    return HookHelper::getInstance().GetFdContext(fd_) == ctx_;
  }

  static void Pause() {
    Processer::Suspend(std::chrono::milliseconds(1));
    Processer::StaticCoYield();
  }

  FdContextPtr const &ctx_;
  int fd_;
  short int event_;
  int fruitless_ = 0;
  bool needRetry_;
  std::chrono::microseconds timeout_{0};
  std::chrono::steady_clock::time_point deadline_;
};

inline bool FailWithPendingError(FdContextPtr const &ctx) {
  int err = ctx->TakePendingError();
  if (!err)
    return false;
  errno = err;
  return true;
}

// 等待期间内部的尝试会把errno改为EAGAIN. 调用成功时恢复调用者的errno: 部分使用者(如OpenSSL)
// 在返回0(EOF)时会检查errno, 残留的EAGAIN会被误认为应当重试.
class ErrnoKeeper {
public:
  ssize_t Return(ssize_t res) {
    if (res >= 0)
      errno = callerErrno_;
    return res;
  }

private:
  int callerErrno_ = errno;
};

// 已传输done字节后失败时的返回值
inline ssize_t FinishPartial(FdContextPtr const &ctx, size_t done) {
  if (done == 0)
    return -1;
  switch (errno) {
  // 这些错误从内核中取出后即被清除, 其余错误在下一次调用时会再次出现
  case ECONNRESET:
  case ECONNABORTED:
  case ETIMEDOUT:
  case EHOSTUNREACH:
  case ENETUNREACH:
  case ENETDOWN:
    ctx->SetPendingError(errno);
  }
  return done;
}

// 执行一次尝试. 已经到达的数据优先于保存的错误, 与内核的顺序一致.
// @return: false表示需要等待后重试
template <typename F>
bool TryOnce(FdContextPtr const &ctx, F const &attempt, ssize_t &res) {
  res = CallWithoutINTR<ssize_t>(attempt);
  if (res > 0 || (res == -1 && !IsWouldBlock(errno)))
    return true;
  bool isDone = res == 0;
  if (FailWithPendingError(ctx)) {
    res = -1;
    return true;
  }
  return isDone;
}

// 反复尝试attempt, 直到得到EAGAIN以外的结果
template <typename F>
ssize_t CoRetry(FdContextPtr const &ctx, int fd, short int event,
                int timeout_so, F const &attempt) {
  ErrnoKeeper keeper;
  ssize_t res;
  if (TryOnce(ctx, attempt, res))
    return keeper.Return(res);

  IoWaiter waiter(ctx, fd, event, timeout_so);
  for (;;) {
    if (!waiter.Wait())
      return -1;
    if (TryOnce(ctx, attempt, res))
      return keeper.Return(res);
  }
}

// 确认就绪后才执行fn. 同一进程内其他协程不能在两步之间抢走就绪状态.
template <typename F>
ssize_t CallIfReady(FdContextPtr const &ctx, int fd, short int event,
                    F const &fn) {
  std::lock_guard<std::mutex> lock(ctx->GetShared().call_);
  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = event;
  pfd.revents = 0;
  int n = CallWithoutINTR<int>(poll_f, &pfd, 1, 0);
  if (n < 0)
    return -1;
  if (n == 0) {
    errno = EAGAIN;
    return -1;
  }
  return fn();
}

inline size_t IovLength(const struct iovec *iov, size_t iovcnt) {
  size_t n = 0;
  for (size_t i = 0; i < iovcnt; ++i)
    n += iov[i].iov_len;
  return n;
}

// 未完成的iovec. 不修改调用者的数组, 仅在需要分多次传输时才复制.
class IovCursor {
public:
  IovCursor(struct msghdr &msg) : msg_(msg) {}

  void Advance(size_t n) {
    if (iov_.empty())
      iov_.assign(msg_.msg_iov, msg_.msg_iov + msg_.msg_iovlen);
    while (pos_ < iov_.size() && n >= iov_[pos_].iov_len) {
      n -= iov_[pos_].iov_len;
      ++pos_;
    }
    if (n > 0) {
      iov_[pos_].iov_base = (char *)iov_[pos_].iov_base + n;
      iov_[pos_].iov_len -= n;
    }
    msg_.msg_iov = iov_.data() + pos_;
    msg_.msg_iovlen = iov_.size() - pos_;
  }

private:
  struct msghdr &msg_;
  std::vector<struct iovec> iov_;
  size_t pos_ = 0;
};

// macOS内核在同时设置MSG_WAITALL时仍会阻塞; 对Linux而言两者同时设置时前者无效
inline int NoWaitRecvFlags(int flags) {
  return (flags & ~MSG_WAITALL) | MSG_DONTWAIT;
}

// 等到就绪后由内核执行阻塞操作
template <typename F>
ssize_t CoKernelIo(FdContextPtr const &ctx, int fd, short int event,
                   int timeout_so, F const &fn) {
  return CoRetry(ctx, fd, event, timeout_so, [&]() -> ssize_t {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = event;
    pfd.revents = 0;
    int n = CallWithoutINTR<int>(poll_f, &pfd, 1, 0);
    if (n > 0)
      return fn();
    if (n == 0)
      errno = EAGAIN;
    return -1;
  });
}

// 数据报socket被shutdown后, 阻塞接收返回0, 而非阻塞接收始终返回EAGAIN
inline bool IsRecvShutdown(int fd) {
#if defined(POLLRDHUP)
  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = POLLRDHUP;
  pfd.revents = 0;
  return CallWithoutINTR<int>(poll_f, &pfd, 1, 0) > 0 &&
         (pfd.revents & POLLRDHUP);
#else
  (void)fd;
  return false;
#endif
}

// 接收socket数据, recvFn(flags)执行一次接收
template <typename F>
ssize_t CoSocketRecv(FdContextPtr const &ctx, int fd, int flags,
                     F const &recvFn) {
  const bool isStream = ctx->GetSocketAttribute().type_ == SOCK_STREAM;
  if (isStream && (ctx->GetShared().recvOptions_.lowat_ || (flags & MSG_WAITALL)))
    return CoKernelIo(ctx, fd, POLLIN, SO_RCVTIMEO,
                      [&] { return recvFn(flags); });

  flags = NoWaitRecvFlags(flags);
  if (isStream)
    return CoRetry(ctx, fd, POLLIN, SO_RCVTIMEO, [&] { return recvFn(flags); });

  bool isFirst = true;
  return CoRetry(ctx, fd, POLLIN, SO_RCVTIMEO, [&]() -> ssize_t {
    ssize_t res = recvFn(flags);
    if (res != -1 || !IsWouldBlock(errno))
      return res;
    if (!isFirst && IsRecvShutdown(fd)) {
      // 再试一次, 避免丢掉shutdown之前到达的数据
      res = recvFn(flags);
      return res == -1 && IsWouldBlock(errno) ? 0 : res;
    }
    isFirst = false;
    errno = EAGAIN;
    return -1;
  });
}

ssize_t SendNoWait(FdContextPtr const &ctx, int fd, const struct msghdr *msg,
                   int flags) {
#if defined(__APPLE__)
  // macOS的发送路径忽略MSG_DONTWAIT, 只能临时切换为非阻塞模式
  std::lock_guard<std::mutex> lock(ctx->GetShared().call_);
  int fl = fcntl_f(fd, F_GETFL, 0);
  if (fl == -1)
    return -1;
  fcntl_f(fd, F_SETFL, fl | O_NONBLOCK);
  ssize_t res = sendmsg_f(fd, msg, flags);
  int err = errno;
  fcntl_f(fd, F_SETFL, fl);
  errno = err;
  return res;
#else
  (void)ctx;
  return sendmsg_f(fd, msg, flags | MSG_DONTWAIT);
#endif
}

// 流式socket按阻塞语义写完全部数据; 中途出错、超时或关闭时返回已写入的字节数.
// 其他类型的socket保持消息边界, 一次写完.
ssize_t SocketWriteAll(FdContextPtr const &ctx, int fd, IoWaiter &waiter,
                       struct msghdr msg, int flags) {
  const bool isStream = ctx->GetSocketAttribute().type_ == SOCK_STREAM;
  const size_t total = IovLength(msg.msg_iov, msg.msg_iovlen);
  size_t done = 0;
  IovCursor cursor(msg);

  if (FailWithPendingError(ctx))
    return -1;
  for (;;) {
    ssize_t res = CallWithoutINTR<ssize_t>(SendNoWait, ctx, fd, &msg, flags);
    if (res >= 0) {
      done += res;
      if (!isStream || res == 0 || done >= total)
        return done;
      cursor.Advance(res);
      // 控制消息已随第一批数据发出
      msg.msg_control = nullptr;
      msg.msg_controllen = 0;
#if defined(MSG_NOSIGNAL)
      // 已写入一部分时, 内核的阻塞写不会触发SIGPIPE, 只返回已写入的字节数
      flags |= MSG_NOSIGNAL;
#endif
      if (!waiter.OnProgress())
        return done;
    } else if (!IsWouldBlock(errno) || !waiter.Wait()) {
      return FinishPartial(ctx, done);
    }

    if (done > 0 && waiter.IsBroken())
      return done;
  }
}

// 流式发送能否拆成多次
inline bool IsSplittable(struct msghdr const &msg, int flags) {
#if defined(MSG_ZEROCOPY)
  // 使用者按send的次数匹配完成通知
  if (flags & MSG_ZEROCOPY)
    return false;
#endif
  (void)flags;
  // 传递的fd只随第一段数据发出, 其他控制消息(如凭据)则作用于全部数据
  struct msghdr *m = const_cast<struct msghdr *>(&msg);
  for (struct cmsghdr *c = msg.msg_control ? CMSG_FIRSTHDR(m) : nullptr; c;
       c = CMSG_NXTHDR(m, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
      return false;
  }
  return true;
}

ssize_t CoSocketWrite(FdContextPtr const &ctx, int fd, struct msghdr const &msg,
                      int flags) {
  ErrnoKeeper keeper;
  IoWaiter waiter(ctx, fd, POLLOUT, SO_SNDTIMEO);
  if (ctx->GetSocketAttribute().type_ != SOCK_STREAM)
    return keeper.Return(SocketWriteAll(ctx, fd, waiter, msg, flags));

  // 一次写入可能分多次完成, 期间不能插入其他协程写入的数据
  WriteLock &lock = ctx->GetShared().write_;
  if (!waiter.LockWrite(lock))
    return -1;
  ssize_t res =
      IsSplittable(msg, flags)
          ? SocketWriteAll(ctx, fd, waiter, msg, flags)
          : CoKernelIo(ctx, fd, POLLOUT, SO_SNDTIMEO,
                       [&] { return sendmsg_f(fd, &msg, flags); });
  int err = errno;
  lock.Unlock();
  errno = err;
  return keeper.Return(res);
}

// 流式socket的recv(MSG_WAITALL): 收满, 或遇到EOF、出错、超时后返回已收到的字节数.
// 与内核的差异: 不会在带外数据标记和SCM_RIGHTS边界处停下.
ssize_t CoSocketReadAll(FdContextPtr const &ctx, int fd, struct msghdr *out,
                        int flags) {
  ErrnoKeeper keeper;
  struct msghdr msg = *out;   // 不含控制消息缓冲区, 见IsWaitAll
  const size_t total = IovLength(msg.msg_iov, msg.msg_iovlen);
  size_t done = 0;
  IovCursor cursor(msg);
  IoWaiter waiter(ctx, fd, POLLIN, SO_RCVTIMEO);
  flags = NoWaitRecvFlags(flags);
  for (;;) {
    ssize_t res = CallWithoutINTR<ssize_t>(recvmsg_f, fd, &msg, flags);
    // 已经到达的数据优先于保存的错误
    if (res <= 0 && done == 0 && (res == 0 || IsWouldBlock(errno)) &&
        FailWithPendingError(ctx))
      return -1;
    if (res >= 0) {
      if (done == 0) {
        out->msg_namelen = msg.msg_namelen;
        out->msg_controllen = msg.msg_controllen;
        out->msg_flags = msg.msg_flags;
      }
      done += res;
      if (res == 0 || done >= total)
        return keeper.Return(done);
      cursor.Advance(res);
      msg.msg_name = nullptr;
      msg.msg_namelen = 0;
      if (!waiter.OnProgress())
        return keeper.Return(done);
    } else if (!IsWouldBlock(errno) || !waiter.Wait()) {
      return keeper.Return(FinishPartial(ctx, done));
    }

    if (done > 0 && waiter.IsBroken())
      return keeper.Return(done);
  }
}

// 不超过PIPE_BUF的写入是原子的, 且管道可写时不会阻塞; 更大的写入拆成多次.
ssize_t CoPipeWrite(FdContextPtr const &ctx, int fd, const struct iovec *iov,
                    int iovcnt) {
  const size_t total = IovLength(iov, iovcnt);
  if (total <= PIPE_BUF) {
    return CoRetry(ctx, fd, POLLOUT, SO_SNDTIMEO, [&] {
      return CallIfReady(ctx, fd, POLLOUT,
                         [&] { return writev_f(fd, iov, iovcnt); });
    });
  }

  ErrnoKeeper keeper;
  size_t done = 0;
  IoWaiter waiter(ctx, fd, POLLOUT, SO_SNDTIMEO);
  for (int i = 0; i < iovcnt; ++i) {
    size_t off = 0;
    while (off < iov[i].iov_len) {
      if (done > 0 && !waiter.CheckFd())
        return keeper.Return(done);
      const char *p = (const char *)iov[i].iov_base + off;
      size_t len = std::min<size_t>(iov[i].iov_len - off, PIPE_BUF);
      ssize_t res = CoRetry(ctx, fd, POLLOUT, SO_SNDTIMEO, [&] {
        return CallIfReady(ctx, fd, POLLOUT,
                           [&] { return write_f(fd, p, len); });
      });
      if (res <= 0)
        return keeper.Return(done > 0 ? (ssize_t)done : res);
      done += res;
      off += res;
    }
  }
  return keeper.Return(done);
}

// 需要由协程等待时返回ctx, 否则返回空, 此时应直接调用原函数
FdContextPtr GetBlockingContext(int fd, const char *hook_fn_name) {
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook %s(fd=%d). %s coroutine.",
             tk->DebugInfo(), hook_fn_name, fd,
             Processer::IsCoroutine() ? "In" : "Not in");

  if (!tk)
    return FdContextPtr();

  FdContextPtr ctx = HookHelper::getInstance().GetFdContext(fd);
  if (!ctx || ctx->IsNonBlocking())
    return FdContextPtr();
  return ctx;
}

// read/write系列被换成了recv/sendmsg. 如果socket经由无法hook的途径关闭, 且fd号被普通文件
// 复用, 会得到ENOTSOCK: 此时没有传输任何数据, 清除失效的context并改用原函数.
inline bool IsStaleContext(FdContextPtr const &ctx, int fd, ssize_t res) {
  if (res != -1 || errno != ENOTSOCK)
    return false;
  if (HookHelper::getInstance().GetFdContext(fd) == ctx)
    HookHelper::getInstance().OnClose(fd);
  return true;
}

// 这些标志本身就要求立即返回, 或不等待普通数据
inline bool IsImmediateRecv(int flags) {
  int mask = MSG_DONTWAIT | MSG_OOB;
#if defined(MSG_ERRQUEUE)
  mask |= MSG_ERRQUEUE;
#endif
  return !!(flags & mask);
}

inline bool IsImmediateSend(int flags) {
  int mask = MSG_DONTWAIT;
#if defined(MSG_FASTOPEN)
  // 相当于connect+send, 非阻塞时返回EINPROGRESS, 不适用重试流程
  mask |= MSG_FASTOPEN;
#endif
  return !!(flags & mask);
}

// 是否由CoSocketReadAll完成MSG_WAITALL, 否则由内核完成
inline bool IsWaitAll(FdContextPtr const &ctx, int flags,
                      bool hasControl = false) {
  return (flags & MSG_WAITALL) && !(flags & MSG_PEEK) && !hasControl &&
         !ctx->GetShared().recvOptions_.passCred_ && !ctx->GetShared().recvOptions_.lowat_ &&
         ctx->GetSocketAttribute().type_ == SOCK_STREAM;
}

// write/writev写SOCK_SEQPACKET时, 内核会附带MSG_EOR
inline int WriteFlags(FdContextPtr const &ctx) {
#if defined(SOCK_SEQPACKET) && defined(MSG_EOR)
  if (ctx->GetSocketAttribute().type_ == SOCK_SEQPACKET)
    return MSG_EOR;
#endif
  return 0;
}

inline struct msghdr MakeMsg(struct iovec *iov, size_t iovcnt) {
  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = iov;
  msg.msg_iovlen = iovcnt;
  return msg;
}

inline struct iovec MakeIov(const void *buf, size_t len) {
  struct iovec iov;
  iov.iov_base = const_cast<void *>(buf);
  iov.iov_len = len;
  return iov;
}

// dup2/dup3会隐式关闭newfd. 与close一样必须在系统调用之前移除context, 否则正在newfd上
// 分多次传输的协程会误以为fd没有变化.
template <typename F>
int ReplaceFd(int oldfd, int newfd, F const &fn) {
  HookHelper &helper = HookHelper::getInstance();
  // oldfd无效时系统调用必定失败, newfd保持不变
  if (fcntl_f(oldfd, F_GETFD) == -1)
    return fn();

  FdContextPtr closedCtx = helper.GetFdContext(newfd);
  helper.OnClose(newfd);
  int ret = fn();
  if (ret < 0) {
    int err = errno;
    helper.Restore(newfd, closedCtx);
    errno = err;
    return ret;
  }
  helper.OnDup(oldfd, newfd);
  return ret;
}

// socket()/socketpair()的type参数可以附带创建标志, 它们不属于socket类型
inline bool HasNonBlockFlag(int type) {
#if defined(SOCK_NONBLOCK)
  return !!(type & SOCK_NONBLOCK);
#else
  (void)type;
  return false;
#endif
}

inline int StripTypeFlags(int type) {
#if defined(SOCK_NONBLOCK)
  type &= ~SOCK_NONBLOCK;
#endif
#if defined(SOCK_CLOEXEC)
  type &= ~SOCK_CLOEXEC;
#endif
  return type;
}

} // namespace

// 动态库(libpq/hiredis等)中的系统调用必须能绑定到下面的hook函数.
// 以-fvisibility=hidden编译本库时(xmake的release模式默认如此), 若不显式导出,
// 这些调用会直接进入libc, 阻塞整个调度线程, 且没有任何提示.
#pragma GCC visibility push(default)

extern "C" {

pipe_t pipe_f = NULL;
socket_t socket_f = NULL;
socketpair_t socketpair_f = NULL;
connect_t connect_f = NULL;
read_t read_f = NULL;
readv_t readv_f = NULL;
recv_t recv_f = NULL;
recvfrom_t recvfrom_f = NULL;
recvmsg_t recvmsg_f = NULL;
write_t write_f = NULL;
writev_t writev_f = NULL;
send_t send_f = NULL;
sendto_t sendto_f = NULL;
sendmsg_t sendmsg_f = NULL;
poll_t poll_f = NULL;
select_t select_f = NULL;
accept_t accept_f = NULL;
sleep_t sleep_f = NULL;
usleep_t usleep_f = NULL;
nanosleep_t nanosleep_f = NULL;
close_t close_f = NULL;
fcntl_t fcntl_f = NULL;
ioctl_t ioctl_f = NULL;
getsockopt_t getsockopt_f = NULL;
setsockopt_t setsockopt_f = NULL;
dup_t dup_f = NULL;
dup2_t dup2_f = NULL;
dup3_t dup3_f = NULL;
fclose_t fclose_f = NULL;
#if defined(LIBGO_SYS_Linux)
pipe2_t pipe2_f = NULL;
gethostbyname_r_t gethostbyname_r_f = NULL;
gethostbyname2_r_t gethostbyname2_r_f = NULL;
gethostbyaddr_r_t gethostbyaddr_r_f = NULL;
epoll_wait_t epoll_wait_f = NULL;
#elif defined(LIBGO_SYS_FreeBSD)
#endif

int pipe(int pipefd[2]) {
  if (!socket_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook pipe.", tk->DebugInfo());

  int res = pipe_f(pipefd);
  if (res == 0) {
    HookHelper::getInstance().OnCreate(pipefd[0], eFdType::ePipe);
    HookHelper::getInstance().OnCreate(pipefd[1], eFdType::ePipe);
  }
  return res;
}
#if defined(LIBGO_SYS_Linux)
int pipe2(int pipefd[2], int flags) {
  if (!socket_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook pipe.", tk->DebugInfo());

  int res = pipe2_f(pipefd, flags);
  if (res == 0) {
    HookHelper::getInstance().OnCreate(pipefd[0], eFdType::ePipe,
                                       !!(flags & O_NONBLOCK));
    HookHelper::getInstance().OnCreate(pipefd[1], eFdType::ePipe,
                                       !!(flags & O_NONBLOCK));
  }
  return res;
}
#endif
int socket(int domain, int type, int protocol) {
  if (!socket_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();

  int sock = socket_f(domain, type, protocol);
  if (sock >= 0) {
    HookHelper::getInstance().OnCreate(
        sock, eFdType::eSocket, HasNonBlockFlag(type),
        SocketAttribute(domain, StripTypeFlags(type), protocol));
  }

  DebugPrint(dbg_hook, "task(%s) hook socket, returns %d.", tk->DebugInfo(),
             sock);
  return sock;
}

int socketpair(int domain, int type, int protocol, int sv[2]) {
  if (!socketpair_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook socketpair.", tk->DebugInfo());

  int res = socketpair_f(domain, type, protocol, sv);
  if (res == 0) {
    SocketAttribute attr(domain, StripTypeFlags(type), protocol);
    bool isNonBlocking = HasNonBlockFlag(type);
    HookHelper::getInstance().OnCreate(sv[0], eFdType::eSocket, isNonBlocking,
                                       attr);
    HookHelper::getInstance().OnCreate(sv[1], eFdType::eSocket, isNonBlocking,
                                       attr);
  }
  return res;
}

int connect(int fd, const struct sockaddr *addr, socklen_t addrlen) {
  if (!connect_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook connect. %s coroutine.", tk->DebugInfo(),
             Processer::IsCoroutine() ? "In" : "Not in");

  if (!tk)
    return connect_f(fd, addr, addrlen);

  FdContextPtr ctx = HookHelper::getInstance().GetFdContext(fd);

  if (!ctx)
    return connect_f(fd, addr, addrlen);

  if (!ctx->IsTcpSocket() || ctx->IsNonBlocking())
    return connect_f(fd, addr, addrlen);

  int res;

  {
    NonBlockingGuard guard(ctx);
    res = connect_f(fd, addr, addrlen);
  }

  if (res == 0) {
    DebugPrint(dbg_hook,
               "continue task(%s) connect completed immediately. fd=%d",
               tk->DebugInfo(), fd);
    return 0;
  } else if (res == -1 && errno == EINPROGRESS) {
    // poll wait
  } else {
    return res;
  }

  // EINPROGRESS. use poll for wait connect complete.
  int connectTimeout = ctx->GetTcpConnectTimeout();
  int pollTimeout = (connectTimeout == 0) ? -1 : connectTimeout;

  struct pollfd pfd;
  pfd.fd = fd;
  pfd.events = POLLOUT;
  pfd.revents = 0;

eintr_connect:
  int triggers = libgo_poll(&pfd, 1, pollTimeout, false);
  if (triggers < 0) {
    if (errno == EINTR) goto eintr_connect;
    return -1;
  }

  // H-08 (fixed): the old check `triggers <= 0 || pfd.revents != POLLOUT`
  // turned *every* failure into ETIMEDOUT.  A refused/host-unreachable
  // loopback connect wakes poll with POLLERR|POLLHUP (and usually POLLOUT as
  // well), so the branch fired before getsockopt(SO_ERROR) could report the
  // real reason (ECONNREFUSED / EHOSTUNREACH / ...).  Only a poll timeout is a
  // timeout; any readiness -- including POLLERR/POLLHUP -- must be resolved
  // through SO_ERROR, which is the authoritative connect result.
  if (triggers == 0) {
    errno = ETIMEDOUT;
    return -1;
  }
  if (pfd.revents & POLLNVAL) {
    errno = EBADF;
    return -1;
  }

  int sockErr = 0;
  socklen_t len = sizeof(int);
  if (-1 == getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &len))
    return -1;

  if (!sockErr)
    return 0;

  errno = sockErr;
  return -1;
}

int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen) {
  if (!accept_f)
    initHook();

  FdContextPtr ctx = HookHelper::getInstance().GetFdContext(sockfd);
  if (!ctx) {
    Task *tk = Processer::GetCurrentTask();
    DebugPrint(dbg_hook, "task(%s) hook accept(fd=%d) no fd_context.",
               tk->DebugInfo(), sockfd);
    errno = EBADF;
    return -1;
  }

  int sock;
  if (!GetBlockingContext(sockfd, "accept")) {
    sock = accept_f(sockfd, addr, addrlen);
  } else {
    sock = CoRetry(ctx, sockfd, POLLIN, SO_RCVTIMEO, [&] {
      return CallIfReady(ctx, sockfd, POLLIN,
                         [&] { return accept_f(sockfd, addr, addrlen); });
    });
  }
  if (sock >= 0) {
    HookHelper::getInstance().OnCreate(sock, eFdType::eSocket, false,
                                       ctx->GetSocketAttribute());
    FdContextPtr newCtx = HookHelper::getInstance().GetFdContext(sock);
    if (newCtx)
      newCtx->InheritOptions(*ctx);
  }
  return sock;
}

ssize_t read(int fd, void *buf, size_t count) {
  if (!read_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(fd, "read");
  if (!ctx || count == 0)
    return read_f(fd, buf, count);
  if (ctx->IsSocket()) {
    ssize_t res = CoSocketRecv(
        ctx, fd, 0, [&](int fl) { return recv_f(fd, buf, count, fl); });
    return IsStaleContext(ctx, fd, res) ? read_f(fd, buf, count) : res;
  }
  return CoRetry(ctx, fd, POLLIN, SO_RCVTIMEO, [&] {
    return CallIfReady(ctx, fd, POLLIN, [&] { return read_f(fd, buf, count); });
  });
}

ssize_t readv(int fd, const struct iovec *iov, int iovcnt) {
  if (!readv_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(fd, "readv");
  if (!ctx || iovcnt <= 0 || iovcnt > IOV_MAX || IovLength(iov, iovcnt) == 0)
    return readv_f(fd, iov, iovcnt);
  if (ctx->IsSocket()) {
    ssize_t res = CoSocketRecv(ctx, fd, 0, [&](int fl) {
      struct msghdr msg = MakeMsg(const_cast<struct iovec *>(iov), iovcnt);
      return recvmsg_f(fd, &msg, fl);
    });
    return IsStaleContext(ctx, fd, res) ? readv_f(fd, iov, iovcnt) : res;
  }
  return CoRetry(ctx, fd, POLLIN, SO_RCVTIMEO, [&] {
    return CallIfReady(ctx, fd, POLLIN,
                       [&] { return readv_f(fd, iov, iovcnt); });
  });
}

ssize_t recv(int sockfd, void *buf, size_t len, int flags) {
  if (!recv_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(sockfd, "recv");
  if (!ctx || !ctx->IsSocket() || IsImmediateRecv(flags))
    return recv_f(sockfd, buf, len, flags);
  if (IsWaitAll(ctx, flags)) {
    struct iovec iov = MakeIov(buf, len);
    struct msghdr msg = MakeMsg(&iov, 1);
    return CoSocketReadAll(ctx, sockfd, &msg, flags);
  }
  return CoSocketRecv(ctx, sockfd, flags, [&](int fl) {
    return recv_f(sockfd, buf, len, fl);
  });
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
                 struct sockaddr *src_addr, socklen_t *addrlen) {
  if (!recvfrom_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(sockfd, "recvfrom");
  if (!ctx || !ctx->IsSocket() || IsImmediateRecv(flags))
    return recvfrom_f(sockfd, buf, len, flags, src_addr, addrlen);
  if (IsWaitAll(ctx, flags) && (!src_addr || addrlen)) {
    struct iovec iov = MakeIov(buf, len);
    struct msghdr msg = MakeMsg(&iov, 1);
    msg.msg_name = src_addr;
    msg.msg_namelen = src_addr ? *addrlen : 0;
    ssize_t res = CoSocketReadAll(ctx, sockfd, &msg, flags);
    if (res >= 0 && src_addr)
      *addrlen = msg.msg_namelen;
    return res;
  }
  return CoSocketRecv(ctx, sockfd, flags, [&](int fl) {
    return recvfrom_f(sockfd, buf, len, fl, src_addr, addrlen);
  });
}

ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags) {
  if (!recvmsg_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(sockfd, "recvmsg");
  if (!ctx || !ctx->IsSocket() || IsImmediateRecv(flags))
    return recvmsg_f(sockfd, msg, flags);
  if (IsWaitAll(ctx, flags, msg->msg_control && msg->msg_controllen > 0))
    return CoSocketReadAll(ctx, sockfd, msg, flags);
  return CoSocketRecv(ctx, sockfd, flags,
                      [&](int fl) { return recvmsg_f(sockfd, msg, fl); });
}

ssize_t write(int fd, const void *buf, size_t count) {
  if (!write_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(fd, "write");
  if (!ctx)
    return write_f(fd, buf, count);
  struct iovec iov = MakeIov(buf, count);
  if (ctx->IsSocket()) {
    ssize_t res = CoSocketWrite(ctx, fd, MakeMsg(&iov, 1), WriteFlags(ctx));
    return IsStaleContext(ctx, fd, res) ? write_f(fd, buf, count) : res;
  }
  if (count == 0)
    return write_f(fd, buf, count);
  return CoPipeWrite(ctx, fd, &iov, 1);
}

ssize_t writev(int fd, const struct iovec *iov, int iovcnt) {
  if (!writev_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(fd, "writev");
  if (!ctx || iovcnt <= 0 || iovcnt > IOV_MAX || IovLength(iov, iovcnt) == 0)
    return writev_f(fd, iov, iovcnt);
  if (ctx->IsSocket()) {
    ssize_t res = CoSocketWrite(
        ctx, fd, MakeMsg(const_cast<struct iovec *>(iov), iovcnt),
        WriteFlags(ctx));
    return IsStaleContext(ctx, fd, res) ? writev_f(fd, iov, iovcnt) : res;
  }
  return CoPipeWrite(ctx, fd, iov, iovcnt);
}

ssize_t send(int sockfd, const void *buf, size_t len, int flags) {
  if (!send_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(sockfd, "send");
  if (!ctx || !ctx->IsSocket() || IsImmediateSend(flags))
    return send_f(sockfd, buf, len, flags);
  struct iovec iov = MakeIov(buf, len);
  return CoSocketWrite(ctx, sockfd, MakeMsg(&iov, 1), flags);
}

ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest_addr, socklen_t addrlen) {
  if (!sendto_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(sockfd, "sendto");
  // 地址长度无效时sendto返回EINVAL, 而sendmsg会忽略地址或将其截断
  const bool isBadAddr =
      dest_addr && (addrlen == 0 || addrlen > sizeof(struct sockaddr_storage));
  if (!ctx || !ctx->IsSocket() || IsImmediateSend(flags) || isBadAddr)
    return sendto_f(sockfd, buf, len, flags, dest_addr, addrlen);
  struct iovec iov = MakeIov(buf, len);
  struct msghdr msg = MakeMsg(&iov, 1);
  msg.msg_name = const_cast<struct sockaddr *>(dest_addr);
  msg.msg_namelen = dest_addr ? addrlen : 0;
  return CoSocketWrite(ctx, sockfd, msg, flags);
}

ssize_t sendmsg(int sockfd, const struct msghdr *msg, int flags) {
  if (!sendmsg_f)
    initHook();
  FdContextPtr ctx = GetBlockingContext(sockfd, "sendmsg");
  if (!ctx || !ctx->IsSocket() || IsImmediateSend(flags) ||
      msg->msg_iovlen > IOV_MAX)
    return sendmsg_f(sockfd, msg, flags);
  return CoSocketWrite(ctx, sockfd, *msg, flags);
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  if (!poll_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(
      dbg_hook,
      "task(%s) hook poll(first-fd=%d, nfds=%d, timeout=%d). %s coroutine.",
      tk->DebugInfo(), nfds > 0 ? fds[0].fd : -1, (int)nfds, timeout,
      Processer::IsCoroutine() ? "In" : "Not in");

  return libgo_poll(fds, nfds, timeout, true);
}

// ---------------------------------------------------------------------------
// ------ for dns syscall
int __poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  if (!poll_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(
      dbg_hook,
      "task(%s) hook __poll(first-fd=%d, nfds=%d, timeout=%d). %s coroutine.",
      tk->DebugInfo(), nfds > 0 ? fds[0].fd : -1, (int)nfds, timeout,
      Processer::IsCoroutine() ? "In" : "Not in");

  return libgo_poll(fds, nfds, timeout, true);
}

#if defined(LIBGO_SYS_Linux)
struct hostent *gethostbyname(const char *name) {
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook gethostbyname(name=%s).", tk->DebugInfo(),
             name ? name : "");

  if (!name)
    return nullptr;
  std::vector<char> &buf = CLS(std::vector<char>);
  if (buf.capacity() > 1024) {
    buf.resize(1024);
    buf.shrink_to_fit();
  } else if (buf.size() < 64) {
    buf.resize(64);
  }

  struct hostent &refh = CLS(struct hostent);
  struct hostent *host = &refh;
  struct hostent *result = nullptr;
  int &host_errno = CLS(int);

  int ret = -1;
  while ((ret = gethostbyname_r(name, host, &buf[0], buf.size(), &result,
                                &host_errno)) == ERANGE &&
         host_errno == NETDB_INTERNAL) {
    if (buf.size() < 1024)
      buf.resize(1024);
    else
      buf.resize(buf.size() * 2);
  }

  if (ret == 0 && (host == result)) {
    return host;
  }

  return nullptr;
}
int gethostbyname_r(const char *__restrict name,
                    struct hostent *__restrict __result_buf,
                    char *__restrict __buf, size_t __buflen,
                    struct hostent **__restrict __result,
                    int *__restrict __h_errnop) {
  if (!gethostbyname_r_f)
    initHook();
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook gethostbyname_r(name=%s, buflen=%d).",
             tk->DebugInfo(), name ? name : "", (int)__buflen);
  std::unique_lock<CoMutex> lock(g_dns_mtx);
  return gethostbyname_r_f(name, __result_buf, __buf, __buflen, __result,
                           __h_errnop);
}

struct hostent *gethostbyname2(const char *name, int af) {
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook gethostbyname2(name=%s, af=%d).",
             tk->DebugInfo(), name ? name : "", af);

  if (!name)
    return nullptr;
  std::vector<char> &buf = CLS(std::vector<char>);
  if (buf.capacity() > 1024) {
    buf.resize(1024);
    buf.shrink_to_fit();
  } else if (buf.size() < 64) {
    buf.resize(64);
  }

  struct hostent &refh = CLS(struct hostent);
  struct hostent *host = &refh;
  struct hostent *result = nullptr;
  int &host_errno = CLS(int);

  int ret = -1;
  while ((ret = gethostbyname2_r(name, af, host, &buf[0], buf.size(), &result,
                                 &host_errno)) == ERANGE &&
         host_errno == NETDB_INTERNAL) {
    if (buf.size() < 1024)
      buf.resize(1024);
    else
      buf.resize(buf.size() * 2);
  }

  if (ret == 0 && (host == result)) {
    return host;
  }

  return nullptr;
}
int gethostbyname2_r(const char *name, int af, struct hostent *ret, char *buf,
                     size_t buflen, struct hostent **result, int *h_errnop) {
  if (!gethostbyname2_r_f)
    initHook();
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook,
             "task(%s) hook gethostbyname2_r(name=%s, af=%d, buflen=%d).",
             tk->DebugInfo(), name ? name : "", af, (int)buflen);
  std::unique_lock<CoMutex> lock(g_dns_mtx);
  return gethostbyname2_r_f(name, af, ret, buf, buflen, result, h_errnop);
}

struct hostent *gethostbyaddr(const void *addr, socklen_t len, int type) {
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook gethostbyaddr(type=%d).", tk->DebugInfo(),
             type);

  if (!addr)
    return nullptr;
  std::vector<char> &buf = CLS(std::vector<char>);
  if (buf.capacity() > 1024) {
    buf.resize(1024);
    buf.shrink_to_fit();
  } else if (buf.size() < 64) {
    buf.resize(64);
  }

  struct hostent &refh = CLS(struct hostent);
  struct hostent *host = &refh;
  struct hostent *result = nullptr;
  int &host_errno = CLS(int);

  int ret = -1;
  while ((ret = gethostbyaddr_r(addr, len, type, host, &buf[0], buf.size(),
                                &result, &host_errno)) == ERANGE &&
         host_errno == NETDB_INTERNAL) {
    if (buf.size() < 1024)
      buf.resize(1024);
    else
      buf.resize(buf.size() * 2);
  }

  if (ret == 0 && (host == result))
    return host;

  return nullptr;
}
int gethostbyaddr_r(const void *addr, socklen_t len, int type,
                    struct hostent *ret, char *buf, size_t buflen,
                    struct hostent **result, int *h_errnop) {
  if (!gethostbyaddr_r_f)
    initHook();
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook gethostbyaddr_r(buflen=%d).",
             tk->DebugInfo(), (int)buflen);
  std::unique_lock<CoMutex> lock(g_dns_mtx);
  return gethostbyaddr_r_f(addr, len, type, ret, buf, buflen, result, h_errnop);
}
#endif

// ---------------------------------------------------------------------------

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
           struct timeval *timeout) {
  if (!select_f)
    initHook();

  int timeout_ms = -1;
  if (timeout)
    timeout_ms = timeout->tv_sec * 1000 + timeout->tv_usec / 1000;

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook,
             "task(%s) hook select(nfds=%d, rd_set=%p, wr_set=%p, er_set=%p, "
             "timeout=%d ms).",
             tk->DebugInfo(), (int)nfds, readfds, writefds, exceptfds,
             timeout_ms);

  if (!tk)
    return select_f(nfds, readfds, writefds, exceptfds, timeout);

  if (timeout_ms == 0)
    return select_f(nfds, readfds, writefds, exceptfds, timeout);

  if (!nfds) {
    Processer::Suspend(std::chrono::milliseconds(timeout_ms));
    Processer::StaticCoYield();
    return 0;
  }

  nfds = std::min<int>(nfds, FD_SETSIZE);

  // 执行一次非阻塞的select, 检测异常或无效fd.
  fd_set rfs, wfs, efs;
  FD_ZERO(&rfs);
  FD_ZERO(&wfs);
  FD_ZERO(&efs);
  if (readfds)
    rfs = *readfds;
  if (writefds)
    wfs = *writefds;
  if (exceptfds)
    efs = *exceptfds;
  timeval zero_tv = {0, 0};
  int n =
      select_f(nfds, (readfds ? &rfs : nullptr), (writefds ? &wfs : nullptr),
               (exceptfds ? &efs : nullptr), &zero_tv);
  if (n != 0) {
    if (readfds)
      *readfds = rfs;
    if (writefds)
      *writefds = wfs;
    if (exceptfds)
      *exceptfds = efs;
    return n;
  }

  // -------------------------------------
  // convert fd_set to pollfd, and clear 3 fd_set.
  std::pair<fd_set *, uint32_t> sets[3] = {
      {readfds, POLLIN}, {writefds, POLLOUT}, {exceptfds, 0}};
  // static const char* set_names[] = {"readfds", "writefds", "exceptfds"};

  std::map<int, int> pfd_map;
  for (int i = 0; i < 3; ++i) {
    fd_set *fds = sets[i].first;
    if (!fds)
      continue;
    int event = sets[i].second;
    for (int fd = 0; fd < nfds; ++fd) {
      if (FD_ISSET(fd, fds)) {
        pfd_map[fd] |= event;
      }
    }
    FD_ZERO(fds);
  }

  std::vector<pollfd> pfds(pfd_map.size());
  int i = 0;
  for (auto &kv : pfd_map) {
    pollfd &pfd = pfds[i++];
    pfd.fd = kv.first;
    pfd.events = kv.second;
  }
  // -------------------------------------

  // -------------------------------------
  // poll
  n = libgo_poll(pfds.data(), pfds.size(), timeout_ms, true);
  if (n <= 0)
    return n;
  // -------------------------------------

  // -------------------------------------
  // convert pollfd to fd_set.
  int ret = 0;
  for (size_t i = 0; i < pfds.size(); ++i) {
    pollfd &pfd = pfds[i];
    if (pfd.revents & POLLIN) {
      if (readfds) {
        FD_SET(pfd.fd, readfds);
        ++ret;
      }
    }

    if (pfd.revents & POLLOUT) {
      if (writefds) {
        FD_SET(pfd.fd, writefds);
        ++ret;
      }
    }

    if (pfd.revents & ~(POLLIN | POLLOUT)) {
      if (exceptfds) {
        FD_SET(pfd.fd, exceptfds);
        ++ret;
      }
    }
  }
  // -------------------------------------

  return ret;
}

unsigned int sleep(unsigned int seconds) {
  if (!sleep_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook sleep(seconds=%u). %s coroutine.",
             tk->DebugInfo(), seconds,
             Processer::IsCoroutine() ? "In" : "Not in");

  if (!tk)
    return sleep_f(seconds);

  Processer::Suspend(std::chrono::seconds(seconds));
  Processer::StaticCoYield();
  return 0;
}

int usleep(useconds_t usec) {
  if (!usleep_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  if (tk) {
    DebugPrint(dbg_hook, "task(%s) hook usleep(microseconds=%u). %s coroutine.",
               tk->DebugInfo(), usec,
               Processer::IsCoroutine() ? "In" : "Not in");
  }

  if (!tk)
    return usleep_f(usec);

  Processer::Suspend(std::chrono::microseconds(usec));
  Processer::StaticCoYield();
  return 0;
}

int nanosleep(const struct timespec *req, struct timespec *rem) {
  if (!nanosleep_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  if (tk) {
    int timeout_ms = req->tv_sec * 1000 + req->tv_nsec / 1000000;
    DebugPrint(dbg_hook,
               "task(%s) hook nanosleep(milliseconds=%d). %s coroutine.",
               tk->DebugInfo(), timeout_ms,
               Processer::IsCoroutine() ? "In" : "Not in");
  }

  if (!tk)
    return nanosleep_f(req, rem);

  Processer::Suspend(
      std::chrono::nanoseconds(req->tv_sec * 1000000000 + req->tv_nsec));
  Processer::StaticCoYield();
  return 0;
}

int close(int fd) {
  if (!close_f)
    initHook();
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook close(fd=%d).", tk->DebugInfo(), fd);

  HookHelper::getInstance().OnClose(fd);
  return close_f(fd);
}

int __close(int fd) {
  if (!close_f)
    initHook();
  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook __close(fd=%d).", tk->DebugInfo(), fd);

  HookHelper::getInstance().OnClose(fd);
  return close_f(fd);
}

#if defined(LIBGO_SYS_Linux) && defined(SYS_close_range)
// M-13 (fixed): close_range(2) closes a whole range of descriptors in one
// syscall without ever calling close()/__close(), so every tracked fd in the
// range kept a stale FdContext (confirmed by REVIEW/net/repro_m13_close_variants:
// "after close_range fd=3 FdContext=PRESENT").  Track it here and drop the
// contexts of the closed range.
//
// glibc exposes close_range() as a thin syscall wrapper; the intercepted
// symbol must therefore perform the syscall itself.  Defined only where the
// kernel ABI exists (SYS_close_range), and only at link time in front of the
// libc wrapper, so hook coverage can only grow.
//
// Limitations (unhookable close paths), documented on purpose:
//   * syscall(SYS_close, fd) bypasses libc entirely -- no interposable symbol
//     exists for a raw syscall instruction, so its FdContext stays until the
//     descriptor number is reused (Insert() closes the stale one then).
//   * execve()/exit() auto-closing descriptors, and fds closed by the kernel
//     (e.g. dup2 replacement target) are equally out of reach.
//   * close_range(..., CLOSE_RANGE_CLOEXEC) only marks fds, it does not close
//     them -> contexts must be kept.
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1U << 2)
#endif

int close_range(unsigned int __fd, unsigned int __max_fd, int __flags) {
  if (!close_f)
    initHook();

  Task *tk = Processer::GetCurrentTask();
  DebugPrint(dbg_hook, "task(%s) hook close_range(first=%u, last=%u, flags=%d).",
             tk->DebugInfo(), __fd, __max_fd, __flags);

  int res = (int)syscall(SYS_close_range, __fd, __max_fd, (unsigned int)__flags);
  if (res == 0 && !(__flags & CLOSE_RANGE_CLOEXEC)) {
    HookHelper::getInstance().OnCloseRange(__fd, __max_fd);
  }
  return res;
}
#endif

int fcntl(int __fd, int __cmd, ...) {
  if (!fcntl_f)
    initHook();

  va_list va;
  va_start(va, __cmd);

  switch (__cmd) {
  // int
  case F_DUPFD:
  case F_DUPFD_CLOEXEC: {
    // TODO: FD_CLOEXEC is not tracked in FdContext (no such flag today).
    int minfd = va_arg(va, int);
    va_end(va);
    int newfd = fcntl_f(__fd, __cmd, minfd);
    if (newfd < 0)
      return newfd;

    // H-04 (fixed): `minfd` is only the lower bound the kernel picks the new
    // descriptor from -- it is NOT the source descriptor.  OnDup(from, to)
    // clones GetFdContext(from), so passing `minfd` gave the duplicate either
    // no FdContext at all (an ordinary open(2) fd is not hooked) or, worse,
    // the context of an unrelated descriptor.  read/write on the duplicate
    // then took the `!ctx` fast path and issued a real blocking syscall,
    // freezing the scheduler thread.  The source fd is `__fd`.
    HookHelper::getInstance().OnDup(__fd, newfd);
    return newfd;
  }

  // int
  case F_SETFD:
  case F_SETOWN:

#if defined(LIBGO_SYS_Linux)
  case F_SETSIG:
  case F_SETLEASE:
  case F_NOTIFY:
#endif

#if defined(F_SETPIPE_SZ)
  case F_SETPIPE_SZ:
#endif
  {
    int arg = va_arg(va, int);
    va_end(va);
    return fcntl_f(__fd, __cmd, arg);
  }

  // int
  case F_SETFL: {
    int flags = va_arg(va, int);
    va_end(va);

    FdContextPtr ctx = HookHelper::getInstance().GetFdContext(__fd);
    if (ctx) {
      bool isNonBlocking = !!(flags & O_NONBLOCK);
      ctx->OnSetNonBlocking(isNonBlocking);
    }
    return fcntl_f(__fd, __cmd, flags);
  }

  // struct flock*
  case F_GETLK:
  case F_SETLK:
  case F_SETLKW: {
    struct flock *arg = va_arg(va, struct flock *);
    va_end(va);
    return fcntl_f(__fd, __cmd, arg);
  }

  // struct f_owner_ex*
#if defined(LIBGO_SYS_Linux)
  case F_GETOWN_EX:
  case F_SETOWN_EX: {
    struct f_owner_exlock *arg = va_arg(va, struct f_owner_exlock *);
    va_end(va);
    return fcntl_f(__fd, __cmd, arg);
  }
#endif

  // void
  case F_GETFL: {
    va_end(va);
    return fcntl_f(__fd, __cmd);
  }

  // void
  case F_GETFD:
  case F_GETOWN:

#if defined(LIBGO_SYS_Linux)
  case F_GETSIG:
  case F_GETLEASE:
#endif

#if defined(F_GETPIPE_SZ)
  case F_GETPIPE_SZ:
#endif
  default: {
    va_end(va);
    return fcntl_f(__fd, __cmd);
  }
  }
}

int ioctl(int fd, unsigned long int request, ...) {
  if (!ioctl_f)
    initHook();

  va_list va;
  va_start(va, request);
  void *arg = va_arg(va, void *);
  va_end(va);

  if (FIONBIO == request) {
    FdContextPtr ctx = HookHelper::getInstance().GetFdContext(fd);
    if (ctx) {
      bool isNonBlocking = !!*(int *)arg;
      ctx->OnSetNonBlocking(isNonBlocking);
    }
  }

  return ioctl_f(fd, request, arg);
}

int getsockopt(int sockfd, int level, int optname, void *optval,
               socklen_t *optlen) {
  if (!getsockopt_f)
    initHook();
  return getsockopt_f(sockfd, level, optname, optval, optlen);
}
int setsockopt(int sockfd, int level, int optname, const void *optval,
               socklen_t optlen) {
  if (!setsockopt_f)
    initHook();

  int res = setsockopt_f(sockfd, level, optname, optval, optlen);

  if (res == 0 && level == SOL_SOCKET) {
    if (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO) {
      FdContextPtr ctx = HookHelper::getInstance().GetFdContext(sockfd);
      if (ctx) {
        const timeval &tv = *(const timeval *)optval;
        int64_t microseconds = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
        ctx->OnSetSocketTimeout(optname, microseconds);
      }
    } else if (optname == SO_RCVLOWAT) {
      FdContextPtr ctx = HookHelper::getInstance().GetFdContext(sockfd);
      // 负数被内核视为INT_MAX
      const int lowat = *(const int *)optval;
      if (ctx)
        ctx->GetShared().recvOptions_.lowat_ = lowat > 1 || lowat < 0;
#if defined(SO_PASSCRED)
    } else if (optname == SO_PASSCRED) {
      FdContextPtr ctx = HookHelper::getInstance().GetFdContext(sockfd);
      if (ctx)
        ctx->GetShared().recvOptions_.passCred_ = *(const int *)optval != 0;
#endif
    }
  }

  return res;
}

int dup(int oldfd) {
  if (!dup_f)
    initHook();

  int newfd = dup_f(oldfd);
  if (newfd < 0)
    return newfd;

  HookHelper::getInstance().OnDup(oldfd, newfd);
  return newfd;
}
// TODO: support FD_CLOEXEC
int dup2(int oldfd, int newfd) {
  if (!dup2_f)
    initHook();

  if (newfd < 0 || oldfd < 0 || oldfd == newfd)
    return dup2_f(oldfd, newfd);

  return ReplaceFd(oldfd, newfd, [&] { return dup2_f(oldfd, newfd); });
}
// TODO: support FD_CLOEXEC
int dup3(int oldfd, int newfd, int flags) {
  if (!dup3_f)
    initHook();
  if (!dup3_f) {
    errno = EPERM;
    return -1;
  }

  if (newfd < 0 || oldfd < 0 || oldfd == newfd)
    return dup3_f(oldfd, newfd, flags);

  return ReplaceFd(oldfd, newfd, [&] { return dup3_f(oldfd, newfd, flags); });
}

int fclose(FILE *fp) {
  if (!fclose_f)
    initHook();
  int fd = fileno(fp);
  HookHelper::getInstance().OnClose(fd);
  return fclose_f(fp);
}

#if defined(LIBGO_SYS_Linux)
/*
int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    if (!epoll_wait_f) initHook();
    return libgo_epoll_wait(epfd, events, maxevents, timeout);
}
*/
#elif defined(LIBGO_SYS_FreeBSD)
#endif

#if defined(LIBGO_SYS_Linux)
ATTRIBUTE_WEAK extern int __pipe(int pipefd[2]);
ATTRIBUTE_WEAK extern int __pipe2(int pipefd[2], int flags);
ATTRIBUTE_WEAK extern int __socket(int domain, int type, int protocol);
ATTRIBUTE_WEAK extern int __socketpair(int domain, int type, int protocol,
                                       int sv[2]);
ATTRIBUTE_WEAK extern int __connect(int fd, const struct sockaddr *addr,
                                    socklen_t addrlen);
ATTRIBUTE_WEAK extern ssize_t __read(int fd, void *buf, size_t count);
ATTRIBUTE_WEAK extern ssize_t __readv(int fd, const struct iovec *iov,
                                      int iovcnt);
ATTRIBUTE_WEAK extern ssize_t __recv(int sockfd, void *buf, size_t len,
                                     int flags);
ATTRIBUTE_WEAK extern ssize_t __recvfrom(int sockfd, void *buf, size_t len,
                                         int flags, struct sockaddr *src_addr,
                                         socklen_t *addrlen);
ATTRIBUTE_WEAK extern ssize_t __recvmsg(int sockfd, struct msghdr *msg,
                                        int flags);
ATTRIBUTE_WEAK extern ssize_t __write(int fd, const void *buf, size_t count);
ATTRIBUTE_WEAK extern ssize_t __writev(int fd, const struct iovec *iov,
                                       int iovcnt);
ATTRIBUTE_WEAK extern ssize_t __send(int sockfd, const void *buf, size_t len,
                                     int flags);
ATTRIBUTE_WEAK extern ssize_t __sendto(int sockfd, const void *buf, size_t len,
                                       int flags,
                                       const struct sockaddr *dest_addr,
                                       socklen_t addrlen);
ATTRIBUTE_WEAK extern ssize_t __sendmsg(int sockfd, const struct msghdr *msg,
                                        int flags);
ATTRIBUTE_WEAK extern int __libc_accept(int sockfd, struct sockaddr *addr,
                                        socklen_t *addrlen);
ATTRIBUTE_WEAK extern int __libc_poll(struct pollfd *fds, nfds_t nfds,
                                      int timeout);
ATTRIBUTE_WEAK extern int __select(int nfds, fd_set *readfds, fd_set *writefds,
                                   fd_set *exceptfds, struct timeval *timeout);
ATTRIBUTE_WEAK extern unsigned int __sleep(unsigned int seconds);
ATTRIBUTE_WEAK extern int __nanosleep(const struct timespec *req,
                                      struct timespec *rem);
ATTRIBUTE_WEAK extern int __libc_close(int);
ATTRIBUTE_WEAK extern int __fcntl(int __fd, int __cmd, ...);
ATTRIBUTE_WEAK extern int __ioctl(int fd, unsigned long int request, ...);
ATTRIBUTE_WEAK extern int __getsockopt(int sockfd, int level, int optname,
                                       void *optval, socklen_t *optlen);
ATTRIBUTE_WEAK extern int __setsockopt(int sockfd, int level, int optname,
                                       const void *optval, socklen_t optlen);
ATTRIBUTE_WEAK extern int __dup(int);
ATTRIBUTE_WEAK extern int __dup2(int, int);
ATTRIBUTE_WEAK extern int __dup3(int, int, int);
ATTRIBUTE_WEAK extern int __usleep(useconds_t usec);
ATTRIBUTE_WEAK extern int __new_fclose(FILE *fp);
#if defined(LIBGO_SYS_Linux)
ATTRIBUTE_WEAK extern int __gethostbyname_r(
    const char *__restrict __name, struct hostent *__restrict __result_buf,
    char *__restrict __buf, size_t __buflen,
    struct hostent **__restrict __result, int *__restrict __h_errnop);
ATTRIBUTE_WEAK extern int
__gethostbyname2_r(const char *name, int af, struct hostent *ret, char *buf,
                   size_t buflen, struct hostent **result, int *h_errnop);
ATTRIBUTE_WEAK extern int __gethostbyaddr_r(const void *addr, socklen_t len,
                                            int type, struct hostent *ret,
                                            char *buf, size_t buflen,
                                            struct hostent **result,
                                            int *h_errnop);
ATTRIBUTE_WEAK extern int __epoll_wait_nocancel(int epfd,
                                                struct epoll_event *events,
                                                int maxevents, int timeout);
#elif defined(LIBGO_SYS_FreeBSD)
#endif

// 某些版本libc.a中没有__usleep.
ATTRIBUTE_WEAK int __usleep(useconds_t usec) {
  // M-14 (fixed): tv_nsec must stay in [0, 1e9).  The old form computed
  // tv_nsec = usec * 1000, which overflows the timespec field for any sleep
  // >= 1e6 us (1s) -> EINVAL from nanosleep (and a silent non-sleep in the
  // static-link fallback path).  Normalise the whole seconds into tv_sec and
  // keep only the sub-second remainder in tv_nsec.
  timespec req;
  req.tv_sec = (time_t)(usec / 1000000);
  req.tv_nsec = (long)(usec % 1000000) * 1000;
  return __nanosleep(&req, nullptr);
}
#endif

} // extern "C"

#pragma GCC visibility pop

namespace co {

static int doInitHook() {
  connect_f = (connect_t)dlsym(RTLD_NEXT, "connect");
  if (connect_f) {
    pipe_f = (pipe_t)dlsym(RTLD_NEXT, "pipe");
    socket_f = (socket_t)dlsym(RTLD_NEXT, "socket");
    socketpair_f = (socketpair_t)dlsym(RTLD_NEXT, "socketpair");
    connect_f = (connect_t)dlsym(RTLD_NEXT, "connect");
    read_f = (read_t)dlsym(RTLD_NEXT, "read");
    readv_f = (readv_t)dlsym(RTLD_NEXT, "readv");
    recv_f = (recv_t)dlsym(RTLD_NEXT, "recv");
    recvfrom_f = (recvfrom_t)dlsym(RTLD_NEXT, "recvfrom");
    recvmsg_f = (recvmsg_t)dlsym(RTLD_NEXT, "recvmsg");
    write_f = (write_t)dlsym(RTLD_NEXT, "write");
    writev_f = (writev_t)dlsym(RTLD_NEXT, "writev");
    send_f = (send_t)dlsym(RTLD_NEXT, "send");
    sendto_f = (sendto_t)dlsym(RTLD_NEXT, "sendto");
    sendmsg_f = (sendmsg_t)dlsym(RTLD_NEXT, "sendmsg");
    accept_f = (accept_t)dlsym(RTLD_NEXT, "accept");
    poll_f = (poll_t)dlsym(RTLD_NEXT, "poll");
    select_f = (select_t)dlsym(RTLD_NEXT, "select");
    sleep_f = (sleep_t)dlsym(RTLD_NEXT, "sleep");
    usleep_f = (usleep_t)dlsym(RTLD_NEXT, "usleep");
    nanosleep_f = (nanosleep_t)dlsym(RTLD_NEXT, "nanosleep");
    close_f = (close_t)dlsym(RTLD_NEXT, "close");
    fcntl_f = (fcntl_t)dlsym(RTLD_NEXT, "fcntl");
    ioctl_f = (ioctl_t)dlsym(RTLD_NEXT, "ioctl");
    getsockopt_f = (getsockopt_t)dlsym(RTLD_NEXT, "getsockopt");
    setsockopt_f = (setsockopt_t)dlsym(RTLD_NEXT, "setsockopt");
    dup_f = (dup_t)dlsym(RTLD_NEXT, "dup");
    dup2_f = (dup2_t)dlsym(RTLD_NEXT, "dup2");
    dup3_f = (dup3_t)dlsym(RTLD_NEXT, "dup3");
    fclose_f = (fclose_t)dlsym(RTLD_NEXT, "fclose");
#if defined(LIBGO_SYS_Linux)
    pipe2_f = (pipe2_t)dlsym(RTLD_NEXT, "pipe2");
    gethostbyname_r_f = (gethostbyname_r_t)dlsym(RTLD_NEXT, "gethostbyname_r");
    gethostbyname2_r_f =
        (gethostbyname2_r_t)dlsym(RTLD_NEXT, "gethostbyname2_r");
    gethostbyaddr_r_f = (gethostbyaddr_r_t)dlsym(RTLD_NEXT, "gethostbyaddr_r");
    epoll_wait_f = (epoll_wait_t)dlsym(RTLD_NEXT, "epoll_wait");
#elif defined(LIBGO_SYS_FreeBSD)
#endif
  } else {
#if defined(LIBGO_SYS_Linux)
    pipe_f = &__pipe;
    //        printf("use static hook. pipe_f=%p\n", (void*)pipe_f);
    socket_f = &__socket;
    socketpair_f = &__socketpair;
    connect_f = &__connect;
    read_f = &__read;
    readv_f = &__readv;
    recv_f = &__recv;
    recvfrom_f = &__recvfrom;
    recvmsg_f = &__recvmsg;
    write_f = &__write;
    writev_f = &__writev;
    send_f = &__send;
    sendto_f = &__sendto;
    sendmsg_f = &__sendmsg;
    accept_f = &__libc_accept;
    poll_f = &__libc_poll;
    select_f = &__select;
    sleep_f = &__sleep;
    usleep_f = &__usleep;
    nanosleep_f = &__nanosleep;
    close_f = &__libc_close;
    fcntl_f = &__fcntl;
    ioctl_f = &__ioctl;
    getsockopt_f = &__getsockopt;
    setsockopt_f = &__setsockopt;
    dup_f = &__dup;
    dup2_f = &__dup2;
    dup3_f = &__dup3;
    fclose_f = &__new_fclose;
#if defined(LIBGO_SYS_Linux)
    pipe2_f = &__pipe2;
    gethostbyname_r_f = &__gethostbyname_r;
    gethostbyname2_r_f = &__gethostbyname2_r;
    gethostbyaddr_r_f = &__gethostbyaddr_r;
    epoll_wait_f = &__epoll_wait_nocancel;
#elif defined(LIBGO_SYS_FreeBSD)
#endif
#endif
  }

  if (!pipe_f || !socket_f || !socketpair_f || !connect_f || !read_f ||
      !write_f || !readv_f || !writev_f || !send_f || !sendto_f || !sendmsg_f ||
      !accept_f || !poll_f || !select_f || !sleep_f || !usleep_f ||
      !nanosleep_f || !close_f || !fcntl_f || !setsockopt_f || !getsockopt_f ||
      !dup_f || !dup2_f || !fclose_f
#if defined(LIBGO_SYS_Linux)
      || !pipe2_f || !gethostbyname_r_f || !gethostbyname2_r_f ||
      !gethostbyaddr_r_f || !epoll_wait_f
#elif defined(LIBGO_SYS_FreeBSD)
#endif
      // 老版本linux中没有dup3, 无需校验
      // || !dup3_f
  ) {
    fprintf(
        stderr,
        "Hook syscall failed. Please don't remove libc.a when static-link.\n");
    exit(1);
  }
  return 0;
}

void initHook() {
  static int isInit = doInitHook();
  (void)isInit;
}

} // namespace co
