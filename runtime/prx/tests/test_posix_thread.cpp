// libkernel POSIX threads (libScePosix exports; port of AnyPS5 Pthread/Posix/Thread.cpp) on the native test
// bridge. Error values are FreeBSD errno numbers returned directly (POSIX pthread convention), not SCE codes:
// EINVAL 22, ENAMETOOLONG 63.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/time.hpp"
#include "prx/libkernel/Pthread/include/Cancel.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"

extern "C" {
int pthread_create_nid_postfix(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg);
int pthread_create_name_np_nid_postfix(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int pthread_join_nid_postfix(Pthread thread, void** value);
void pthread_exit_nid_postfix(void* value);
Pthread pthread_self_nid_postfix(void);
int pthread_equal_nid_postfix(Pthread first, Pthread second);
int pthread_cancel_nid_postfix(Pthread thread);
void pthread_testcancel_nid_postfix(void);
int pthread_rename_np_nid_postfix(Pthread thread, const char* name);
int pthread_getname_np_nid_postfix(Pthread thread, char* name);
int pthread_getschedparam_nid_postfix(Pthread thread, int* policy, KernelSchedParam* param);
int pthread_setschedparam_nid_postfix(Pthread thread, int policy, const KernelSchedParam* param);
int sched_yield_nid_postfix(void);
int pthread_detach_nid_postfix(Pthread thread);
}
namespace {

constexpr int kEINVAL = 22, kENAMETOOLONG = 63;
constexpr int kSchedFifo = 1, kSchedRr = 3;

void* AddOne(void* arg) { return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(arg) + 1); }

TEST(posix_pthread_create_join_returns_value) {
    prxtest::EnsureNativeBridge();
    Pthread t = nullptr;
    CHECK(pthread_create_nid_postfix(&t, nullptr, AddOne, reinterpret_cast<void*>(6)) == 0);
    CHECK(t != nullptr);
    void* ret = nullptr;
    CHECK(pthread_join_nid_postfix(t, &ret) == 0);
    CHECK(reinterpret_cast<std::uintptr_t>(ret) == 7);
}

std::atomic<int> g_named{0};
void* ReadOwnName(void*) {
    char name[32] = {};
    CHECK(pthread_getname_np_nid_postfix(pthread_self_nid_postfix(), name) == 0);
    g_named = std::strcmp(name, "posix-named") == 0 ? 1 : 2;
    return nullptr;
}

TEST(posix_pthread_create_name_np_names_the_thread) {
    prxtest::EnsureNativeBridge();
    g_named = 0;
    Pthread t = nullptr;
    CHECK(pthread_create_name_np_nid_postfix(&t, nullptr, ReadOwnName, nullptr, "posix-named") == 0);
    CHECK(pthread_join_nid_postfix(t, nullptr) == 0);
    CHECK(g_named.load() == 1);
}

void* ExitWith(void* arg) {
    pthread_exit_nid_postfix(arg);
    return nullptr;  // not reached
}

TEST(posix_pthread_exit_value_reaches_join) {
    prxtest::EnsureNativeBridge();
    Pthread t = nullptr;
    CHECK(pthread_create_nid_postfix(&t, nullptr, ExitWith, reinterpret_cast<void*>(0x1234)) == 0);
    void* ret = nullptr;
    CHECK(pthread_join_nid_postfix(t, &ret) == 0);
    CHECK(ret == reinterpret_cast<void*>(0x1234));
}

std::atomic<Pthread> g_selfSeen{nullptr};
void* RecordSelf(void*) {
    g_selfSeen = pthread_self_nid_postfix();
    return nullptr;
}

TEST(posix_pthread_self_and_equal) {
    prxtest::EnsureNativeBridge();
    Pthread t = nullptr;
    CHECK(pthread_create_nid_postfix(&t, nullptr, RecordSelf, nullptr) == 0);
    CHECK(pthread_join_nid_postfix(t, nullptr) == 0);
    CHECK(pthread_equal_nid_postfix(g_selfSeen.load(), t) == 1);
    CHECK(pthread_equal_nid_postfix(pthread_self_nid_postfix(), t) == 0);
    CHECK(pthread_equal_nid_postfix(pthread_self_nid_postfix(), pthread_self_nid_postfix()) == 1);
}

void* SpinCancel(void*) {
    for (;;) {
        pthread_testcancel_nid_postfix();
        CHECK(sched_yield_nid_postfix() == 0);
        rt::platform::SleepNanos(100000);
    }
}

TEST(posix_pthread_cancel_joins_with_canceled) {
    prxtest::EnsureNativeBridge();
    Pthread t = nullptr;
    CHECK(pthread_create_nid_postfix(&t, nullptr, SpinCancel, nullptr) == 0);
    rt::platform::SleepNanos(2000000);
    CHECK(pthread_cancel_nid_postfix(t) == 0);
    void* ret = nullptr;
    CHECK(pthread_join_nid_postfix(t, &ret) == 0);
    CHECK(ret == GUEST_CANCELED);
}

TEST(posix_pthread_rename_np_limits_and_roundtrip) {
    prxtest::EnsureNativeBridge();
    Pthread self = pthread_self_nid_postfix();
    char old[32] = {};
    CHECK(pthread_getname_np_nid_postfix(self, old) == 0);
    CHECK(pthread_rename_np_nid_postfix(self, "renamed-posix") == 0);
    char now[32] = {};
    CHECK(pthread_getname_np_nid_postfix(self, now) == 0);
    CHECK(std::strcmp(now, "renamed-posix") == 0);
    char longName[40];
    std::memset(longName, 'x', sizeof(longName) - 1);
    longName[sizeof(longName) - 1] = '\0';
    CHECK(pthread_rename_np_nid_postfix(self, longName) == kENAMETOOLONG);
    CHECK(pthread_rename_np_nid_postfix(self, old) == 0);
}

TEST(posix_pthread_schedparam_roundtrip_and_validation) {
    prxtest::EnsureNativeBridge();
    Pthread self = pthread_self_nid_postfix();
    int policy = -1;
    KernelSchedParam param{};
    CHECK(pthread_getschedparam_nid_postfix(self, &policy, &param) == 0);
    const int oldPolicy = policy, oldPrio = param.sched_priority;
    KernelSchedParam want{};
    want.sched_priority = 700;
    CHECK(pthread_setschedparam_nid_postfix(self, kSchedFifo, &want) == 0);
    CHECK(pthread_getschedparam_nid_postfix(self, &policy, &param) == 0);
    CHECK(policy == kSchedFifo);
    CHECK(param.sched_priority == 700);
    // PS5 priority bands are 256..767 and 896..959; SCHED_OTHER (2) is refused.
    want.sched_priority = 800;
    CHECK(pthread_setschedparam_nid_postfix(self, kSchedRr, &want) == kEINVAL);
    want.sched_priority = 700;
    CHECK(pthread_setschedparam_nid_postfix(self, 2, &want) == kEINVAL);
    CHECK(pthread_setschedparam_nid_postfix(self, kSchedRr, nullptr) == kEINVAL);
    CHECK(pthread_getschedparam_nid_postfix(self, nullptr, &param) == kEINVAL);
    want.sched_priority = oldPrio;
    if (oldPolicy == kSchedFifo || oldPolicy == kSchedRr) CHECK(pthread_setschedparam_nid_postfix(self, oldPolicy, &want) == 0);
}

}  // namespace
