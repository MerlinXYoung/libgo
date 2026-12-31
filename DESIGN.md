# libgo 深度设计文档

> 分析对象：`/home/merlin/work/libgo`，MerlinXYoung fork @ commit `2a737fb`（上游 `yyzybb537/libgo`），版本 3.2.4，MIT。
> 关键结论标注源码位置（`文件:行号`），图中节点/消息名与实现一致；推断性风险在 §7 以「验证状态」单独标记，未复现条目不视为已确认缺陷。
> 本文只做分析与设计梳理，**不修改任何源码**；bug 与优化建议集中见 §7、§8。
> **2026-12-12 修复批次**：15 条已实测确认缺陷（H-01/02/03/04/05/06/08、M-01/05/06/07/13/14/15、L-02）与 `Mutex::try_lock_for` 编译错误已在分支 `fix/confirmed-defects` 修复，16 条「修复后契约」回归用例 3/3 轮通过、并在 pristine HEAD 上全部失败（反证矩阵见 `REVIEW/verify/RESULTS.md` §3）。§7 对应行的「验证状态」已改为**已修复**并附用例路径，逐条根因/改法见 `REVIEW/REPORT.md` 第 6 节。

---

## 目录

1. [项目定位与总览](#1-项目定位与总览)
2. [总体架构](#2-总体架构)
3. [核心调度子系统](#3-核心调度子系统)
4. [同步原语与 routine_sync 层](#4-同步原语与-routine_sync-层)
5. [网络 IO / Hook 子系统](#5-网络-io--hook-子系统)
6. [辅助子系统（定时器 / 池 / CLS / Defer / 调试）](#6-辅助子系统)
7. [潜在 Bug 与风险清单](#7-潜在-bug-与风险清单)
8. [优化建议与升级方向](#8-优化建议与升级方向)
9. [构建系统与文档一致性](#9-构建系统与文档一致性)
10. [附录：验证方式与测试覆盖](#10-附录验证方式与测试覆盖)

---

## 1. 项目定位与总览

libgo 是一个 **C++11 栈式协程（stackful coroutine）库**，主打「像写同步代码一样写异步网络程序」。它以 boost.context 的 fcontext 汇编为栈切换底座，通过 **系统调用 Hook（符号插入）** 把阻塞式 BSD socket 调用 transparently 改造成协程挂起，配合工作窃取调度器实现高并发。

核心特征：

| 维度 | 实现 |
|---|---|
| 协程模型 | 栈式协程，每个协程独占可配置栈（默认 1 MiB，`common/config.h:148`） |
| 栈切换 | vendored boost.context fcontext 汇编（`libgo_jump_fcontext` / `libgo_make_fcontext`） |
| 调度 | 每 OS 线程一个 `Processer`，N 个 Processer 工作窃取，`Scheduler` 统一纳管 |
| 阻塞改造 | 导出同名 C 符号覆盖 libc（read/write/poll/select/connect/sleep/...），`dlsym(RTLD_NEXT)` 或 glibc `__xxx` 弱符号解析真函数 |
| IO 事件 | 单例/多例 `Reactor`（Linux epoll / FreeBSD kqueue），ET 模式，独立线程 epoll_wait |
| 同步 | 两层：`sync/*` 用户别名 + `routine_sync/*` 泛型模板，经 `RoutineSwitcherI` 映射到协程挂起；核心是 futex 风格 `Rutex` |
| 定时器 | skiplist + 单一后台轮询线程（20ms 空转间隔，1ms 最小精度），非 timerfd |
| 生态 | 协程池 `AsyncCoroutinePool`、连接池 `ConnectionPool`、CLS、defer、调试器/监听器等 |

一句话概括设计哲学：**「用同步的表象承载异步的实质」**——用户代码看到的是阻塞 socket 与_mutex，库内部则把它们全部映射到「协程挂起 + 事件驱动唤醒」。

---

## 2. 总体架构

### 2.1 分层架构图

```mermaid
flowchart TB
    subgraph APP["用户应用层"]
        UC["用户协程代码<br/>go f; / co_sleep / co_chan / co_mutex"]
        TUT["tutorial/ 示例<br/>sample1-15"]
    end

    subgraph API["公开 API 层 (coroutine.h / syntax_helper.h)"]
        GO["go / go_stack / co_scheduler<br/>__go::operator-"]
        WRAP["co_chan / co_mutex / co_rwmutex<br/>co_condition_variable / co_cls / co_defer"]
        OPT["CoroutineOptions 单例<br/>栈大小/事件数/超时/异常处理"]
    end

    subgraph CORE["调度核心 (scheduler/ task/ context/)"]
        SCHED["Scheduler<br/>单例 + Processer 列表 + Timer"]
        PROC["Processer × N<br/>每线程一执行器/工作窃取"]
        TASK["Task<br/>状态机 + fcontext 栈"]
        CTX["Context (fcontext)<br/>栈分配/保护页/SwapIn-Out"]
    end

    subgraph SYNC["同步层 (sync/ + routine_sync/)"]
        RSYNC["Mutex / ConditionVariable<br/>SharedMutex / Channel"]
        RUTEX["Rutex (futex 风格)<br/>双检查等待 + ABBA 握手"]
        SWITCH["RoutineSwitcherI<br/>mark/sleep/wake"]
        SWITCHLIB["LibgoSwitcher<br/>→ Processer::Suspend/CoYield/Wakeup"]
    end

    subgraph NET["网络 IO 层 (netio/)"]
        HOOK["Hook 符号插入层<br/>read/write/poll/select/connect/sleep/close/fcntl"]
        HFH["HookHelper + FdContext<br/>fd→上下文映射/超时/非阻塞缓存"]
        REACTOR["Reactor (epoll/kqueue)<br/>ReactorElement 等待队列状态机"]
    end

    subgraph AUX["辅助子系统"]
        TIMER["CoTimer / RoutineSyncTimer<br/>skiplist + 轮询线程"]
        POOL["AsyncCoroutinePool / ConnectionPool"]
        CLS["CLS / Defer / Debugger / Listener"]
    end

    subgraph BASE["底座"]
        FC["boost.context fcontext 汇编<br/>(vendored)"]
        CLOCK["FastSteadyClock<br/>spinlock / anys / TSQueue"]
    end

    UC --> GO
    UC --> WRAP
    GO --> SCHED
    SCHED --> PROC
    PROC --> TASK
    TASK --> CTX
    WRAP --> RSYNC
    RSYNC --> RUTEX
    RUTEX --> SWITCH
    SWITCH --> SWITCHLIB
    SWITCHLIB --> PROC
    WRAP --> TIMER
    HOOK --> HFH
    HOOK --> PROC
    HFH --> REACTOR
    REACTOR --> PROC
    TIMER --> PROC
    POOL --> SCHED
    CTX --> FC
    PROC --> CLOCK
    REACTOR --> CLOCK
```

### 2.2 一次网络请求的完整数据流（架构视图）

```mermaid
flowchart LR
    A["用户协程<br/>read(fd, buf, n)"] --> B{"Hook read()<br/>是否协程/FdContext?"}
    B -->|否/非阻塞| C["真实 libc read()"]
    B -->|是| D["libgo_poll(fd, POLLIN)<br/>先非阻塞预探"]
    D --> E["Processer::Suspend()<br/>Task 移入 waitQueue"]
    E --> F["ReactorElement::Add()<br/>epoll_ctl ADD EPOLLIN|ET"]
    F --> G["StaticCoYield()<br/>OS 线程转去跑其他协程"]
    H["Reactor 线程<br/>epoll_wait(10ms)"] -->|EPOLLIN| I["FdContext::Trigger()<br/>写 revents + Wakeup"]
    I --> J["Processer::Wakeup()<br/>Task 移回 runnableQueue"]
    J --> K["协程恢复 → 真实 read()"]
```

---

## 3. 核心调度子系统

### 3.1 类图

```mermaid
classDiagram
    class Scheduler {
        -Deque_ProcesserPtr_ processers_
        -LFLock started_
        -atomic~uint32~ taskCount_
        -volatile uint32 lastActive_
        -TimerType timer_
        -int minThreadNumber_
        -int maxThreadNumber_
        -thread dispatchThread_
        -bool stop_
        +getInstance() Scheduler$
        +Create() Scheduler$
        +CreateTask(fn, opt) Task*
        +Start(min, max)
        +Stop()
        +goStart()
        +AddTask(tk)
        +DispatcherThread()
        +NewProcessThread()
        +DispatchBlocks()
        +LoadBalance()
        +GetTimer() TimerType*
        +IsExiting() bool
    }

    class Processer {
        -Scheduler* scheduler_
        -uint32 id_
        -volatile bool active_
        -Task* runningTask_
        -int addNewQuota_
        -uint64 markTick_
        -uint64 markSwitch_
        -uint64 switchCount_
        -TSQueue~Task,true~ runnableQueue_
        -TSQueue~Task,true~ waitQueue_
        -TSQueue~Task,true~ newQueue_
        -TSQueue~Task,false~ gcQueue_
        -ConditionVariable cv_
        +Process()
        +Suspend() SuspendEntry
        +Suspend(dur) SuspendEntry
        +Suspend(timepoint) SuspendEntry
        +Wakeup(entry, functor) bool
        +Steal(n) size_t
        +StealAll()
        +IsBlocking() bool
        +NotifyCondition()
    }

    class SuspendEntry {
        -WeakPtr~Task~ tk_
        -uint64 id_
        +IsExpire() bool
    }

    class Task {
        -TaskState state_
        -uint64 id_
        -Processer* proc_
        -Context ctx_
        -TaskF fn_
        -exception_ptr eptr_
        -TaskAnys anys_
        -LibgoSwitcher* extern_switcher_
        -uint64 suspendId_
        -bool isInTimer_
        +Run()
        +SwapIn()
        +SwapOut()
        +StaticRun()$
        +StaticCoYield()$
    }

    class Context {
        -char* stack_
        -size_t stackSize_
        -fcontext_t ctx_
        +SwapIn()
        +SwapOut()
        +SwapTo()
        +ProtectStack()
    }

    class LibgoSwitcher {
        -SuspendEntry entry_
        +mark()
        +sleep()
        +wake() bool
        +clsRef()
    }

    class RoutineSyncPolicy {
        +registerSwitchers(level)$
        +clsRef() RoutineSwitcherI*$
    }

    class ProcesserThread {
        <<OS 线程>>
    }

    Scheduler "1" *-- "*" Processer : 拥有
    Scheduler "1" --> "1..*" ProcesserThread : 启动
    Scheduler "1" --> "1" Timer : 持有
    Processer "1" --> "*" Task : 调度/侵入队列
    Processer "1" --> "1" SuspendEntry : 生成
    Task "1" --> "1" Context : 拥有
    Task "1" --> "1" LibgoSwitcher : 外挂
    LibgoSwitcher ..|> RoutineSyncPolicy : 注册
    LibgoSwitcher --> Processer : mark/sleep/wake 委托
    ProcesserThread --> Processer : 运行 Process()
```

### 3.2 关键机制

- **队列结构**（`scheduler/processer.cpp:14`）：`waitQueue_` 与 `runnableQueue_` 共享同一把锁（`waitQueue_.setLock(&runnableQueue_.LockRef())`）；`newQueue_` 独立锁；`gcQueue_` 用 `FakeLock`（单线程假设）。运行中的任务留在 `runnableQueue_` 中，不出队；通常在队首，被 `Steal` 放回后可能在队尾，因此不能依赖它的位置。
- **工作窃取**（`processer.cpp:238-294`）：`Steal(n)` 先偷 `newQueue_` 尾部，不足则锁住 `runnableQueue_` 用 `check_` 代际戳取出 `runningTask_` 后摘尾部，再把它放回队尾；`StealAll()` 即 `Steal(0)`。dispatcher 每 1ms（`dispatcher_thread_cycle_us` 默认 1000µs）醒来收集活跃/阻塞表，把任务从重 P 迁给轻 P，并在全阻塞时扩容线程。
- **引用计数**（`util.h:35-295`）：强引用 `reference_` + 弱引用 `weak_`，队列增删严格配平；`SuspendEntry` 用弱引用 + 代际 id，唤醒时 `weak.lock()` + `id == TaskRefSuspendId(tk)` 双校验（`processer.cpp:370-376`），保证「一次挂起只被唤醒一次」，且失效的 entry 是安全的。
- **栈切换**：`jump_x86_64_sysv_elf_gas.S:38-95` 通过 `jmp *%r8` 间接跳转（非 call），两个汇编文件均无 `.cfi_*` 元数据 → C++ 异常不能跨越协程栈帧展开（原 H-05）。**本批次已修复**：`Task::Run()` 改为**无条件** try/catch，异常在协程栈内捕获后写入 `Task::eptr_`，由 `Processer::Process()` 在 done 分支、即调度器栈上 `rethrow_exception`，异常以原类型穿出 `Scheduler::Start()`，不再跨越 fcontext（回归 `REVIEW/verify/h05.cpp`，见 §3.3 时序图）。`finish` 入口在协程函数自然返回时会 `_exit` 整个进程，所以 `Task::Run()` 必须以 `StaticCoYield()` 结束（`task.cpp:73-74`）。
- **C++ 异常状态**：运行时按线程保存正在处理的异常链和未捕获计数（`__cxa_get_globals`）。每个 `Task` 各存一份（`context/eh_globals.h`），由调度器在 `SwapIn` 前后交换，因此可以在 `catch` 块中或栈展开期间挂起。两边都为空时（绝大多数切换）只读不写，避免写入再读回的数据依赖拖慢切换。Windows 尚未实现。回归 `test/gtest_unit/exception_switch.cpp`。
- **调度器上下文**：协程切出时返回的位置存放在 `Processer::schedulerContext_`，不使用线程局部变量。协程让出后可能在另一个线程恢复，而编译器会缓存线程局部变量的地址；`Processer::GetCurrentProcesser()` 因同样的原因不能内联。回归 `test/gtest_unit/yield_migrate.cpp`。
- **让出后的顺序**：`co_yield` 的协程由 `TSQueue::moveToBackWithoutLock` 移到就绪队列末尾，与新加入的协程轮流执行。每次切换都从队首取下一个协程，而不是沿着当前协程的 `next` 继续：`Steal` 会把正在执行的协程放回队尾，排到它前面的协程否则会一直得不到执行（回归 `test/gtest_unit/new_task_starvation.cpp`）。
- **调度公平性**：`co_yield` 的协程回到可运行队列末尾；每轮循环以及每 64 次切换取一次 `newQueue_`。原先只在可运行队列走空时才取，持续有协程被唤醒时，新建的和被偷来的协程得不到执行。回归 `test/gtest_unit/new_task_starvation.cpp`。
- **使用方的编译选项**：Linux 上，在协程中访问 `errno` 的 C++ 代码必须以 `-D__const__=__unused__` 编译（本库自身也是如此）。否则编译器会在函数内缓存 `errno` 的地址，协程换线程恢复后读写的是旧线程的 `errno`；`pthread_self()` 同理。
- **跨线程读取的计数**：队列长度、切换次数等由单一线程或在锁内修改、其他线程读取近似值的变量使用 `RelaxedAtomic`（`common/relaxed_atomic.h`），以“读出再写回”实现，不引入原子读改写的开销。
- **移动语义**：`go` 的临时闭包一路移动到 `Task`；具名对象按 `const&` 拷贝。channel 的右值写入全程不拷贝，支持只能移动的类型；写入失败时参数保持不变。

### 3.3 协程生命周期时序图

```mermaid
sequenceDiagram
    autonumber
    participant U as 用户线程
    participant S as Scheduler
    participant P as Processer(线程)
    participant T as Task/Context
    participant D as Dispatcher线程

    U->>S: go f  (__go::operator- → CreateTask)
    S->>T: new Task + Context(malloc栈 + make_fcontext)
    S->>P: AddTask → newQueue_.push (+1 ref)
    S->>P: Start(min,max) 启动 min-1 线程 + dispatcher
    P->>P: Process() 主循环
    P->>P: AddNewTasks: newQueue → runnableQueue
    P->>T: SwapIn → jump_fcontext → StaticRun → Run() → fn_()
    alt fn_ 正常执行完成
        T->>P: state_=done + StaticCoYield (SwapOut)
        P->>P: erase(-1ref) + gcQueue_.push(+1ref)
        P->>P: GC 双减 → ref=0 → DeleteTask → free 栈
    else fn_ 抛出异常 (H-05 已修复)
        T->>T: Task::Run() catch(...) → eptr_=current_exception, fn_=TaskF
        T->>P: state_=done + StaticCoYield (SwapOut)
        P->>P: done 分支: erase(-1ref) + gcQueue_.push(+1ref)
        P->>P: rethrow_exception(eptr_) 于调度器栈
        Note over U,P: 异常以原类型传至 Scheduler::Start() 调用方，不再跨越 fcontext
    else fn_ 中挂起 (IO/timer/mutex)
        T->>P: Suspend() → state_=block, ++suspendId, runnable→waitQueue
        T->>P: StaticCoYield (SwapOut)
        P->>P: 继续调度其他 Task
        Note over D: IO 事件 / 定时器到期 / 锁释放
        D->>P: Wakeup(SuspendEntry) → 校验弱引用+代际
        P->>P: waitQueue.erase → runnableQueue.push (+Notify)
        P->>T: SwapIn 恢复，从 suspend 点继续
    end
    U->>S: Stop() → stop_=true, notify P, timer_->stop, join dispatcher
    Note over P: P 在下次 !IsStop() 检查时退出 (processer 线程未 join)
```

### 3.4 Task 状态机

```mermaid
stateDiagram-v2
    [*] --> runnable : CreateTask + AddTask
    runnable --> runnable : SwapIn→yield→重新排队
    runnable --> block : Suspend()/IO/timer/mutex
    block --> runnable : Wakeup(entry) 代际校验通过
    runnable --> done : fn_() 返回 / 抛异常被 Task::Run 捕获
    done --> [*] : GC → DeleteTask → 释放栈
    note right of block
        SuspendEntry = WeakPtr<Task> + id
        唤醒时双重校验防止 ABA/重复唤醒
    end note
    note right of done
        异常路径: eptr_ 非空 → Process() 在调度器栈 rethrow
    end note
```

---

## 4. 同步原语与 routine_sync 层

### 4.1 双层设计类图

```mermaid
classDiagram
    class RoutineSwitcherI {
        <<interface>>
        +mark()*
        +sleep()*
        +wake() bool*
        +clsRef()*
    }

    class LibgoSwitcher {
        -SuspendEntry entry_
        +mark()
        +sleep()
        +wake() bool
        +clsRef()
    }
    class PThreadSwitcher {
        -mutex mtx_
        -condition_variable cv_
        +mark()
        +sleep()
        +wake() bool
    }
    RoutineSwitcherI <|.. LibgoSwitcher
    RoutineSwitcherI <|.. PThreadSwitcher

    class Mutex {
        -Rutex~unsigned~ rutex_
        +lock()
        +try_lock() bool
        +unlock()
        +lock(abstime) bool
        +requeue_in_lock(src)
    }
    class ConditionVariable {
        -Rutex~unsigned~ rutex_
        +notify_one()
        +notify_all()
        +wait(lock)
        +wait_until(lock, tp)
        +fast_notify_all(lock)
    }
    class SharedMutex {
        -atomic~uint64~ word_
        -Rutex~uint64,true~ readers_
        -Rutex~uint64~ writers_
        +lock()
        +lock_shared()
        +unlock()
        +unlock_shared()
        +try_lock() bool
        +try_lock_shared() bool
    }
    class Channel~T~ {
        -Mutex mtx_
        -ConditionVariable pushCv_
        -ConditionVariable popCv_
        -deque~T~ q_
        +push()
        +pop()
        +try_push()
        +try_pop()
        +close()
    }
    class Rutex~IntValueType,Reference~ {
        -LinkedList waiters_
        -mutex mtx_
        +wait(expect)
        +wait_until(expect, abstime)
        +notify_one()
        +notify_all()
        +requeue(other)
    }
    class RutexWaiter {
        -atomic_RutexBasePtr_ owner_
        -mutex wakeMtx_
        -SuspendEntry entry_
        +mark()
        +sleep(abstime)
        +wake()
        +join()
    }
    class RoutineSyncTimerT {
        -LinkedSkipList container_
        -thread runner_
        +schedule(id, tp, fn)
        +join_unschedule(id) bool
        +run()
    }
    class FuncWrapper {
        -atomic_bool canceled_
        -bool done_
        +set(fn)
        +invoke() bool
        +cancel()
    }

    Mutex --> Rutex : 等待委托
    ConditionVariable --> Rutex : 等待委托
    SharedMutex --> Rutex : 读写等待队列
    Channel --> Mutex
    Channel --> ConditionVariable
    Rutex "1" *-- "*" RutexWaiter : 等待者链表
    RutexWaiter --> RoutineSwitcherI : mark/sleep/wake
    RutexWaiter --> RoutineSyncTimerT : 超时注册
    RoutineSyncTimerT "1" *-- "*" FuncWrapper : skiplist 节点
```

### 4.2 「协程感知阻塞」的核心协议

关键点：`Mutex::lock()` 的最终阻塞路径落到 `Rutex::wait_until()`（`routine_sync/rutex.h:194-278`），其流程是：

1. **双重检查**：先在 `mtx_` 外 relaxed 读值（`:197`），不符则进入 `mtx_` 内再读一次并注册 `RutexWaiter`（`:225-249`）——关闭经典 lost-wakeup 窗口。
2. **挂起协程**：`rw.mark()` → `LibgoSwitcher::mark()` → `Processer::Suspend()`（Task 进入 block 队列，拿到 `SuspendEntry`）；`rw.sleep()` → `StaticCoYield()` 让出栈；OS 线程继续跑别的协程。
3. **唤醒**：通知方 `rutex_.notify_one()` 经 `switcher_->wake()` → `Processer::Wakeup(entry)` 把 Task 移回 runnable。
4. **ABBA 握手**：notifier 先拿 `rw->wakeMtx_` 再摘链；waiter 的 `join()` 先置 `waked_`、摘链、再阻塞在 `wakeMtx_` 上，保证 `state_` 在 waiter 读取前已就绪（`rutex.h:136-159, 289-305`）。
5. **超时**：`RutexWaiter::sleep()` 在定时器上注册 `wake_by_timer`，与常规通知以“谁成功摘链谁负责唤醒”仲裁。原先定时器先 `try_lock(wakeMtx_)` 再摘链，两者同时发生时都会放弃唤醒，等待者永久挂起（已修复，回归 `test/gtest_unit/rutex_timeout.cpp`）。

`mark/sleep/wake` 三段式接口刻意允许 `mark→wake→sleep` 与 `mark→sleep→wake` 两种时序（`switcher.h:21-51` 注释），这是协议正确性的关键契约。

### 4.3 同步层 bug 摘要（详见 §7）

> 2026-12-12 修复批次：M-05 / M-06 / M-07 已修复（回归用例 `REVIEW/verify/m05.cpp`、`m06.cpp`、`m07.cpp`），H-09/H-10 仍为实测未复现，M-04 仍 Inconclusive；修复要点见 §7 状态列与 `REVIEW/REPORT.md` 第 6 节。

- **H-09（实测未复现 / Refuted）**：`Mutex::lock_contended()` 超时返回（`:103-105`）确不恢复 word，但 owner 的 `unlock()` 用 `whole.exchange(0)`（`mutex.h:50`）无条件清零整字，覆盖了超时残留的 CONTENDED；2 次直跑 + 30 轮 pthread 压力 + 协程上下文均 0 失败，后续 `try_lock()=1`。原「`locked=1` 无主 → 永久死锁」结论在本机实测不成立。
- **H-10（实测未复现 / Refuted）**：`SharedMutex::lock()` 超时（`:275-281`）确遗留 `write_wait=1`，但 `SharedMutex::notify()` 在 `notify_one()==false`（无等待写者）分支清 `write_wait=0` 并置 `locked=0`（`shared_mutex.h:421-425`），抵消残留；读者 `try_lock_shared()=1`，30 轮压力 0 失败。原「读者永久饿死」结论在本机实测不成立。
- **M-04（Inconclusive）**：`SharedMutex` 阻塞路径 CAS 成功只用 `memory_order_release`（`:235,309`），缺 acquire；x86-TSO 不可判定。**M-06（已实测确认，本批次已修复）**：`try_lock_shared()` 原不检查 `write_wait`（`:121-134`），写者排队时读者仍可进入；修复后快速路径条件补 `write_wait` 与 `locked >= 0x7fffffff` 上溢保护，与 `lock_shared()` 完全一致（回归 `REVIEW/verify/m06.cpp`）。

---

## 5. 网络 IO / Hook 子系统

### 5.1 类图

```mermaid
classDiagram
    class HookHelper {
        -unordered_map~int,FdSlotPtr~ buckets[1024]
        +getInstance() HookHelper$
        +OnCreate(fd)
        +OnDup(from, to)
        +OnClose(fd)
        +OnCloseRange(first, last)
        +GetFdContext(fd) FdContextPtr
        +Insert(fd, ctx)
    }
    class FdSlot {
        -LFLock lock_
        -FdContextPtr ctx_
    }
    class FdContext {
        -int fd_
        -eFdType fdType_
        -SocketAttribute sockAttr_
        -bool isNonBlocking_
        -int tcpConnectTimeout_
        -long recvTimeout_
        -long sendTimeout_
        +IsTcpSocket() bool
        +IsNonBlocking() bool
        +SetNonBlocking(bool)
        +GetSocketTimeoutMicroSeconds() long
        +Clone() FdContextPtr
        +OnClose()
    }
    class NonBlockingGuard {
        -int fd_
        +NonBlockingGuard(fd)
        +~NonBlockingGuard()
    }
    class ReactorElement {
        -int fd_
        -int event_
        -mutex mtx_
        -EntryList in_
        -EntryList out_
        -EntryList inAndOut_
        -EntryList err_
        +Add(fd, events, entry) bool
        +Trigger(reactor, revents)
        +OnClose()
    }
    class Entry {
        -SuspendEntry suspendEntry_
        -shared_ptr~short~ revents_
        -size_t idx_
    }
    class Reactor {
        -vector_ReactorPtr_ sReactors_
        +Select(fd) Reactor$
        +Add(fd, events, entry) bool
        +InitializeReactorCount(n)
    }
    class EpollReactor {
        -int epfd_
        +AddEvent(fd, delta, full)
        +DelEvent(fd, delta, full)
        +Run()
    }
    class KqueueReactor {
        -int kqfd_
        +AddEvent()
        +DelEvent()
        +Run()
    }
    class Processer {
        +Suspend() SuspendEntry
        +Suspend(dur) SuspendEntry
        +Wakeup(entry) bool
        +StaticCoYield()$
    }

    HookHelper "1" *-- "*" FdSlot : 桶数组
    FdSlot "1" --> "1" FdContext : 持 shared_ptr
    FdContext --|> ReactorElement : 继承
    ReactorElement "1" *-- "*" Entry : 四类等待链表
    Entry "1" --> "1" Processer : SuspendEntry 唤醒
    Reactor "1" *-- "*" EpollReactor
    Reactor "1" *-- "*" KqueueReactor
    Reactor --> HookHelper : 事件到来时 GetFdContext(fd)
    EpollReactor ..|> Reactor
    KqueueReactor ..|> Reactor
    NonBlockingGuard ..> FdContext : 临时切换非阻塞
```

### 5.2 Hook 安装机制

```mermaid
flowchart TB
    A["任意 Hook 入口<br/>read / connect / poll ..."] --> B{"read_f<br/>已解析?"}
    B -->|否| C["initHook() → doInitHook()"]
    C --> D{"dlsym(RTLD_NEXT, connect)<br/>成功?"}
    D -->|是| E["机制A: 动态 Hook<br/>全部 &lt;fn&gt;_f = dlsym(RTLD_NEXT)"]
    D -->|否| F["机制B: 静态 Hook<br/>&lt;fn&gt;_f = &__read / &__libc_poll ...<br/>(weak 符号 + static_hook.cpp 强制链接)"]
    E --> G{必需符号齐全?}
    F --> G
    G -->|否| H["exit(1): Hook syscall failed.<br/>Please don't remove libc.a when static-link."]
    G -->|是| I["解析完成，进入实际 Hook 逻辑"]
    B -->|是| I
```

### 5.3 阻塞 `read()` 遇到 EAGAIN 的时序图（核心路径）

```mermaid
sequenceDiagram
    autonumber
    participant C as 用户协程
    participant H as Hook read()
    participant R as read_write_mode
    participant P as Processer
    participant F as FdContext/ReactorElement
    participant E as Reactor线程(epoll)

    C->>H: read(fd, buf, n)
    H->>H: initHook() 惰性解析真函数
    H->>R: read_write_mode(fd, read_f, POLLIN, SO_RCVTIMEO)
    R->>R: GetCurrentTask / GetFdContext
    alt 非协程 or 无 FdContext or 已非阻塞
        R->>R: 直接 read_f(fd,...) 返回
    else 协程 + 阻塞 fd
        R->>R: socketTimeout→pollTimeout (无超时=-1)
        R->>R: libgo_poll(fd, POLLIN, -1, precheck=true)
        R->>R: poll_f(fds,1,0) 非阻塞预探 → 无数据
        R->>P: Suspend() → 生成 SuspendEntry
        R->>F: Reactor::Select(fd).Add(fd, POLLIN, Entry)
        F->>E: epoll_ctl(ADD, EPOLLIN|EPOLLET)
        R->>P: StaticCoYield() → 让出执行权
        Note over C: 协程挂起在 waitQueue，OS 线程跑别的协程
        E->>E: epoll_wait(10ms) → EPOLLIN
        E->>F: FdContext::Trigger(POLLIN)
        F->>F: 写 revents_[0]=POLLIN (持 fd mutex)
        F->>P: Wakeup(SuspendEntry) → runnableQueue
        P->>C: 协程恢复，libgo_poll 返回 n=1
        C->>R: triggers>0 → 调用真 read_f(fd, buf, n)
        alt read 返回 -1/EINTR
            R->>R: retry_intr_fn 重试
        else 数据读到 / 竞态 EAGAIN
            R->>C: 返回字节数 / EAGAIN
        end
    end
```

### 5.4 设计要点与风险摘要

- **Hook 的双重机制**：动态 `dlsym` 与静态 glibc `__xxx` 弱符号并存，任一必需符号缺失就 `exit(1)`（`hook.cpp:1244-1261`）。静态Hook 文件 `static_hook.cpp` 刻意 `#undef ENABLE_HOOK` 只做强制链接。
- **epoll 未被 Hook**：`epoll_wait` 的 hook 主体仍被注释（`hook.cpp:1069-1077`），只保留 `libgo_epoll_wait()` 作为可选 API；**本批次已修复**其 timeout 语义（无 FdContext 时走真实阻塞 `epoll_wait(timeout)`；协程路径去掉无意义的 `POLLOUT` 订阅、`timeout==0` 直接透传；回归 `REVIEW/verify/m15.cpp`，§7 M-15）。
- **阻塞 fd 上的读写（已重写）**：内核 fd 保持阻塞模式，协程中以 `MSG_DONTWAIT`（socket）或“锁内 `poll(0)` 后调用”（管道、`accept`）尝试，遇到 `EAGAIN` 才挂起，唤醒后重试；流式写入循环到写完，期间持有按到达顺序交接的 `WriteLock`。每次继续之前确认 fd 仍是原来的对象，已关闭则返回 `EBADF`。原先“等到就绪后直接调用”会在缓冲区不足、多个等待者或 fd 被复用时阻塞整个调度线程。
  - **仍可能阻塞调度线程**：设置了 `SO_RCVLOWAT` 的流式接收；`MSG_WAITALL` 与 `MSG_PEEK`、控制消息缓冲区或 `SO_PASSCRED` 同时使用；流式发送附带 `SCM_RIGHTS` 以外的控制消息或使用 `MSG_ZEROCOPY`。这些用法的语义无法在用户态准确重现，交由内核完成。
  - **与内核的差异**：`MSG_WAITALL` 不在带外数据标记和 `SCM_RIGHTS` 边界处停下；unix socket 写入挂起时，`shutdown` 最多约 100ms 后才被发现。
- **poll 误报可读（已修复）**：`poll` 超时后等待者失效，但 fd 仍登记在 epoll 中。若数据恰在此时到达，reactor 线程取走事件后、调用 `Trigger` 之前，协程可能已读完数据并加入下一次等待，随即被这个旧事件唤醒。原先直接返回可读，“先 `poll(超时)` 再阻塞 `read`”的调用者会无限期挂起，超时失去作用。现在被唤醒后用 `poll(0)` 重新确认，确无事件则按剩余时间继续等待（回归 `test/gtest_unit/hook/poll_spurious.cpp`）。
- **hook 符号必须导出**：以 `-fvisibility=hidden` 编译（xmake release 默认如此）时，若不导出，动态库（libpq、hiredis 等）的调用会绕过 hook 且没有提示。`hook.cpp` 用 `#pragma GCC visibility` 固定导出。
- **风险现状（2026-12-12 修复批次后）**：已修复 `fcntl(F_DUPFD/F_DUPFD_CLOEXEC)` 源 fd（H-04）、connect 改查 `SO_ERROR` 区分 `ECONNREFUSED`（H-08）、`libgo_poll` 全无效 fd 的返回值/errno（M-14）与 `libgo_epoll_wait` timeout（M-15），并新增可 hook 的 `close_range()` 清理（M-13，裸 `syscall(SYS_close*)` 仍属文档化限制）。**仍存在**：fd 以「号码」为身份、无代际标记的 close/复用 ABA（H-07，Inconclusive）；Windows 选择器 `Interrupter::reset()` 死循环（H-11，Windows-only）。

---

## 6. 辅助子系统

### 6.1 定时器

```mermaid
flowchart LR
    A["ExpireAt(tp, cb)"] --> B["FuncWrapper.set(cb)<br/>canceled_=false, done_=false"]
    B --> C["LinkedSkipList 插入<br/>key=time_point (O(log n))"]
    D["后台 run() 线程<br/>cv_.wait_for(min(1ms, delta))<br/>空表 20ms"] --> E{"front() 到期?"}
    E -->|是| F["摘节点 + 释放锁后 invoke()"]
    E -->|否| D
    F --> G["cb() (异常被吞)"]
    H["TimerId::StopTimer()"] --> I["join_unschedule():<br/>cancel() 置 canceled_=true<br/>+ 持节点锁摘除"]
```

- `CoTimer` 只是 `RoutineSyncTimerT<libgo::Mutex, libgo::ConditionVariable>` 的包装；`Initialize()` 用 `go` 把 `run()` 作为协程跑在 scheduler 上（`timer.cpp:9`），也可经 `UseAloneTimerThread` 用独立线程。
- **已确认 bug H-01（本批次已修复）**：原 `FuncWrapper::cancel()` 写的是 `canceled_.store(false)`（`routine_sync/timer.h:58`），而 `invoke()` 检查 `if (canceled_.load()) return false`（`:48`）——取消标志永远为 false，取消逻辑是死代码。修复：`cancel()` 改为 `canceled_.store(true)`（release），`set()` 仍会重新置 `false` 以复用 `TimerId`；已排定回调不再执行，`join_unschedule()` 在到期前撤除（回归 `REVIEW/verify/h01.cpp`）。
- **poll 超时与 fd 就绪并发时死锁（已修复，上游 issue #302）**：原 `Processer::WakeupBySelf()` 持等待队列锁调用 `join_unschedule()`（等待回调锁），而定时器线程持回调锁进入 `WakeupBySelf()` 等待队列锁，形成 ABBA，此后所有等待 fd 的协程都不再被唤醒。修复：先用 CAS 抢占 `suspendId_`，失败者不加锁直接返回；获胜者先撤销定时器，再获取队列锁（回归 `test/gtest_unit/timer_race.cpp`）。
- **`ExpireAt` 节点永久泄漏（已修复）**：原闭包捕获 `TimerIdImpl`，又存放在其内部，自引用成环。现由 `schedule()` 的可选参数 `owner` 在触发或取消之前持有节点，之后释放节点与用户闭包；`~CoTimer` 同步清理未触发的任务。`StopTimer()` 返回后，已触发的闭包也已析构完成；允许在自身回调或自身闭包的析构函数中调用 `StopTimer()`，此时不等待。

### 6.2 协程池与连接池

- `AsyncCoroutinePool`（`pool/async_coroutine_pool.h`）：`Create/InitCoroutinePool/Start(min,max)/Post(...)`，单一全局 `Channel<PoolTask>` 队列 + 预生成worker协程 + 轮询分发的 `CallbackPoint` 数组。
  - **已确认 bug M-01（本批次已修复）**：原无 `Stop()`（析构空实现，Start 起的 detached 线程和 scheduler 从不回收）。修复：新增幂等 `Stop()` + `IsStopped()`，析构公开并调用 `Stop()`；调度线程改为可 join 并 `scheduler_->Stop()`（scheduler 归 atexit ExitList 所有，不 delete），worker 改用 `pop_for(10ms)` 轮询 + 停止标志（因 `Channel::close()` 只唤醒一个等待者），`points_` 由析构释放；回归 `REVIEW/verify/m01.cpp`（停止后线程数回到 baseline）。`AddCallbackPoint` 先占位后 CAS 发布存在乱序发布窗口（M-02，仍为静态分析项）。
- `ConnectionPool`（`pool/connection_pool.h`，header-only）：空闲连接放有界 Channel，返回的 `shared_ptr` 自定义 deleter 把连接还池。
  - **已确认 bug H-02（本批次已修复）**：原注释说 `maxConnection=0` 表示不限（`:21`），但 `CreateOne()` 用 `if (++count_ > maxConnection_)`，默认 0 时 `1>0` 恒真 → 默认构造的池永远创建不出连接。修复：`maxConnection_==0` 时完全跳过上限判断，非 0 路径改为 `fetch_add` 后超限回退，`count_` 增减配平；同时把 `maxIdleConnection==0`（不限）映射为 `SIZE_MAX`，避免 `Channel(0)` 的会合语义让归还连接被立即销毁（回归 `REVIEW/verify/h02.cpp`）。
  - **H-06（本批次已修复）**：原 deleter 捕获裸 `this`（`:167-178`），`ConnectionPtr` 比池活得久则 UAF。修复：引入 `shared_ptr<State>` 承载 `channel_/deleter_/count_/stopped_`，deleter 捕获状态而非池对象；析构先 `Shutdown()` 再 drain 空闲连接（回归 `REVIEW/verify/h06.cpp`，ASan 反证 HEAD UAF @ `channel.h:663`）。

### 6.3 CLS / Defer / 调试

- **CLS**（`cls/co_local_storage.h`）：`CLS(type,...)` 宏以函数内 static 变量地址为 key，值存入当前 Task 的 `anys_`（`TaskRefClsMap`），无协程时回退 thread_local `CLSMap`。销毁顺序为 unordered_map 迭代顺序，无保证。
- **Defer**（`defer/defer.h`）：`co_defer fn;` 靠局部对象析构执行回调，`co_last_defer()` 用「最后一个 defer」单槽（协程内 CLS、线程内 TLS）。
  - **M-07（本批次已修复）**：原 `__defer::operator=` 缺 `return *this`（`:34-40`）→ UB；析构中回调无 try/catch → 抛异常时 `std::terminate`。修复：补 `return *this`，析构标 `noexcept` 并用 `try/catch(...)` 吞掉回调异常（正常回调仍执行）；外层 defer 先于内层销毁时 `GetLastDefer()` 悬空一项仍为静态风险，未在本批次改动（回归 `REVIEW/verify/m07.cpp`）。
- **Debugger/Listener**（`debug/`）：`CoDebugger` 按 (TaskState, SourceLocation) 聚合统计；`Listener::TaskListener` 提供生命周期回调，但全局裸指针无同步（M-08）。`co_debugger` 宏实际被注释（`coroutine.h:76-77`），文档仍引用。

---

## 7. 潜在 Bug 与风险清单

> 严重度定义：**高**=数据损坏/崩溃/死锁/接口语义完全失效；**中**=特定并发或平台下出错、资源泄漏、未定义行为；**低**=文档漂移、死代码、诊断性竞争。
> 验证状态（2026-12-12 已按本机实测更新，详见 `REVIEW/REPORT.md` 与各 `REVIEW/*/RESULTS.md`）：**已修复**=本批次（分支 `fix/confirmed-defects`）已修复并通过 `REVIEW/verify/<id>.cpp`「修复后契约」用例（16/16 ×3 轮全通过，同一用例在 pristine HEAD 上全部失败，见 `REVIEW/verify/RESULTS.md` §3）；**已实测确认**=独立 reproducer/ASan/TSan 运行证据证明（未在本批次修复者保持此状态）；**未复现 / Refuted**=reproducer 反证原结论不成立（H-09/H-10）；**Inconclusive**=本机不可判定（H-07 跨唤醒、M-04 弱内存序）；**部分确认**=部分子结论实测成立、其余未复现（H-12）；**Not-applicable-on-Linux**=Windows-only 路径；**静态分析 / 待复现**=仅源码推断、未实测，不视为已确认缺陷。旧标注「已复核」=源码逐行确认结论本身（含 §10.2 回归用例设计）。M-20 为本批次新确认并修复的编译错误（原表未列，新增行）。

### 7.1 高风险（High）

| 编号 | 位置 | 问题与机制 | 影响 | 验证状态（实测，见 REVIEW/REPORT.md） |
|---|---|---|---|---|
| **H-01** | `libgo/routine_sync/timer.h:58` | `cancel()` 写 `canceled_.store(false)`，而 `invoke()` 检查 `canceled_.load()` 为真才跳过 → 取消标志永远为 false，取消是死代码；与 TODO 中「已改进 cancel」的声明矛盾 | 定时器取消无效，已弹出的回调照常执行；超时/重试/清理语义被破坏 | 已实测确认（`h01_timer_cancel`：invoke=1 calls=1）；**已修复**（回归用例 `REVIEW/verify/h01.cpp`） |
| **H-02** | `libgo/pool/connection_pool.h:21,142` | 文档称 `maxConnection=0` 为不限，但 `if (++count_ > maxConnection_)` 在默认 0 时恒真 | 默认构造的连接池永远无法建立连接 | 已实测确认（`h02_default_pool`：factory_calls=0）；**已修复**（回归用例 `REVIEW/verify/h02.cpp`） |
| **H-03** | `libgo/common/config.cpp:126-141` | `Format()`/`P()` 用固定 `char buf[4096]`；`Format` 在 `len>=4096` 时 `std::string(buf,len)` 越界读，`P` 在 `len>=4095` 时 `buf[len+1]='\0'` 越界写。是否可达可控输入见下方说明 | 越界读/写可能造成信息泄露、崩溃或内存破坏；能否升级为 RCE 取决于可控输入与暴露面，需 PoC 验证 | 已实测确认越界（`h03_config_oob` ASan READ/WRITE）；**已修复**（两遍 `vsnprintf` 按需分配，回归用例 `REVIEW/verify/h03.cpp`）；RCE 可升级性仍待 PoC |
| **H-04** | `libgo/netio/unix/hook.cpp:882-888` | `fcntl(F_DUPFD)` 分支：`int fd = va_arg(va,int)` 取得的是**最小 fd**而非源 fd，却 `OnDup(fd, newfd)` | 复制出的 fd 无正确 FdContext → 后续 read 走真实阻塞 Syscall，冻结调度线程；或继承错误 socket 属性 | 已实测确认（`repro_h04_fcntl_dupfd`：dup fd 6 无 FdContext；hang exit 124）；**已修复**（`F_DUPFD`/`F_DUPFD_CLOEXEC` 按源 fd 克隆 context，回归用例 `REVIEW/verify/h04.cpp`） |
| **H-05** | `libgo/task/task.h:34`, `task.cpp:48-64`, `processer.cpp:160-163`, `jump_*.S` | 重抛分支**确实存在**，但由于 `eptr_` 从未被写入，该分支实际不可达（不能把「分支存在」等同于「异常语义已实现」）。catch 只存局部 `eptr` 记日志/通知 listener；默认 `immedaitely_throw` 无 try/catch，异常跨越无 `.cfi_*` 的 fcontext 汇编 = UB/terminate | 协程内异常导致未定义行为或进程终止，异常语义失效 | 已实测确认（`h05_exception`：throw → terminate exit 134；无异常对照 exit 0）；**已修复**（`Task::Run()` 无条件 try/catch → `eptr_` → 调度器栈重抛，回归用例 `REVIEW/verify/h05.cpp`） |
| **H-06** | `libgo/pool/connection_pool.h:167-178` | 返回的连接 `shared_ptr` 自定义 deleter 捕获裸 `this`；`~ConnectionPool` 只清空闲连接 | 连接对象比池活得久时 UAF | 已实测确认（`h06_pool_uaf` ASan heap-use-after-free in `Put`）；**已修复**（`shared_ptr<State>` 承载 channel/deleter/count，回归用例 `REVIEW/verify/h06.cpp`） |
| **H-07** | `hook_helper.cpp:29-39,74-92`, `epoll_reactor.cpp:90-97`, `reactor_element.cpp:16-105` | fd 以「号码」为身份，**无代际标记**；`OnClose`/`Insert` 在释放锁后才调用旧 context 的 `OnClose()`，事件投递时按 fd 现查 context | close→复用 ABA：陈旧事件唤醒新 context 的等待者、错误修改新 fd 的 epoll 掩码 → 丢失/虚假唤醒、协程挂死（服务器高频 close/open 场景） | **Inconclusive**（`repro_h07_fd_aba` 300 轮：stale_ctx=300/reused=300/spurious_POLLIN=0；前置条件已确认，跨唤醒未复现） |
| **H-08** | `libgo/netio/unix/hook.cpp:366-370` | 阻塞 connect：`triggers<=0 \|\| pfd.revents != POLLOUT` 一律 `errno=ETIMEDOUT`；`POLLERR\|POLLHUP`（如 ECONNREFUSED）被误判，跳过 `SO_ERROR` 查询 | 所有 TCP 连接失败都上报 ETIMEDOUT，破坏依赖 errno 区分的重试逻辑 | 已实测确认（`repro_h08_connect_etimedout`：errno=110 ETIMEDOUT）；**已修复**（`triggers==0` 才 ETIMEDOUT，其余查 `SO_ERROR`，`POLLNVAL→EBADF`，回归用例 `REVIEW/verify/h08.cpp`） |
| **H-09** | `libgo/routine_sync/mutex.h:90-108` | `lock_contended()` 超时返回（`:103-105`）确不恢复 word；但 owner `unlock()` 用 `whole.exchange(0)`（`mutex.h:50`）清除 CONTENDED 残留 | ~~单次超时使 mutex 永久处于「已锁无主」状态，后续所有 lock 永久死锁~~ **实测不成立**：超时等待者退出 + owner unlock 后 is_lock=0、try_lock()=1 | **未复现 / Refuted**（`h09_mutex_timeout` + `h09_h10_stress`：2 次直跑 + 30 轮压力 + 协程上下文均 0 失败） |
| **H-10** | `libgo/routine_sync/shared_mutex.h:217-288` | 写者超时返回（`:275-281`）确遗留 `write_wait=1`；但 `notify()` 在无等待写者分支清 `write_wait=0` 并置 `locked=0`（`shared_mutex.h:421-425`） | ~~所有读者饥饿直到无关写者到来~~ **实测不成立**：writer 超时 + owner unlock 后 is_idle=1、读者 try_lock_shared()=1 | **未复现 / Refuted**（`h10_shared_mutex_writer_timeout` + `h09_h10_stress`：30 轮压力 0 失败） |
| **H-11** | `libgo/netio/windows/reactor.cpp:208-212` | `Interrupter::reset()` 用 `while (recv(...) < sizeof(buf))`（4096），但每次 interrupter 只发 1 字节 → 非阻塞 recv 返回 1/-1 均满足条件 → 无限忙等 | Windows 版任何 Watch 都会让选择器线程死循环，饿死全部 socket 监听 | Not-applicable-on-Linux（Windows-only 源码路径，本机未测） |
| **H-12** | `scheduler.cpp:100-154,175-185`, `scheduler.h:65-68` | `NewProcessThread`/`goStart`/clock 线程全部 detach；`Stop()` 只 join dispatcher，不 join processer；`~Scheduler` 由 atexit 调用 | 退出时进程可能仍在运行持有 `this` 的 detached 线程 → UAF；协程阻塞在 syscall 无法唤醒则进程挂起 | **部分确认**（`h12_scheduler_lifecycle` TSan 16 警告：stop_、processers_ deque、FastSteadyClock 竞争已确认；ASan 析构 UAF 未复现/Inconclusive）；**已修复**：曾在 release 构建中复现段错误与 `std::terminate`，先调用 `Stop()` 再退出同样会发生。现在退出时只停止、不析构调度器，被调度线程使用的其他静态对象（`Anys` 键表、切换器回调、`Reactor` 列表等）也不析构；`Stop` 与线程创建用 `stopMtx_` 互斥。不等待线程结束：`Stop` 可能在协程中调用，协程也可能正阻塞（回归 `test/gtest_unit/exit_while_running.cpp`） |

### 7.2 中风险（Medium）

| 编号 | 位置 | 问题与机制 | 影响 | 验证状态 |
|---|---|---|---|---|
| M-01 | `pool/async_coroutine_pool.h:67`, `async_coroutine_pool.cpp:14-28` | 无 `Stop()`，析构空实现，detached 调度线程/scheduler/points 从不回收 | 资源泄漏、无确定性停止 | 已确认（`m01_async_pool_no_stop`：API+运行时探针；无崩溃）；**已修复**（新增幂等 `Stop()`/`IsStopped()`，回归用例 `REVIEW/verify/m01.cpp`） |
| M-02 | `pool/async_coroutine_pool.cpp:58-68` | `AddCallbackPoint` 先 `writePointsCount_++` 占位再 CAS 发布 `pointsCount_`，高 slot 可先发布，低 slot 未写入 → `Go()` 读到未初始化指针；`points_` 未初始化分配；无移除 API | 崩溃 / 未定义行为（并发注册时） | 静态分析（并发时序未实测） |
| M-03 | `common/clock.h` | x86_64 上 `FastSteadyClock` 以 RDTSC 加检查点推算时间，后台线程与 `now()` 无同步：读取线程被挂起超过 20ms 后检查点被改写，得到相差几百年的时间 | 休眠、`poll` 超时和定时器永远不触发，协程挂起（原文只提到 `IsBlocking` 误判） | **已修复**：所有平台直接使用 `std::chrono::steady_clock`，移除后台线程（回归 `test/gtest_unit/clock.cpp`） |
| M-04 | `routine_sync/shared_mutex.h:235-236,309-310` | 阻塞路径 CAS 成功用 `memory_order_release`，缺 acquire；`try_lock*` 用 acquire 正确 → 不一致 | 弱内存序平台数据竞争/陈旧读 | Inconclusive（x86-TSO 不可判定，未写运行型 repro） |
| M-05 | `common/spinlock.h:8-30`, `common/lock_free_ring_queue.h:61-68` | `BooleanFakeLock` 用普通 bool 做 test-and-set（非原子）；`LockFreeRingQueue::Push` 把 `write` 当 CAS expected（应为 `readable`），`notify` 判断被破坏；两者当前无使用点 | 潜伏缺陷，一旦被采用即破坏互斥/丢失唤醒 | 已实测确认（`m05_ring_queue`：8000 push 仅 7995 唯一值被 pop，丢 5）；**已修复**（`Push` 的 CAS expected 改用 `readable`、notify 改为判空→非空，回归用例 `REVIEW/verify/m05.cpp`；`BooleanFakeLock` 当前无使用点，未改动） |
| M-06 | `routine_sync/shared_mutex.h:121-134` | `try_lock_shared` 不检查 `write_wait`，与 `lock_shared` 的写优先检查不一致 | 读流量可绕过等待写者 → 写者饥饿，违背写优先承诺 | 已实测确认（`m06_try_lock_shared_writer_wait`：写者排队时 try_lock_shared()=1）；**已修复**（快速路径补 `write_wait` 与上溢保护，回归用例 `REVIEW/verify/m06.cpp`） |
| M-07 | `defer/defer.h:34-40,47-49` | `operator=` 缺 `return *this`；析构回调无 try/catch；「最后 defer」单槽在嵌套销毁时悬空 | UB / terminate / 悬空指针 | 已实测确认（`m07_assign_return` 编译告警 defer.h:40 + `m07_defer` throw → terminate exit 134）；**已修复**（补 `return *this`、析构 `noexcept` 吞异常，回归用例 `REVIEW/verify/m07.cpp`；「最后 defer」嵌套销毁悬空仍为静态风险） |
| M-08 | `debug/listener.h:97-103`, `debug/debugger.cpp:70` | 全局 `TaskListener*` 裸指针无同步/生命周期管理，回调在所有 scheduler 线程触发；`GetCurrentTaskDebugInfo()` 无 null 检查 | 数据竞争 / native 线程调用崩溃 | 静态分析 |
| M-09 | `routine_sync/channel.h` | 无缓冲 channel 的等待者共用 `pushWaiting_/popWaiting_` 判断结果：关闭与匹配并发时返回值错误；等待者超时后排队者无人接替；`close()` 只唤醒一个排队者，重复关闭崩溃（原文所述栈上指针悬空不成立，指针只在阻塞期间发布） | 数据丢失、协程永久挂起、崩溃 | **已修复**：每个等待者在自己的栈上记录结果（回归 `test/gtest_unit/move_semantics.cpp`） |
| M-10 | `netio/unix/hook.cpp` | 多个等待者被同时唤醒，后到者读空后执行真实的阻塞调用 | 阻塞整个调度线程（原文所写“得到 EAGAIN”有误） | **已修复**：改为非阻塞尝试并重新等待（回归 `test/gtest_unit/hook/blocking_io.cpp`） |
| M-11 | `scheduler/processer.cpp:308-327`, `routine_sync/timer.h:105-115` | 定时挂起被 IO 事件先唤醒后，旧 timer 回调用旧 `entry` 唤醒失败（代际校验），但 `isInTimer_/schedTimer_` 未清理、旧 timer 未撤销；lambda 捕获裸 `Task*` | 状态残留导致下次定时挂起走错误分支；Task 回收后 UAF 隐患 | 静态分析 / 待复现 |
| M-12 | `scheduler/scheduler.h:16,128`, `scheduler.cpp:76`, `syntax_helper.h:32-37` | `opt_affinity` 存了从不读取；`processers_` 是无锁 deque，dispatcher push 与 AddTask 读并发；`stop_/lastActive_/active_/markTick_` 等跨线程标量用 volatile/普通而非 atomic | 亲和性功能失效；deque 数据竞争/损坏；形式 UB | 静态分析 / 待复现（deque 并发损坏） |
| M-13 | `netio/unix/hook.cpp:850-868,1061`, `hook_helper.h:36-37` | 部分 close 变体（close_range/syscall(SYS_close)/exec 自动关闭等）无法 Hook，FdContext 残留直到该 fd 号下次被创建 | 长进程 fd 高频变动时内存增长 + 陈旧 context 被复用 | 已实测确认（`repro_m13_close_variants`：close_range/SYS_close 后 context PRESENT，hooked close → ABSENT）；**已修复（libc `close_range()` 路径）**：新增可 hook 的 `close_range()` → `OnCloseRange` 逐 fd `OnClose`（`CLOSE_RANGE_CLOEXEC` 只标记不关闭，保留 context）；裸 `syscall(SYS_close/SYS_close_range)` 无 libc 符号可拦截，属文档化限制（原始 repro 因此仍 CONFIRMED）；回归用例 `REVIEW/verify/m13.cpp` |
| M-14 | `hook.cpp:144-162,677,845`, `hook.cpp:1151` | `libgo_poll` 全无效 fd 路径返回 `nfds` 而非有效数并清零 errno；`select`/`nanosleep` 超时计算无溢出保护；`__usleep` fallback 微秒换算错误（`tv_nsec` 可 ≥1e9） | 语义偏差 / timeout 溢出 / 静态链接回退路径 UB | 已实测确认 poll 路径（`repro_m14_invalid_poll`：ret=nfds、errno 清零）；`__usleep` tv_nsec 静态分析（弱回退本机不可达）；**已修复**（全 invalid 路径只计有 `revents` 的 fd、保持调用者 errno，`nonblocking_check` 区分 `res>0`/`res<0`，`__usleep` 进位 `tv_nsec`，回归用例 `REVIEW/verify/m14.cpp`） |
| M-15 | `netio/unix/hook.cpp:44-70`, `1069-1077` | `co::libgo_epoll_wait()` 对 epoll fd 注册 `POLLIN\|POLLOUT`（POLLOUT 无意义），且 epoll fd 未经 Hook 通常无 FdContext → Add 失败；嵌套 epoll-on-epoll 脆弱 | 可选 API 几乎不可用/忙等，需文档劝退或修复 | 已实测确认（`repro_m15_libgo_epoll_wait`：1000ms timeout 下 0ms 即返回 ret=0）；**已修复**（无 FdContext 走真实阻塞 `epoll_wait(timeout)`，协程路径去掉 `POLLOUT`、`timeout==0` 透传，回归用例 `REVIEW/verify/m15.cpp`） |
| M-16 | `win_vc_hook.cpp:121-136,170-179` | Windows 用 `SO_GROUP_PRIORITY` 记录非阻塞标志（无关语义，可能被系统覆盖），错误码处理不一致 | 阻塞性分类错误 → 冻结调度线程或跳过协程化 | Not-applicable-on-Linux（Windows-only，本机未测） |
| M-17 | `win_vc_hook.cpp:895-945` | xhook 只 patch 自有函数指针槽，`GetProcAddress` 直接调用/其他模块导入不受控；任一可选函数缺失即 `exit(1)` | Windows Hook 覆盖有限，缺函数直接终止进程 | Not-applicable-on-Linux（Windows-only，本机未测） |
| M-18 | 全仓库 | 无 `pthread_atfork`；fork 后 reactor detach 线程消失但状态继承、HookHelper 锁可能已被继承锁住、initHook 标记继承 | libgo 程序中 fork() 不安全（死锁/挂起） | 静态分析 / 待复现 |
| M-19 | `timer.h:141-145`, `rutex.h:126-128` | 定时器 1ms 精度下限；`RutexWaiter` 退避 `delayMs_<<1` 无上限，~31 次后 int 溢出为负 | 短超时语义受限；罕见竞态下退避溢出 | 静态分析 |
| M-20（本批新增） | `routine_sync/mutex.h:71-74` | `Mutex::try_lock_for()` 把 `time_point*` 传给形参为 `const time_point&` 的 `try_lock_until()`，模板一实例化即编译失败（debug 构建实测 HEAD：no matching function） | 任何使用 `try_lock_for` 的代码无法编译 | **已修复**（改为传值 `try_lock_until(abstime)`，回归用例 `REVIEW/verify/x_mutex_trylock_for.cpp`） |

### 7.3 低风险 / 文档与死代码（Low）

| 编号 | 位置 | 问题 |
|---|---|---|
| L-01 | `timer/timer.h:56-60` | `CoTimer(duration,...)` 构造函数忽略 duration 参数 |
| L-02 | `common/any.h:190-193` | `any_cast(any&&)` 用未定义的 `BOOST_STATIC_ASSERT_MSG`，独立构建实例化时编译失败（已实测：`l02_any_static_assert.cpp` 报 `'BOOST_STATIC_ASSERT_MSG' was not declared in this scope`）；**已修复**（改为 C++11 `static_assert`，回归用例 `REVIEW/verify/l02.cpp`） |
| L-03 | `sync/channel.h:16`, `sync/co_rwmutex.h:12-14`, `syntax_helper.h:10` | `choose1/choose2`、`writePriority`、`opt_dispatch` 等参数/选项被忽略或无实现 |
| L-04 | `error.cpp:64-84` | `ThrowError/ThrowException` 在已有异常在飞时直接 return，静默吞掉错误 |
| L-05 | `routine_sync/timer_suspend.h:23`, `win_vc_hook.cpp:374-404` | 死代码：`CoSuspend` 拼写错误 `duration_cas`；`accept_mode_hook` 引用不存在的 `Reactor::Watch` 返回值 |
| L-06 | `netio/unix/errno_hook.*` | errno 隔离机制未启用（`coroutine.h:19` 的 include 被注释），errno 是线程局部非协程局部，挂起/恢复间可能被其他协程改写 |
| L-07 | `DOCUMENTATION.md:219-226,341`, `README.md` | 文档漂移：默认栈写成 128KB（实为 1MiB）、`ConnectionPool::Init()/GetConnection()` 不存在、`co_debugger` 宏已注释；README 的 `xmake --build_dynamic/--include_static_hook/debug/release/profile` 在 xmake.lua 中不存在 |
| L-08 | 测试覆盖 | 无 ConnectionPool/CLS/defer/debugger/listener 单测；无 timer 取消测试；无池关闭/并发 `AddCallbackPoint` 压力测试 |

### 7.4 已特别核验的「非 bug」

- `ConditionVariable::wait_until_impl`（`routine_sync/condition_variable.h:116-138`）**不存在** lost-wakeup 窗口：`Rutex::wait_until` 在释放用户 mutex 后、于 `rutex.mtx_` 内做第二次值检查（`:225-229`），关闭了 capture→register 竞态。
- `RutexWaiter::wake()` 在 `switcher_->wake()` 之后写 `state_/waked_` 是安全的：通知方持有 `rw->wakeMtx_` 直到写完成，waiter 的 `join()` 阻塞在该 mutex 上。
- 正常路径下 Task 引用计数配平（newQueue +1 → runnable 保持 → done 时 erase -1 + gcQueue +1 → GC 双减 → 0 释放），无泄漏。

---

## 8. 优化建议与升级方向

### 8.1  correctness 优先（P0：先修 bug）

```mermaid
flowchart LR
    P0["P0 正确性"] --> A["定时器取消<br/>cancel()→store(true)<br/>✅ 已修复"]
    P0 --> B["超时锁状态恢复<br/>Mutex/SharedMutex<br/>未实施（实测无需）"]
    P0 --> C["fd 代际标记<br/>消除 close/复用 ABA<br/>未实施（H-07 范围外）"]
    P0 --> D["fcntl F_DUPFD 源 fd<br/>✅ 已修复"]
    P0 --> E["connect errno: 查 SO_ERROR<br/>✅ 已修复"]
    P0 --> F["异常语义: eptr_ 重抛<br/>✅ 已修复"]
    P0 --> G["config 格式化双遍 vsnprintf<br/>✅ 已修复"]
    P0 --> H["退出时调度线程仍在运行<br/>✅ 已修复（不析构调度器）"]
    A & D & E & F & G --> V["回归: 16/16 契约用例 + ASan/TSan"]
    B & C --> W["仍开放项（见 §7）"]
```

1. **定时器取消 ✅ 已完成**：`cancel()` 改为 `canceled_.store(true)`；回归用例 `REVIEW/verify/h01.cpp`（已排定回调不执行、`set()` 可复用）。
2. **超时锁状态清理（防御性，非前置修复）— 未实施**：`Mutex::lock_contended` 超时时可 `fetch_and(~LOCKED_BIT)` 显式恢复；`SharedMutex` 超时时可 CAS 清 `write_wait/read_wait`。注：H-09/H-10 经实测未复现——owner 的 `unlock()`/`notify()` 已覆盖残留状态，故本批次不做。
3. **fd 代际化 — 未实施（本批次范围外）**：原计划一揽子解决 H-07/M-13；本批次只补了可 hook 的 `close_range()` 清理（M-13，回归 `REVIEW/verify/m13.cpp`），`FdContext/FdSlot` 的 64 位 generation 与 epoll `data` payload 代际校验仍未做，H-07 保持 Inconclusive。
4. **异常处理统一 ✅ 已完成**：采用「异常存入 `Task::eptr_`、在 `Processer::Process()` 调度器栈上 `rethrow_exception`」路线（未给 fcontext 汇编加 `.cfi_*`）；默认模式不再 terminate，回归 `REVIEW/verify/h05.cpp`。
5. **连接/协程池生命周期 ✅ 已完成**：`ConnectionPool` 用 `shared_ptr<State>` 共享控制块，deleter 不再捕获裸 `this`；`AsyncCoroutinePool` 增加 `Stop()` 与确定性析构；`maxConnection==0` 按文档实现为不限（回归 `REVIEW/verify/h02.cpp`、`h06.cpp`、`m01.cpp`）。
6. **缓冲区 ✅ 已完成**：`Format/P` 改为两遍 `vsnprintf` 按需分配，去掉 4096 硬上限（回归 `REVIEW/verify/h03.cpp`）。
7. **Windows 专项 — 未实施**：`Interrupter::reset()` 改 `while (recv(...) > 0)`；删除 `accept_mode_hook` 死代码；用独立 map 替代 `SO_GROUP_PRIORITY`。H-11/M-16/M-17 仍为 Not-applicable-on-Linux，本批次未改。

### 8.2 性能与架构优化（P1）

| 方向 | 具体措施 | 收益 |
|---|---|---|
| 跨线程状态原子化 | `stop_/active_/markTick_/switchCount_/processers_` 等改 `std::atomic` 或读写锁/RCU | 消除形式 UB，稳定性提升 |
| dispatcher 事件化 | 用 condition_variable 在 AddTask/NewProcessThread/Stop 时唤醒，替代固定 1ms 轮询 | 空闲 CPU 大幅下降 |
| Reactor 唤醒优化 | 用 `epoll_data.ptr` 指向侵入节点 + `EPOLLONESHOT` 替代 fd 哈希查找；10ms tick 改为无限等待 + 唤醒 fd | 降延迟、去轮询、天然避免多等待者同事件（缓解 M-10） |
| 定时器精度/规模 | deadline 感知 `wait_until` 合并唤醒；规模增大时引入分层时间轮替代 skiplist + 轮询 | 取消 1ms 轮询，支持大量定时器 |
| 队列/引用热路径 | `AddNewTasks` 直接链表拼接；`SuspendEntry` 缓存复用；`Anys` 偏移在 Register 时预计算；`LibgoSwitcher` 内嵌为 Task 成员省一次 new | 降低每次挂起/创建成本 |
| 批量 epoll_ctl | 一次 `libgo_poll/select` 的多个 fd 变更后批量下发 | 大 select 集下减少系统调用 |
| 同步层 | 无竞争 MVClock/CV 快路径保持；`requeue_in_lock` 用 CAS 保留 contended 位；`RS_DBG` 加编译期 `#if` 零开销 | 微基准提升 |

### 8.3 升级方向（P2：生态与前瞻）

```mermaid
flowchart TB
    NOW["当前 v3.2.4<br/>栈式协程 + Syscall Hook"] --> P2A["可观测性<br/>内置协程/调度/Reactor 指标 + trace_id"]
    NOW --> P2B["多 Io 后端<br/>io_uring 实验后端"]
    NOW --> P2C["多 Channel 等待<br/>select 风格任一路就绪 (TODO 未做)"]
    NOW --> P2D["C++17/20 现代化<br/>atomic 全面替换 volatile + 概念约束"]
    NOW --> P2E["平台补齐<br/>macOS 主支持 + Windows Hook 重写 + fork 安全"]
    NOW --> P2F["Build/CI<br/>补齐 xmake 缺失目标 + 文档同步 + 单测补全"]
    P2A & P2B & P2C & P2D & P2E & P2F --> GOAL["目标: 可作为生产级协程网络库"]
```

- **可观测性**：借鉴当前工作区 cherry-cpp 项目的 P2-2 面板实践——基于已有 atomic 钩子暴露 `/debug/status` 与 Prometheus 指标（协程数、任务数、Reactor 等待数、handler 耗时直方图），并贯穿 trace_id。
- **io_uring 后端**：在 `netio/` 下新增可选后端，把 Hook 的「挂起 + epoll」路径替换为 SQ/CQ 提交，需保持 `ReactorElement` 状态机接口不变。
- **多 Channel 等待**：实现 Go 风格 `select` 语义（TODO 中未做项），与 `Channel` 的 `choose1/choose2` 预留参数呼应。
- **平台策略**：macOS 升为主支持；Windows 用事件驱动 hook 重写；为 fork 增加 `pthread_atfork` 或明确「禁止 fork」并文档化。
- **质量体系**：补齐 §7 L-08 的测试空白；引入 TSan/ASan CI；把 README 中失效的 `--build_dynamic/--include_static_hook` 等旧命令更新为 xmake.lua 实际支持的 `--hook=n`、`-m debug/release/profile`、`xmake -g tests`，并据此补全构建矩阵。

---

## 9. 构建系统与文档一致性

### 9.1 构建

| 系统 | 关键事实 |
|---|---|
| CMakeLists.txt | cmake 3.0，`enable_language(C ASM)`，默认 RELEASE；`ENABLE_DEBUGGER`/`DISABLE_HOOK` 选项；`configure_file` 把 `cmake_config.h` 写进**源码树**（`libgo/common/cmake_config.h`）；调用 `third_party/select_asm.sh` + boost.context bootstrap 生成 fcontext 汇编；目标 `libgo_static→liblibgo.a`、`static_hook`、可选 `libgo_dynamic`；自定义 `debug/release/profile/uninstall`。**根 CMakeLists.txt 不 `find_package(Boost)`**——Boost 只由 `test/gtest_unit/CMakeLists.txt` 通过 `boost.cmake`（`:7 find_package(Boost REQUIRED thread system date_time chrono regex)`）查找 |
| xmake.lua | project libgo 3.2.4；`libgo_config` headeronly 重生成配置头；`libgo_static` + `static_hook`；按平台重命名 boost.context 汇编符号到 `build/xmake/asm`；gtest/gtest_main；按文件生成 `test_<name>` 目标（`set_group("tests")`，**非默认目标，必须 `xmake -g tests` 才编译**）。链接：库目标本身不链接 Boost；只有测试目标链接 Boost + pthread，Linux 额外链接 `dl`，macOS 不链接 `dl`（`:181/:189`）；`third_party/fast_asio` 是 git submodule |

**注意**：CMake 的 `BUILD_DYNAMIC` 被 message 引用却从未声明为 option；`configure_file` 写源码树导致并行构建/多配置互相覆盖（本工作区 cherry-cpp 项目已有「并行构建冲突」教训，同理适用）。合法 xmake 选项只有 `hook`（`--hook=n` 禁用 hook）、`debugger`、`small_test` 与标准 `-m debug/release/profile`。

### 9.2 文档漂移（需同步）

- `DOCUMENTATION.md:219-226`：`ConnectionPool::Init()/GetConnection()` 不存在。
- `DOCUMENTATION.md:341`：默认栈写 128KB，实为 1MiB（`common/config.h:148`）。
- `coroutine.h:76-77`：`co_debugger` 宏被注释，文档仍引用。
- `README.md` 的「🚀 XMake 构建方式（推荐）」整章（`:97-184`）与 xmake.lua 不一致：`--build_dynamic`、`--include_static_hook`、`--enable_debugger`、`--disable_hook` 以及 `xmake debug/release/profile` 自定义任务在 xmake.lua 中均不存在。当前 xmake.lua 实际提供的选项是 `--hook=n`（禁用 hook）、`debugger`、`small_test` 与标准 `-m debug/release/profile`，测试用 `xmake -g tests` 编译（不运行）。仓库的 `.codebuddy/plans/` 与 `.xmake` 历史里已有这些正确命令，但 README 尚未同步——建议整章重写，避免用户按旧命令构建失败。
- **本批次处理结论（2026-12-12）**：以上 L-07 漂移项**未在本批次更正**。本批次的文档写回范围限定为 `DESIGN.md` 与 `REVIEW/REPORT.md`（验证结果回写），`README.md` 仅新增了 `DESIGN.md` 链接（+2 行）；`DOCUMENTATION.md` 的 128KB 栈大小与 `ConnectionPool::Init()/GetConnection()` 描述原样保留。逐项核对结果：`libgo/common/config.h:148` 默认 `stack_size = 1 MiB`；`libgo/pool/connection_pool.h` 只提供构造 + `Create()`，无 `Init()/GetConnection()`；`xmake.lua` 无 README 所列选项。建议作为独立文档任务（doc-only，不涉及源码）整章重写 README 的 XMake 章节。

---

## 10. 附录：验证方式与测试覆盖

### 10.1 测试现状

- gtest 单测（`test/gtest_unit/`，25 个 cpp，81 个 TEST/TEST_F）：channel 12、condition_variable 8、ts_queue 6、routine_sync_timer 5、linked_skiplist 4、timer 3、async_pool 1 等；hook 测试 poll 9、select 6、sleep 4。
- `test/hook/` 有 10 个共享 fixture；`test/test/` 有 1thread/cpu/errno/mutex/simple/sleep 等；`test/util/` 有性能基准。
- 覆盖空白（§7 L-08）：ConnectionPool、CLS、defer、debugger/listener、timer 取消、池关闭/并发注册均无单测。

### 10.2 回归门禁（可直接执行）

本批次固化的 16 条「修复后契约」门禁（`<id>` 取 `h01 h02 h03 h04 h05 h06 h08 m01 m05 m06 m07 m13 m14 m15 l02 x_mutex_trylock_for`；用例源码 `REVIEW/verify/<id>.cpp`，说明见 `REVIEW/verify/RESULTS.md` §3）：

```sh
cd /home/merlin/work/libgo
# 单条：先全量构建，再跑契约用例
bash REVIEW/tools/build.sh build/xmake && bash REVIEW/verify/run.sh <id>

# 全量 16 条（每条退出码 0=通过，1=缺陷仍在/超时，2=用例编译失败，3=库构建失败）
for id in h01 h02 h03 h04 h05 h06 h08 m01 m05 m06 m07 m13 m14 m15 l02 x_mutex_trylock_for; do
    bash REVIEW/verify/run.sh "$id" --no-lib || { echo "GATE FAILED: $id"; exit 1; }
done
```

每条用例断言的是 §7「验证状态」列引用的**修复后契约**，且在 pristine HEAD（`git archive HEAD`）上全部失败（13 个运行时失败/中止 + 3 个编译失败），因此可区分「缺陷存在」与「已修复」。

补充门禁（沿用既有测试资产）：

1. 全量 gtest + hook 测试：`bash test/gtest_unit/runall.sh`。2026-12-12 基线为 25 个二进制 22 通过 / 3 个既有失败（`shared_mutex` 卡在 `RWMutex.write_first`、`hook_dns` 解析器断言、`hook_io_timed` SEGV），修复前后完全一致 → 无回归。
2. ASan/TSan：ASan 跑 `h03`/`h05`/`h06`（须设 `ASAN_OPTIONS=detect_stack_use_after_return=0`，否则协程栈切换会被误报为 stack-use-after-return）；HEAD 正对照为 `config.cpp:132` stack-buffer-overflow 与 `channel.h:663` heap-use-after-free，修复树为 0 error。TSan 对 `h12_scheduler_lifecycle` 为 16 条既有告警（与修复前同集合），`m01` 因 fcontext 切换触发 DEADLYSIGNAL，属工具限制。
3. 尚未运行时确证的项仍需单独 PoC：H-07 close→复用 fd 串唤醒（Inconclusive，前置条件已确认）、H-12 退出时的析构 UAF（部分确认：竞争已确认、UAF 未复现）；H-11 为 Windows-only，需 Windows 单独跑 Watch/stress 用例验证 `Interrupter::reset()`。

### 10.3 CI

`.github/workflows/ci.yml` 在 Linux x86_64 上对 `master` 的推送和所有 PR 运行：

- **test**：以 xmake release 构建（gcc 与 clang），运行 `test/gtest_unit` 下的全部测试。新增的测试自动纳入；不能作为门禁的测试及原因列在 `tools/ci/run_tests.sh` 的 `skip_reason` 中。
- **debug**：不定义 `NDEBUG` 的构建下运行同一批测试，检查代码中的断言。
- **asan**：对近期修复的回归测试做内存检查。
- **headers**：以 C++11 至 C++23 编译公共头文件。

本地运行：

```sh
xmake f -P . -m release -y && xmake build -P . -g tests
tools/ci/run_tests.sh build/xmake/linux/x86_64/release            # 全部
REPEAT=20 tools/ci/run_tests.sh build/xmake/linux/x86_64/release blocking_io   # 排查偶发失败
```

---

## 结语

libgo 的整体设计——**栈式协程 + 系统调用 Hook + 工作窃取 + futex 风格同步**——在 2017-2020 年的 C++ 协程库中属于紧凑而完整的方案，公开 API 简洁，正常路径的引用计数与挂起/唤醒代际协议设计严谨。文档初版确认的 15 条缺陷（**H-01 定时器取消写反、H-02 连接池默认参数恒失败、H-03 格式化缓冲区越界、H-04 F_DUPFD 传错 fd、H-05 异常穿越无 CFI 汇编导致 terminate、H-06 连接 deleter 捕获裸 this 的 UAF、H-08 connect errno 误报**，以及 **M-01/M-05/M-06/M-07/M-13/M-14/M-15**）与 `Mutex::try_lock_for` 编译错误已于 2026-12-12 的修复批次（分支 `fix/confirmed-defects`）**全部修复**：16 条契约用例 3/3 轮通过（48/48），并在 pristine HEAD 上全部失败，ASan 在 H-03/H-05/H-06 上由 HEAD 的越界/UAF 变为 0 error，gtest 与 TSan 均无新增失败或告警（详见 `REVIEW/verify/RESULTS.md` 与 `REVIEW/REPORT.md` 第 6 节）。原列入的「超时锁状态遗留（H-09/H-10）」经 reproducer 实测**未复现**（owner 的 `unlock()`/`notify()` 已清除残留），保持非确认缺陷；「fd 复用 ABA（H-07）」仍为 **Inconclusive**（危险前置条件已确认、跨唤醒未复现，fd 代际化未在本批次实施），H-12 的调度器生命周期竞争与 Windows-only 的 H-11/M-16/M-17 亦仍在范围外。建议以 §10.2 的可执行门禁作为后续每次改动的准入门槛，再推进 §8.2 的性能优化与 §8.3 的生态升级。
