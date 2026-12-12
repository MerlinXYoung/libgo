#pragma once
#include <atomic>
#include <functional>
#include <limits>
#include <memory>

#include "../common/config.h"
#include "../common/clock.h"
#include "../common/spinlock.h"
#include "../sync/channel.h"

namespace co {

// 连接池
// @typename Connection: 连接类型
//
// 生命周期契约(修复 H-06 后):
//   返回的 ConnectionPtr 可以比 ConnectionPool 对象活得久. 池对象析构时会把
//   仍留在池中的空闲连接全部销毁, 并把内部状态标记为关闭; 之后归还的连接
//   (无论来自池析构前还是析构后借出的 ConnectionPtr) 都会直接销毁, 不会泄漏.
//   归还路径只依赖内部共享状态(shared_ptr<State>), 不再捕获池对象的 this.
template <typename Connection>
class ConnectionPool
{
public:
    typedef std::shared_ptr<Connection> ConnectionPtr;
    typedef std::function<Connection*()> Factory;
    typedef std::function<void(Connection*)> Deleter;
    typedef std::function<bool(Connection*)> CheckAlive;

    // @Factory: 创建连接的工厂
    // @Deleter: 销毁连接, 传递NULL时会使用delete删除连接.
    // @maxConnection: 最大连接数, 0表示不限数量
    // @maxIdleConnection: 最大空闲连接数, 0表示不限数量
    // 注意：Factory和Deleter的调用可能会并行.
    explicit ConnectionPool(Factory f, Deleter d = NULL, size_t maxConnection = 0, size_t maxIdleConnection = 0)
        : state_(new State(f, d, maxConnection, maxIdleConnection))
    {
    }

    ~ConnectionPool()
    {
        // 1. 先关闭归还路径: 之后到达的归还一律直接销毁连接(见 State::Put).
        state_->Shutdown();

        // 2. 销毁仍留在池中的空闲连接.
        Connection* ptr = nullptr;
        while (state_->channel_.TryPop(ptr)) {
            state_->Destroy(ptr);
        }

        // 注意: 池析构时仍有调用者阻塞在 Get() 的等待路径上属于使用错误
        // (析构池与调用 Get 并发), 不在本修复的契约内; 这里不 Close channel
        // 以避免把「挂起等待」变成「在协程内抛异常」的新崩溃路径.

        // state_ 由所有外借的 ConnectionPtr 的 deleter 共同持有, 因此外借连接
        // 在本对象析构后仍然可以安全释放(见 State::Put / State::Destroy).
    }

    // 预创建一些连接
    // @nConnection: 连接数量, 大于maxIdleConnection_的部分无效
    void Reserve(size_t nConnection)
    {
        size_t target = nConnection;
        if (state_->maxIdleConnection_ != 0 && target > state_->maxIdleConnection_)
            target = state_->maxIdleConnection_;

        for (size_t i = Count(); i < target; ++i)
        {
            Connection* connection = CreateOne();
            if (!connection) break;
            if (!state_->channel_.TryPush(connection)) {
                state_->Destroy(connection);
                break;
            }
        }
    }

    // 获取一个连接
    // 如果池空了并且连接数达到上限, 则会等待
    // 返回的智能指针销毁时, 会自动将连接归还给池
    ConnectionPtr Get(CheckAlive checkAliveOnGet = NULL,
            CheckAlive checkAliveOnPut = NULL)
    {
        Connection* connection = nullptr;
retry_get:
        if (state_->channel_.TryPop(connection)) {
            if (checkAliveOnGet && !checkAliveOnGet(connection)) {
                state_->Destroy(connection);
                connection = nullptr;
                goto retry_get;
            }

            return Out(connection, checkAliveOnPut);
        }

        connection = CreateOne();
        if (connection)
            return Out(connection, checkAliveOnPut);

        state_->channel_ >> connection;
        if (checkAliveOnGet && !checkAliveOnGet(connection)) {
            state_->Destroy(connection);
            connection = nullptr;
            goto retry_get;
        }

        return Out(connection, checkAliveOnPut);
    }

    // 获取一个连接
    // 如果池空了并且连接数达到上限, 则会等待
    // 返回的智能指针销毁时, 会自动将连接归还给池
    //
    // @timeout: 等待超时时间, 仅在协程中有效, 例: std::chrono::seconds(1)
    // @checkAliveOnGet: 申请时检查连接是否还有效
    // @checkAliveOnPut: 归还时检查连接是否还有效
    ConnectionPtr Get(FastSteadyClock::duration timeout,
            CheckAlive checkAliveOnGet = NULL,
            CheckAlive checkAliveOnPut = NULL)
    {
        FastSteadyClock::time_point deadline = FastSteadyClock::now() + timeout;
        Connection* connection = nullptr;
retry_get:
        if (state_->channel_.TryPop(connection)) {
            if (checkAliveOnGet && !checkAliveOnGet(connection)) {
                state_->Destroy(connection);
                connection = nullptr;
                goto retry_get;
            }

            return Out(connection, checkAliveOnPut);
        }

        connection = CreateOne();
        if (connection)
            return Out(connection, checkAliveOnPut);

        if (state_->channel_.TimedPop(connection, deadline)) {
            if (checkAliveOnGet && !checkAliveOnGet(connection)) {
                state_->Destroy(connection);
                connection = nullptr;
                goto retry_get;
            }

            return Out(connection, checkAliveOnPut);
        }

        return ConnectionPtr();
    }

    size_t Count()
    {
        return state_->count_.load();
    }

private:
    // 池的共享状态: 由 ConnectionPool 对象和所有外借连接的 deleter 共同持有.
    // 归还/销毁连接只依赖本对象, 不依赖 ConnectionPool 的地址.
    struct State
    {
        State(Factory const& f, Deleter const& d, size_t maxConnection, size_t maxIdleConnection)
            : factory_(f), deleter_(d), count_(0),
            maxConnection_(maxConnection),
            maxIdleConnection_(maxIdleConnection == 0 ? maxConnection : maxIdleConnection),
            channel_(IdleCapacity(maxIdleConnection_))
        {
            if (!deleter_) {
                deleter_ = [](Connection * ptr){ delete ptr; };
            }
        }

        // 空闲队列容量.
        // 注意: libgo 的 Channel(capacity == 0) 是「无缓冲会合通道」, push 必须
        // 有等待中的 pop 才成功, 不能当作「不限容量」使用. 因此 maxIdleConnection
        // 为 0(不限) 时用 SIZE_MAX 作为容量, 使队列无上限地增长.
        static size_t IdleCapacity(size_t maxIdleConnection)
        {
            return maxIdleConnection == 0 ? (std::numeric_limits<size_t>::max)()
                                         : maxIdleConnection;
        }

        // 归还一个连接: 池已关闭则直接销毁, 否则放回空闲队列.
        void Put(Connection* connection)
        {
            mutex_.lock();
            if (stopped_) {
                mutex_.unlock();
                Destroy(connection);
                return;
            }
            bool ok = channel_.TryPush(connection);
            mutex_.unlock();

            if (!ok) {
                Destroy(connection);
            }
        }

        // 销毁一个连接(连接计数与用户 deleter 的唯一入口).
        void Destroy(Connection* connection)
        {
            --count_;
            deleter_(connection);
        }

        // 关闭归还路径. 与 Put 通过 mutex_ 互斥, 保证:
        //   - Shutdown() 返回前已成功入队的连接, 都能被池析构函数取走销毁;
        //   - Shutdown() 之后到达的归还, 一律走 Destroy, 不会滞留在 channel 里.
        void Shutdown()
        {
            mutex_.lock();
            stopped_ = true;
            mutex_.unlock();
        }

        Factory factory_;
        Deleter deleter_;
        std::atomic<size_t> count_;
        size_t maxConnection_;
        size_t maxIdleConnection_;
        Channel<Connection*> channel_;
        LFLock mutex_;
        bool stopped_ = false;   // 由 mutex_ 保护
    };

    Connection* CreateOne()
    {
        // maxConnection_ == 0 表示不限数量(H-02): 此时不做上限判断.
        if (state_->maxConnection_ != 0) {
            size_t n = state_->count_.fetch_add(1) + 1;
            if (n > state_->maxConnection_) {
                --state_->count_;
                return nullptr;
            }
        } else {
            ++state_->count_;
        }

        Connection *ret = state_->factory_();
        if (!ret)
            --state_->count_;
        return ret;
    }

    ConnectionPtr Out(Connection* connection, CheckAlive checkAliveOnPut)
    {
        if (!connection)
            return ConnectionPtr();

        // 捕获共享状态而不是 this: 池对象先析构时, deleter 仍然有效.
        std::shared_ptr<State> state = state_;
        return ConnectionPtr(connection, [state, checkAliveOnPut](Connection* ptr){
                    if (checkAliveOnPut && !checkAliveOnPut(ptr)) {
                        state->Destroy(ptr);
                        return ;
                    }

                    state->Put(ptr);
                });
    }

private:
    std::shared_ptr<State> state_;
};

} // namespace co
