#pragma once
#include "../common/config.h"
#include "fcontext.h"

#if defined(LIBGO_SYS_Windows)
# include "fiber/context.h"
#else
namespace co {

// 调度器一侧的上下文, 由Processer持有.
// 不能存放在线程局部变量中: 协程让出后可能在另一个线程恢复, 而编译器会认为同一函数内
// 线程局部变量的地址不变, 使用缓存的旧地址会跳到别的线程的调度器栈上.
typedef fcontext_t SchedulerContext;

class Context
{
public:
    Context(fn_t fn, intptr_t vp, std::size_t stackSize)
        : fn_(fn), vp_(vp), stackSize_(stackSize)
    {
        stack_ = (char*)StackTraits::MallocFunc()(stackSize_);
        DebugPrint(dbg_task, "valloc stack. size=%u ptr=%p",
                stackSize_, stack_);

        ctx_ = libgo_make_fcontext(stack_ + stackSize_, stackSize_, fn_);

        int protectPage = StackTraits::GetProtectStackPageSize();
        if (protectPage && StackTraits::ProtectStack(stack_, stackSize_, protectPage))
            protectPage_ = protectPage;
    }
    ~Context()
    {
        if (stack_) {
            DebugPrint(dbg_task, "free stack. ptr=%p", stack_);
            if (protectPage_)
                StackTraits::UnprotectStack(stack_, protectPage_);
            StackTraits::FreeFunc()(stack_);
            stack_ = NULL;
        }
    }

    ALWAYS_INLINE void SwapIn(SchedulerContext & scheduler)
    {
        libgo_jump_fcontext(&scheduler, ctx_, vp_);
    }

    ALWAYS_INLINE void SwapTo(Context & other)
    {
        libgo_jump_fcontext(&ctx_, other.ctx_, other.vp_);
    }

    ALWAYS_INLINE void SwapOut(SchedulerContext & scheduler)
    {
        libgo_jump_fcontext(&ctx_, scheduler, 0);
    }

private:
    fcontext_t ctx_;
    fn_t fn_;
    intptr_t vp_;
    char* stack_ = nullptr;
    uint32_t stackSize_ = 0;
    int protectPage_ = 0;
};
} // namespace co

#endif
