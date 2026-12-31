#include "reactor.h"

#include <poll.h>

#include <thread>

#include "epoll_reactor.h"
#include "fd_context.h"
#include "hook_helper.h"
#include "kqueue_reactor.h"


namespace co {

std::vector<Reactor*>& Reactor::Reactors() {
    // 不析构: 进程退出时调度线程可能还在等待fd
    static std::vector<Reactor*>* obj = new std::vector<Reactor*>;
    return *obj;
}

Reactor& Reactor::Select(int fd) {
    static int ignore = InitializeReactorCount(1);
    (void)ignore;
    return *Reactors()[fd % Reactors().size()];
}

int Reactor::InitializeReactorCount(uint8_t n) {
    if (!Reactors().empty()) return 0;
    Reactors().reserve(n);
    for (uint8_t i = 0; i < n; i++) {
#if defined(LIBGO_SYS_Linux)
        Reactors().push_back(new EpollReactor);
#elif defined(LIBGO_SYS_FreeBSD)
        Reactors().push_back(new KqueueReactor);
#endif
    }
    return 0;
}

int Reactor::GetReactorThreadCount() { return Reactors().size(); }

Reactor::Reactor() {}

void Reactor::InitLoopThread() {
    std::thread thr([this] {
        DebugPrint(dbg_thread, "Start reactor(epoll/kqueue) thread id: %lu", NativeThreadID());
        for (;;) this->Run();
    });
    thr.detach();
}

bool Reactor::Add(int fd, short int pollEvent, Entry const& entry) {
    FdContextPtr ctx = HookHelper::getInstance().GetFdContext(fd);
    if (!ctx) return false;

    return ctx->Add(this, pollEvent, entry);
}

}  // namespace co
