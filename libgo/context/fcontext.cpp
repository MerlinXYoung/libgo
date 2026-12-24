#include "fcontext.h"
#include "context.h"
#include <memory>
#include <string.h>

#if defined(LIBGO_SYS_Unix)
#include <sys/mman.h>
#endif

namespace co
{
#if defined(LIBGO_SYS_Unix)
    __attribute__((noinline)) fcontext_t& Context::GetTlsContext()
    {
        static thread_local fcontext_t tls_context;
        // 防止编译器把本函数当作纯函数, 合并多次调用
        asm volatile("");
        return tls_context;
    }
#endif

    stack_malloc_fn_t& StackTraits::MallocFunc()
    {
        static stack_malloc_fn_t fn = &::std::malloc;
        return fn;
    }
    stack_free_fn_t& StackTraits::FreeFunc()
    {
        static stack_free_fn_t fn = &::std::free;
        return fn;
    }
    int& StackTraits::GetProtectStackPageSize()
    {
        static int size = 0;
        return size;
    }
#if defined(LIBGO_SYS_Unix)
    bool StackTraits::ProtectStack(void* stack, std::size_t size, int pageSize)
    {
        if (!pageSize) return false;

        if ((int)size <= getpagesize() * (pageSize + 1))
            return false;

        void *protect_page_addr = ((std::size_t)stack & 0xfff) ? (void*)(((std::size_t)stack & ~(std::size_t)0xfff) + 0x1000) : stack;
        if (-1 == mprotect(protect_page_addr, getpagesize() * pageSize, PROT_NONE)) {
            DebugPrint(dbg_task, "origin_addr:%p, align_addr:%p, page_size:%d, protect_page:%u, protect stack stack error: %s",
                    stack, protect_page_addr, getpagesize(), pageSize, strerror(errno));
            return false;
        } else {
            DebugPrint(dbg_task, "origin_addr:%p, align_addr:%p, page_size:%d, protect_page:%u, protect stack success.",
                    stack, protect_page_addr, pageSize, getpagesize());
            return true;
        }
    }
    void StackTraits::UnprotectStack(void *stack, int pageSize)
    {
        if (!pageSize) return ;

        void *protect_page_addr = ((std::size_t)stack & 0xfff) ? (void*)(((std::size_t)stack & ~(std::size_t)0xfff) + 0x1000) : stack;
        if (-1 == mprotect(protect_page_addr, getpagesize() * pageSize, PROT_READ|PROT_WRITE)) {
            DebugPrint(dbg_task, "origin_addr:%p, align_addr:%p, page_size:%d, protect_page:%u, protect stack stack error: %s",
                    stack, protect_page_addr, getpagesize(), pageSize, strerror(errno));
        } else {
            DebugPrint(dbg_task, "origin_addr:%p, align_addr:%p, page_size:%d, protect_page:%u, protect stack success.",
                    stack, protect_page_addr, pageSize, getpagesize());
        }
    }
#else //defined(LIBGO_SYS_Unix)
    bool StackTraits::ProtectStack(void* stack, std::size_t size, int pageSize)
    {
        return false;
    }

    void StackTraits::UnprotectStack(void *stack, int pageSize)
    {
        return ;
    }
#endif //defined(LIBGO_SYS_Unix)

} //namespace co

