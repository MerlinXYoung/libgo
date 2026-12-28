#include "processer.h"
#include "../common/clock.h"
#include "../common/error.h"
#include "ref.h"
#include "scheduler.h"
#include <assert.h>

namespace co {

int Processer::s_check_ = 0;

Processer::Processer(Scheduler *scheduler, int id)
    : scheduler_(scheduler), id_(id) {
  waitQueue_.setLock(&runnableQueue_.LockRef());
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
Processer *&Processer::GetCurrentProcesser() {
  static thread_local Processer *proc = nullptr;
#if defined(__GNUC__)
  // 防止编译器把本函数当作纯函数而合并多次调用
  asm volatile("");
#endif
  return proc;
}

Scheduler *Processer::GetCurrentScheduler() {
  auto proc = GetCurrentProcesser();
  return proc ? proc->scheduler_ : nullptr;
}

void Processer::AddTask(Task *tk) {
  DebugPrint(dbg_task | dbg_scheduler, "task(%s) add into proc(%u)(%p)",
             tk->DebugInfo(), id_, (void *)this);
  std::unique_lock<TaskQueue::lock_t> lock(newQueue_.LockRef());
  newQueue_.pushWithoutLock(tk);
  newQueue_.AssertLink();
  if (waiting_)
    cv_.notify_all();
  else
    notified_ = true;
}

void Processer::AddTask(SList<Task> &&slist) {
  DebugPrint(dbg_scheduler, "task(num=%d) add into proc(%u)", (int)slist.size(),
             id_);
  std::unique_lock<TaskQueue::lock_t> lock(newQueue_.LockRef());
  newQueue_.pushWithoutLock(std::move(slist));
  newQueue_.AssertLink();
  if (waiting_)
    cv_.notify_all();
  else
    notified_ = true;
}

void Processer::NotifyCondition() {
  std::unique_lock<TaskQueue::lock_t> lock(newQueue_.LockRef());
  if (waiting_) {
    DebugPrint(
        dbg_scheduler,
        "NotifyCondition for condition. [Proc(%d)] --------------------------",
        id_);
    cv_.notify_all();
  } else {
    DebugPrint(
        dbg_scheduler,
        "NotifyCondition for flag. [Proc(%d)] --------------------------", id_);
    notified_ = true;
  }
}

void Processer::Process() {
  GetCurrentProcesser() = this;

#if defined(LIBGO_SYS_Windows)
  FiberScopedGuard sg;
#endif

  const EhGlobals::ThreadState eh = EhGlobals::Current();

  // 持续有协程被唤醒时runnableQueue_不会变空, 需要主动取出新协程, 否则它们得不到执行
  const int kAddNewInterval = 64;
  int switchesSinceAddNew = 0;

  while (!scheduler_->IsStop()) {
    if (!newQueue_.emptyUnsafe())
      AddNewTasks();
    runnableQueue_.front(runningTask_);

    if (!runningTask_) {
      if (AddNewTasks())
        runnableQueue_.front(runningTask_);

      if (!runningTask_) {
        WaitCondition();
        AddNewTasks();
        continue;
      }
    }

#if ENABLE_DEBUGGER
    DebugPrint(dbg_scheduler,
               "Run [Proc(%d) QueueSize:%lu] --------------------------", id_,
               RunnableSize());
#endif

    addNewQuota_ = 1;
    while (runningTask_ && !scheduler_->IsStop()) {
      if (++switchesSinceAddNew >= kAddNewInterval) {
        switchesSinceAddNew = 0;
        if (!newQueue_.emptyUnsafe())
          AddNewTasks();
      }

      runningTask_->state_ = TaskState::runnable;
      runningTask_->proc_ = this;

#if ENABLE_DEBUGGER
      DebugPrint(dbg_switch, "enter task(%s)", runningTask_->DebugInfo());
      if (Listener::GetTaskListener())
        Listener::GetTaskListener()->onSwapIn(runningTask_->id_);
#endif

      ++switchCount_;

      runningTask_->SwapIn(schedulerContext_, eh);

#if ENABLE_DEBUGGER
      DebugPrint(dbg_switch, "leave task(%s) state=%d",
                 runningTask_->DebugInfo(), (int)runningTask_->state_);
#endif

      switch (runningTask_->state_) {
      // 每次都从队首取下一个协程, 保证先排队的先执行. 不能沿着当前协程的next继续: Steal会改变
      // 队列中的顺序, 排到当前协程前面的将一直得不到执行.
      case TaskState::runnable: {
        std::unique_lock<TaskQueue::lock_t> lock(runnableQueue_.LockRef());
        runnableQueue_.moveToBackWithoutLock(runningTask_);
        Task *next = runnableQueue_.frontWithoutLock();
        if (next == runningTask_) {   // 队列中只有它自己
          if (addNewQuota_ < 1 || newQueue_.emptyUnsafe()) {
            next = nullptr;
          } else {
            lock.unlock();
            AddNewTasks();
            --addNewQuota_;
            lock.lock();
            runnableQueue_.moveToBackWithoutLock(runningTask_);
            next = runnableQueue_.frontWithoutLock();
          }
        }
        runningTask_ = next;
      } break;

      case TaskState::block: {
        std::unique_lock<TaskQueue::lock_t> lock(runnableQueue_.LockRef());
        runningTask_ = runnableQueue_.frontWithoutLock();
      } break;

      case TaskState::done:
      default: {
        if (runnableQueue_.size() == 1 && addNewQuota_ > 0) {
          AddNewTasks();
          --addNewQuota_;
        }

        DebugPrint(dbg_task, "task(%s) done.", runningTask_->DebugInfo());
        runnableQueue_.erase(runningTask_);
        if (gcQueue_.size() > 16)
          GC();
        gcQueue_.push(runningTask_);
        if (runningTask_->eptr_) {
          std::exception_ptr ep = runningTask_->eptr_;
          std::rethrow_exception(ep);
        }

        std::unique_lock<TaskQueue::lock_t> lock(runnableQueue_.LockRef());
        runningTask_ = runnableQueue_.frontWithoutLock();
      } break;
      }
    }
  }
}

Task *Processer::GetCurrentTask() {
  auto proc = GetCurrentProcesser();
  return proc ? proc->runningTask_ : nullptr;
}

bool Processer::IsCoroutine() { return !!GetCurrentTask(); }

std::size_t Processer::RunnableSize() const noexcept {
  return runnableQueue_.size() + newQueue_.size();
}

void Processer::WaitCondition() {
  GC();
  std::unique_lock<TaskQueue::lock_t> lock(newQueue_.LockRef());
  if (notified_) {
    DebugPrint(
        dbg_scheduler,
        "WaitCondition by Notified. [Proc(%d)] --------------------------",
        id_);
    notified_ = false;
    return;
  }

  waiting_ = true;
  DebugPrint(dbg_scheduler,
             "WaitCondition. [Proc(%d)] --------------------------", id_);
  cv_.wait(lock);
  waiting_ = false;
}

void Processer::GC() {
  auto list = gcQueue_.pop_all();
  for (Task &tk : list) {
    tk.DecrementRef();
  }
  list.clear();
}

bool Processer::AddNewTasks() {
  runnableQueue_.push(newQueue_.pop_all());
  newQueue_.AssertLink();
  return true;
}

bool Processer::IsBlocking() const {
  if (!markSwitch_ || markSwitch_ != switchCount_)
    return false;
  return NowMicrosecond() >
         markTick_ + CoroutineOptions::getInstance().cycle_timeout_us;
}

void Processer::Mark() {
  if (runningTask_ && markSwitch_ != switchCount_) {
    markSwitch_ = switchCount_;
    markTick_ = NowMicrosecond();
  }
}

int64_t Processer::NowMicrosecond() const {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             FastSteadyClock::now().time_since_epoch())
      .count();
}

SList<Task> Processer::Steal(std::size_t n) {
  if (n > 0) {
    // steal some
    newQueue_.AssertLink();
    auto slist = newQueue_.pop_back(n);
    newQueue_.AssertLink();
    if (slist.size() >= n)
      return slist;

    std::unique_lock<TaskQueue::lock_t> lock(runnableQueue_.LockRef());
    bool pushRunningTask = false;
    if (runningTask_)
      pushRunningTask = runnableQueue_.eraseWithoutLock(runningTask_, true) ||
                        slist.erase(runningTask_, newQueue_.check_);
    auto slist2 = runnableQueue_.pop_backWithoutLock(n - slist.size());
    if (pushRunningTask)
      runnableQueue_.pushWithoutLock(runningTask_);
    lock.unlock();

    slist2.append(std::move(slist));
    if (!slist2.empty())
      DebugPrint(dbg_scheduler, "Proc(%d).Stealed = %d", id_,
                 (int)slist2.size());
    return slist2;
  } else {
    // steal all
    newQueue_.AssertLink();
    auto slist = newQueue_.pop_all();
    newQueue_.AssertLink();

    std::unique_lock<TaskQueue::lock_t> lock(runnableQueue_.LockRef());
    bool pushRunningTask = false;
    if (runningTask_)
      pushRunningTask = runnableQueue_.eraseWithoutLock(runningTask_, true) ||
                        slist.erase(runningTask_, newQueue_.check_);
    auto slist2 = runnableQueue_.pop_allWithoutLock();
    if (pushRunningTask)
      runnableQueue_.pushWithoutLock(runningTask_);
    lock.unlock();

    slist2.append(std::move(slist));
    if (!slist2.empty())
      DebugPrint(dbg_scheduler, "Proc(%d).Stealed all = %d", id_,
                 (int)slist2.size());
    return slist2;
  }
}

Processer::SuspendEntry Processer::Suspend() {
  Task *tk = GetCurrentTask();
  assert(tk);
  assert(tk->proc_);
  return tk->proc_->SuspendBySelf(tk);
}

Processer::SuspendEntry Processer::Suspend(FastSteadyClock::duration dur) {
  FastSteadyClock::time_point tp = FastSteadyClock::now();
  tp += dur;
  return Suspend(tp);
}
Processer::SuspendEntry
Processer::Suspend(FastSteadyClock::time_point timepoint) {
  SuspendEntry entry = Suspend();
  Task *tk = GetCurrentTask();
  if (tk->isInTimer_) {
    tk->schedTimer_->join_unschedule(tk->suspendTimerId_);
    tk->schedTimer_ = nullptr;
  } else {
    tk->isInTimer_ = true;
  }

  tk->schedTimer_ = &GetCurrentScheduler()->GetTimer();
  tk->schedTimer_->schedule(tk->suspendTimerId_, timepoint,
                            [entry, tk]() mutable {
                              Processer::Wakeup(entry, [tk] {
                                tk->isInTimer_ = false;
                                tk->schedTimer_ = nullptr;
                              });
                            });
  return entry;
}

Processer::SuspendEntry Processer::SuspendBySelf(Task *tk) {
  assert(tk == runningTask_);
  assert(tk->state_ == TaskState::runnable);

  tk->state_ = TaskState::block;
  uint64_t id = ++TaskRefSuspendId(tk);

  std::unique_lock<TaskQueue::lock_t> lock(runnableQueue_.LockRef());
  runnableQueue_.eraseWithoutLock(runningTask_, false, false);

  DebugPrint(dbg_suspend, "tk(%s) Suspend.", tk->DebugInfo());
  waitQueue_.pushWithoutLock(runningTask_, false);
  return SuspendEntry{WeakPtr<Task>(tk), id};
}

bool Processer::IsExpire(SuspendEntry const &entry) {
  IncursivePtr<Task> tkPtr = entry.tk_.lock();
  if (!tkPtr)
    return true;
  if (entry.id_ != TaskRefSuspendId(tkPtr.get()))
    return true;
  return false;
}

bool Processer::Wakeup(SuspendEntry const &entry,
                       std::function<void()> const &functor) {
  IncursivePtr<Task> tkPtr = entry.tk_.lock();
  if (!tkPtr)
    return false;

  auto proc = tkPtr->proc_;
  return proc ? proc->WakeupBySelf(tkPtr, entry.id_, functor) : false;
}

bool Processer::WakeupBySelf(IncursivePtr<Task> const &tkPtr, uint64_t id,
                             std::function<void()> const &functor) {
  Task *tk = tkPtr.get();

  // 用CAS抢占本次挂起的唤醒权, 失败者不加任何锁直接返回.
  // 抢占成功后, 直到把tk放回runnableQueue_之前, 只有当前线程会访问tk的定时器字段.
  uint64_t expected = id;
  if (!TaskRefSuspendId(tk).compare_exchange_strong(expected, id + 1))
    return false;

  if (functor)
    functor();

  // join_unschedule会等待正在执行的定时器回调, 而该回调也会走到本函数,
  // 因此必须在获取队列锁之前调用, 否则与定时器线程形成ABBA死锁.
  if (tk->isInTimer_) {
    tk->isInTimer_ = false;
    tk->schedTimer_->join_unschedule(tk->suspendTimerId_);
    tk->schedTimer_ = nullptr;
  }

  std::unique_lock<TaskQueue::lock_t> lock(waitQueue_.LockRef());
  bool ret = waitQueue_.eraseWithoutLock(tk, false, false);
  (void)ret;
  assert(ret);
  size_t sizeAfterPush = runnableQueue_.pushWithoutLock(tk, false);
  DebugPrint(
      dbg_suspend,
      "tk(%s) Wakeup. tk->state_ = %s. is-in-proc(%d). sizeAfterPush=%lu",
      tk->DebugInfo(), GetTaskStateName(tk->state_),
      GetCurrentProcesser() == this, sizeAfterPush);
  if (sizeAfterPush == 1 && GetCurrentProcesser() != this) {
    lock.unlock();
    NotifyCondition();
  }
  return true;
}

} // namespace co
