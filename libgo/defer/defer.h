#pragma once

#include <utility>

namespace co
{
    struct dismisser
    {
        virtual bool dismiss() = 0;

        static dismisser*& GetLastDefer();
        static void SetLastDefer(dismisser*);
        static void ClearLastDefer(dismisser*);
    };

    template<typename Func>
    class __defer : public dismisser
    {
    public:
        explicit __defer(Func && on_exit_scope)
            : on_exit_scope_(on_exit_scope), dismiss_(false) 
        {
            SetLastDefer(this);
        }

        __defer(__defer && other)
            : on_exit_scope_(std::forward<Func>(other.on_exit_scope_))
        {
            dismiss_ = other.dismiss_;
            other.dismiss_ = true;
            SetLastDefer(this);
        }

        __defer& operator=(__defer && other)
        {
            on_exit_scope_ = std::forward<Func>(other.on_exit_scope_);
            dismiss_ = other.dismiss_;
            other.dismiss_ = true;
            SetLastDefer(this);
            return *this;
        }

        ~__defer() noexcept
        {
            if (GetLastDefer() == this) {
                ClearLastDefer(this);
            }

            // 析构函数里绝不能让异常逃逸(否则 std::terminate), 回调抛异常就吞掉.
            if (!dismiss_) {
                try {
                    on_exit_scope_();
                } catch (...) {
                }
            }
        }

        virtual bool dismiss() override
        {
            if (!dismiss_) {
                dismiss_ = true;
                return true;
            } else {
                return false;
            }
        }

    private:
        Func on_exit_scope_;
        bool dismiss_;

    private: // noncopyable
        __defer(__defer const &) = delete;
        __defer& operator=(__defer const &) = delete;
    };

    struct __defer_op
    {
        template <typename Func>
        __defer<Func> operator-(Func && func)
        {
            return __defer<Func>(std::forward<Func>(func));
        }
    };

    dismisser& GetLastDefer();

} // namespace co

