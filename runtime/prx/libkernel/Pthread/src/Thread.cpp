// Ported from AnyPS5 core/libs/prx/libkernel/Pthread/src/Thread.cpp (GPL-2.0, commit 5507642).
//
// Native macOS arm64 port (ABI_BRIDGE.md §6.1):
//  * The guest stack is guest memory (platform::Reserve/Commit with a no-access guard page below it) and the
//    host stack is separate: max(2 x guest stack, 512 KiB), owned by a platform::Thread. AnyPS5 on Linux ran
//    the guest on the host stack (pthread_attr_setstack over its guest mapping) and measured the host reserve
//    through pthread_getattr_np, which macOS lacks; none of that is needed when the stacks are separate.
//  * The guest entry, guest cleanup handlers, scePthreadOnce init routines run through rt::guest::Call
//    (never a direct call through a guest function pointer); the bridge makes the host thread a guest thread
//    with rt::guest::ThreadEnter before the entry and tears it down with ThreadLeave afterwards.
//  * Detached threads free their own guest stack after the guest part has finished (AnyPS5 reaped retired
//    stacks by polling /proc/self/task/<tid>, Linux-only, because its host thread still ran on them).
//  * Per-thread CPU clocks: rt::prxhost::ThreadCpuClock (macOS: thread_info on the thread's Mach port).
//  * Guest stacks are mapped in the guest arena through libkernel's DoMapAnon/DoMprotect (P-5); the guest TLS
//    block placement is the bridge's (R-10).
#include "../include/Pthread.hpp"
#include "../include/ThreadLifecycle.hpp"
#include "../include/Cancel.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"  // PS5_PAGE_SIZE
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <utility>
#include <vector>
#include <string>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <system_error>

#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <pthread.h>

#include "platform/memory.hpp"
#include "rt/guest_call.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include <condition_variable>
#include <mutex>

static constexpr int SCE_OK = 0;

static constexpr std::size_t DEFAULT_STACK_SIZE = 1u << 20;
static constexpr std::size_t MIN_HOST_STACK = 512u << 10;
static constexpr int DETACH_DETACHED = 1;
static constexpr std::size_t THREAD_NAME_CAPACITY = 32;
// CleanupHandler::onHeap marker for handlers whose routine is native runtime code (scePthreadOnce's reset),
// not a guest function. Guest pushes always store 0 there.
static constexpr int CLEANUP_NATIVE_ROUTINE = 0x5654414e;  // 'NATV'

// PX-THREAD-QOS: PS5 priorities run 256 (highest) .. 767 (lowest), 700 is the default (Attr.cpp). Map the
// bands onto macOS QoS so a title's time-critical mixer/render thread is not descheduled behind worker
// threads when the machine is loaded; that starvation is audible as crackle (the mixer misses grains).
static rt::platform::ThreadQos QosForGuestPriority(int priority) {
    if (priority < 256) return rt::platform::ThreadQos::Default;  // titles that pass 0: no request, not highest
    if (priority <= 449) return rt::platform::ThreadQos::UserInteractive;
    if (priority <= 599) return rt::platform::ThreadQos::UserInitiated;
    if (priority <= 700) return rt::platform::ThreadQos::Default;
    return rt::platform::ThreadQos::Utility;
}

static bool TraceThreads() {
    static const bool on = [] { const char* e = std::getenv("APS5_TRACE_THREADS"); return e && e[0] != '0'; }();
    return on;
}

struct ThreadArgs {
    PthreadEntry entry;
    void* arg;
    PthreadPrivate* self;
    sigset_t signalMask;
};

static std::atomic<thread_dtors_func_t> threadDtors{nullptr};
static std::atomic<get_thread_atexit_count_func_t> threadAtexitCount{nullptr};
static std::atomic<thread_atexit_report_func_t> threadAtexitReport{nullptr};

struct GuestThreadState {
    PthreadPrivate* current = nullptr;
    bool finishing = false;
    bool exiting = false;
    int cancelState = GUEST_CANCEL_ENABLE;
    int cancelType = GUEST_CANCEL_DEFERRED;
    CleanupHandler* cleanupHandlers = nullptr;
};
static GuestThreadState& CurrentGuestState() {
    static thread_local GuestThreadState state;
    return state;
}
static std::mutex stackLock;
static std::map<PthreadPrivate*, std::pair<std::uintptr_t, std::uintptr_t>> liveStacks;
static std::map<std::uintptr_t, std::size_t> protectedStackPages;

// Guest stack mappings (whole mapping incl. guard) so DirectMemory can refuse guest mappings over them.
struct GuestStackMapping {
    std::uintptr_t mappingEnd;
    std::uintptr_t stackStart;
    std::uintptr_t stackEnd;
};
static std::mutex guestStackMappingsLock;
static std::map<std::uintptr_t, GuestStackMapping> guestStackMappings;

static void RegisterGuestStackMapping(PthreadPrivate* thread) {
    const auto mappingStart = reinterpret_cast<std::uintptr_t>(thread->guestStack);
    const auto stackStart = reinterpret_cast<std::uintptr_t>(thread->stackAddress);
    std::lock_guard lock(guestStackMappingsLock);
    guestStackMappings[mappingStart] = {mappingStart + thread->guestStackBytes, stackStart, stackStart + thread->stackSize};
}

static void UnregisterGuestStackMapping(void* mapping) {
    std::lock_guard lock(guestStackMappingsLock);
    guestStackMappings.erase(reinterpret_cast<std::uintptr_t>(mapping));
}

static std::size_t GuestStackGuard() {
    // At least the PS5 page, and a whole host page so the guard really faults (16 KiB on macOS arm64).
    return std::max<std::size_t>(PS5_PAGE_SIZE, rt::platform::PageSize());
}

static std::size_t RoundUp(std::size_t value, std::size_t unit) {
    return (value + unit - 1) / unit * unit;
}

// Guest stack: [guard (no access)][usable stack (RW)], usable size rounded up to the host page.
// P-5: the stack is guest memory in the guest arena, mapped through libkernel's own region table
// (DoMapAnon + DoMprotect), so it lies in the PS5 application area and sceKernelVirtualQuery /
// sceKernelQueryMemoryProtection report it like any anonymous mapping (PS5 libkernel maps thread stacks
// with mmap too). The guard is a 16 KiB (PS5 page = macOS page) no-access range below the stack.
static void AllocateGuestStack(PthreadPrivate* thread, std::size_t usableBytes) {
    const std::size_t page = rt::platform::PageSize();
    const std::size_t guard = GuestStackGuard();
    const std::size_t usable = RoundUp(usableBytes, std::max<std::size_t>(PS5_PAGE_SIZE, page));
    const std::size_t bytes = usable + guard;
    constexpr int GuestReadWrite = 0x3;
    void* mapping = nullptr;
    if (const int result = DoMapAnon(&mapping, bytes, GuestReadWrite, 0, PS5_PAGE_SIZE); result != 0) {
        char message[128];
        std::snprintf(message, sizeof(message), "scePthreadCreate: cannot map the guest thread stack (0x%zx bytes): 0x%x", bytes, static_cast<unsigned>(result));
        throw std::runtime_error(message);
    }
    try {
        if (const int result = DoMprotect(mapping, guard, 0); result != 0) throw std::runtime_error("scePthreadCreate: cannot protect the guest stack guard");
    } catch (...) {
        (void)DoMunmap(mapping, bytes);
        throw;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(mapping);
    thread->guestStack = mapping;
    thread->guestStackBytes = bytes;
    thread->stackAddress = reinterpret_cast<void*>(base + guard);
    thread->stackSize = usable;
    RegisterGuestStackMapping(thread);
}

static void FreeGuestStack(PthreadPrivate* thread) {
    if (thread->guestStack == nullptr) return;
    void* const mapping = thread->guestStack;
    UnregisterGuestStackMapping(mapping);
    try {
        if (DoMunmap(mapping, thread->guestStackBytes) != 0) std::fprintf(stderr, "[thread] cannot release guest stack %p\n", mapping);
    } catch (const std::exception& error) {
        // The guest unmapped (part of) its own stack, or GPU work still leases it: loud, not fatal here.
        std::fprintf(stderr, "[thread] cannot release guest stack %p: %s\n", mapping, error.what());
    }
    thread->guestStack = nullptr;
    thread->guestStackBytes = 0;
}

// The calling thread's guest stack: for scePthreadCreate threads the one allocated above; for any other
// guest thread (the initial thread the loader created) the bridge knows it.
static bool CurrentStack(std::uintptr_t* low, std::uintptr_t* high) {
    if (CurrentGuestState().current && CurrentGuestState().current->stackAddress) {
        *low = reinterpret_cast<std::uintptr_t>(CurrentGuestState().current->stackAddress);
        *high = *low + CurrentGuestState().current->stackSize;
        return true;
    }
    std::uint64_t lo = 0, hi = 0;
    if (!rt::guest::CurrentGuestStack("guest thread stack query", &lo, &hi) || hi <= lo) return false;
    *low = static_cast<std::uintptr_t>(lo);
    *high = static_cast<std::uintptr_t>(hi);
    return true;
}

static void SetStackFromBridge(PthreadPrivate* thread) {
    std::uintptr_t low = 0;
    std::uintptr_t high = 0;
    if (!CurrentStack(&low, &high)) throw std::runtime_error("scePthreadSelf: the calling host thread has no guest stack");
    thread->stackAddress = reinterpret_cast<void*>(low);
    thread->stackSize = static_cast<std::size_t>(high - low);
}

static void RegisterStack(PthreadPrivate* self) {
    std::uintptr_t low = 0;
    std::uintptr_t high = 0;
    if (!CurrentStack(&low, &high))
        throw std::runtime_error("Cannot query guest thread stack");
    std::lock_guard lock(stackLock);
    liveStacks[self] = {low, high};
}

static void RestoreStackPages(std::uintptr_t start, std::size_t bytes) noexcept {
    // Guest stack pages are host-page aligned by construction (AllocateGuestStack); a guest mprotect of a
    // sub-page range is recorded by libkernel's region table and widened there (ABI_BRIDGE.md §9).
    const std::size_t page = rt::platform::PageSize();
    const std::uintptr_t lo = start / page * page;
    const std::uintptr_t hi = RoundUp(start + bytes, page);
    const auto st = rt::platform::Protect(lo, hi - lo, rt::platform::ProtReadWrite);
    if (!st) std::fprintf(stderr, "[thread] cannot restore the protection of guest stack pages 0x%llx+0x%zx at thread exit: %s\n", static_cast<unsigned long long>(start), bytes, rt::platform::ErrName(st.err));
}

void NoteGuestStackProtection(std::uintptr_t start, std::size_t bytes, bool readWrite) {
    std::lock_guard lock(stackLock);
    auto it = protectedStackPages.upper_bound(start);
    if (it != protectedStackPages.begin() && std::prev(it)->first + std::prev(it)->second > start) --it;
    while (it != protectedStackPages.end() && it->first < start + bytes) it = protectedStackPages.erase(it);
    if (!readWrite) protectedStackPages[start] = bytes;
}

static void UnregisterStack(PthreadPrivate* self) {
    std::lock_guard lock(stackLock);
    if (const auto found = liveStacks.find(self); found != liveStacks.end()) {
        const auto [low, high] = found->second;
        for (auto it = protectedStackPages.begin(); it != protectedStackPages.end();) {
            if (it->first < high && it->first + it->second > low) {
                RestoreStackPages(it->first, it->second);
                it = protectedStackPages.erase(it);
            } else {
                ++it;
            }
        }
    }
    liveStacks.erase(self);
}

bool GuestThreadStack(std::uintptr_t address, std::uintptr_t* start, std::uintptr_t* end) {
    {
        std::lock_guard lock(stackLock);
        for (const auto& [thread, range] : liveStacks) {
            if (address >= range.first && address < range.second) {
                *start = range.first;
                *end = range.second;
                return true;
            }
        }
    }
    std::uintptr_t low = 0;
    std::uintptr_t high = 0;
    if (CurrentGuestState().current && CurrentStack(&low, &high) && address >= low && address < high) {
        *start = low;
        *end = high;
        return true;
    }
    return false;
}

bool GuestThreadStackHostRangeOverlaps(std::uintptr_t start, std::uintptr_t end) {
    std::lock_guard lock(guestStackMappingsLock);
    auto it = guestStackMappings.upper_bound(start);
    if (it != guestStackMappings.begin()) --it;
    for (; it != guestStackMappings.end() && it->first < end; ++it) {
        const auto mappingStart = it->first;
        const auto& stack = it->second;
        if (start < stack.stackStart && end > mappingStart) return true;
        if (start < stack.mappingEnd && end > stack.stackEnd) return true;
    }
    return false;
}

struct CpuClockRegistry {
    std::mutex lock;
    std::map<int, PthreadPrivate*> threads;
    int nextThread = 100000;
    KernelCpumask processAffinity = DEFAULT_THREAD_AFFINITY;
};

static CpuClockRegistry& CpuClocks() {
    static auto* registry = new CpuClockRegistry();
    return *registry;
}

PthreadPrivate::PthreadPrivate(const PthreadAttrPrivate* attr) : _finished(false), _retval(nullptr), _detached(false), _adopted(false) {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    const auto* parent = CurrentGuestState().current;
    const KernelCpumask inherited = parent ? parent->affinity.load(std::memory_order_relaxed) : registry.processAffinity;
    affinity.store(attr && attr->_affinityExplicit ? attr->_affinity : inherited, std::memory_order_relaxed);
    constexpr int ExplicitSched = 0;
    const int inheritedPolicy = parent ? parent->schedPolicy.load(std::memory_order_relaxed) : schedPolicy.load(std::memory_order_relaxed);
    schedPolicy.store(attr && attr->_inheritsched == ExplicitSched ? attr->_schedpolicy : inheritedPolicy, std::memory_order_relaxed);
    if (registry.nextThread > static_cast<int>(CPU_CLOCK_ID_MASK))
        throw std::runtime_error("Guest thread CPU clock identifiers are exhausted");
    cpuClockThread = registry.nextThread++;
    registry.threads.emplace(cpuClockThread, this);
}

PthreadPrivate::~PthreadPrivate() {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    registry.threads.erase(cpuClockThread);
}

static void BindHostCpuClock(PthreadPrivate* self) {
    rt::prxhost::ThreadCpuClock clock{};
    int error = 0;
    if (!rt::prxhost::BindCurrentThreadCpuClock(&clock, &error))
        throw std::system_error(error, std::generic_category(), "Querying the guest thread CPU clock");
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    self->hostCpuClock = clock;
    self->hostCpuClockBound = true;
}

int GuestThreadCpuClockId(const PthreadPrivate* thread) {
    return static_cast<int>(CPU_CLOCK_BIT | static_cast<std::uint32_t>(thread->cpuClockThread));
}

void SetLiveGuestThreadsAffinity(KernelCpumask mask) {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    registry.processAffinity = mask;
    for (const auto& [id, thread] : registry.threads) {
        if (!thread->_finished.load(std::memory_order_acquire)) thread->affinity.store(mask, std::memory_order_relaxed);
    }
}

KernelCpumask LiveGuestThreadsAffinity() {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    KernelCpumask mask = 0;
    for (const auto& [id, thread] : registry.threads) {
        if (!thread->_finished.load(std::memory_order_acquire)) mask |= thread->affinity.load(std::memory_order_relaxed);
    }
    return mask;
}

bool GuestThreadIsLive(const PthreadPrivate* thread) {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    for (const auto& [id, live] : registry.threads) {
        if (live != thread) continue;
        return !live->_finished.load(std::memory_order_acquire);
    }
    return false;
}

bool LiveGuestThreadExists(std::int64_t tid) {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    for (const auto& [id, thread] : registry.threads) {
        if (!thread->_finished.load(std::memory_order_acquire) && thread->tid == tid) return true;
    }
    return false;
}

bool GuestThreadCpuNanos(int cpuClockThread, std::uint64_t* nanos) {
    auto& registry = CpuClocks();
    std::lock_guard lock(registry.lock);
    const auto found = registry.threads.find(cpuClockThread);
    if (found == registry.threads.end())
        return false;
    PthreadPrivate* thread = found->second;
    if (thread->_finished.load(std::memory_order_acquire))
        return false;
    if (!thread->hostCpuClockBound) {
        *nanos = 0;
        return true;
    }
    if (!rt::prxhost::ReadThreadCpuNanos(thread->hostCpuClock, nanos))
        throw std::runtime_error("Querying guest thread CPU time failed");
    return true;
}
static thread_local std::unique_ptr<PthreadPrivate> adoptedThread;
// scePthreadExit jumps back to the thread start routine with a host longjmp, discarding the native frames of
// the recompiled guest code in between without unwinding them (AnyPS5 does the same, because unwinding guest
// frames with the host unwinder fails). Recompiled code has no host destructors; library code that waits
// (ThreadCancel::WaitUntil) releases its locks before it can reach scePthreadExit. The guest stack is simply
// abandoned, as on a PS5.
static thread_local std::jmp_buf* threadExitJump = nullptr;

void ThreadLifecycle::SetThreadDtors(thread_dtors_func_t callback) {
    if (!callback)
        throw std::runtime_error("Thread destructor callback is null");
    thread_dtors_func_t expected = nullptr;
    if (!threadDtors.compare_exchange_strong(expected, callback))
        throw std::runtime_error("Thread destructor callback is already registered");
}

void ThreadLifecycle::SetThreadAtexitCount(get_thread_atexit_count_func_t callback) {
    if (!callback)
        throw std::runtime_error("Thread atexit count callback is null");
    get_thread_atexit_count_func_t expected = nullptr;
    if (!threadAtexitCount.compare_exchange_strong(expected, callback))
        throw std::runtime_error("Thread atexit count callback is already registered");
}

void ThreadLifecycle::SetThreadAtexitReport(thread_atexit_report_func_t callback) {
    if (!callback)
        throw std::runtime_error("Thread atexit report callback is null");
    thread_atexit_report_func_t expected = nullptr;
    if (!threadAtexitReport.compare_exchange_strong(expected, callback))
        throw std::runtime_error("Thread atexit report callback is already registered");
}

static void finishThread(PthreadPrivate* self, void* retval) {
    if (!self || self != CurrentGuestState().current)
        throw std::runtime_error("Finishing an unregistered guest thread");
    if (CurrentGuestState().finishing)
        throw std::runtime_error("Guest thread is already finishing");
    CurrentGuestState().finishing = true;
    CurrentGuestState().exiting = true;
    UnregisterStack(self);
    // The callback is a guest function (libc registers it via sceKernelSetThreadDtors): enter it through the
    // guest bridge, never as a host call.
    if (const auto callback = threadDtors.load())
        rt::guest::Call("sceKernelSetThreadDtors callback", rt::guest::Fn(callback), {});
    ThreadLifecycle::RunKeyDtors();
    {
        std::unique_lock<std::mutex> lk(self->_join_mtx);
        self->_retval = retval;
        self->_finished.store(true, std::memory_order_release);
    }
    self->_join_cv.NotifyAll();
}

bool ThreadCancel::Requested() {
    return CurrentGuestState().current && !CurrentGuestState().exiting && CurrentGuestState().cancelState == GUEST_CANCEL_ENABLE && CurrentGuestState().current->cancelPending.load();
}

void ThreadCancel::Check() {
    if (Requested()) scePthreadExit(GUEST_CANCELED);
}

static void PushCleanup(void (APS5_VABI* routine)(void*), void* argument, void* info, int kind) {
    auto* handler = static_cast<CleanupHandler*>(info);
    handler->routine = routine;
    handler->argument = argument;
    handler->onHeap = kind;
    handler->previous = CurrentGuestState().cleanupHandlers;
    CurrentGuestState().cleanupHandlers = handler;
}

void ThreadCancel::PushNativeCleanup(void (*routine)(void*), void* argument, CleanupHandler* handler) {
    PushCleanup(routine, argument, handler, CLEANUP_NATIVE_ROUTINE);
}

void* ThreadCancel::CleanupMark() {
    return CurrentGuestState().cleanupHandlers;
}

void ThreadCancel::CleanupRestore(void* mark) {
    CurrentGuestState().cleanupHandlers = static_cast<CleanupHandler*>(mark);
}

void ThreadCancel::BeginWait(TimedWait::Condition* condition) {
    if (!CurrentGuestState().current) return;
    std::lock_guard lock(CurrentGuestState().current->cancelLock);
    CurrentGuestState().current->cancelWait = condition;
}

void ThreadCancel::EndWait() {
    BeginWait(nullptr);
}

// Guest threads created by scePthreadCreate that have not finished their guest part. The initial guest thread
// waits on this after scePthreadExit (FreeBSD libthr: the process ends with exit(0) when its last thread exits).
// Never destroyed: the process exit that this wait leads to runs static destructors while the last worker may
// still be returning from LiveThreadRemove (seen under TSan).
struct LiveThreads {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t count = 0;
};
static LiveThreads& Live() {
    static auto* live = new LiveThreads;
    return *live;
}

static void LiveThreadAdd() {
    std::lock_guard lock(Live().mutex);
    ++Live().count;
}

static void LiveThreadRemove() {
    std::lock_guard lock(Live().mutex);
    --Live().count;
    Live().changed.notify_all();  // under the lock: the waiter cannot run on to exit before this returns
}

static void RunThread(std::unique_ptr<ThreadArgs> args) {
    APS5_LOG_OUT_DEBUG("RunThread entry=0x%llx arg=%p self=%p", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(args->entry)), args->arg, static_cast<void*>(args->self));
    const auto entry = args->entry;
    void* arg = args->arg;
    PthreadPrivate* self = args->self;
    BindHostCpuClock(self);
    TimedWait::BindThreadWaitState(&self->waitCount);
    CurrentGuestState().current = self;
    RegisterStack(self);
    const sigset_t signalMask = args->signalMask;
    args.reset();
    pthread_sigmask(SIG_SETMASK, &signalMask, nullptr);
    void* const result = reinterpret_cast<void*>(static_cast<std::uintptr_t>(
        rt::guest::Call("scePthreadCreate entry", rt::guest::Fn(entry), {rt::guest::Arg(arg)})));
    finishThread(self, result);
    CurrentGuestState().current = nullptr;
}

static void ReleaseThread(PthreadPrivate* thread) {
    if (thread->_adopted)
        return;
    if (thread->references.fetch_sub(1, std::memory_order_acq_rel) != 1)
        return;
    delete thread;
}


struct NativeThreadArgs {
    std::unique_ptr<ThreadArgs> guest;
    std::future<bool> start;
    std::promise<void> initialized;
};

static void StartNativeThread(void* opaque) {
    std::unique_ptr<NativeThreadArgs> args(static_cast<NativeThreadArgs*>(opaque));
    auto* self = args->guest->self;
    try {
        self->threadId = std::this_thread::get_id();
        LiveThreadAdd();  // before scePthreadCreate returns, so the initial thread's exit wait sees it
        args->initialized.set_value();
    } catch (...) {
        args->initialized.set_exception(std::current_exception());
        return;
    }
    if (!args->start.get()) {
        LiveThreadRemove();
        return;
    }
    auto* guest = args->guest.release();
    args.reset();
    // Every guest thread keeps its guest stack until the guest part has finished; a detached thread then
    // frees it itself (nobody joins it), a joinable one leaves it to scePthreadJoin.
    rt::guest::ThreadEnter("scePthreadCreate", self->stackAddress, self->stackSize);
    struct ThreadGuard {
        PthreadPrivate* self;
        ~ThreadGuard() {
            CurrentGuestState().current = nullptr;
            rt::guest::ThreadLeave("scePthreadCreate");
            bool freeStack;
            {
                std::lock_guard lock(self->_join_mtx);
                self->guestPartExited = true;
                freeStack = self->_detached;
            }
            if (freeStack) FreeGuestStack(self);
            ReleaseThread(self);
            LiveThreadRemove();
        }
    } guard{self};
    std::jmp_buf exitJump;
    if (setjmp(exitJump) == 0) {
        threadExitJump = &exitJump;
        RunThread(std::unique_ptr<ThreadArgs>(guest));
    }
    threadExitJump = nullptr;
}

extern "C" {

int APS5_VABI scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name) {
    if (!thread || !entry) throw std::runtime_error("scePthreadCreate: null arg");
    if (attr && !*attr) attr = nullptr;
    auto p = std::make_unique<PthreadPrivate>(attr ? *attr : nullptr);
    bool detached = false;
    if (attr && *attr) detached = ((*attr)->_detachstate == DETACH_DETACHED);
    p->_detached = detached;
    p->stackSize = attr ? (*attr)->_stacksize : DEFAULT_STACK_SIZE;
    if (attr) {
        p->priority.store((*attr)->_schedpriority, std::memory_order_relaxed);
        if ((*attr)->_inheritsched != GUEST_INHERIT_SCHED)
            p->scope = (*attr)->_scope;
        else if (CurrentGuestState().current)
            p->scope = CurrentGuestState().current->scope;
    } else if (CurrentGuestState().current) {
        p->scope = CurrentGuestState().current->scope;
    }
    if (name) p->name = name;
    std::promise<bool> start;
    auto args = std::make_unique<ThreadArgs>(ThreadArgs{entry, arg, p.get(), {}});
    if (p->stackSize < 16384 || p->stackSize > (std::size_t{1} << 40))
        throw std::runtime_error("scePthreadCreate: invalid stack size");
    sigset_t creatorMask;
    pthread_sigmask(SIG_SETMASK, nullptr, &creatorMask);
    args->signalMask = creatorMask;
    if (attr && (*attr)->stackAddress) {
        // Caller-supplied stack (scePthreadAttrSetstack/Setstackaddr): guest memory the guest owns; it is used
        // as is, with no guard page, and never freed here (FreeBSD libthr). Port fix (review P-0): AnyPS5 and
        // the first port ignored it and ran the thread on a stack of its own.
        p->stackAddress = (*attr)->stackAddress;
    } else {
        AllocateGuestStack(p.get(), p->stackSize);
    }
    // Host stack: native frames mirror guest frames one-to-one; x2 covers spill-heavy recompiled frames.
    const std::size_t hostStack = RoundUp(std::max<std::size_t>(2 * p->stackSize, MIN_HOST_STACK), rt::platform::PageSize());
    auto native = std::make_unique<NativeThreadArgs>(NativeThreadArgs{std::move(args), start.get_future(), {}});
    auto initialized = native->initialized.get_future();
    rt::platform::ThreadOptions options;
    options.stack_size = hostStack;
    options.name = name;
    options.qos = QosForGuestPriority(p->priority.load(std::memory_order_relaxed));
    if (TraceThreads()) {
        std::fprintf(stderr, "[thread] create \"%s\" prio=%d qos=%u stack=%zu\n", name != nullptr ? name : "",
                     p->priority.load(std::memory_order_relaxed), static_cast<unsigned>(options.qos), p->stackSize);
    }
    // The new thread starts with every signal blocked and installs the creator's mask itself (RunThread).
    sigset_t allSignals;
    sigfillset(&allSignals);
    pthread_sigmask(SIG_BLOCK, &allSignals, nullptr);
    const auto created = rt::platform::Thread::Create(options, StartNativeThread, native.get(), &p->hostThread);
    pthread_sigmask(SIG_SETMASK, &creatorMask, nullptr);
    if (!created) {
        FreeGuestStack(p.get());
        throw std::system_error(created.os_code, std::generic_category(), std::string("Creating guest thread: ") + rt::platform::ErrName(created.err));
    }
    native.release();
    try {
        initialized.get();
        if (detached) {
            if (const auto st = p->hostThread.Detach(); !st)
                throw std::system_error(st.os_code, std::generic_category(), "Detaching guest thread");
        }
    } catch (...) {
        start.set_value(false);
        if (p->hostThread.joinable()) (void)p->hostThread.Join();
        FreeGuestStack(p.get());
        throw;
    }
    auto* published = p.release();
    *thread = published;
    start.set_value(true);
    if (detached)
        ReleaseThread(published);
    return SCE_OK;
}

int APS5_VABI scePthreadJoin(Pthread thread, void** retval) {
    if (!thread) return SCE_KERNEL_ERROR_EINVAL;
    if (thread->_detached) return SCE_KERNEL_ERROR_EINVAL;
    if (thread == CurrentGuestState().current) return SCE_KERNEL_ERROR_EDEADLK;
    ThreadCancel::Check();
    {
        std::unique_lock lock(thread->_join_mtx);
        ThreadCancel::WaitUntil(thread->_join_cv, lock, std::nullopt, [&] { return thread->_finished.load(); });
    }
    if (const auto st = thread->hostThread.Join(); !st)
        throw std::system_error(st.os_code, std::generic_category(), "Joining guest thread");
    FreeGuestStack(thread);
    if (retval) *retval = thread->_retval;
    ReleaseThread(thread);
    return SCE_OK;
}

int APS5_VABI scePthreadDetach(Pthread thread) {
    if (!thread) return SCE_KERNEL_ERROR_EINVAL;
    if (thread->_detached) return SCE_KERNEL_ERROR_EINVAL;
    if (thread->_adopted) return SCE_KERNEL_ERROR_EINVAL;
    bool freeStack;
    {
        // A thread whose guest part already exited no longer frees its own stack; do it here.
        std::lock_guard lock(thread->_join_mtx);
        thread->_detached = true;
        freeStack = thread->guestPartExited;
    }
    if (const auto st = thread->hostThread.Detach(); !st)
        throw std::system_error(st.os_code, std::generic_category(), "Detaching guest thread");
    if (freeStack) FreeGuestStack(thread);
    ReleaseThread(thread);
    return SCE_OK;
}

void APS5_VABI scePthreadExit(void* retval) {
    if (!CurrentGuestState().current)
        throw std::runtime_error("scePthreadExit: current thread is not registered");
    auto* self = CurrentGuestState().current;
    CurrentGuestState().exiting = true;
    while (CurrentGuestState().cleanupHandlers) __pthread_cleanup_pop_imp_nid_postfix(1);
    finishThread(self, retval);
    CurrentGuestState().current = nullptr;
    if (threadExitJump)
        std::longjmp(*threadExitJump, 1);
    // The initial guest thread (no start routine to return to). FreeBSD libthr: the thread ends, the process
    // keeps running while other threads live, and the last thread to exit ends the process with exit(0).
    // This thread stays parked (it still owns the loader-made stack) and performs that exit(0) once every
    // scePthreadCreate thread has finished its guest part; a thread that calls exit() first ends the process.
    {
        std::unique_lock lock(Live().mutex);
        Live().changed.wait(lock, [] { return Live().count == 0; });
    }
    LibcExit_nid_no_patch(0);
}

Pthread APS5_VABI scePthreadSelf() {
    if (!CurrentGuestState().current) {
        adoptedThread = std::make_unique<PthreadPrivate>();
        adoptedThread->_detached = true;
        adoptedThread->_adopted = true;
        BindHostCpuClock(adoptedThread.get());
        adoptedThread->threadId = std::this_thread::get_id();
        SetStackFromBridge(adoptedThread.get());
        CurrentGuestState().current = adoptedThread.get();
    }
    return CurrentGuestState().current;
}

void APS5_VABI scePthreadYield() {
    std::this_thread::yield();
}

int APS5_VABI scePthreadCancel(Pthread thread) {
    if (!thread) return SCE_KERNEL_ERROR_ESRCH;
    thread->cancelPending.store(true);
    for (;;) {
        {
            std::lock_guard lock(thread->cancelLock);
            if (!thread->cancelWait) return SCE_OK;
            thread->cancelWait->NotifyAll();
        }
        std::this_thread::yield();
    }
}

// Guest pushes: routine is a guest function, called through the bridge on pop.
void APS5_VABI __pthread_cleanup_push_imp_nid_postfix(void (APS5_VABI* routine)(void*), void* argument, void* info) {
    PushCleanup(routine, argument, info, 0);
}

void APS5_VABI __pthread_cleanup_pop_imp_nid_postfix(int execute) {
    auto* handler = CurrentGuestState().cleanupHandlers;
    if (!handler) return;
    CurrentGuestState().cleanupHandlers = handler->previous;
    if (!execute) return;
    if (handler->onHeap == CLEANUP_NATIVE_ROUTINE) handler->routine(handler->argument);
    else rt::guest::Call("pthread cleanup handler", rt::guest::Fn(handler->routine), {rt::guest::Arg(handler->argument)});
}

int APS5_VABI scePthreadEqual(Pthread thread1, Pthread thread2) {
    return thread1 == thread2 ? 1 : 0;
}

KernelCpumask APS5_VABI sceKernelGetAvailableCpumask(void) {
    return DEFAULT_THREAD_AFFINITY;
}

int APS5_VABI scePthreadGetaffinity(Pthread thread, KernelCpumask* mask) {
    if (!thread || !mask) return SCE_KERNEL_ERROR_EINVAL;
    *mask = thread->affinity.load(std::memory_order_relaxed);
    return SCE_OK;
}

int APS5_VABI scePthreadGetname(Pthread thread, char* name) {
    if (!thread || !name) return SCE_KERNEL_ERROR_EINVAL;
    std::lock_guard lock(thread->nameLock);
    const std::size_t length = std::min<std::size_t>(thread->name.size(), THREAD_NAME_CAPACITY - 1);
    std::memcpy(name, thread->name.data(), length);
    name[length] = '\0';
    return SCE_OK;
}

int APS5_VABI scePthreadGetprio(Pthread thread, int* prio) {
    if (!thread || !prio) return SCE_KERNEL_ERROR_EINVAL;
    *prio = thread->priority.load(std::memory_order_relaxed);
    return SCE_OK;
}

int APS5_VABI scePthreadGetthreadid(void) {
    return static_cast<int>(scePthreadSelf()->tid);
}

int APS5_VABI scePthreadRename(Pthread thread, const char* name) {
    if (!thread || !name) return SCE_KERNEL_ERROR_EINVAL;
    std::lock_guard lock(thread->nameLock);
    thread->name = name;
    return SCE_OK;
}

int APS5_VABI scePthreadSetaffinity(Pthread thread, KernelCpumask mask) {
    if (!thread || mask == 0) return SCE_KERNEL_ERROR_EINVAL;
    thread->affinity.store(mask, std::memory_order_relaxed);
    return SCE_OK;
}

int APS5_VABI scePthreadSetcancelstate(int state, int* old_state) {
    if (state != GUEST_CANCEL_ENABLE && state != GUEST_CANCEL_DISABLE) return SCE_KERNEL_ERROR_EINVAL;
    if (old_state) *old_state = CurrentGuestState().cancelState;
    CurrentGuestState().cancelState = state;
    if (CurrentGuestState().cancelType == GUEST_CANCEL_ASYNCHRONOUS) ThreadCancel::Check();
    return SCE_OK;
}

int APS5_VABI scePthreadSetcanceltype(int type, int* old_type) {
    if (type != GUEST_CANCEL_DEFERRED && type != GUEST_CANCEL_ASYNCHRONOUS) return SCE_KERNEL_ERROR_EINVAL;
    if (old_type) *old_type = CurrentGuestState().cancelType;
    CurrentGuestState().cancelType = type;
    if (CurrentGuestState().cancelType == GUEST_CANCEL_ASYNCHRONOUS) ThreadCancel::Check();
    return SCE_OK;
}

void APS5_VABI scePthreadTestcancel() {
    ThreadCancel::Check();
}

int APS5_VABI scePthreadSetprio(Pthread thread, int prio) {
    if (!thread) return SCE_KERNEL_ERROR_EINVAL;
    thread->priority.store(prio, std::memory_order_relaxed);
    // PX-THREAD-QOS: a title raises its mixer thread from inside it (FMOD/Unity do); honour that on the host.
    if (thread == scePthreadSelf()) {
        const auto qos = QosForGuestPriority(prio);
        rt::platform::SetCurrentThreadQos(qos);
        if (TraceThreads()) std::fprintf(stderr, "[thread] setprio self prio=%d qos=%u\n", prio, static_cast<unsigned>(qos));
    } else if (TraceThreads()) {
        std::fprintf(stderr, "[thread] setprio other prio=%d (host class unchanged)\n", prio);
    }
    return SCE_OK;
}

static void APS5_VABI ResetOnce(void* once) {
    constexpr int32_t Never = 0;
    std::atomic_ref<int32_t> state(*static_cast<int32_t*>(once));
    state.store(Never, std::memory_order_release);
    state.notify_all();
}

int APS5_VABI scePthreadOnce(int32_t* once, void (APS5_VABI* init)(void)) {
    if (!once || !init) return SCE_KERNEL_ERROR_EINVAL;
    constexpr int32_t Never = 0;
    constexpr int32_t Done = 1;
    constexpr int32_t Running = 2;
    std::atomic_ref<int32_t> state(*once);
    for (int32_t expected = Never; !state.compare_exchange_strong(expected, Running, std::memory_order_acq_rel); expected = Never) {
        if (expected != Running) return SCE_OK;
        state.wait(Running, std::memory_order_acquire);
    }
    CleanupHandler reset{};
    void* const mark = ThreadCancel::CleanupMark();
    PushCleanup(ResetOnce, once, &reset, CLEANUP_NATIVE_ROUTINE);
    try {
        rt::guest::Call("scePthreadOnce init", rt::guest::Fn(init), {});
    } catch (...) {
        ThreadCancel::CleanupRestore(mark);
        ResetOnce(once);
        throw;
    }
    ThreadCancel::CleanupRestore(mark);
    state.store(Done, std::memory_order_release);
    state.notify_all();
    return SCE_OK;
}

}

extern "C" {

void APS5_VABI __pthread_cxa_finalize_nid_postfix(void* argument) {
    CxaFinalize_nid_no_patch(argument);
}

}
