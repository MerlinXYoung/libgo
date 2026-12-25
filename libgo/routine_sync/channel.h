#pragma once
#include <cstddef>
#include <deque>
#include <exception>
#include <iomanip>
#include <type_traits>
#include <utility>

#include "condition_variable.h"
#include "timer.h"

namespace libgo {

template <typename T, typename QueueT>
class ChannelImpl;

template <typename T, typename QueueT = std::deque<T>>
class Channel;

// 无缓冲channel: push和pop直接交接数据.
// 同一时刻最多各有一个push和pop在等待匹配(pushWaiter_/popWaiter_), 其余的在pushCv_/popCv_上
// 排队. 每个等待者用自己栈上的状态记录结果, 由匹配方或close在mtx_内写入: 等待者醒来之前,
// 后继的等待者可能已经占用了它原来的位置.
template <typename T>
class ChannelImplWithSignal : public DebuggerId<ChannelImplWithSignal<int>> {
  public:
    template <typename _Clock, typename _Duration>
    bool pop_impl_with_signal_noqueued(T &t, bool isWait,
                                       const std::chrono::time_point<_Clock, _Duration> *abstime,
                                       std::unique_lock<Mutex> &lock) {
        if (pushWaiter_) {  // 有push协程在等待, 读出来 & 清理
            pushWaiter_->transfer(t, pushWaiter_->value);
            Finish(pushWaiter_, kMatched, lock);

            RS_DBG(dbg_channel, "channel=%ld | %s | match pop success | notify peer", id(),
                   __func__);

            pushCv_.notify_one();
            popCv_.notify_one();
            return true;
        }

        if (closed_) return false;

        if (!isWait) {
            RS_DBG(dbg_channel, "channel=%ld | %s | not match && not wait | return false", id(),
                   __func__);
            return false;
        }

        // 开始等待
        T temp;
        PopWaiter self;
        self.slot = &temp;
        popWaiter_ = &self;

        RS_DBG(dbg_channel, "channel=%ld | %s | begin wait matched", id(), __func__);

        (void)self.cv.wait_until_p(lock, abstime, [&] { return self.state != kWaiting; });

        RS_DBG(dbg_channel, "channel=%ld | %s | waked | state=%d", id(), __func__,
               (int)self.state);

        if (self.state == kWaiting) {
            // 超时，清理, 并让下一个排队者接替
            popWaiter_ = nullptr;
            popCv_.notify_one();
            return false;
        }

        if (self.state == kClosed) return false;

        t = std::move(temp);  // 对外部T的写操作放到本线程来做, 降低使用难度
        return true;
    }

    template <typename _Clock, typename _Duration>
    bool pop_impl_with_signal(T &t, bool isWait,
                              const std::chrono::time_point<_Clock, _Duration> *abstime) {
        std::unique_lock<Mutex> lock(mtx_);

        RS_DBG(dbg_channel,
               "channel=%ld | %s | ptr(t)=0x%p | isWait=%d | abstime=%d | "
               "closed=%d | popWaiter_=%p | pushWaiter_=%p",
               id(), __func__, (void *)&t, isWait, !!abstime, closed_, (void *)popWaiter_,
               (void *)pushWaiter_);

        if (!WaitTurn(popCv_, popWaiter_, isWait, abstime, lock)) return false;

        try {
            return pop_impl_with_signal_noqueued(t, isWait, abstime, lock);
        } catch (...) {
            // T的构造或赋值抛异常: 把轮到自己的机会转交给下一个排队者
            popCv_.notify_one();
            throw;
        }
    }

    // U为T const&(拷贝)或T(移动). 仅在成功时才会从t移走数据.
    template <typename U, typename _Clock, typename _Duration>
    bool push_impl_with_signal_noqueued(U &&t, bool isWait,
                                        const std::chrono::time_point<_Clock, _Duration> *abstime,
                                        std::unique_lock<Mutex> &lock) {
        if (popWaiter_) {  // 有pop协程在等待, 写入 & 清理
            *popWaiter_->slot = std::forward<U>(t);
            Finish(popWaiter_, kMatched, lock);

            RS_DBG(dbg_channel, "channel=%ld | %s | match push success | notify peer", id(),
                   __func__);

            pushCv_.notify_one();
            popCv_.notify_one();
            return true;
        }

        if (closed_) return false;

        if (!isWait) {
            RS_DBG(dbg_channel, "channel=%ld | %s | not match && not wait | return false", id(),
                   __func__);
            return false;
        }

        // 开始等待
        PushWaiter self;
        self.value = &t;
        self.transfer = &Transfer<U>;
        pushWaiter_ = &self;

        RS_DBG(dbg_channel, "channel=%ld | %s | begin wait matched", id(), __func__);

        (void)self.cv.wait_until_p(lock, abstime, [&] { return self.state != kWaiting; });

        RS_DBG(dbg_channel, "channel=%ld | %s | waked | state=%d", id(), __func__,
               (int)self.state);

        if (self.state == kWaiting) {
            // 超时，清理, 并让下一个排队者接替
            pushWaiter_ = nullptr;
            pushCv_.notify_one();
        }

        return self.state == kMatched;
    }

    template <typename U, typename _Clock, typename _Duration>
    bool push_impl_with_signal(U &&t, bool isWait,
                               const std::chrono::time_point<_Clock, _Duration> *abstime) {
        std::unique_lock<Mutex> lock(mtx_);

        RS_DBG(dbg_channel,
               "channel=%ld | %s | ptr(t)=0x%p | isWait=%d | abstime=%d | "
               "closed=%d | popWaiter_=%p | pushWaiter_=%p",
               id(), __func__, (void *)&t, isWait, !!abstime, closed_, (void *)popWaiter_,
               (void *)pushWaiter_);

        if (!WaitTurn(pushCv_, pushWaiter_, isWait, abstime, lock)) return false;

        try {
            return push_impl_with_signal_noqueued(std::forward<U>(t), isWait, abstime, lock);
        } catch (...) {
            pushCv_.notify_one();
            throw;
        }
    }

    // 可以重复调用
    void impl_with_signal_close(std::unique_lock<Mutex> &lock) {
        if (pushWaiter_) Finish(pushWaiter_, kClosed, lock);
        if (popWaiter_) Finish(popWaiter_, kClosed, lock);
    }

  private:
    enum WaitState {
        kWaiting,
        kMatched,
        kClosed,
    };

    struct PushWaiter {
        T const *value = nullptr;
        // 由push方决定以拷贝还是移动的方式交出数据, 使只能移动的类型不会实例化拷贝
        void (*transfer)(T &, T const *) = nullptr;
        ConditionVariable cv;
        WaitState state = kWaiting;
    };

    struct PopWaiter {
        T *slot = nullptr;
        ConditionVariable cv;
        WaitState state = kWaiting;
    };

    template <typename U>
    static void Transfer(T &dst, T const *src) {
        dst = static_cast<U &&>(*const_cast<T *>(src));
    }

    // 写入结果并唤醒等待者. 等待者重新取得锁之后才会返回, 因此持锁期间waiter一直有效.
    template <typename Waiter>
    static void Finish(Waiter *&waiter, WaitState state, std::unique_lock<Mutex> &lock) {
        Waiter *w = waiter;
        waiter = nullptr;
        w->state = state;
        w->cv.fast_notify_all(lock);
    }

    // 排队, 直到可以成为等待匹配的一方. 返回false表示超时、不等待或已关闭.
    template <typename Waiter, typename _Clock, typename _Duration>
    bool WaitTurn(ConditionVariable &cv, Waiter *const &waiter, bool isWait,
                  const std::chrono::time_point<_Clock, _Duration> *abstime,
                  std::unique_lock<Mutex> &lock) {
        while (waiter && !closed_) {
            if (!isWait || cv.wait_until_impl(lock, abstime) == std::cv_status::timeout) {
                RS_DBG(dbg_channel, "channel=%ld | %s | contended | isWait=%d | return false",
                       id(), __func__, isWait);
                return false;
            }
        }
        return !closed_;
    }

    PushWaiter *pushWaiter_{nullptr};
    PopWaiter *popWaiter_{nullptr};

  protected:
    mutable Mutex mtx_;
    ConditionVariable pushCv_;
    ConditionVariable popCv_;
    bool closed_{false};
};

template <typename T, typename QueueT>
class ChannelImpl : public ChannelImplWithSignal<T> {
  public:
    using ChannelImplWithSignal<T>::mtx_;
    using ChannelImplWithSignal<T>::pushCv_;
    using ChannelImplWithSignal<T>::popCv_;
    using ChannelImplWithSignal<T>::closed_;
    using ChannelImplWithSignal<T>::pop_impl_with_signal;
    using ChannelImplWithSignal<T>::push_impl_with_signal;
    using ChannelImplWithSignal<T>::id;
    using ChannelImplWithSignal<T>::impl_with_signal_close;

    explicit ChannelImpl(std::size_t capacity = 0) : cap_(capacity) {}

    // U为T const&(拷贝)或T(移动). 失败时t保持不变.
    template <typename U, typename _Clock, typename _Duration>
    bool push(U &&t, bool isWait, const std::chrono::time_point<_Clock, _Duration> *abstime) {
        if (cap_) {
            return push_impl_with_cap(std::forward<U>(t), isWait, abstime);
        }

        return push_impl_with_signal(std::forward<U>(t), isWait, abstime);
    }

    template <typename _Clock, typename _Duration>
    bool pop(T &t, bool isWait, const std::chrono::time_point<_Clock, _Duration> *abstime) {
        if (cap_) {
            return pop_impl_with_cap(t, isWait, abstime);
        }

        return pop_impl_with_signal(t, isWait, abstime);
    }

    std::size_t capacity() const noexcept { return cap_; }

    bool closed() const noexcept { return closed_; }

    std::size_t size() const noexcept {
        std::unique_lock<Mutex> lock(mtx_);
        return q_.size();
    }

    bool empty() const noexcept { return !size(); }

    void close() {
        std::unique_lock<Mutex> lock(mtx_);
        closed_ = true;
        if (!cap_) {
            impl_with_signal_close(lock);
        }

        long push_wakeup = pushCv_.fast_notify_all(lock);
        long pop_wakeup = popCv_.fast_notify_all(lock);
        (void)push_wakeup;
        (void)pop_wakeup;

        RS_DBG(dbg_channel,
               "channel(queue)=%ld | %s | cap=%lu | size=%lu | push-wakeup=%ld | "
               "pop-wakeup=%ld",
               id(), __func__, cap_, q_.size(), push_wakeup, pop_wakeup);
    }

  private:
    template <typename U, typename _Clock, typename _Duration>
    bool push_impl_with_cap(U &&t, bool isWait,
                            const std::chrono::time_point<_Clock, _Duration> *abstime) {
        std::unique_lock<Mutex> lock(mtx_);

        RS_DBG(dbg_channel,
               "channel(queue)=%ld | %s | ptr(t)=0x%p | isWait=%d | abstime=%d | "
               "closed=%d | cap=%lu | size=%lu",
               id(), __func__, (void *)&t, isWait, !!abstime, closed_, cap_, q_.size());

        if (closed_) return false;

        if (q_.size() < cap_) {
            q_.push_back(std::forward<U>(t));
            popCv_.notify_one();

            RS_DBG(dbg_channel, "channel(queue)=%ld | %s | ptr(t)=0x%p | push success | notify",
                   id(), __func__, (void *)&t);

            return true;
        }

        if (!isWait) {
            RS_DBG(dbg_channel, "channel(queue)=%ld | %s | not match && not wait | return false",
                   id(), __func__);
            return false;
        }

        auto p = [this] { return q_.size() < cap_ || closed_; };

        RS_DBG(dbg_channel, "channel(queue)=%ld | %s | begin wait", id(), __func__);

        std::cv_status status = pushCv_.wait_until_p(lock, abstime, p);

        RS_DBG(dbg_channel, "channel(queue)=%ld | %s | waked | status=%s | closed=%d", id(),
               __func__, (status == std::cv_status::timeout) ? "timeout" : "no_timeout", closed_);

        if (status == std::cv_status::timeout) return false;

        if (closed_) return false;

        q_.push_back(std::forward<U>(t));
        popCv_.notify_one();

        RS_DBG(dbg_channel,
               "channel(queue)=%ld | %s | ptr(t)=0x%p | push success after wait | "
               "size=%lu | notify",
               id(), __func__, (void *)&t, q_.size());

        return true;
    }

    template <typename _Clock, typename _Duration>
    bool pop_impl_with_cap(T &t, bool isWait,
                           const std::chrono::time_point<_Clock, _Duration> *abstime) {
        std::unique_lock<Mutex> lock(mtx_);

        RS_DBG(dbg_channel,
               "channel(queue)=%ld | %s | ptr(t)=0x%p | isWait=%d | abstime=%d | "
               "closed=%d | cap=%lu | size=%lu",
               id(), __func__, (void *)&t, isWait, !!abstime, closed_, cap_, q_.size());

        if (!q_.empty()) {
            t = std::move(q_.front());
            q_.pop_front();
            pushCv_.notify_one();

            RS_DBG(dbg_channel, "channel(queue)=%ld | %s | ptr(t)=0x%p | pop success | notify",
                   id(), __func__, (void *)&t);

            return true;
        }

        if (closed_) return false;

        if (!isWait) {
            RS_DBG(dbg_channel, "channel(queue)=%ld | %s | not match && not wait | return false",
                   id(), __func__);
            return false;
        }

        auto p = [this] { return !q_.empty() || closed_; };

        RS_DBG(dbg_channel, "channel(queue)=%ld | %s | begin wait", id(), __func__);

        std::cv_status status = popCv_.wait_until_p(lock, abstime, p);

        RS_DBG(dbg_channel, "channel(queue)=%ld | %s | waked | status=%s | closed=%d", id(),
               __func__, (status == std::cv_status::timeout) ? "timeout" : "no_timeout", closed_);

        if (status == std::cv_status::timeout) return false;

        if (q_.empty()) return false;

        t = std::move(q_.front());
        q_.pop_front();
        pushCv_.notify_one();

        RS_DBG(dbg_channel,
               "channel(queue)=%ld | %s | ptr(t)=0x%p | pop success after wait | "
               "size=%lu | notify",
               id(), __func__, (void *)&t, q_.size());

        return true;
    }

  private:
    QueueT q_;
    std::size_t cap_;
};

// 仅计数
template <typename QueueT>
class ChannelImpl<std::nullptr_t, QueueT> : public ChannelImplWithSignal<std::nullptr_t> {
  public:
    using ChannelImplWithSignal<std::nullptr_t>::mtx_;
    using ChannelImplWithSignal<std::nullptr_t>::pushCv_;
    using ChannelImplWithSignal<std::nullptr_t>::popCv_;
    using ChannelImplWithSignal<std::nullptr_t>::closed_;
    using ChannelImplWithSignal<std::nullptr_t>::pop_impl_with_signal;
    using ChannelImplWithSignal<std::nullptr_t>::push_impl_with_signal;
    using ChannelImplWithSignal<std::nullptr_t>::id;
    using ChannelImplWithSignal<std::nullptr_t>::impl_with_signal_close;

    explicit ChannelImpl(std::size_t capacity = 0) : cap_(capacity), count_(0) {}

    template <typename _Clock, typename _Duration>
    bool push(std::nullptr_t const &t, bool isWait,
              const std::chrono::time_point<_Clock, _Duration> *abstime) {
        if (cap_) {
            return push_impl_with_cap(t, isWait, abstime);
        }

        return push_impl_with_signal(t, isWait, abstime);
    }

    template <typename _Clock, typename _Duration>
    bool pop(std::nullptr_t &t, bool isWait, const std::chrono::time_point<_Clock, _Duration> *abstime) {
        if (cap_) {
            return pop_impl_with_cap(t, isWait, abstime);
        }

        return pop_impl_with_signal(t, isWait, abstime);
    }

    inline std::size_t capacity() const noexcept { return cap_; }

    inline bool closed() const noexcept { return closed_; }

    inline std::size_t size() const noexcept {
        std::unique_lock<Mutex> lock(mtx_);
        return count_;
    }

    inline bool empty() const noexcept { return !size(); }

    void close() {
        std::unique_lock<Mutex> lock(mtx_);
        closed_ = true;
        if (!cap_) {
            impl_with_signal_close(lock);
        }

        long push_wakeup = pushCv_.fast_notify_all(lock);
        long pop_wakeup = popCv_.fast_notify_all(lock);
        (void)push_wakeup;
        (void)pop_wakeup;

        RS_DBG(dbg_channel,
               "channel(void)=%ld | %s | cap=%lu | size=%lu | push-wakeup=%ld | "
               "pop-wakeup=%ld",
               id(), __func__, cap_, count_, push_wakeup, pop_wakeup);
    }

  private:
    template <typename _Clock, typename _Duration>
    bool push_impl_with_cap(std::nullptr_t const &t, bool isWait,
                            const std::chrono::time_point<_Clock, _Duration> *abstime) {
        std::unique_lock<Mutex> lock(mtx_);

        RS_DBG(dbg_channel,
               "channel(void)=%ld | %s | isWait=%d | abstime=%d | closed=%d | "
               "cap=%lu | size=%lu",
               id(), __func__, isWait, !!abstime, closed_, cap_, count_);

        if (closed_) return false;

        if (count_ < cap_) {
            ++count_;
            popCv_.notify_one();

            RS_DBG(dbg_channel, "channel(void)=%ld | %s | push success | notify", id(), __func__);

            return true;
        }

        if (!isWait) {
            RS_DBG(dbg_channel, "channel(void)=%ld | %s | not match && not wait | return false",
                   id(), __func__);
            return false;
        }

        auto p = [this] { return count_ < cap_ || closed_; };

        RS_DBG(dbg_channel, "channel(void)=%ld | %s | begin wait", id(), __func__);

        std::cv_status status = pushCv_.wait_until_p(lock, abstime, p);

        RS_DBG(dbg_channel, "channel(void)=%ld | %s | waked | status=%s | closed=%d", id(),
               __func__, (status == std::cv_status::timeout) ? "timeout" : "no_timeout", closed_);

        if (status == std::cv_status::timeout) return false;

        if (closed_) return false;

        ++count_;
        popCv_.notify_one();

        RS_DBG(dbg_channel, "channel(void)=%ld | %s | push success after wait | size=%lu | notify",
               id(), __func__, count_);

        return true;
    }

    template <typename _Clock, typename _Duration>
    bool pop_impl_with_cap(std::nullptr_t &t, bool isWait,
                           const std::chrono::time_point<_Clock, _Duration> *abstime) {
        std::unique_lock<Mutex> lock(mtx_);

        RS_DBG(dbg_channel,
               "channel(void)=%ld | %s | isWait=%d | abstime=%d | closed=%d | "
               "cap=%lu | size=%lu",
               id(), __func__, isWait, !!abstime, closed_, cap_, count_);

        if (count_ > 0) {
            --count_;
            pushCv_.notify_one();

            RS_DBG(dbg_channel, "channel(void)=%ld | %s | pop success | notify", id(), __func__);
            return true;
        }

        if (closed_) return false;

        if (!isWait) {
            RS_DBG(dbg_channel, "channel(void)=%ld | %s | not match && not wait | return false",
                   id(), __func__);
            return false;
        }

        auto p = [this] { return count_ > 0 || closed_; };

        RS_DBG(dbg_channel, "channel(void)=%ld | %s | begin wait", id(), __func__);

        std::cv_status status = popCv_.wait_until_p(lock, abstime, p);

        RS_DBG(dbg_channel, "channel(void)=%ld | %s | waked | status=%s | closed=%d", id(),
               __func__, (status == std::cv_status::timeout) ? "timeout" : "no_timeout", closed_);

        if (status == std::cv_status::timeout) return false;

        if (count_ <= 0) return false;

        --count_;
        pushCv_.notify_one();

        RS_DBG(dbg_channel, "channel(void)=%ld | %s | pop success after wait | size=%lu | notify",
               id(), __func__, count_);

        return true;
    }

  private:
    std::size_t cap_;
    std::size_t count_;
};

template <typename T, typename QueueT>
class Channel {
    typedef ChannelImpl<T, QueueT> ImplType;

  public:
    explicit Channel(std::size_t capacity = 0, bool throw_ex_if_operator_failed = true) {
        impl_ = std::make_shared<ImplType>(capacity);
        throw_ex_if_operator_failed_ = throw_ex_if_operator_failed;
    }

    Channel const &operator<<(T const &t) const {
        if (!impl_->push(t, true, RoutineSyncTimer::null_tp()) && throw_ex_if_operator_failed_) {
            throw std::runtime_error("channel operator<<(T) error");
        }
        return *this;
    }

    Channel const &operator<<(T &&t) const {
        if (!impl_->push(std::move(t), true, RoutineSyncTimer::null_tp()) &&
            throw_ex_if_operator_failed_) {
            throw std::runtime_error("channel operator<<(T) error");
        }
        return *this;
    }

    template <typename U>
    typename std::enable_if<!std::is_same<U, std::nullptr_t>::value && std::is_same<U, T>::value,
                            Channel const &>::type
    operator>>(U &t) const {
        if (!impl_->pop(t, true, RoutineSyncTimer::null_tp()) && throw_ex_if_operator_failed_) {
            throw std::runtime_error("channel operator>>(T) error");
        }
        return *this;
    }

    Channel const &operator>>(std::nullptr_t ignore) const {
        T t;
        if (!impl_->pop(t, true, RoutineSyncTimer::null_tp()) && throw_ex_if_operator_failed_) {
            throw std::runtime_error("channel operator<<(ignore) error");
        }
        return *this;
    }

    bool push(T const &t) const { return impl_->push(t, true, RoutineSyncTimer::null_tp()); }

    // 右值版本: 移动而不拷贝. 返回false时t保持不变.
    bool push(T &&t) const { return impl_->push(std::move(t), true, RoutineSyncTimer::null_tp()); }

    template <typename U>
    typename std::enable_if<!std::is_same<U, std::nullptr_t>::value && std::is_same<U, T>::value,
                            bool>::type
    pop(U &t) const {
        return impl_->pop(t, true, RoutineSyncTimer::null_tp());
    }

    bool pop(std::nullptr_t ignore) const {
        T t;
        return impl_->pop(t, true, RoutineSyncTimer::null_tp());
    }

    bool try_push(T const &t) const { return impl_->push(t, false, RoutineSyncTimer::null_tp()); }

    bool try_push(T &&t) const {
        return impl_->push(std::move(t), false, RoutineSyncTimer::null_tp());
    }

    template <typename U>
    typename std::enable_if<!std::is_same<U, std::nullptr_t>::value && std::is_same<U, T>::value,
                            bool>::type
    try_pop(U &t) const {
        return impl_->pop(t, false, RoutineSyncTimer::null_tp());
    }

    bool try_pop(std::nullptr_t ignore) const {
        T t;
        return impl_->pop(t, false, RoutineSyncTimer::null_tp());
    }

    template <typename Rep, typename Period>
    bool push_for(T const &t, std::chrono::duration<Rep, Period> dur) const {
        auto abstime = RoutineSyncTimer::now() + dur;
        return impl_->push(t, true, &abstime);
    }

    template <typename Rep, typename Period>
    bool push_for(T &&t, std::chrono::duration<Rep, Period> dur) const {
        auto abstime = RoutineSyncTimer::now() + dur;
        return impl_->push(std::move(t), true, &abstime);
    }

    bool push_until(T const &t, RoutineSyncTimer::clock_type::time_point deadline) const {
        return impl_->push(t, true, &deadline);
    }

    bool push_until(T &&t, RoutineSyncTimer::clock_type::time_point deadline) const {
        return impl_->push(std::move(t), true, &deadline);
    }

    template <typename U, typename Rep, typename Period>
    typename std::enable_if<!std::is_same<U, std::nullptr_t>::value && std::is_same<U, T>::value,
                            bool>::type
    pop_for(U &t, std::chrono::duration<Rep, Period> dur) const {
        auto abstime = RoutineSyncTimer::now() + dur;
        return impl_->pop(t, true, &abstime);
    }

    template <typename Rep, typename Period>
    bool pop_for(std::nullptr_t ignore, std::chrono::duration<Rep, Period> dur) const {
        auto abstime = RoutineSyncTimer::now() + dur;
        T t;
        return impl_->pop(t, true, &abstime);
    }

    template <typename U>
    typename std::enable_if<!std::is_same<U, std::nullptr_t>::value && std::is_same<U, T>::value,
                            bool>::type
    pop_until(U &t, RoutineSyncTimer::clock_type::time_point deadline) const {
        return impl_->pop(t, true, &deadline);
    }

    // todo: template abstime
    bool pop_until(std::nullptr_t ignore, RoutineSyncTimer::clock_type::time_point deadline) const {
        T t;
        return impl_->pop(t, true, &deadline);
    }

    inline bool unique() const { return impl_.unique(); }

    inline void close() const { impl_->close(); }

    inline bool closed() const noexcept { return impl_->closed(); }

    inline bool empty() const noexcept { return impl_->empty(); }

    inline std::size_t size() const noexcept { return impl_->size(); }

  private:
    bool throw_ex_if_operator_failed_;
    std::shared_ptr<ImplType> impl_;
};

template <typename QueueT>
class Channel<void, QueueT> : public Channel<std::nullptr_t, QueueT> {
  public:
    explicit Channel(std::size_t capacity = 0) : Channel<std::nullptr_t>(capacity) {}
};

}  // namespace libgo
