#pragma once
#include <mutex>

#include "../../common/config.h"
#include "../../common/spinlock.h"
#include "fd_context.h"


namespace co {

struct NonBlockingGuard {
    explicit NonBlockingGuard(FdContextPtr const& fdCtx);
    ~NonBlockingGuard();

    FdContextPtr fdCtx_;
    bool isNonBlocking_;
};

class HookHelper {
  public:
    static const int kStaticFdSize = 128;
    static const int kBucketShift = 10;
    static const int kBucketCount = (1 << kBucketShift) - 1;

    struct FdSlot {
        FdContextPtr ctx_;
        LFLock lock_;
    };
    typedef std::shared_ptr<FdSlot> FdSlotPtr;

    static HookHelper& getInstance();

    FdContextPtr GetFdContext(int fd);

  public:
    // 有些socket的close行为hook不到, 创建时如果有旧的context直接close掉即可.
    void OnCreate(int fd, eFdType fdType, bool isNonBlocking = false,
                  SocketAttribute sockAttr = SocketAttribute());

    // 在syscall之前调用
    void OnClose(int fd);

    // 关闭 [first, last] 区间内的所有fd, 在syscall之后调用.
    // 用于 close_range(2): 逐个清理区间内有 FdContext 的 fd, 避免陈旧
    // context 残留. 只遍历 hook 表(桶数量固定), 不随区间宽度线性增长.
    void OnCloseRange(unsigned int first, unsigned int last);

    // 在syscall之后调用
    void OnDup(int from, int to);

    // 替换fd的系统调用失败, fd仍然有效时, 恢复已移除的context
    void Restore(int fd, FdContextPtr const& closedCtx);

  private:
    FdSlotPtr GetSlot(int fd);

    void Insert(int fd, FdContextPtr ctx);

    FdSlotPtr& GetOrCreateSlot(int fd);

  private:
    typedef std::unordered_map<int, FdSlotPtr> Slots;
    Slots buckets_[kBucketCount + 1];
    std::mutex bucketMtx_[kBucketCount + 1];
};

}  // namespace co
