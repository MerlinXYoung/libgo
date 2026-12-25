#include "task.h"
#include "../common/config.h"
#include <iostream>
#include <string.h>
#include <string>
#include <algorithm>
#include "../debug/listener.h"
#include "../scheduler/scheduler.h"
#include "../scheduler/ref.h"
#include "../routine_sync_libgo/libgo_switcher.h"

namespace co
{

const char* GetTaskStateName(TaskState state)
{
    switch (state) {
    case TaskState::runnable:
        return "Runnable";
    case TaskState::block:
        return "Block";
    case TaskState::done:
        return "Done";
    default:
        return "Unkown";
    }
}

void Task::Run()
{
    auto call_fn = [this]() {
#if ENABLE_DEBUGGER
        if (Listener::GetTaskListener()) {
            Listener::GetTaskListener()->onStart(this->id_);
        }
#endif

        this->fn_();
        this->fn_ = TaskF(); //让协程function对象的析构也在协程中执行

#if ENABLE_DEBUGGER
        if (Listener::GetTaskListener()) {
            Listener::GetTaskListener()->onCompleted(this->id_);
        }
#endif
    };

    // 协程栈由fcontext的汇编代码切换, 汇编中没有CFI信息, 异常穿越协程栈是未定义行为
    // (默认配置immedaitely_throw下直接调用fn_, 协程内未捕获的异常会立即std::terminate)。
    // 因此这里无论exception_handle如何配置, 都必须在本协程内捕获所有异常,
    // 记录到eptr_后正常切回调度器; 由Processer在任务结束之后(调度器栈上)重抛,
    // 使异常以原类型传播到Scheduler::Start()的调用方。
    try {
        call_fn();
    } catch (...) {
        this->fn_ = TaskF();

        this->eptr_ = std::current_exception();
        DebugPrint(dbg_exception, "task(%s) catched exception.", DebugInfo());

#if ENABLE_DEBUGGER
        // on_listener模式下把异常交给监听器处理, 回调可将eptr置空以忽略该异常;
        // immedaitely_throw模式下本事件与既有语义一致, 保持不触发。
        if (CoroutineOptions::getInstance().exception_handle == eCoExHandle::on_listener &&
            Listener::GetTaskListener()) {
            Listener::GetTaskListener()->onException(this->id_, this->eptr_);
        }
#endif
    }

#if ENABLE_DEBUGGER
    if (Listener::GetTaskListener()) {
        Listener::GetTaskListener()->onFinished(this->id_);
    }
#endif

    state_ = TaskState::done;
    Processer::StaticCoYield();
}

void FCONTEXT_CALL Task::StaticRun(intptr_t vp)
{
    Task* tk = (Task*)vp;
    tk->Run();
}

Task::Task(TaskF fn, std::size_t stack_size)
    : ctx_(&Task::StaticRun, (intptr_t)this, stack_size), fn_(std::move(fn))
{
//    DebugPrint(dbg_task, "task(%s) construct. this=%p", DebugInfo(), this);
    extern_switcher_ = (void*)(new LibgoSwitcher);
}

Task::~Task()
{
//    printf("delete Task = %p, impl = %p, weak = %ld\n", this, this->impl_, (long)this->impl_->weak_);
    assert(!this->prev);
    assert(!this->next);
//    DebugPrint(dbg_task, "task(%s) destruct. this=%p", DebugInfo(), this);
    delete (LibgoSwitcher*)extern_switcher_;
    extern_switcher_ = nullptr;
}

const char* Task::DebugInfo()
{
    if (reinterpret_cast<void*>(this) == nullptr) return "nil";

    return TaskDebugInfo(this);
}

} //namespace co
