// Regression tests for the bugs found by review P-0 ([review-prx], reviews/P-0.md): one test per fix commit.
#include <atomic>
#include <cstdint>
#include <thread>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include "prx/libkernel/Pthread/include/Mutex.hpp"

extern "C" {
int _umtx_op_nid_postfix(void* object, int operation, std::uint64_t value, void* sizeArgument, void* timeArgument);
int* __error_nid_postfix();
}

namespace {

// FreeBSD: _umtx_op(UMTX_OP_WAIT*, size 0, invalid timespec) fails with EINVAL; the port aborted the process.
TEST(review_p0_umtx_wait_invalid_timespec_size0_is_einval) {
    alignas(8) std::uint64_t word = 7;
    KernelTimespec bad[] = {{0, -1}, {0, 1000000000}, {-1, 0}};
    for (auto& ts : bad) {
        for (int op : {2 /*WAIT*/, 11 /*WAIT_UINT*/, 15 /*WAIT_UINT_PRIVATE*/}) {
            *__error_nid_postfix() = 0;
            CHECK(_umtx_op_nid_postfix(&word, op, 7, nullptr, &ts) == -1);
            CHECK(*__error_nid_postfix() == 22);
            *__error_nid_postfix() = 0;
            CHECK(_umtx_op_nid_postfix(&word, op, 7, reinterpret_cast<void*>(sizeof(KernelTimespec)), &ts) == -1);
            CHECK(*__error_nid_postfix() == 22);
        }
    }
    // A valid relative timeout with size 0 still times out with ETIMEDOUT.
    KernelTimespec shortWait{0, 1000000};
    CHECK(_umtx_op_nid_postfix(&word, 2, 7, nullptr, &shortWait) == -1);
    CHECK(*__error_nid_postfix() == 60);
}

}  // namespace

extern "C" {
int scePthreadKeyCreate(PthreadKey* key, pthread_key_destructor_func_t destructor);
int scePthreadKeyDelete(PthreadKey key);
int scePthreadSetspecific(PthreadKey key, void* value);
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadJoin(Pthread thread, void** retval);
}

namespace {
std::atomic<int> g_keyDtorCalls{0};
void CountKeyDtor(void*) { g_keyDtorCalls.fetch_add(1); }
PthreadKey g_dtorKey = 0;
void* SetKeyAndReturn(void*) {
    scePthreadSetspecific(g_dtorKey, reinterpret_cast<void*>(0x1234));
    return nullptr;
}

// Key destructors are guest code: they run when a guest thread exits (finishThread), never from the host
// thread_local destructor of a thread without a guest exit path (FreeBSD does not run them at exit() either).
TEST(review_p0_key_destructors_only_on_guest_thread_exit) {
    prxtest::EnsureNativeBridge();
    CHECK(scePthreadKeyCreate(&g_dtorKey, reinterpret_cast<pthread_key_destructor_func_t>(CountKeyDtor)) == 0);
    g_keyDtorCalls = 0;
    std::thread([] { CHECK(scePthreadSetspecific(g_dtorKey, reinterpret_cast<void*>(0x99)) == 0); }).join();
    CHECK(g_keyDtorCalls.load() == 0);
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, nullptr, SetKeyAndReturn, nullptr, "key") == 0);
    CHECK(scePthreadJoin(t, nullptr) == 0);
    CHECK(g_keyDtorCalls.load() == 1);
    CHECK(scePthreadKeyDelete(g_dtorKey) == 0);
}
}  // namespace

extern "C" {
int scePthreadAttrInit(PthreadAttr* attr);
int scePthreadAttrDestroy(PthreadAttr* attr);
int scePthreadAttrSetstack(PthreadAttr* attr, void* addr, size_t size);
int scePthreadAttrGet(Pthread thread, PthreadAttr* attr);
int scePthreadAttrGetstack(const PthreadAttr* attr, void** stackaddr, std::size_t* stacksize);
Pthread scePthreadSelf();
}

namespace {
std::atomic<std::uintptr_t> g_seenStack{0}, g_seenSize{0};
void* ReportOwnStack(void*) {
    PthreadAttr attr = nullptr;
    scePthreadAttrInit(&attr);
    scePthreadAttrGet(scePthreadSelf(), &attr);
    void* addr = nullptr;
    std::size_t size = 0;
    scePthreadAttrGetstack(&attr, &addr, &size);
    g_seenStack = reinterpret_cast<std::uintptr_t>(addr);
    g_seenSize = size;
    scePthreadAttrDestroy(&attr);
    return nullptr;
}

// scePthreadAttrSetstack: the thread must run on (and report) the caller's stack, which the runtime must
// neither replace nor free.
TEST(review_p0_create_uses_caller_supplied_stack) {
    prxtest::EnsureNativeBridge();
    constexpr std::size_t kSize = 256 * 1024;
    auto* stack = static_cast<unsigned char*>(::operator new(kSize, std::align_val_t{64}));
    PthreadAttr attr = nullptr;
    CHECK(scePthreadAttrInit(&attr) == 0);
    CHECK(scePthreadAttrSetstack(&attr, stack, kSize) == 0);
    Pthread t = nullptr;
    CHECK(scePthreadCreate(&t, &attr, ReportOwnStack, nullptr, "ownstack") == 0);
    CHECK(scePthreadJoin(t, nullptr) == 0);
    CHECK(g_seenStack.load() == reinterpret_cast<std::uintptr_t>(stack));
    CHECK(g_seenSize.load() == kSize);
    stack[0] = 1;  // still ours (ASan would flag a runtime free)
    stack[kSize - 1] = 1;
    scePthreadAttrDestroy(&attr);
    ::operator delete(stack, std::align_val_t{64});
}
}  // namespace

namespace {
// FreeBSD mutex_self_lock: timed lock of an owned non-recursive mutex waits out the timeout, then ETIMEDOUT.
TEST(review_p0_mutex_self_timedlock_times_out) {
    constexpr int kTimedOut = static_cast<int>(0x8002003C), kDeadlock = static_cast<int>(0x8002000B);
    for (int type : {1 /*errorcheck*/, 3 /*normal*/, 4 /*adaptive*/}) {
        PthreadMutexattr a = nullptr;
        PthreadMutex m = nullptr;
        CHECK(scePthreadMutexattrInit(&a) == 0);
        CHECK(scePthreadMutexattrSettype(&a, type) == 0);
        CHECK(scePthreadMutexInit(&m, &a, "self") == 0);
        CHECK(scePthreadMutexLock(&m) == 0);
        const std::uint64_t t0 = rt::platform::MonotonicNanos();
        CHECK(scePthreadMutexTimedlock(&m, 2000) == kTimedOut);
        CHECK(rt::platform::MonotonicNanos() - t0 >= 2000000);
        if (type != 3) CHECK(scePthreadMutexLock(&m) == kDeadlock);  // untimed self-lock: EDEADLK
        CHECK(scePthreadMutexUnlock(&m) == 0);
        CHECK(scePthreadMutexDestroy(&m) == 0);
        scePthreadMutexattrDestroy(&a);
    }
    // Recursive: a timed relock succeeds immediately.
    PthreadMutexattr a = nullptr;
    PthreadMutex m = nullptr;
    scePthreadMutexattrInit(&a);
    scePthreadMutexattrSettype(&a, 2);
    scePthreadMutexInit(&m, &a, "rec");
    CHECK(scePthreadMutexLock(&m) == 0);
    CHECK(scePthreadMutexTimedlock(&m, 1000000) == 0);
    CHECK(scePthreadMutexUnlock(&m) == 0);
    CHECK(scePthreadMutexUnlock(&m) == 0);
    scePthreadMutexDestroy(&m);
    scePthreadMutexattrDestroy(&a);
}
}  // namespace
