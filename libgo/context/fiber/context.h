#pragma once
#include "../../common/config.h"
#include "../../common/error.h"
#include <WinSock2.h>
#include <Windows.h>
#include "../fcontext.h"

namespace co {

    struct FiberScopedGuard
    {
        FiberScopedGuard::FiberScopedGuard()
        {
            GetTlsContext() = ConvertThreadToFiber(nullptr);
        }
        FiberScopedGuard::~FiberScopedGuard()
        {
            ConvertFiberToThread();
            GetTlsContext() = nullptr;
        }
        static void*& GetTlsContext()
        {
            static thread_local void* native = nullptr;
            return native;
        }
    };

    // Windows的调度器上下文保存在FiberScopedGuard中, 此处仅为统一接口
    struct SchedulerContext {};

    class Context
    {
    public:
        Context(fn_t fn, intptr_t vp, std::size_t stackSize)
        {
            DebugPrint(dbg_task, "valloc stack. size=%lu", (unsigned long)stackSize);

            SIZE_T commit_size = 4 * 1024;
            ctx_ = CreateFiberEx(commit_size,
                std::max<std::size_t>(stackSize, commit_size), FIBER_FLAG_FLOAT_SWITCH,
                (LPFIBER_START_ROUTINE)fn, (LPVOID)vp);
            if (!ctx_) {
                ThrowError(eCoErrorCode::ec_makecontext_failed);
                return;
            }
        }
        ~Context()
        {
            DeleteFiber(ctx_);
        }

        ALWAYS_INLINE void SwapIn(SchedulerContext &)
        {
            SwitchToFiber(ctx_);
        }

        ALWAYS_INLINE void SwapOut(SchedulerContext &)
        {
            SwitchToFiber(FiberScopedGuard::GetTlsContext());
        }

    private:
        void* ctx_;
    };

} // namespace co
