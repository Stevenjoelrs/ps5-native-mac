// libkernel event queues (prx/libkernel/Equeue): user, timer and file (EVFILT_VNODE) events.
#include <chrono>
#include <cstring>
#include <thread>

#include "guest_fs.hpp"
#include "minitest.hpp"
#include "prx/libkernel/File/include/FileFlags.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "SceTypes.hpp"

extern "C" {
int sceKernelCreateEqueue(KernelEqueue* eq, const char* name);
int sceKernelDeleteEqueue(KernelEqueue eq);
int sceKernelWaitEqueue(KernelEqueue eq, KernelEvent* ev, int num, int* out, const KernelUseconds* timo);
int sceKernelAddUserEvent(KernelEqueue eq, int id);
int sceKernelAddUserEventEdge(KernelEqueue eq, int id);
int sceKernelTriggerUserEvent(KernelEqueue eq, int id, void* udata);
int sceKernelDeleteUserEvent(KernelEqueue eq, int id);
int sceKernelAddTimerEvent(KernelEqueue eq, int id, KernelUseconds usec, void* udata);
int sceKernelDeleteTimerEvent(KernelEqueue eq, int id);
int sceKernelAddFileEvent(KernelEqueue eq, int fd, int watch, void* udata);
int sceKernelDeleteFileEvent(KernelEqueue eq, int fd);
int sceKernelOpen(const char* path, int flags, std::uint16_t mode);
int sceKernelClose(int d);
std::int64_t sceKernelWrite(int d, const void* buf, std::size_t nbytes);
}

TEST(equeue_user_event_wakes_a_waiter) {
    KernelEqueue eq = 0;
    REQUIRE(sceKernelCreateEqueue(&eq, "user") == 0);
    REQUIRE(sceKernelAddUserEvent(eq, 7) == 0);
    int marker = 0;
    std::thread trigger([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(sceKernelTriggerUserEvent(eq, 7, &marker) == 0);
    });
    KernelEvent ev[2]{};
    int out = 0;
    CHECK(sceKernelWaitEqueue(eq, ev, 2, &out, nullptr) == 0);
    trigger.join();
    CHECK(out == 1);
    CHECK(ev[0].ident == 7 && ev[0].filter == -11 /*EVFILT_USER*/ && ev[0].udata == &marker);
    // A level user event (no EV_CLEAR) stays triggered: the next wait returns it again at once.
    const KernelUseconds timeout = 10000;
    CHECK(sceKernelWaitEqueue(eq, ev, 2, &out, &timeout) == 0 && out == 1 && ev[0].ident == 7);
    CHECK(sceKernelDeleteUserEvent(eq, 7) == 0);
    // An edge user event is reported once per trigger; afterwards a timed wait times out.
    REQUIRE(sceKernelAddUserEventEdge(eq, 8) == 0);
    CHECK(sceKernelTriggerUserEvent(eq, 8, nullptr) == 0);
    CHECK(sceKernelWaitEqueue(eq, ev, 2, &out, &timeout) == 0 && out == 1 && ev[0].ident == 8);
    CHECK(sceKernelWaitEqueue(eq, ev, 2, &out, &timeout) == SCE_KERNEL_ERROR_ETIMEDOUT);
    CHECK(sceKernelDeleteUserEvent(eq, 8) == 0);
    CHECK(sceKernelTriggerUserEvent(eq, 7, nullptr) == SCE_KERNEL_ERROR_ENOENT);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    CHECK(sceKernelDeleteEqueue(eq) == SCE_KERNEL_ERROR_EBADF);
}

TEST(equeue_timer_event_fires_after_its_period) {
    KernelEqueue eq = 0;
    REQUIRE(sceKernelCreateEqueue(&eq, "timer") == 0);
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(sceKernelAddTimerEvent(eq, 3, 30000, nullptr) == 0);
    KernelEvent ev{};
    int out = 0;
    CHECK(sceKernelWaitEqueue(eq, &ev, 1, &out, nullptr) == 0);
    const auto waited = std::chrono::steady_clock::now() - start;
    CHECK(out == 1 && ev.ident == 3 && ev.filter == -7 /*EVFILT_TIMER*/);
    CHECK(waited >= std::chrono::milliseconds(29));
    CHECK(sceKernelDeleteTimerEvent(eq, 3) == 0);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
}

TEST(equeue_file_event_reports_writes) {
    prxtest::EnsureGuestFs();
    const int fd = sceKernelOpen("/temp0/watched.txt", SCE_KERNEL_O_RDWR | SCE_KERNEL_O_CREAT | SCE_KERNEL_O_TRUNC, 0644);
    REQUIRE(fd >= 0);
    KernelEqueue eq = 0;
    REQUIRE(sceKernelCreateEqueue(&eq, "file") == 0);
    int tag = 0;
    REQUIRE(sceKernelAddFileEvent(eq, fd, 0x2 /*NOTE_WRITE*/ | 0x4 /*NOTE_EXTEND*/, &tag) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // watcher thread arms its host watch
    CHECK(sceKernelWrite(fd, "abc", 3) == 3);
    KernelEvent ev{};
    int out = 0;
    const KernelUseconds timeout = 2000000;
    CHECK(sceKernelWaitEqueue(eq, &ev, 1, &out, &timeout) == 0);
    CHECK(out == 1 && ev.ident == static_cast<std::uintptr_t>(fd) && ev.filter == -4 /*EVFILT_VNODE*/);
    CHECK((ev.fflags & 0x2) != 0 && ev.udata == &tag);
    CHECK(sceKernelDeleteFileEvent(eq, fd) == 0);
    CHECK(sceKernelDeleteEqueue(eq) == 0);
    CHECK(sceKernelClose(fd) == 0);
}
