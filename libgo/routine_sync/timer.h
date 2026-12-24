#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>

#include "linked_skiplist.h"
#include "switcher.h"

namespace libgo {

template <typename MutexT, typename ConditionVariableT>
class RoutineSyncTimerT {
  public:
    RoutineSyncTimerT() {}
    RoutineSyncTimerT(RoutineSyncTimerT const &) = delete;
    RoutineSyncTimerT &operator=(RoutineSyncTimerT const &) = delete;

    virtual ~RoutineSyncTimerT() { stop(); }

    virtual void stop() {
        std::unique_lock<MutexT> lock(mtx_);
        if (exit_) {
            return;
        }

        exit_ = true;
        cv_.notify_one();
    }

    typedef std::function<void()> func_type;
    typedef std::chrono::steady_clock clock_type;

    struct FuncWrapper {
        FuncWrapper() : mtx_(std::make_shared<MutexT>()) {}

        void set(func_type const &fn, std::shared_ptr<void> const &owner) {
            fn_ = fn;
            owner_ = owner;
            canceled_.store(false, std::memory_order_release);
            reset();
        }

        void reset() noexcept { done_ = false; }

        std::shared_ptr<MutexT> mutex() { return mtx_; }

        bool invoke() {
            if (canceled_.load(std::memory_order_acquire)) return false;

            done_ = true;  // 先设置done, 为了reschedule中能重置状态
            try {
                fn_();
            } catch (...) {
            }
            return true;
        }

        // 取消语义: invoke() 在 canceled_ 为 true 时跳过回调并返回 false.
        // set() 会重新置为 false, 因此 TimerId 可以重复使用.
        void cancel() { canceled_.store(true, std::memory_order_release); }

        bool done() const noexcept { return done_; }

      private:
        friend class RoutineSyncTimerT;
        func_type fn_;
        // 挂在定时器上期间对节点自身的强引用(可为空), 触发/取消/清理时释放.
        std::shared_ptr<void> owner_;
        std::shared_ptr<MutexT> mtx_;
        std::atomic_bool canceled_{false};
        bool done_{false};
    };

    typedef LinkedSkipList<clock_type::time_point, FuncWrapper> container_type;
    typedef typename container_type::Node TimerId;

    inline static clock_type::time_point *null_tp() { return nullptr; }

    inline static clock_type::time_point now() { return clock_type::now(); }

    inline static std::chrono::milliseconds &loop_interval() {
        static std::chrono::milliseconds interval(20);
        return interval;
    }

    // @owner: 可选, 持有id所在对象的强引用. 传入后由定时器保证id在触发或取消之前有效,
    //         并在触发或取消之后释放owner和fn. 带owner的id不支持reschedule.
    template <typename _Clock, typename _Duration>
    void schedule(TimerId &id, const std::chrono::time_point<_Clock, _Duration> &abstime,
                  func_type const &fn, std::shared_ptr<void> const &owner = nullptr) {
        clock_type::time_point tp = convert(abstime);
        id.key = tp;
        id.value.set(fn, owner);
        orderedList_.buildNode(&id);

        std::unique_lock<MutexT> lock(mtx_);
        insert(id);
    }

    // 向后延期重新执行 (只能在定时回调函数中使用)
    template <typename _Clock, typename _Duration>
    void reschedule(TimerId &id, const std::chrono::time_point<_Clock, _Duration> &abstime) {
        clock_type::time_point tp = convert(abstime);
        id.key = tp;
        id.value.reset();

        std::unique_lock<MutexT> lock(mtx_);
        insert(id);
    }

    // 取消定时任务, 并等待正在执行的回调结束.
    // 对于带owner的id, 还会等待已触发的闭包析构完成. 允许在自身的回调或闭包析构中调用,
    // 此时不等待, 直接返回true.
    // @return: 回调是否已经触发
    bool join_unschedule(TimerId &id) {
        // 只有当前routine就是执行者时两个条件才会同时成立, 因此无须加锁
        if (current_.load(std::memory_order_acquire) == &id &&
            runner_.load(std::memory_order_relaxed) == &RoutineSyncPolicy::clsRef())
            return true;

        // 声明在锁之前, 保证用户闭包和节点在解锁之后才析构
        func_type fn;
        std::shared_ptr<void> owner;
        std::shared_ptr<MutexT> invoke_mtx = id.value.mutex();

        std::unique_lock<MutexT> invoke_lock(*invoke_mtx);  // ABBA
        id.value.cancel();

        std::unique_lock<MutexT> lock(mtx_);
        orderedList_.erase(&id);

        bool done = id.value.done();
        if (id.value.owner_) {
            owner.swap(id.value.owner_);
            fn.swap(id.value.fn_);
        }
        return done;
    }

    // 丢弃所有未触发的定时任务, 释放它们的owner和fn. 要求所有id此时仍然有效.
    // 可以与run/join_unschedule并发, 不等待正在执行的回调.
    void release_pending() {
        for (;;) {
            func_type fn;
            std::shared_ptr<void> owner;
            std::unique_lock<MutexT> lock(mtx_);
            TimerId *id = orderedList_.front();
            if (!id) return;
            orderedList_.erase(id);
            owner.swap(id->value.owner_);
            fn.swap(id->value.fn_);
        }
    }

  public:
    void run() {
        std::unique_lock<MutexT> lock(mtx_);
        while (!exit_) {
            TimerId *id = orderedList_.front();
            auto nowTp = now();
            if (id && nowTp >= id->key) {
                std::shared_ptr<MutexT> invoke_mtx = id->value.mutex();
                std::unique_lock<MutexT> invoke_lock(*invoke_mtx, std::defer_lock);
                bool locked = invoke_lock.try_lock();  // ABBA

                orderedList_.erase(id);

                if (locked) {
                    // 无owner的id在invoke返回后可能已被使用者复用或销毁, 不能再访问;
                    // 有owner时由这里的局部引用保证id有效.
                    func_type fn;
                    std::shared_ptr<void> owner;
                    owner.swap(id->value.owner_);
                    if (owner) {
                        runner_.store(&RoutineSyncPolicy::clsRef(), std::memory_order_relaxed);
                        current_.store(id, std::memory_order_release);
                    }
                    lock.unlock();

                    id->value.invoke();

                    if (owner) {
                        // 在释放invoke_lock之前析构用户闭包, 使join_unschedule返回后
                        // 使用者可以安全销毁闭包所引用的对象
                        fn.swap(id->value.fn_);
                        fn = nullptr;
                        current_.store(nullptr, std::memory_order_release);
                    }
                    invoke_lock.unlock();
                    owner.reset();

                    lock.lock();
                }

                continue;
            }

            std::chrono::milliseconds sleepTime(1);
            if (id) {
                std::chrono::milliseconds delta =
                    std::chrono::duration_cast<std::chrono::milliseconds>(id->key - nowTp);
                sleepTime = (std::min)(sleepTime, delta);
            } else {
                sleepTime = loop_interval();
            }

            nextCheckAbstime_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    (now() + sleepTime).time_since_epoch())
                                    .count();

            cv_.wait_for(lock, sleepTime);
        }
    }

  private:
    void insert(TimerId &id) {
        TimerId *front = orderedList_.front();
        orderedList_.insert(&id);
        if (&id == orderedList_.front()) {
            if (!front || (front && id.key < front->key)) {
                if (std::chrono::duration_cast<std::chrono::nanoseconds>(
                        (id.key).time_since_epoch())
                        .count() < nextCheckAbstime_) {
                    cv_.notify_one();
                }
            }
        }
    }

    template <typename _Clock, typename _Duration>
    clock_type::time_point convert(const std::chrono::time_point<_Clock, _Duration> &abstime) {
        // DR 887 - Sync unknown clock to known clock.
        const typename _Clock::time_point c = _Clock::now();
        const clock_type::time_point s = clock_type::now();
        const auto delta = abstime - c;
        return s + delta;
    }

    clock_type::time_point convert(const clock_type::time_point &abstime) { return abstime; }

  private:
    MutexT mtx_;
    container_type orderedList_;
    ConditionVariableT cv_;
    bool exit_{false};
    // 正在执行回调的带owner的id, 及执行它的routine. 用于识别在自身回调中取消自己
    std::atomic<TimerId *> current_{nullptr};
    std::atomic<RoutineSwitcherI *> runner_{nullptr};
    int64_t nextCheckAbstime_ = 0;
};

class RoutineSyncTimer : public RoutineSyncTimerT<std::mutex, std::condition_variable> {
  public:
    typedef RoutineSyncTimerT<std::mutex, std::condition_variable> base_t;
    typedef base_t::func_type func_type;
    typedef base_t::clock_type clock_type;
    typedef base_t::TimerId TimerId;

    static RoutineSyncTimer &getInstance() {
        static RoutineSyncTimer *obj = new RoutineSyncTimer;
        return *obj;
    }

    RoutineSyncTimer() : thread_([this] { run(); }) {}

    virtual void stop() override {
        base_t::stop();
        if (thread_.joinable()) thread_.join();
    }

  private:
    std::thread thread_;
};

}  // namespace libgo
