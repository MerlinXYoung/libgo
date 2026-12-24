#pragma once
#include <deque>
#include <mutex>

#include "../../common/config.h"
#include "../../scheduler/processer.h"

namespace co {

// 按到达顺序交接的协程锁, 只能在协程中使用.
//
// 流式写入会在持锁期间挂起. CoMutex不保证公平, 连续写入大块数据的协程解锁后会立即重新
// 取得锁, 使同一连接上的其他写入者饿死. 这里在解锁时直接把所有权移交给队首.
class WriteLock {
  public:
    bool TryLock() {
        std::unique_lock<std::mutex> lock(mtx_);
        if (locked_) return false;
        locked_ = true;
        return true;
    }

    // @nextWait: 返回下一次最多等待的毫秒数, 返回0表示放弃. 等待期间不会失去排队位置.
    template <typename F>
    bool Lock(F const& nextWait) {
        Waiter self;
        bool queued = false;
        for (;;) {
            int ms = nextWait();
            {
                std::unique_lock<std::mutex> lock(mtx_);
                if (self.granted_) break;
                if (!queued && !locked_) {
                    locked_ = true;
                    return true;
                }
                if (ms <= 0) {
                    if (queued) Remove(&self);
                    return false;
                }
                self.entry_ = Processer::Suspend(std::chrono::milliseconds(ms));
                if (!queued) {
                    waiters_.push_back(&self);
                    queued = true;
                }
            }
            Processer::StaticCoYield();
        }
        return true;
    }

    void Unlock() {
        Processer::SuspendEntry entry;
        {
            std::unique_lock<std::mutex> lock(mtx_);
            if (waiters_.empty()) {
                locked_ = false;
                return;
            }
            // 解锁后队首随时可能返回并销毁Waiter, 因此复制entry_
            Waiter* next = waiters_.front();
            waiters_.pop_front();
            next->granted_ = true;
            entry = next->entry_;
        }
        // 队首可能恰好因超时而醒来, 此时唤醒失败, 但它会看到granted_
        Processer::Wakeup(entry);
    }

  private:
    struct Waiter {
        Processer::SuspendEntry entry_;
        bool granted_ = false;
    };

    void Remove(Waiter* waiter) {
        for (auto itr = waiters_.begin(); itr != waiters_.end(); ++itr) {
            if (*itr == waiter) {
                waiters_.erase(itr);
                return;
            }
        }
    }

    std::mutex mtx_;
    bool locked_ = false;
    std::deque<Waiter*> waiters_;
};

}  // namespace co
