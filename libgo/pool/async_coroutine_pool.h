#pragma once
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

#include "../common/config.h"
#include "../common/spinlock.h"
#include "../sync/channel.h"
#include "../scheduler/scheduler.h"

namespace co {

// 协程池
// 可以无缝与异步代码结合, 处理异步框架中的阻塞事件
//
// 生命周期契约(修复 M-01 后):
//   Stop() 显式停止协程池, 并回收内部资源; 可重复调用(幂等), 线程安全.
//   Stop() 之后 Post() 变为空操作(任务被丢弃), 不会抛异常也不会崩溃.
//   析构函数会调用 Stop(). 析构函数已改为 public, 因此可以 delete 池对象.
class AsyncCoroutinePool
{
public:
    static AsyncCoroutinePool* Create(size_t maxCallbackPoints = 128);

    typedef std::function<void()> Func;

    // 初始化协程数量
    void InitCoroutinePool(size_t maxCoroutineCount);

    // 启动协程池 
    void Start(int minThreadNumber, int maxThreadNumber = 0);

    // 停止协程池: 关闭任务队列, 等待 worker 协程退出, 停止内部 scheduler
    // 并 join Start() 起的调度线程. 幂等, 可重复调用.
    // 注意: 不要在池内任务中调用 Stop() (会等待自身退出).
    void Stop();

    // 是否已停止
    bool IsStopped() const noexcept { return stopped_.load(std::memory_order_acquire); }

    void Post(Func const& func, Func const& callback);

    template <typename R>
    void Post(Channel<R> const& ret, std::function<R()> const& func) {
        Post([=]{ ret << func(); }, NULL);
    }

    void Post(Channel<void> const& ret, std::function<void()> const& func) {
        Post([=]{ func(); ret << nullptr; }, NULL);
    }

    template <typename R>
    void Post(std::function<R()> const& func, std::function<void(R&)> const& callback) {
        std::shared_ptr<R> ctx(new R);
        Post([=]{ *ctx = func(); }, [=]{ callback(*ctx); });
    }

    // 触发点
    struct CallbackPoint
    {
        size_t Run(size_t maxTrigger = 0);

        void SetNotifyFunc(Func const& notify);

    private:
        friend class AsyncCoroutinePool;

        void Post(Func && cb);

        void Notify();

    private:
        Channel<Func> channel_;
        Func notify_;
    };

    // 绑定回调函数触发点, 可以绑定多个触发点, 轮流使用.
    // 如果不绑定触发点, 则回调函数直接在协程池的工作线程中触发.
    // 线程安全接口
    bool AddCallbackPoint(CallbackPoint * point);

    ~AsyncCoroutinePool();

private:
    AsyncCoroutinePool(size_t maxCallbackPoints);

    void Go();

    struct PoolTask {
        Func func_;
        Func cb_;
    };

private:
    size_t maxCoroutineCount_;
    std::atomic<int> coroutineCount_{0};
    Scheduler* scheduler_;
    Channel<PoolTask> tasks_;
    std::atomic<size_t> pointsCount_{0};
    std::atomic<size_t> writePointsCount_{0};
    size_t maxCallbackPoints_;
    std::atomic<size_t> robin_{0};
    CallbackPoint ** points_;
    LFLock started_;
    std::thread startThread_;              // Start() 起的调度线程, Stop() 中 join
    std::atomic<bool> stopped_{false};     // Stop() 已执行(Post 空操作)
    std::atomic<size_t> activeWorkers_{0}; // 尚未退出 Go() 的 worker 协程数
    std::mutex stopMtx_;                   // 保护 stopping_ / stopDone_
    std::condition_variable stopCv_;
    bool stopping_ = false;                // 有线程正在执行 Stop()
    bool stopDone_ = false;                // Stop() 已完成(幂等标记)
};

} // namespace co
