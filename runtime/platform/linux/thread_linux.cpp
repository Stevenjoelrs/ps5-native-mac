// Linux implementation of platform/thread.hpp (test host).
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "platform/memory.hpp"
#include "platform/thread.hpp"

namespace rt::platform {

namespace {

constexpr std::size_t kMinStack = 64 * 1024;

struct StartBlock {
    ThreadFn fn;
    void* arg;
    char name[64];
};

void* Trampoline(void* p) {
    StartBlock block = *static_cast<StartBlock*>(p);
    delete static_cast<StartBlock*>(p);
    if (block.name[0] != '\0') SetCurrentThreadName(block.name);
    block.fn(block.arg);
    return nullptr;
}

std::size_t RoundStack(std::size_t size) {
    if (size < kMinStack) size = kMinStack;
    const std::size_t page = PageSize();
    return (size + page - 1) & ~(page - 1);
}

pthread_t Handle(std::uintptr_t h) {
    pthread_t t;
    static_assert(sizeof(pthread_t) <= sizeof(std::uintptr_t));
    std::memcpy(&t, &h, sizeof t);
    return t;
}

std::uintptr_t FromHandle(pthread_t t) {
    std::uintptr_t h = 0;
    std::memcpy(&h, &t, sizeof t);
    return h;
}

}  // namespace

Thread::~Thread() {
    if (joinable_) {
        std::fprintf(stderr, "rt::platform::Thread destroyed while joinable\n");
        std::abort();
    }
}

Thread::Thread(Thread&& other) noexcept : handle_(other.handle_), joinable_(other.joinable_) {
    other.handle_ = 0;
    other.joinable_ = false;
}

Thread& Thread::operator=(Thread&& other) noexcept {
    if (this != &other) {
        if (joinable_) {
            std::fprintf(stderr, "rt::platform::Thread overwritten while joinable\n");
            std::abort();
        }
        handle_ = other.handle_;
        joinable_ = other.joinable_;
        other.handle_ = 0;
        other.joinable_ = false;
    }
    return *this;
}

Status Thread::Create(const ThreadOptions& options, ThreadFn fn, void* arg, Thread* out) {
    if (fn == nullptr || out == nullptr || out->joinable_) return Status::Fail(Err::Invalid);
    auto* block = new (std::nothrow) StartBlock{fn, arg, {}};
    if (block == nullptr) return Status::Fail(Err::NoMemory);
    if (options.name != nullptr) std::snprintf(block->name, sizeof block->name, "%s", options.name);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (options.stack_size != 0) {
        const int e = pthread_attr_setstacksize(&attr, RoundStack(options.stack_size));
        if (e != 0) {
            pthread_attr_destroy(&attr);
            delete block;
            return Status::Fail(Err::Invalid, e);
        }
    }
    // ThreadQos is ignored on the Linux test host (no unprivileged equivalent worth emulating).
    pthread_t t;
    const int e = pthread_create(&t, &attr, &Trampoline, block);
    pthread_attr_destroy(&attr);
    if (e != 0) {
        delete block;
        return Status::Fail(e == EAGAIN ? Err::NoMemory : Err::Os, e);
    }
    out->handle_ = FromHandle(t);
    out->joinable_ = true;
    return Status::Ok();
}

Status Thread::Join() {
    if (!joinable_) return Status::Fail(Err::Invalid);
    const int e = pthread_join(Handle(handle_), nullptr);
    if (e != 0) return Status::Fail(Err::Os, e);
    joinable_ = false;
    return Status::Ok();
}

Status Thread::Detach() {
    if (!joinable_) return Status::Fail(Err::Invalid);
    const int e = pthread_detach(Handle(handle_));
    if (e != 0) return Status::Fail(Err::Os, e);
    joinable_ = false;
    return Status::Ok();
}

Status Thread::SetQos(ThreadQos qos) {
    (void)qos;
    return handle_ == 0 ? Status::Fail(Err::Invalid) : Status::Fail(Err::Unsupported);
}

void SetCurrentThreadQos(ThreadQos qos) { (void)qos; }

std::uint64_t CurrentThreadId() { return static_cast<std::uint64_t>(::syscall(SYS_gettid)); }

void SetCurrentThreadName(const char* name) {
    if (name == nullptr) return;
    char truncated[16];
    std::snprintf(truncated, sizeof truncated, "%s", name);
    (void)pthread_setname_np(pthread_self(), truncated);
}

Status SetCurrentThreadAffinityHint(std::uint64_t cpu_mask) {
    if (cpu_mask == 0) return Status::Fail(Err::Invalid);
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int cpu = 0; cpu < 64; ++cpu) {
        if ((cpu_mask >> cpu) & 1u) CPU_SET(cpu, &set);
    }
    const int e = pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    if (e == EINVAL) return Status::Fail(Err::Invalid, e);  // no online CPU in the mask
    return e == 0 ? Status::Ok() : Status::Fail(Err::Os, e);
}

void YieldThread() { sched_yield(); }

Status CurrentThreadStack(StackRange* out) {
    if (out == nullptr) return Status::Fail(Err::Invalid);
    pthread_attr_t attr;
    if (const int e = pthread_getattr_np(pthread_self(), &attr); e != 0) return Status::Fail(Err::Os, e);
    void* low = nullptr;
    std::size_t size = 0;
    const int e = pthread_attr_getstack(&attr, &low, &size);
    pthread_attr_destroy(&attr);
    if (e != 0) return Status::Fail(Err::Os, e);
    out->low = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(low));
    out->high = out->low + size;
    return Status::Ok();
}

}  // namespace rt::platform
