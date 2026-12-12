#include "config.h"

#include <poll.h>
#include <stdarg.h>
#include <string.h>

#include "../context/fcontext.h"
#include "../scheduler/processer.h"

#if defined(LIBGO_SYS_Unix)
#include <pthread.h>
#include <sys/time.h>

#endif

#include "../cls/co_local_storage.h"
#include "../scheduler/ref.h"


namespace co {

#if ENABLE_HOOK
#if defined(LIBGO_SYS_Linux) || defined(LIBGO_SYS_Windows)
extern void initHook();
#endif
#endif

static int staticInitialize() {
    // scheduler
    TaskRefInit(Affinity);
    TaskRefInit(Location);
    TaskRefInit(DebugInfo);
    //    TaskRefInit(SuspendId);

    // cls
    TaskRefInit(ClsMap);

#if ENABLE_HOOK
#if defined(LIBGO_SYS_Linux) || defined(LIBGO_SYS_Windows)
    initHook();
#endif
#endif
    return 0;
}

void LibgoInitialize() {
    static int ignore = staticInitialize();
    (void)ignore;
}

std::mutex gDbgLock;

CoroutineOptions::CoroutineOptions()
    : protect_stack_page(StackTraits::GetProtectStackPageSize()),
      stack_malloc_fn(StackTraits::MallocFunc()),
      stack_free_fn(StackTraits::FreeFunc()) {}

const char* BaseFile(const char* file) {
    const char* p = strrchr(file, '/');
    if (p) return p + 1;

    p = strrchr(file, '\\');
    if (p) return p + 1;

    return file;
}

int GetCurrentProcessID() {
#if defined(LIBGO_SYS_Unix)
    return getpid();
#else
    return 0;
#endif
}

int GetCurrentThreadID() {
    auto proc = Processer::GetCurrentProcesser();
    return proc ? proc->Id() : -1;
}

int GetCurrentCoroID() {
    Task* tk = Processer::GetCurrentTask();
    return tk ? tk->id_ : 0;
}

std::string GetCurrentTimeStr() {
#if defined(LIBGO_SYS_Unix)
    struct tm local;
    struct timeval tv;
    // TODO: 优化，避免重复调用gettimeofday
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &local);
    char buffer[128];
    snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d.%06d", local.tm_year + 1900,
             local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec,
             (int)tv.tv_usec);
    return std::string(buffer);
#else
    return std::string();
#endif
}

const char* PollEvent2Str(short int event) {
    event &= POLLIN | POLLOUT | POLLERR;
    switch (event) {
        LIBGO_E2S_DEFINE(POLLIN);
        LIBGO_E2S_DEFINE(POLLOUT);
        LIBGO_E2S_DEFINE(POLLERR);
        LIBGO_E2S_DEFINE(POLLNVAL);
        LIBGO_E2S_DEFINE(POLLIN | POLLOUT);
        LIBGO_E2S_DEFINE(POLLIN | POLLERR);
        LIBGO_E2S_DEFINE(POLLOUT | POLLERR);
        LIBGO_E2S_DEFINE(POLLIN | POLLOUT | POLLERR);
        default:
            return "Zero";
    }
}
unsigned long NativeThreadID() {
#if defined(LIBGO_SYS_Unix)
    return reinterpret_cast<unsigned long>(pthread_self());
#else
    return (unsigned long)GetCurrentThreadId();
#endif
}

// 按需分配缓冲区地格式化: 先用vsnprintf探测所需长度, 再分配恰好大小的缓冲区重排一次,
// 彻底去掉固定长度缓冲区的假设(原实现用char[4096], 超长输入时Format越界读、P越界写)。
static std::string VFormat(const char* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int need = vsnprintf(nullptr, 0, fmt, ap2);
    va_end(ap2);
    if (need < 0) return std::string();  // 格式化失败(非法格式串/编码错误)

    // +1用于vsnprintf写入的结尾'\0', 该字节随后被resize裁掉, 不进入返回值。
    std::string buf(static_cast<std::size_t>(need) + 1, '\0');
    int len = vsnprintf(&buf[0], buf.size(), fmt, ap);
    if (len < 0) return std::string();

    // len理论上等于need; 若期间locale等状态变化导致更短, 以实际长度为准。
    if (static_cast<std::size_t>(len) > buf.size() - 1) len = (int)(buf.size() - 1);
    buf.resize(static_cast<std::size_t>(len));
    return buf;
}

std::string Format(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::string ret = VFormat(fmt, ap);
    va_end(ap);
    return ret;
}

std::string P(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::string ret = VFormat(fmt, ap);
    va_end(ap);
    ret += '\n';
    return ret;
}
std::string P() { return "\n"; }

}  // namespace co
