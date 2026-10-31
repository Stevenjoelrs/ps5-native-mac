// libkernel direct / flexible / anonymous memory (prx/libkernel/DirectMemory/*) on runtime/platform and the
// guest arena. Synthetic inputs only; every address is checked to lie in the PS5 application area.
#include <atomic>
#include <string>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include "SceTypes.hpp"
#include "guest_fs.hpp"
#include "minitest.hpp"
#include "platform/memory.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/KernelErrors.hpp"

extern "C" {
int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t*);
int sceKernelAllocateMainDirectMemory(size_t, size_t, int, int64_t*);
int sceKernelGetDirectMemoryType(int64_t, int*, int64_t*, int64_t*);
int sceKernelDirectMemoryQuery(int64_t, int, void*, size_t);
int sceKernelAvailableDirectMemorySize(int64_t, int64_t, size_t, int64_t*, size_t*);
int sceKernelMapDirectMemory(void**, size_t, int, int, int64_t, size_t);
int sceKernelMapNamedDirectMemory(void**, size_t, int, int, int64_t, size_t, const char*);
int sceKernelReleaseDirectMemory(int64_t, size_t);
int sceKernelCheckedReleaseDirectMemory(int64_t, size_t);
int sceKernelMapFlexibleMemory(void**, size_t, int, int);
int sceKernelReleaseFlexibleMemory(void*, size_t);
int sceKernelAvailableFlexibleMemorySize(size_t*);
int sceKernelConfiguredFlexibleMemorySize(size_t*);
int sceKernelMprotect(const void*, size_t, int);
int sceKernelMtypeprotect(const void*, size_t, int, int);
int sceKernelMunmap(uint64_t, size_t);
int sceKernelReserveVirtualRange(void**, size_t, int, size_t);
int sceKernelVirtualQuery(const void*, int, VirtualQueryInfo*, uint64_t);
int sceKernelQueryMemoryProtection(void*, void**, void**, int*);
int sceKernelBatchMap(KernelBatchMapEntry*, int, int*);
int sceKernelSetVirtualRangeName(const void*, uint64_t, const char*);
void* mmap_nid_postfix(void*, std::size_t, int, int, int, std::int64_t) noexcept;
int munmap_nid_postfix(void*, std::size_t) noexcept;
int mprotect_nid_postfix(void*, std::size_t, int) noexcept;
int* __error_nid_postfix();

// Loader contract (PX-LOADER): bytes of loaded guest image segments charged to flexible memory. The real
// definition belongs to the loader; this test supplies a fixed value.
// Standalone fallback; the loader-backed ModuleInfo implementation wins in a
// native launcher build.
__attribute__((weak)) std::uint64_t GuestImageSegmentBytes_nid_no_patch() { return 0x100000; }
}

namespace {
constexpr std::size_t kPage = 0x4000;
constexpr int kRead = 1, kWrite = 2, kExec = 4, kGpuRW = 0x30;
constexpr int kMapFixed = 0x10, kMapNoOverwrite = 0x80;
constexpr int kWB = 0, kWC = 3;

bool InArena(const void* p, std::size_t n) { return GuestArena::GuestArenaContains_nid_postfix(p, n); }
}  // namespace

TEST(memory_direct_allocate_map_alias_release) {
    prxtest::EnsureGuestFs();
    int64_t phys = -1;
    REQUIRE(sceKernelAllocateMainDirectMemory(4 * kPage, 0x10000, kWB, &phys) == 0);
    CHECK(phys >= 0 && phys % 0x10000 == 0);
    int type = -1;
    int64_t start = 0, end = 0;
    CHECK(sceKernelGetDirectMemoryType(phys, &type, &start, &end) == 0 && type == kWB && start == phys && end == phys + int64_t(4 * kPage));
    // Two views of the same physical pages alias (PS5 dmem aliasing).
    void* a = nullptr;
    void* b = nullptr;
    REQUIRE(sceKernelMapDirectMemory(&a, 4 * kPage, kRead | kWrite | kGpuRW, 0, phys, 0) == 0);
    REQUIRE(sceKernelMapNamedDirectMemory(&b, 2 * kPage, kRead | kWrite, 0, phys + int64_t(2 * kPage), 0, "alias") == 0);
    CHECK(InArena(a, 4 * kPage) && InArena(b, 2 * kPage) && a != b);
    auto* pa = static_cast<unsigned char*>(a);
    auto* pb = static_cast<unsigned char*>(b);
    CHECK(pa[0] == 0 && pa[4 * kPage - 1] == 0);  // fresh physical memory is zero
    pa[2 * kPage + 5] = 0x77;
    CHECK(pb[5] == 0x77);
    pb[kPage] = 0x99;
    CHECK(pa[3 * kPage] == 0x99);
    VirtualQueryInfo info{};
    REQUIRE(sceKernelVirtualQuery(pb + 10, 0, &info, sizeof(info)) == 0);
    CHECK(info.is_direct && !info.is_flexible && info.offset == uint64_t(phys) + 2 * kPage);
    CHECK(info.start == reinterpret_cast<uintptr_t>(b) && info.end == reinterpret_cast<uintptr_t>(b) + 2 * kPage);
    CHECK(std::strcmp(info.name, "alias") == 0 && info.protection == (kRead | kWrite));
    // Read-only protection: reads work, writes fault, both views keep sharing.
    REQUIRE(sceKernelMprotect(b, 2 * kPage, kRead) == 0);
    CHECK(pb[5] == 0x77);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { pb[0] = 1; })));
    // Releasing the physical memory unmaps every view of it.
    REQUIRE(sceKernelReleaseDirectMemory(phys, 4 * kPage) == 0);
    CHECK(sceKernelVirtualQuery(a, 0, &info, sizeof(info)) == SCE_KERNEL_ERROR_EACCES);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { volatile unsigned char x = pa[0]; (void)x; })));
    CHECK(sceKernelGetDirectMemoryType(phys, &type, &start, &end) == SCE_KERNEL_ERROR_ENOENT);
    // The same physical range handed out again is zero-filled (re-used pages are cleared).
    int64_t again = -1;
    REQUIRE(sceKernelAllocateDirectMemory(phys, phys + int64_t(4 * kPage), 4 * kPage, 0, kWC, &again) == 0);
    CHECK(again == phys);
    void* c = nullptr;
    REQUIRE(sceKernelMapDirectMemory(&c, 4 * kPage, kRead | kWrite, 0, again, 0) == 0);
    CHECK(static_cast<unsigned char*>(c)[2 * kPage + 5] == 0 && static_cast<unsigned char*>(c)[3 * kPage] == 0);
    REQUIRE(sceKernelMunmap(reinterpret_cast<uint64_t>(c), 4 * kPage) == 0);
    CHECK(sceKernelCheckedReleaseDirectMemory(again, 4 * kPage) == 0);
    CHECK(sceKernelCheckedReleaseDirectMemory(again, 4 * kPage) == SCE_KERNEL_ERROR_ENOENT);
}

TEST(memory_unmap_forgets_range_names) {
    prxtest::EnsureGuestFs();
    void* p = nullptr;
    REQUIRE(sceKernelMapFlexibleMemory(&p, 4 * kPage, kRead | kWrite, 0) == 0);
    REQUIRE(sceKernelSetVirtualRangeName(static_cast<char*>(p) + 2 * kPage, kPage, "stale") == 0);
    VirtualQueryInfo info{};
    REQUIRE(sceKernelReleaseFlexibleMemory(p, 4 * kPage) == 0);
    void* q = p;
    REQUIRE(sceKernelMapFlexibleMemory(&q, 4 * kPage, kRead | kWrite, kMapFixed) == 0);
    REQUIRE(sceKernelVirtualQuery(static_cast<char*>(q) + 3 * kPage, 0, &info, sizeof(info)) == 0);
    CHECK(info.name[0] == 0 && info.start == reinterpret_cast<uintptr_t>(q) && info.end == reinterpret_cast<uintptr_t>(q) + 4 * kPage);
    REQUIRE(sceKernelReleaseFlexibleMemory(q, 4 * kPage) == 0);
}

TEST(memory_direct_argument_errors_and_query) {
    prxtest::EnsureGuestFs();
    int64_t phys = 0;
    CHECK(sceKernelAllocateDirectMemory(0, int64_t(DIRECT_MEMORY_SIZE), 0x1000, 0, kWB, &phys) == SCE_KERNEL_ERROR_EINVAL);  // 4 KiB: not a 16 KiB multiple
    CHECK(sceKernelAllocateDirectMemory(0, int64_t(DIRECT_MEMORY_SIZE), kPage, 0x1000, kWB, &phys) == SCE_KERNEL_ERROR_EINVAL);
    CHECK(sceKernelAllocateDirectMemory(0, int64_t(DIRECT_MEMORY_SIZE), DIRECT_MEMORY_SIZE + kPage, 0, kWB, &phys) == SCE_KERNEL_ERROR_EAGAIN);
    void* v = nullptr;
    CHECK(sceKernelMapDirectMemory(&v, 0x1000, kRead, 0, 0, 0) == SCE_KERNEL_ERROR_EINVAL);
    REQUIRE(sceKernelAllocateMainDirectMemory(2 * kPage, 0, kWB, &phys) == 0);
    struct { int64_t start, end; int type; } q{};
    CHECK(sceKernelDirectMemoryQuery(phys, 0, &q, sizeof(q)) == 0 && q.start == phys && q.end == phys + int64_t(2 * kPage));
    int64_t freeStart = 0;
    size_t freeSize = 0;
    CHECK(sceKernelAvailableDirectMemorySize(0, int64_t(DIRECT_MEMORY_SIZE), 0, &freeStart, &freeSize) == 0 && freeSize > 0);
    CHECK(sceKernelReleaseDirectMemory(phys, 2 * kPage) == 0);
}

TEST(memory_reserve_then_map_fixed_inside) {
    prxtest::EnsureGuestFs();
    void* base = nullptr;
    REQUIRE(sceKernelReserveVirtualRange(&base, 8 * kPage, 0, 0x100000) == 0);
    CHECK(InArena(base, 8 * kPage) && reinterpret_cast<uintptr_t>(base) % 0x100000 == 0);
    auto* p = static_cast<unsigned char*>(base);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { volatile unsigned char x = p[0]; (void)x; })));  // reserved: no access
    VirtualQueryInfo info{};
    CHECK(sceKernelVirtualQuery(p + kPage, 0, &info, sizeof(info)) == 0 && info.start == reinterpret_cast<uintptr_t>(base));
    int64_t phys = -1;
    REQUIRE(sceKernelAllocateMainDirectMemory(2 * kPage, 0, kWB, &phys) == 0);
    // A hinted (non-fixed) map that falls in a reservation is placed exactly there.
    void* at = p + 2 * kPage;
    REQUIRE(sceKernelMapDirectMemory(&at, 2 * kPage, kRead | kWrite, 0, phys, 0) == 0);
    CHECK(at == p + 2 * kPage);
    p[2 * kPage] = 1;
    // Flexible memory fixed into the same reservation.
    void* flex = p + 6 * kPage;
    REQUIRE(sceKernelMapFlexibleMemory(&flex, 2 * kPage, kRead | kWrite, kMapFixed) == 0);
    CHECK(flex == p + 6 * kPage && p[6 * kPage] == 0);
    p[7 * kPage] = 2;
    // No-overwrite onto a live mapping outside a reservation fails with ENOMEM.
    void* clash = at;
    void* dummy = nullptr;
    REQUIRE(sceKernelMapFlexibleMemory(&dummy, kPage, kRead | kWrite, 0) == 0);
    clash = dummy;
    CHECK(sceKernelMapFlexibleMemory(&clash, kPage, kRead | kWrite, kMapFixed | kMapNoOverwrite) == SCE_KERNEL_ERROR_ENOMEM);
    CHECK(sceKernelReleaseFlexibleMemory(dummy, kPage) == 0);
    REQUIRE(sceKernelMunmap(reinterpret_cast<uint64_t>(base), 8 * kPage) == 0);
    CHECK(sceKernelVirtualQuery(p + 2 * kPage, 0, &info, sizeof(info)) == SCE_KERNEL_ERROR_EACCES);
    CHECK(sceKernelReleaseDirectMemory(phys, 2 * kPage) == 0);
}

TEST(memory_flexible_accounting) {
    prxtest::EnsureGuestFs();
    size_t configured = 0, before = 0, during = 0, after = 0;
    REQUIRE(sceKernelConfiguredFlexibleMemorySize(&configured) == 0);
    CHECK(configured == 448ull << 20);  // test param.json has no kernel.flexibleMemorySize: PS5 default
    REQUIRE(sceKernelAvailableFlexibleMemorySize(&before) == 0);
    CHECK(before <= configured - GuestImageSegmentBytes_nid_no_patch());
    void* p = nullptr;
    REQUIRE(sceKernelMapFlexibleMemory(&p, 16 * kPage, kRead | kWrite, 0) == 0);
    CHECK(InArena(p, 16 * kPage));
    REQUIRE(sceKernelAvailableFlexibleMemorySize(&during) == 0);
    CHECK(during == before - 16 * kPage);
    std::memset(p, 0x42, 16 * kPage);
    VirtualQueryInfo info{};
    REQUIRE(sceKernelVirtualQuery(p, 0, &info, sizeof(info)) == 0);
    CHECK(info.is_flexible && !info.is_direct && info.protection == (kRead | kWrite));
    void* q = nullptr;
    CHECK(sceKernelMapFlexibleMemory(&q, configured, kRead | kWrite, 0) == SCE_KERNEL_ERROR_ENOMEM);
    REQUIRE(sceKernelReleaseFlexibleMemory(p, 16 * kPage) == 0);
    REQUIRE(sceKernelAvailableFlexibleMemorySize(&after) == 0);
    CHECK(after == before);
}

TEST(memory_exec_is_recorded_never_host_executable) {
    prxtest::EnsureGuestFs();
    void* p = nullptr;
    REQUIRE(sceKernelMapFlexibleMemory(&p, kPage, kRead | kExec, 0) == 0);
    void* s = nullptr;
    void* e = nullptr;
    int prot = 0;
    REQUIRE(sceKernelQueryMemoryProtection(p, &s, &e, &prot) == 0);
    CHECK(prot == (kRead | kExec) && s == p);
    rt::platform::RegionInfo host;
    REQUIRE(rt::platform::Query(reinterpret_cast<uintptr_t>(p), &host).ok());
    CHECK(host.mapped && host.prot == rt::platform::ProtRead);  // host never gets exec
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { static_cast<unsigned char*>(p)[0] = 1; })));
    REQUIRE(sceKernelMprotect(p, 100, kRead | kWrite) == 0);  // 4 KiB-granular guest length rounds to the 16 KiB page
    static_cast<unsigned char*>(p)[kPage - 1] = 1;
    REQUIRE(sceKernelReleaseFlexibleMemory(p, kPage) == 0);
}

TEST(memory_mtypeprotect_retypes_physical_block) {
    prxtest::EnsureGuestFs();
    int64_t phys = -1;
    REQUIRE(sceKernelAllocateMainDirectMemory(2 * kPage, 0, kWB, &phys) == 0);
    void* v = nullptr;
    REQUIRE(sceKernelMapDirectMemory(&v, 2 * kPage, kRead | kWrite, 0, phys, 0) == 0);
    REQUIRE(sceKernelMtypeprotect(static_cast<char*>(v) + kPage, kPage, kWC, kRead) == 0);
    int type = -1;
    int64_t start = 0, end = 0;
    CHECK(sceKernelGetDirectMemoryType(phys + int64_t(kPage), &type, &start, &end) == 0 && type == kWC && start == phys + int64_t(kPage));
    CHECK(sceKernelGetDirectMemoryType(phys, &type, &start, &end) == 0 && type == kWB);
    VirtualQueryInfo info{};
    REQUIRE(sceKernelVirtualQuery(static_cast<char*>(v) + kPage, 0, &info, sizeof(info)) == 0);
    CHECK(info.memory_type == kWC && info.protection == kRead);
    REQUIRE(sceKernelReleaseDirectMemory(phys, 2 * kPage) == 0);
}

TEST(memory_batch_map) {
    prxtest::EnsureGuestFs();
    int64_t phys = -1;
    REQUIRE(sceKernelAllocateMainDirectMemory(2 * kPage, 0, kWB, &phys) == 0);
    void* base = nullptr;
    REQUIRE(sceKernelReserveVirtualRange(&base, 4 * kPage, 0, 0) == 0);
    KernelBatchMapEntry entries[3] = {};
    entries[0] = {base, uint64_t(phys), 2 * kPage, char(kRead | kWrite), 0, 0, 0};                     // map direct
    entries[1] = {static_cast<char*>(base) + 2 * kPage, 0, 2 * kPage, char(kRead | kWrite), 0, 0, 3};  // map flexible
    entries[2] = {base, 0, kPage, char(kRead), 0, 0, 2};                                               // protect
    int done = 0;
    REQUIRE(sceKernelBatchMap(entries, 3, &done) == 0);
    CHECK(done == 3);
    static_cast<unsigned char*>(base)[3 * kPage] = 5;
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { static_cast<unsigned char*>(base)[0] = 1; })));
    KernelBatchMapEntry bad = {base, 0, 0, 0, 0, 0, 1};
    CHECK(sceKernelBatchMap(&bad, 1, &done) == SCE_KERNEL_ERROR_EINVAL && done == 0);
    REQUIRE(sceKernelMunmap(reinterpret_cast<uint64_t>(base), 4 * kPage) == 0);
    REQUIRE(sceKernelReleaseDirectMemory(phys, 2 * kPage) == 0);
}

TEST(memory_posix_mmap_anonymous_and_file) {
    prxtest::EnsureGuestFs();
    constexpr int kPrivate = 0x2, kAnon = 0x1000, kShared = 0x1;
    void* p = mmap_nid_postfix(nullptr, 5000, kRead | kWrite, kPrivate | kAnon, -1, 0);  // rounds to 16 KiB
    REQUIRE(p != reinterpret_cast<void*>(-1));
    CHECK(InArena(p, kPage));
    static_cast<char*>(p)[kPage - 1] = 1;
    CHECK(mprotect_nid_postfix(p, kPage, kRead) == 0);
    CHECK(munmap_nid_postfix(p, kPage) == 0);
    CHECK(munmap_nid_postfix(static_cast<char*>(p) + 0x1000, kPage) == -1 && *__error_nid_postfix() == 22);  // 4 KiB-aligned: EINVAL
    CHECK(mmap_nid_postfix(nullptr, kPage, kRead, kPrivate | kAnon, 3, 0) == reinterpret_cast<void*>(-1) && *__error_nid_postfix() == 22);
    // File-backed: a host file mapped shared; writes through the mapping reach the file.
    const auto& fs = prxtest::EnsureGuestFs();
    const auto path = (fs.temp / "mmap.bin").string();
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    REQUIRE(fd >= 0);
    std::string data(2 * kPage, 'x');
    data[kPage] = 'y';
    REQUIRE(::write(fd, data.data(), data.size()) == ssize_t(data.size()));
    void* f = mmap_nid_postfix(nullptr, 2 * kPage, kRead | kWrite, kShared, fd, 0);
    REQUIRE(f != reinterpret_cast<void*>(-1));
    CHECK(InArena(f, 2 * kPage));
    CHECK(static_cast<char*>(f)[kPage] == 'y');
    static_cast<char*>(f)[0] = 'z';
    CHECK(munmap_nid_postfix(f, 2 * kPage) == 0);
    char first = 0;
    CHECK(::pread(fd, &first, 1, 0) == 1 && first == 'z');
    CHECK(mmap_nid_postfix(nullptr, kPage, kRead, kShared, fd, 0x1000) == reinterpret_cast<void*>(-1) && *__error_nid_postfix() == 22);  // unaligned offset
    ::close(fd);
}

TEST(memory_concurrent_flexible_map_unmap) {
    prxtest::EnsureGuestFs();
    std::atomic<int> failures{0};
    auto worker = [&] {
        for (int i = 0; i < 200; ++i) {
            void* p = nullptr;
            if (sceKernelMapFlexibleMemory(&p, 2 * kPage, kRead | kWrite, 0) != 0) { ++failures; continue; }
            static_cast<volatile unsigned char*>(p)[kPage] = static_cast<unsigned char>(i);
            if (sceKernelReleaseFlexibleMemory(p, 2 * kPage) != 0) ++failures;
        }
    };
    std::thread a(worker), b(worker), c(worker);
    a.join();
    b.join();
    c.join();
    CHECK(failures.load() == 0);
}

// P-5: scePthreadCreate stacks are guest memory in the arena, visible to VirtualQuery, with a no-access guard.
#include "native_bridge.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
extern "C" {
int scePthreadCreate(Pthread* thread, const PthreadAttr* attr, PthreadEntry entry, void* arg, const char* name);
int scePthreadJoin(Pthread thread, void** value);
int scePthreadAttrInit(PthreadAttr* attr);
int scePthreadAttrDestroy(PthreadAttr* attr);
int scePthreadAttrGet(Pthread thread, PthreadAttr* attr);
int scePthreadAttrGetstack(const PthreadAttr* attr, void** addr, std::size_t* size);
Pthread scePthreadSelf();
}
namespace {
std::atomic<std::uintptr_t> g_threadStackLow{0};
std::atomic<std::size_t> g_threadStackSize{0};
std::atomic<bool> g_threadRelease{false};
void* HoldStack(void*) {
    PthreadAttr attr = nullptr;
    scePthreadAttrInit(&attr);
    scePthreadAttrGet(scePthreadSelf(), &attr);
    void* addr = nullptr;
    std::size_t size = 0;
    scePthreadAttrGetstack(&attr, &addr, &size);
    scePthreadAttrDestroy(&attr);
    g_threadStackSize = size;
    g_threadStackLow = reinterpret_cast<std::uintptr_t>(addr);
    while (!g_threadRelease.load()) std::this_thread::yield();
    return nullptr;
}
}  // namespace

TEST(memory_thread_stacks_live_in_the_arena) {
    prxtest::EnsureGuestFs();
    prxtest::EnsureNativeBridge();
    Pthread t = nullptr;
    REQUIRE(scePthreadCreate(&t, nullptr, HoldStack, nullptr, "stack-in-arena") == 0);
    while (g_threadStackLow.load() == 0) std::this_thread::yield();
    const auto low = g_threadStackLow.load();
    const auto size = g_threadStackSize.load();
    auto* stack = reinterpret_cast<unsigned char*>(low);
    CHECK(InArena(stack, size));
    VirtualQueryInfo info{};
    REQUIRE(sceKernelVirtualQuery(stack + 16, 0, &info, sizeof(info)) == 0);
    CHECK(info.start <= low && info.end >= low + size && (info.protection & 3) == 3);
    CHECK(sceKernelVirtualQuery(stack - 16, 0, &info, sizeof(info)) == 0 && info.protection == 0);  // guard
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { volatile unsigned char x = stack[-1]; (void)x; })));
    stack[size - 1] = 1;  // usable top
    g_threadRelease = true;
    REQUIRE(scePthreadJoin(t, nullptr) == 0);
    CHECK(sceKernelVirtualQuery(stack + 16, 0, &info, sizeof(info)) == SCE_KERNEL_ERROR_EACCES);  // freed at join
}
