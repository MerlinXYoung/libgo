#include "hook_helper.h"

#include "hook.h"
#include "libgo/common/config.h"

namespace co {

HookHelper& HookHelper::getInstance() {
    // 故意不析构: 进程退出时, 其他动态库的析构函数和仍在运行的线程还会调用close等
    // hook函数, 若此时本对象已销毁, 会访问已释放的内存.
    static HookHelper* obj = new HookHelper;
    return *obj;
}

NonBlockingGuard::NonBlockingGuard(FdContextPtr const& fdCtx) : fdCtx_(fdCtx) {
    isNonBlocking_ = fdCtx_->IsNonBlocking();
    if (!isNonBlocking_) fdCtx_->SetNonBlocking(true);
}
NonBlockingGuard::~NonBlockingGuard() {
    if (!isNonBlocking_) {
        ErrnoStore es;
        fdCtx_->SetNonBlocking(false);
    }
}

void HookHelper::OnCreate(int fd, eFdType fdType, bool isNonBlocking, SocketAttribute sockAttr) {
    FdContextPtr ctx(new FdContext(fd, fdType, isNonBlocking, sockAttr));
    Insert(fd, ctx);
}

void HookHelper::OnClose(int fd) {
    FdSlotPtr slot = GetSlot(fd);
    if (!slot) return;

    FdContextPtr ctx;
    std::unique_lock<LFLock> lock(slot->lock_);
    slot->ctx_.swap(ctx);
    lock.unlock();

    if (ctx) ctx->OnClose();
}

void HookHelper::OnCloseRange(unsigned int first, unsigned int last) {
    // M-13: close_range(2) closes a whole range in one syscall and therefore
    // never goes through the hooked close()/__close(), leaving one stale
    // FdContext per closed descriptor (memory growth in long-lived processes
    // plus a context that can be observed on a later reuse of the fd number).
    //
    // Collect the tracked fds that fall inside [first, last] while holding the
    // bucket locks, then clear them outside the locks: OnClose() wakes waiters
    // (ReactorElement::OnClose -> Trigger -> Processer::Wakeup), which must not
    // run under a bucket mutex.
    std::vector<int> victims;
    for (int i = 0; i <= kBucketCount; ++i) {
        std::unique_lock<std::mutex> lock(bucketMtx_[i]);
        Slots& bucket = buckets_[i];
        for (Slots::iterator itr = bucket.begin(); itr != bucket.end(); ++itr) {
            int fd = itr->first;
            if (fd < 0) continue;
            if ((unsigned int)fd < first || (unsigned int)fd > last) continue;
            victims.push_back(fd);
        }
    }

    for (size_t i = 0; i < victims.size(); ++i) OnClose(victims[i]);
}

void HookHelper::OnDup(int from, int to) {
    FdContextPtr ctx = GetFdContext(from);
    if (!ctx) {
        // from未被跟踪(如普通文件), to上若有残留的context则已失效
        OnClose(to);
        return;
    }

    Insert(to, ctx->Clone(to));
}

void HookHelper::Restore(int fd, FdContextPtr const& closedCtx) {
    if (closedCtx && !GetFdContext(fd)) Insert(fd, closedCtx->Clone(fd));
}

HookHelper::FdSlotPtr HookHelper::GetSlot(int fd) {
    int bucketIdx = fd & kBucketCount;
    std::unique_lock<std::mutex> lock(bucketMtx_[bucketIdx]);
    auto& bucket = buckets_[bucketIdx];
    auto itr = bucket.find(fd);
    if (itr == bucket.end()) return FdSlotPtr();
    return itr->second;
}

FdContextPtr HookHelper::GetFdContext(int fd) {
    FdSlotPtr slot = GetSlot(fd);
    if (!slot) return FdContextPtr();

    std::unique_lock<LFLock> lock(slot->lock_);
    FdContextPtr ctx(slot->ctx_);
    return ctx;
}
ALWAYS_INLINE HookHelper::FdSlotPtr& HookHelper::GetOrCreateSlot(int fd) {
    int bucketIdx = fd & kBucketCount;
    std::unique_lock<std::mutex> lock(bucketMtx_[bucketIdx]);
    auto& bucket = buckets_[bucketIdx];
    FdSlotPtr& slot = bucket[fd];
    if (!slot) slot.reset(new FdSlot);
    return slot;
    // lock.unlock();
}
void HookHelper::Insert(int fd, FdContextPtr ctx) {
    // int bucketIdx = fd & kBucketCount;
    // std::unique_lock<std::mutex> lock(bucketMtx_[bucketIdx]);
    // auto& bucket = buckets_[bucketIdx];
    // FdSlotPtr& slot = bucket[fd];
    // if (!slot) slot.reset(new FdSlot);
    // lock.unlock();
    FdSlotPtr& slot = GetOrCreateSlot(fd);

    FdContextPtr closedCtx;
    {
        std::unique_lock<LFLock> lock2(slot->lock_);
        closedCtx.swap(slot->ctx_);
        slot->ctx_ = ctx;
    }
    // lock2.unlock();

    if (closedCtx) closedCtx->OnClose();
}

}  // namespace co
