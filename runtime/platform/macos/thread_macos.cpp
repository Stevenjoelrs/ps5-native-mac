// macOS implementation of platform/thread.hpp.
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>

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

qos_class_t HostQos(ThreadQos q) {
    switch (q) {
        case ThreadQos::Default: return QOS_CLASS_DEFAULT;
        case ThreadQos::UserInteractive: return QOS_CLASS_USER_INTERACTIVE;
        case ThreadQos::UserInitiated: return QOS_CLASS_USER_INITIATED;
        case ThreadQos::Utility: return QOS_CLASS_UTILITY;
        case ThreadQos::Background: return QOS_CLASS_BACKGROUND;
    }
    return QOS_CLASS_DEFAULT;
}

pthread_t Handle(std::uintptr_t h) { return reinterpret_cast<pthread_t>(h); }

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
    pthread_attr_set_qos_class_np(&attr, HostQos(options.qos), 0);  // explicit: never inherit a promoted creator
    pthread_t t = nullptr;
    const int e = pthread_create(&t, &attr, &Trampoline, block);
    pthread_attr_destroy(&attr);
    if (e != 0) {
        delete block;
        return Status::Fail(e == EAGAIN ? Err::NoMemory : Err::Os, e);
    }
    out->handle_ = reinterpret_cast<std::uintptr_t>(t);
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

// PX-THREAD-QOS: macOS has no persistent cross-thread QoS setter (pthread_override_qos_class_start_np
// is a donation that ends with its token), so only the calling thread retunes itself.
Status Thread::SetQos(ThreadQos qos) {
    if (handle_ == 0) return Status::Fail(Err::Invalid);
    if (!pthread_equal(pthread_self(), Handle(handle_))) return Status::Fail(Err::Unsupported);
    SetCurrentThreadQos(qos);
    return Status::Ok();
}

void SetCurrentThreadQos(ThreadQos qos) {
    (void)pthread_set_qos_class_self_np(HostQos(qos), 0);
}

std::uint64_t CurrentThreadId() {
    std::uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return id;
}

void SetCurrentThreadName(const char* name) {
    if (name == nullptr) return;
    char truncated[64];  // MAXTHREADNAMESIZE
    std::snprintf(truncated, sizeof truncated, "%s", name);
    (void)pthread_setname_np(truncated);  // macOS names only the calling thread
}

Status SetCurrentThreadAffinityHint(std::uint64_t cpu_mask) {
    if (cpu_mask == 0) return Status::Fail(Err::Invalid);
    // THREAD_AFFINITY_POLICY returns KERN_NOT_SUPPORTED on Apple Silicon; scheduling is steered by QoS.
    return Status::Fail(Err::Unsupported);
}

void YieldThread() { sched_yield(); }

Status CurrentThreadStack(StackRange* out) {
    if (out == nullptr) return Status::Fail(Err::Invalid);
    pthread_t self = pthread_self();
    const auto high = reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(self));  // top of stack
    const std::size_t size = pthread_get_stacksize_np(self);
    out->high = static_cast<std::uint64_t>(high);
    out->low = out->high - size;
    return Status::Ok();
}

}  // namespace rt::platform
