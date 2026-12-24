#include "timer.h"
#include "../scheduler/scheduler.h"
#include "../scheduler/processer.h"
#include "../libgo.h"

namespace co
{

std::shared_ptr<CoTimer::CoroutineTimer> CoTimer::CreateImpl()
{
    return std::shared_ptr<CoroutineTimer>(new CoroutineTimer, [](CoroutineTimer* p) {
        p->release_pending();
        delete p;
    });
}

void CoTimer::Initialize(Scheduler * scheduler)
{
    std::shared_ptr<CoroutineTimer> ptr = impl_;
    go co_scheduler(scheduler) [ptr] {
        ptr->run();
    };
}

CoTimer::~CoTimer()
{
    impl_->stop();

    // 在返回之前析构未触发的闭包, 避免它们在定时器协程中晚于其引用的对象析构.
    // 正在执行的回调及其闭包不等待; 它若再次挂载定时器, 由CreateImpl中的deleter兜底清理.
    impl_->release_pending();
}

CoTimer::TimerId CoTimer::ExpireAt(FastSteadyClock::duration dur, func_t const& cb)
{
    auto tp = FastSteadyClock::now();
    tp += dur;
    return ExpireAt(tp, cb);
}

CoTimer::TimerId CoTimer::ExpireAt(FastSteadyClock::time_point tp, func_t const& cb)
{
    TimerIdImplPtr idImpl = std::make_shared<TimerIdImpl>(impl_);
    // 闭包不能捕获idImpl: 闭包存放在idImpl->id_内, 会形成自引用环而永久泄漏.
    // 改由定时器在触发或取消之前持有idImpl.
    impl_->schedule(idImpl->id_, tp, cb, idImpl);
    return TimerId(idImpl);
}

} //namespace co
