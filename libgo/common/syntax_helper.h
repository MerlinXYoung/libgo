#pragma once
#include <type_traits>
#include <utility>
#include "../scheduler/scheduler.h"

namespace co
{

enum {
    opt_scheduler,
    opt_stack_size,
    opt_dispatch,
    opt_affinity,
};

template <int OptType>
struct __go_option;

template <>
struct __go_option<opt_scheduler>
{
    Scheduler* scheduler_;
    explicit __go_option(Scheduler* scheduler) : scheduler_(scheduler) {}
    explicit __go_option(Scheduler& scheduler) : scheduler_(&scheduler) {}
};

template <>
struct __go_option<opt_stack_size>
{
    std::size_t stack_size_;
    explicit __go_option(std::size_t v) : stack_size_(v) {}
};

template <>
struct __go_option<opt_affinity>
{
    bool affinity_;
    explicit __go_option(bool affinity) : affinity_(affinity) {}
};

struct __go
{
    __go(const char* file, int lineno)
    {
        scheduler_ = nullptr;
        opt_.file_ = file;
        opt_.lineno_ = lineno;
    }

    // 临时闭包一路移动到Task中; 具名对象按const&拷贝, 不改变调用者的对象, 也避免非const左值
    // 匹配到函数对象自身的转发构造函数.
    template <typename Function>
    ALWAYS_INLINE void operator-(Function&& f)
    {
        if (!scheduler_) scheduler_ = Processer::GetCurrentScheduler();
        if (!scheduler_) scheduler_ = &Scheduler::getInstance();
        typedef typename std::remove_reference<Function>::type Callable;
        typedef typename std::conditional<std::is_lvalue_reference<Function>::value,
                                          Callable const&, Callable&&>::type Arg;
        scheduler_->CreateTask(TaskF(static_cast<Arg>(f)), opt_);
    }

    // 选项按值传递: 使重载决议优先于上面的转发引用
    ALWAYS_INLINE __go& operator-(__go_option<opt_scheduler> opt)
    {
        scheduler_ = opt.scheduler_;
        return *this;
    }

    ALWAYS_INLINE __go& operator-(__go_option<opt_stack_size> opt)
    {
        opt_.stack_size_ = opt.stack_size_;
        return *this;
    }

    ALWAYS_INLINE __go& operator-(__go_option<opt_affinity> opt)
    {
        opt_.affinity_ = opt.affinity_;
        return *this;
    }

    TaskOpt opt_;
    Scheduler* scheduler_;
};

//template <typename R>
//struct __async_wait
//{
//    R result_;
//    Channel<R> ch_;
//
//    __async_wait() : ch_(1) {}
//
//    template <typename F>
//    ALWAYS_INLINE R&& operator-(F const& fn)
//    {
//        g_Scheduler.GetThreadPool().AsyncWait<R>(ch_, fn);
//        ch_ >> result_;
//        return std::move(result_);
//    }
//};
//
//template <>
//struct __async_wait<void>
//{
//    Channel<void> ch_;
//
//    template <typename F>
//    ALWAYS_INLINE void operator-(F const& fn)
//    {
//        g_Scheduler.GetThreadPool().AsyncWait<void>(ch_, fn);
//        ch_ >> nullptr;
//    }
//};
//
//typedef	::co::Scheduler::TaskListener co_listener;

} //namespace co

