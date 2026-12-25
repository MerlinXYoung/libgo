#pragma once
#include "../common/config.h"

#if defined(LIBGO_SYS_Unix)
#include <cxxabi.h>
#if defined(_LIBCPP_VERSION)
// libc++abi的公开头文件没有声明该函数
namespace __cxxabiv1 {
struct __cxa_eh_globals;
extern "C" __cxa_eh_globals* __cxa_get_globals() noexcept;
}  // namespace __cxxabiv1
#endif
#endif

// 是否使用ARM EHABI. 不用__ARM_EABI_UNWINDER__判断: 它由<unwind.h>定义, 会使布局取决于
// 头文件的包含顺序.
#if defined(__arm__) && defined(__ARM_EABI__) && !defined(__USING_SJLJ_EXCEPTIONS__) && \
    !defined(__ARM_DWARF_EH__)
#define LIBGO_ARM_EHABI 1
#endif

namespace co {

// C++运行时按线程保存异常处理状态: 正在处理的异常链和未捕获异常的计数.
// 协程在catch块中或栈展开期间(如析构函数内)挂起时, 同一线程上的其他协程会改写这份状态,
// 协程也可能在另一个线程恢复, 造成异常对象被提前释放或重抛出别人的异常.
// 因此每个协程各保存一份, 由调度器在切换时交换.
class EhGlobals {
#if defined(LIBGO_SYS_Unix)
    // 布局由Itanium C++ ABI规定, libstdc++与libc++abi一致
    struct Data {
        void* caughtExceptions = nullptr;
        unsigned int uncaughtExceptions = 0;
#if defined(LIBGO_ARM_EHABI)
        void* propagatingExceptions = nullptr;
#endif
    };
    Data data_;

    ALWAYS_INLINE static bool IsEmpty(Data const& d) {
        return !d.caughtExceptions && !d.uncaughtExceptions
#if defined(LIBGO_ARM_EHABI)
               && !d.propagatingExceptions
#endif
            ;
    }

  public:
    typedef Data* ThreadState;

    // 当前线程的状态. 地址在线程的生命周期内不变, 调度线程只需取一次.
    // 只能在调度器栈上使用: 协程可能换到另一个线程恢复.
    static ThreadState Current() {
        return reinterpret_cast<ThreadState>(abi::__cxa_get_globals());
    }

    // 与线程的状态交换. 绝大多数切换发生在没有处理异常的时候, 两边都为空, 此时只读不写:
    // 每次都写入再读回会形成跨切换的数据依赖, 明显拖慢切换.
    ALWAYS_INLINE void Swap(ThreadState current) {
        if (UNLIKELY(!IsEmpty(*current) || !IsEmpty(data_))) {
            Data tmp = *current;
            *current = data_;
            data_ = tmp;
        }
    }
#else
  public:
    typedef void* ThreadState;
    static ThreadState Current() { return nullptr; }
    ALWAYS_INLINE void Swap(ThreadState) {}
#endif
};

}  // namespace co
