#include "fd_context.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "hook.h"
#if defined(LIBGO_SYS_Linux)
#include <sys/epoll.h>
#elif defined(LIBGO_SYS_FreeBSD)
#include <sys/event.h>
#include <sys/time.h>
#endif

namespace co {

const char *FdType2Str(eFdType fdType) {
    switch (fdType) {
        LIBGO_E2S_DEFINE(eFdType::eSocket);
        LIBGO_E2S_DEFINE(eFdType::ePipe);
        default:
            return "Unkown FdType";
    }
}

FdContext::FdContext(int fd, eFdType fdType, bool isNonBlocking, SocketAttribute sockAttr)
    : ReactorElement(fd) {
    fd_ = fd;
    fdType_ = fdType;
    sockAttr_ = sockAttr;
    isNonBlocking_ = isNonBlocking;
    tcpConnectTimeout_ = 0;
    shared_ = std::make_shared<Shared>();
    DebugPrint(dbg_fd_ctx,
               "create FdContext(fd = %d, type = %s, isNonBlocking = %d, attr(%d,%d,%d)", fd,
               FdType2Str(fdType), (int)isNonBlocking, sockAttr_.domain_, sockAttr.type_,
               sockAttr_.protocol_);
}
// bool FdContext::IsSocket() const noexcept {
//   return fdType_ == eFdType::eSocket;
// }
bool FdContext::IsTcpSocket() const noexcept {
    if (!IsSocket()) return false;

    return sockAttr_.type_ == SOCK_STREAM &&
           (sockAttr_.domain_ == AF_INET || sockAttr_.domain_ == AF_INET6);
}
bool FdContext::SetNonBlocking(bool isNonBlocking) {
    int flags = CallWithoutINTR<int>(fcntl_f, fd_, F_GETFL, 0);
    bool old = flags & O_NONBLOCK;
    if (isNonBlocking == old) return old;

    CallWithoutINTR<int>(fcntl_f, fd_, F_SETFL,
                         isNonBlocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    OnSetNonBlocking(isNonBlocking);
    return true;
}
void FdContext::OnSetNonBlocking(bool isNonBlocking) { isNonBlocking_ = isNonBlocking; }
// bool FdContext::IsNonBlocking() const noexcept { return isNonBlocking_; }
// void FdContext::SetTcpConnectTimeout(int milliseconds) {
//   tcpConnectTimeout_ = milliseconds;
// }
// int FdContext::GetTcpConnectTimeout() { return tcpConnectTimeout_; }
int64_t FdContext::GetSocketTimeoutMicroSeconds(int timeoutType) {
    switch (timeoutType) {
        case SO_RCVTIMEO:
            return shared_->recvTimeout_;

        case SO_SNDTIMEO:
            return shared_->sendTimeout_;
    }

    return 0;
}
void FdContext::OnSetSocketTimeout(int timeoutType, int64_t microseconds) {
    switch (timeoutType) {
        case SO_RCVTIMEO:
            shared_->recvTimeout_ = microseconds;
            break;

        case SO_SNDTIMEO:
            shared_->sendTimeout_ = microseconds;
            break;
    }
}

void FdContext::InheritOptions(FdContext& listener) {
    shared_->recvOptions_ = listener.shared_->recvOptions_;
    // 是否继承超时取决于协议族, 以内核的实际值为准
    const int types[] = {SO_RCVTIMEO, SO_SNDTIMEO};
    for (int type : types) {
        struct timeval tv;
        socklen_t len = sizeof(tv);
        if (getsockopt_f(fd_, SOL_SOCKET, type, &tv, &len) == 0)
            OnSetSocketTimeout(type, (int64_t)tv.tv_sec * 1000000 + tv.tv_usec);
    }
}

FdContextPtr FdContext::Clone(int newFd) {
    FdContextPtr ctx(new FdContext(newFd, fdType_, isNonBlocking_, sockAttr_));
    ctx->tcpConnectTimeout_ = tcpConnectTimeout_;
    ctx->shared_ = shared_;
    return ctx;
}

void FdContext::OnClose() {
    ReactorElement::OnClose();
    DebugPrint(dbg_fd_ctx, "close FdContext(fd = %d)", fd_);
}

}  // namespace co
