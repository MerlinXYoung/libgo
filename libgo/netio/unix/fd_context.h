#pragma once
#include "../../common/config.h"
#include <atomic>
#include "reactor_element.h"
#include "write_lock.h"

namespace co {

class FdContext;
typedef std::shared_ptr<FdContext> FdContextPtr;

enum class eFdType : uint8_t {
    eSocket,
    ePipe,
};
const char *FdType2Str(eFdType fdType);

struct SocketAttribute {
    int domain_ = -1;
    int type_ = -1;
    int protocol_ = -1;

    inline SocketAttribute() {}
    inline SocketAttribute(int domain, int type, int protocol)
        : domain_(domain), type_(type), protocol_(protocol) {}
    inline bool Initialized() const noexcept { return domain_ != -1; }
};

template <typename R, typename F, typename... Args>
static R CallWithoutINTR(F f, Args &&...args) {
retry:
    R res = f(std::forward<Args>(args)...);
    if (res == -1 && errno == EINTR) goto retry;
    return res;
}

class FdContext : public ReactorElement {
  public:
    explicit FdContext(int fd, eFdType fdType, bool isNonBlocking, SocketAttribute sockAttr);

    bool IsTcpSocket() const noexcept;

    // bool IsSocket() const noexcept;
    ALWAYS_INLINE bool IsSocket() const noexcept { return fdType_ == eFdType::eSocket; }

    // bool IsNonBlocking() const noexcept;
    ALWAYS_INLINE bool IsNonBlocking() const noexcept { return isNonBlocking_; }

    // void SetTcpConnectTimeout(int milliseconds);
    ALWAYS_INLINE void SetTcpConnectTimeout(int milliseconds) { tcpConnectTimeout_ = milliseconds; }

    // int GetTcpConnectTimeout();
    ALWAYS_INLINE int GetTcpConnectTimeout() { return tcpConnectTimeout_; }

    int64_t GetSocketTimeoutMicroSeconds(int timeoutType);

    ALWAYS_INLINE SocketAttribute GetSocketAttribute() const { return sockAttr_; }

  public:
    void OnSetNonBlocking(bool isNonBlocking);

    void OnSetSocketTimeout(int timeoutType, int64_t microseconds);

    FdContextPtr Clone(int newFd);

    void OnClose();

    // 会改变接收语义的socket选项, 对应的接收由内核完成(见hook.cpp中的CoKernelIo)
    struct RecvOptions {
        bool lowat_ = false;     // 设置了SO_RCVLOWAT
        bool passCred_ = false;  // SO_PASSCRED
    };

    // 属于文件而不是fd号的状态, 由dup出的fd共用
    struct Shared {
        // 对没有MSG_DONTWAIT语义的调用(如accept和管道读写), 串行化"检查就绪+调用"两步.
        // 持有期间不会让出协程.
        std::mutex call_;
        // 流式写入分多次完成时, 避免多个协程写入的数据互相穿插. 会跨越挂起点持有.
        WriteLock write_;

        RecvOptions recvOptions_;
        std::atomic<int64_t> recvTimeout_{0};  // 微秒
        std::atomic<int64_t> sendTimeout_{0};

        // 传输了一部分数据之后才取到的连接错误. 本次调用只能返回已传输的字节数, 而内核中的
        // 错误状态已被清除, 因此保存下来由下一次读写返回. (通常会先用poll发现错误并把它留在
        // 内核中, 仅在错误恰好发生于检查之后时才会用到)
        std::atomic<int> pendingError_{0};
    };
    ALWAYS_INLINE Shared& GetShared() { return *shared_; }

    ALWAYS_INLINE void SetPendingError(int err) { shared_->pendingError_ = err; }
    ALWAYS_INLINE int TakePendingError() {
        std::atomic<int>& err = shared_->pendingError_;
        return err.load(std::memory_order_relaxed) ? err.exchange(0) : 0;
    }

    // accept得到的socket会继承监听socket的部分选项
    void InheritOptions(FdContext& listener);

  public:
    bool SetNonBlocking(bool isNonBlocking);

  private:
    int fd_;
    eFdType fdType_;
    SocketAttribute sockAttr_;
    bool isNonBlocking_;
    int tcpConnectTimeout_;
    std::shared_ptr<Shared> shared_;
};

}  // namespace co
