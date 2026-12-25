#pragma once
#include <atomic>

namespace co {

// 供其他线程随时读取的近似值, 如队列长度和切换次数.
//
// 所有修改必须来自同一线程, 或由同一把锁保护: 自增等操作是"读出再写回"而不是原子的
// 读改写, 因此与普通变量一样快. 读取方不能据此推断其他数据的状态(宽松内存序).
template <typename T>
class RelaxedAtomic {
  public:
    RelaxedAtomic(T v = T()) noexcept : v_(v) {}
    RelaxedAtomic(RelaxedAtomic const&) = delete;
    RelaxedAtomic& operator=(RelaxedAtomic const&) = delete;

    operator T() const noexcept { return v_.load(std::memory_order_relaxed); }

    RelaxedAtomic& operator=(T v) noexcept {
        v_.store(v, std::memory_order_relaxed);
        return *this;
    }
    RelaxedAtomic& operator+=(T v) noexcept { return *this = T(*this) + v; }
    RelaxedAtomic& operator-=(T v) noexcept { return *this = T(*this) - v; }
    RelaxedAtomic& operator++() noexcept { return *this += T(1); }
    RelaxedAtomic& operator--() noexcept { return *this -= T(1); }

  private:
    std::atomic<T> v_;
};

}  // namespace co
