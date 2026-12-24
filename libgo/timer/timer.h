#pragma once
#include "../common/config.h"
#include "../common/spinlock.h"
#include "../routine_sync/condition_variable.h"
#include "../routine_sync/timer.h"
#include "../scheduler/processer.h"
#include "../scheduler/scheduler.h"
#include "../sync/channel.h"

namespace co {

class CoTimer {
public:
  typedef ::libgo::RoutineSyncTimerT<::libgo::Mutex, ::libgo::ConditionVariable>
      CoroutineTimer;
  typedef CoroutineTimer::func_type func_t;

  struct TimerIdImpl {
  public:
    explicit TimerIdImpl(std::shared_ptr<CoroutineTimer> const &timer)
        : timer_(timer) {}

    bool join_unschedule() {
      auto timer = timer_.lock();
      if (!timer)
        return false;
      return timer->join_unschedule(id_);
    }

  private:
    friend class CoTimer;
    std::weak_ptr<CoroutineTimer> timer_;
    CoroutineTimer::TimerId id_;
  };
  typedef std::shared_ptr<TimerIdImpl> TimerIdImplPtr;

  struct TimerId {
  public:
    TimerId() = default;
    TimerId(TimerIdImplPtr const &ptr) : impl_(ptr) {}

    explicit operator bool() const noexcept { return !!impl_; }

    // 取消定时器. 返回后回调不再执行, 已触发的闭包也已析构完成.
    // 在自身回调或自身闭包的析构函数中调用时不等待, 直接返回true.
    // 注意: 不要持有回调或闭包析构所需的锁来调用, 否则会死锁.
    // 多个线程并发取消同一个定时器时, 仅实际摘除它的一方保证返回时闭包已析构.
    // @return: 回调是否已经触发
    bool StopTimer() {
      // 取消会析构用户闭包, 而闭包可能持有本对象, 因此先保留一份引用
      TimerIdImplPtr impl = impl_;
      if (!impl)
        return false;
      return impl->join_unschedule();
    }

  private:
    TimerIdImplPtr impl_;
  };

public:
  template <typename Rep, typename Period>
  explicit CoTimer(std::chrono::duration<Rep, Period> dur,
                   Scheduler *scheduler = nullptr) {
    impl_ = CreateImpl();
    Initialize(scheduler);
  }

  explicit CoTimer(Scheduler *scheduler = nullptr) {
    impl_ = CreateImpl();
    Initialize(scheduler);
  }

  // 丢弃所有未触发的定时器, 但不等待正在执行的回调及其闭包析构.
  // 如果回调引用的对象会随后销毁, 需要先对相应的TimerId调用StopTimer.
  ~CoTimer();

  TimerId ExpireAt(FastSteadyClock::duration dur, func_t const &cb);

  TimerId ExpireAt(FastSteadyClock::time_point tp, func_t const &cb);

  template <typename Rep, typename Period>
  TimerId ExpireAt(std::chrono::duration<Rep, Period> dur, func_t const &fn) {
    return ExpireAt(std::chrono::duration_cast<FastSteadyClock::duration>(dur),
                    fn);
  }

private:
  CoTimer(CoTimer const &) = delete;
  CoTimer &operator=(CoTimer const &) = delete;

  static std::shared_ptr<CoroutineTimer> CreateImpl();

  void Initialize(Scheduler *scheduler);

private:
  std::shared_ptr<CoroutineTimer> impl_;
};

} // namespace co
