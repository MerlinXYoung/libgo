#pragma once
#include "../common/anys.h"
#include "../common/config.h"
#include "../common/ts_queue.h"
#include "../context/context.h"
#include "../context/eh_globals.h"
#include "../debug/debugger.h"
#include "../routine_sync/timer.h"

namespace co {

enum class TaskState {
  runnable,
  block,
  done,
};

const char *GetTaskStateName(TaskState state);

typedef std::function<void()> TaskF;

struct TaskGroupKey {};
typedef Anys<TaskGroupKey> TaskAnys;

class Processer;

struct Task : public TSQueueHook,
              public SharedRefObject,
              public CoDebugger::DebuggerBase<Task> {
  TaskState state_ = TaskState::runnable;
  uint64_t id_;
  Processer *proc_ = nullptr;
  Context ctx_;
  EhGlobals ehGlobals_;
  TaskF fn_;
  std::exception_ptr eptr_; // 保存exception的指针
  TaskAnys anys_;
  void *extern_switcher_{nullptr};

  ::libgo::RoutineSyncTimer::TimerId suspendTimerId_;
  ::libgo::RoutineSyncTimer *schedTimer_ = nullptr;
  bool isInTimer_{false};

  uint64_t yieldCount_ = 0;

  atomic_t<uint64_t> suspendId_{0};

  Task(TaskF fn, std::size_t stack_size);
  ~Task();

  // 只在调度器栈上调用
  ALWAYS_INLINE void SwapIn(SchedulerContext &scheduler,
                            EhGlobals::ThreadState eh) {
    ehGlobals_.Swap(eh);
    ctx_.SwapIn(scheduler);
    ehGlobals_.Swap(eh);
  }
  // ALWAYS_INLINE void SwapTo(Task* other)
  //{
  //    ctx_.SwapTo(other->ctx_);
  //}
  ALWAYS_INLINE void SwapOut(SchedulerContext &scheduler) {
    ctx_.SwapOut(scheduler);
  }

  const char *DebugInfo();

private:
  void Run();

  static void FCONTEXT_CALL StaticRun(intptr_t vp);

  Task(Task const &) = delete;
  Task(Task &&) = delete;
  Task &operator=(Task const &) = delete;
  Task &operator=(Task &&) = delete;
};

#define TaskInitPtr reinterpret_cast<Task *>(0x1)
#define TaskRefDefine(type, name)                                              \
  ALWAYS_INLINE type &TaskRef##name(Task *tk) {                                \
    typedef type T;                                                            \
    static int idx = -1;                                                       \
    if (UNLIKELY(tk == TaskInitPtr)) {                                         \
      if (idx == -1)                                                           \
        idx = TaskAnys::Register<T>();                                         \
      static T ignore{};                                                       \
      return ignore;                                                           \
    }                                                                          \
    return tk->anys_.get<T>(idx);                                              \
  }

#define TaskRefInit(name)                                                      \
  do {                                                                         \
    TaskRef##name(TaskInitPtr);                                                \
  } while (0)

} // namespace co
