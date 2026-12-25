#pragma once
#include <chrono>
#include <thread>

#include "config.h"
#include "spinlock.h"

namespace co {

// 直接使用系统的单调时钟.
//
// 旧版在x86_64上用rdtsc加后台线程维护的检查点推算时间, 每次约省13ns. 但读取线程若在
// 取得检查点之后被挂起超过20ms, 检查点会被改写而得到相差几百年的时间, 使休眠、超时和
// 定时器永远不触发. 本库只在挂起、定时等操作中读取时钟, 不值得冒这个风险.
class FastSteadyClock : public std::chrono::steady_clock {
  public:
    // 兼容旧接口, 不再需要后台线程
    static void ThreadRun() {}
};

}  // namespace co
