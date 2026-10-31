// libkernel Pthread core (port of AnyPS5 Pthread/src/Thread.cpp, Attr.cpp, Tsd.cpp) on the native test bridge.
#include <atomic>
#include <cstring>
#include <thread>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/memory.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Cancel.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"

extern "C" {
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadJoin(Pthread thread, void** retval);
int scePthreadDetach(Pthread thread);
void scePthreadExit(void* retval);
Pthread scePthreadSelf();
int scePthreadCancel(Pthread thread);
void scePthreadTestcancel();
int scePthreadGetname(Pthread thread, char* name);
int scePthreadAttrInit(PthreadAttr* attr);
int scePthreadAttrDestroy(PthreadAttr* attr);
int scePthreadAttrSetstacksize(PthreadAttr* attr, std::size_t stacksize);
int scePthreadAttrSetdetachstate(PthreadAttr* attr, int detachstate);
int scePthreadAttrGet(Pthread thread, PthreadAttr* attr);
int scePthreadAttrGetstack(const PthreadAttr* attr, void** stackaddr, std::size_t* stacksize);
int scePthreadKeyCreate(PthreadKey* key, pthread_key_destructor_func_t destructor);
int scePthreadKeyDelete(PthreadKey key);
int scePthreadSetspecific(PthreadKey key, void* value);
void* scePthreadGetspecific(PthreadKey key);
int scePthreadOnce(int32_t* once, void (*init)(void));
}

namespace {

void* ReturnArgPlusOne(void* arg) { return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(arg) + 1); }

TEST(pthread_create_join_returns_entry_value) {
    prxtest::EnsureNativeBridge();
    const auto enters = prxtest::ThreadEnters();
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, nullptr, ReturnArgPlusOne, reinterpret_cast<void*>(41), "worker") == 0);
    void* ret = nullptr;
    CHECK(scePthreadJoin(t, &ret) == 0);
    CHECK(reinterpret_cast<std::uintptr_t>(ret) == 42);
    CHECK(prxtest::ThreadEnters() == enters + 1);
    CHECK(prxtest::ThreadLeaves() >= enters + 1);
}

std::atomic<std::uintptr_t> g_stackLow{0}, g_stackSize{0};
void* RecordStack(void*) {
    PthreadAttr attr = nullptr;
    scePthreadAttrInit(&attr);
    scePthreadAttrGet(scePthreadSelf(), &attr);
    void* addr = nullptr;
    std::size_t size = 0;
    scePthreadAttrGetstack(&attr, &addr, &size);
    g_stackSize = size;  // before g_stackLow: the test thread waits on g_stackLow, then reads g_stackSize
    g_stackLow = reinterpret_cast<std::uintptr_t>(addr);
    scePthreadAttrDestroy(&attr);
    char name[32] = {};
    scePthreadGetname(scePthreadSelf(), name);
    return reinterpret_cast<void*>(std::strcmp(name, "stacky") == 0 ? 1 : 0);
}

TEST(pthread_guest_stack_is_separate_guest_memory_with_guard) {
    prxtest::EnsureNativeBridge();
    PthreadAttr attr = nullptr;
    CHECK(scePthreadAttrInit(&attr) == 0);
    CHECK(scePthreadAttrSetstacksize(&attr, 100000) == 0);
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, &attr, RecordStack, nullptr, "stacky") == 0);
    // While the thread object lives (joinable, not yet joined) its guest stack stays mapped.
    void* ret = nullptr;
    const std::uintptr_t low_before_join = [&] {
        while (g_stackLow.load() == 0) std::this_thread::yield();
        return g_stackLow.load();
    }();
    CHECK(g_stackSize.load() >= 100000);
    CHECK(g_stackSize.load() % rt::platform::PageSize() == 0);
    rt::platform::RegionInfo info;
    CHECK(rt::platform::Query(low_before_join - rt::platform::PageSize(), &info).ok());
    CHECK(info.mapped && info.prot == rt::platform::ProtNone);  // guard page below the stack
    CHECK(rt::platform::Query(low_before_join, &info).ok());
    CHECK(info.mapped && info.prot == rt::platform::ProtReadWrite);
    int dummy = 0;  // the guest stack is not the host stack the entry runs on
    CHECK(!(reinterpret_cast<std::uintptr_t>(&dummy) >= low_before_join && reinterpret_cast<std::uintptr_t>(&dummy) < low_before_join + g_stackSize.load()));
    CHECK(scePthreadJoin(t, &ret) == 0);
    CHECK(ret == reinterpret_cast<void*>(1));  // name was set
    // Joined: the guest stack mapping is released.
    CHECK(rt::platform::Query(low_before_join, &info).err != rt::platform::Err::Ok || !info.mapped || info.base != low_before_join - rt::platform::PageSize() || info.prot != rt::platform::ProtReadWrite);
    scePthreadAttrDestroy(&attr);
}

std::atomic<int> g_cleanups{0};
void CountCleanup(void* p) { g_cleanups.fetch_add(static_cast<int>(reinterpret_cast<std::uintptr_t>(p))); }
void DeepExit(int depth) {
    if (depth == 0) {
        scePthreadExit(reinterpret_cast<void*>(7));
        return;
    }
    DeepExit(depth - 1);
}
void* ExitFromNestedFrames(void*) {
    CleanupHandler a{}, b{};
    __pthread_cleanup_push_imp_nid_postfix(CountCleanup, reinterpret_cast<void*>(1), &a);
    __pthread_cleanup_push_imp_nid_postfix(CountCleanup, reinterpret_cast<void*>(10), &b);
    DeepExit(5);
    return nullptr;  // not reached
}

TEST(pthread_exit_from_nested_frames_runs_cleanups_and_sets_retval) {
    prxtest::EnsureNativeBridge();
    g_cleanups = 0;
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, nullptr, ExitFromNestedFrames, nullptr, "exiter") == 0);
    void* ret = nullptr;
    CHECK(scePthreadJoin(t, &ret) == 0);
    CHECK(ret == reinterpret_cast<void*>(7));
    CHECK(g_cleanups.load() == 11);
}

std::atomic<bool> g_detachedRan{false};
std::atomic<std::uintptr_t> g_detachedStack{0};
void* DetachedBody(void*) {
    PthreadAttr attr = nullptr;
    scePthreadAttrInit(&attr);
    scePthreadAttrGet(scePthreadSelf(), &attr);
    void* addr = nullptr;
    std::size_t size = 0;
    scePthreadAttrGetstack(&attr, &addr, &size);
    scePthreadAttrDestroy(&attr);
    g_detachedStack = reinterpret_cast<std::uintptr_t>(addr);
    g_detachedRan = true;
    return nullptr;
}

TEST(pthread_detached_thread_frees_its_guest_stack) {
    prxtest::EnsureNativeBridge();
    const auto leaves = prxtest::ThreadLeaves();
    PthreadAttr attr = nullptr;
    scePthreadAttrInit(&attr);
    scePthreadAttrSetdetachstate(&attr, 1);
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, &attr, DetachedBody, nullptr, "detached") == 0);
    scePthreadAttrDestroy(&attr);
    const std::uint64_t deadline = rt::platform::MonotonicNanos() + 5000000000ULL;
    while (prxtest::ThreadLeaves() == leaves && rt::platform::MonotonicNanos() < deadline) std::this_thread::yield();
    CHECK(g_detachedRan.load());
    // The guard releases the stack right after ThreadLeave; poll briefly for it.
    bool released = false;
    while (!released && rt::platform::MonotonicNanos() < deadline) {
        rt::platform::RegionInfo info;
        const auto st = rt::platform::Query(g_detachedStack.load(), &info);
        released = !st.ok() || !info.mapped || info.base > g_detachedStack.load() || info.prot != rt::platform::ProtReadWrite;
        if (!released) std::this_thread::yield();
    }
    CHECK(released);
}

std::atomic<int> g_keyDtor{0};
void KeyDtor(void* v) { g_keyDtor.fetch_add(static_cast<int>(reinterpret_cast<std::uintptr_t>(v))); }
PthreadKey g_key = 0;
void* SetKey(void*) {
    scePthreadSetspecific(g_key, reinterpret_cast<void*>(5));
    return scePthreadGetspecific(g_key);
}

TEST(pthread_key_destructor_runs_at_guest_thread_exit) {
    prxtest::EnsureNativeBridge();
    g_keyDtor = 0;
    CHECK(scePthreadKeyCreate(&g_key, reinterpret_cast<pthread_key_destructor_func_t>(KeyDtor)) == 0);
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, nullptr, SetKey, nullptr, "keys") == 0);
    void* ret = nullptr;
    CHECK(scePthreadJoin(t, &ret) == 0);
    CHECK(ret == reinterpret_cast<void*>(5));
    CHECK(g_keyDtor.load() == 5);
    CHECK(scePthreadGetspecific(g_key) == nullptr);  // per-thread
    CHECK(scePthreadKeyDelete(g_key) == 0);
}

std::atomic<int> g_onceRuns{0};
int32_t g_once = 0;
void OnceInit() {
    rt::platform::SleepNanos(2000000);
    g_onceRuns.fetch_add(1);
}
void* CallOnce(void*) {
    scePthreadOnce(&g_once, OnceInit);
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(g_onceRuns.load()));
}

TEST(pthread_once_runs_guest_init_exactly_once) {
    prxtest::EnsureNativeBridge();
    Pthread t[4] = {};
    for (auto& x : t) CHECK(scePthreadCreate(&x, nullptr, CallOnce, nullptr, "once") == 0);
    for (auto& x : t) {
        void* ret = nullptr;
        CHECK(scePthreadJoin(x, &ret) == 0);
        CHECK(ret == reinterpret_cast<void*>(1));  // every caller returned after init finished
    }
    CHECK(g_onceRuns.load() == 1);
}

void* SpinUntilCanceled(void*) {
    for (;;) {
        scePthreadTestcancel();
        rt::platform::SleepNanos(100000);
    }
}

TEST(pthread_cancel_deferred_exits_with_canceled) {
    prxtest::EnsureNativeBridge();
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, nullptr, SpinUntilCanceled, nullptr, "cancel") == 0);
    rt::platform::SleepNanos(2000000);
    CHECK(scePthreadCancel(t) == 0);
    void* ret = nullptr;
    CHECK(scePthreadJoin(t, &ret) == 0);
    CHECK(ret == GUEST_CANCELED);
}

TEST(pthread_self_adopts_initial_thread_with_bridge_stack) {
    prxtest::EnsureNativeBridge();
    // Run in a fresh host thread so the adoption is observed from scratch.
    std::thread([] {
        Pthread self = scePthreadSelf();
        CHECK(self != nullptr);
        CHECK(self == scePthreadSelf());
        const auto frame = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));  // not an ASan fake-stack local
        const auto low = reinterpret_cast<std::uintptr_t>(self->stackAddress);
        CHECK(frame >= low && frame < low + self->stackSize);
    }).join();
}

}  // namespace
