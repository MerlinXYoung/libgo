#include "async_coroutine_pool.h"
#include "../coroutine.h"

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace co {

namespace {
// Stop() 等待 worker 协程退出的上限. 阻塞在网络 IO 上的任务理应自行结束,
// 这里只作为兜底, 避免 Stop() 永久挂起.
const long kStopWaitMaxMs = 5000;
} // namespace

AsyncCoroutinePool * AsyncCoroutinePool::Create(size_t maxCallbackPoints)
{
    return new AsyncCoroutinePool(maxCallbackPoints);
}
void AsyncCoroutinePool::InitCoroutinePool(size_t maxCoroutineCount)
{
    maxCoroutineCount_ = maxCoroutineCount;
}
void AsyncCoroutinePool::Start(int minThreadNumber, int maxThreadNumber)
{
    // 已停止的池不再启动(Stop 不可逆, 与 Scheduler::Stop 的语义一致).
    if (stopped_.load(std::memory_order_acquire)) return;

    if (!started_.try_lock()) return ;

    // 保存线程句柄, 使 Stop() 可以 join, 而不是 detach 后泄漏调度线程.
    startThread_ = std::thread([this, minThreadNumber, maxThreadNumber]{
        scheduler_->Start(minThreadNumber, maxThreadNumber);
    });

    if (maxCoroutineCount_ == 0) {
        maxCoroutineCount_ = (std::max)(minThreadNumber * 128, maxThreadNumber);
        maxCoroutineCount_ = (std::min<size_t>)(maxCoroutineCount_, 10240);
    }
    for (size_t i = 0; i < maxCoroutineCount_; ++i) {
        activeWorkers_.fetch_add(1, std::memory_order_acq_rel);
        go co_scheduler(scheduler_) [this]{
            this->Go();
        };
    }
}
void AsyncCoroutinePool::Go()
{
    // 用带超时的 pop 轮询停止标志, 而不是依赖 channel 的 close():
    // libgo 的 Channel::close() 只唤醒一个挂起的 pop, 多余等待者的谓词
    // (popWaiting_ == nullptr)会被 kClosedWaiting 永久置假, 于是 worker
    // 协程永远退不出去(见 routine_sync/channel.h 的 impl_with_signal_close).
    // 轮询间隔只影响「停止发现延迟」, 不影响取任务延迟: pop_for 在有任务时
    // 会立刻返回.
    const std::chrono::milliseconds kPollInterval(10);

    for (;;) {
        PoolTask task;
        bool got = tasks_.pop_for(task, kPollInterval);
        if (!got) {
            if (stopped_.load(std::memory_order_acquire))
                break;
            continue;
        }

        if (task.func_)
            task.func_();

        if (!task.cb_)
            continue;

        size_t pointsCount = pointsCount_.load(std::memory_order_acquire);
        if (!pointsCount) {
            task.cb_();
            continue;
        }

        size_t idx = ++robin_ % pointsCount;
        points_[idx]->Post(std::move(task.cb_));
        points_[idx]->Notify();
    }

    activeWorkers_.fetch_sub(1, std::memory_order_acq_rel);
}
void AsyncCoroutinePool::Post(Func const& func, Func const& callback)
{
    if (stopped_.load(std::memory_order_acquire)) return;

    PoolTask task{func, callback};
    // push 返回 bool 且不抛异常: 与 Stop() 竞争的投递会被安全丢弃.
    tasks_.push(task);
}
void AsyncCoroutinePool::Stop()
{
    std::unique_lock<std::mutex> lock(stopMtx_);
    if (stopDone_) return;              // 幂等: 已停过
    if (stopping_) {                    // 另一个线程正在停, 等它完成
        stopCv_.wait(lock, [this]{ return stopDone_; });
        return;
    }
    stopping_ = true;
    // 先置 stopped_, 让 Post() 立即变成空操作.
    stopped_.store(true, std::memory_order_release);
    lock.unlock();

    // 1. 关闭任务队列: 让正在等待的 pop 立即返回 false, 同时使并发 Post
    //    的 push 立即失败(而不是继续阻塞), 于是不会有新任务进入 worker.
    tasks_.Close();

    // 2. 等所有 worker 协程真正退出, 之后 points_ 才不会再被访问.
    long waited = 0;
    while (activeWorkers_.load(std::memory_order_acquire) != 0 && waited < kStopWaitMaxMs) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ++waited;
    }

    // 3. 停止内部 scheduler(唤醒其 processer 线程)并 join 调度线程.
    //    scheduler_ 对象本身由 libgo 的 exit-list(Scheduler::Create) 持有,
    //    在进程退出时统一释放, 这里只负责停止其全部线程.
    if (scheduler_) scheduler_->Stop();
    if (startThread_.joinable()) startThread_.join();

    lock.lock();
    stopping_ = false;
    stopDone_ = true;
    stopCv_.notify_all();
}
bool AsyncCoroutinePool::AddCallbackPoint(AsyncCoroutinePool::CallbackPoint * point)
{
    if (!point) return false;

    size_t writeIdx = writePointsCount_++;
    if (writeIdx >= maxCallbackPoints_) {
        --writePointsCount_;
        return false;
    }

    points_[writeIdx] = point;
    while (!pointsCount_.compare_exchange_weak(writeIdx, writeIdx + 1,
                std::memory_order_acq_rel, std::memory_order_relaxed)) ;
    return true;
}
AsyncCoroutinePool::AsyncCoroutinePool(size_t maxCallbackPoints)
{
    maxCoroutineCount_ = 0;
    maxCallbackPoints_ = maxCallbackPoints;
    scheduler_ = Scheduler::Create();
    points_ = new CallbackPoint*[maxCallbackPoints_]();
}
AsyncCoroutinePool::~AsyncCoroutinePool()
{
    Stop();
    delete[] points_;
    points_ = nullptr;
}

size_t AsyncCoroutinePool::CallbackPoint::Run(size_t maxTrigger)
{
    size_t i = 0;
    for (; i < maxTrigger || maxTrigger == 0; ++i) {
        Func cb;
        if (!channel_.TryPop(cb))
            break;
        cb();
    }
    return i;
}

void AsyncCoroutinePool::CallbackPoint::Post(Func && cb)
{
    channel_ << std::move(cb);
}
void AsyncCoroutinePool::CallbackPoint::SetNotifyFunc(Func const& notify)
{
    notify_ = notify;
}
void AsyncCoroutinePool::CallbackPoint::Notify()
{
    if (notify_) notify_();
}

} // namespace co
