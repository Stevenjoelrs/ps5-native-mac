// libc allocation tracking and heaps (prx/libc/src/GuestAllocations.cpp, GuestHeap.cpp, Mspace.cpp,
// ApplicationHeap.cpp) on the platform-backed guest arena. Synthetic inputs only.
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "platform/memory.hpp"
#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestHeap.hpp"

extern "C" {
void* sceLibcMspaceCreate_nid_postfix(const char* name, void* base, std::size_t size, unsigned flags);
int sceLibcMspaceDestroy_nid_postfix(void* handle);
void* sceLibcMspaceMalloc_nid_postfix(void* handle, std::size_t size);
void sceLibcMspaceFree_nid_postfix(void* handle, void* pointer);
void* sceLibcMspaceMemalign_nid_postfix(void* handle, std::size_t alignment, std::size_t size);
std::size_t sceLibcMspaceMallocUsableSize_nid_postfix(const void* pointer);
int* __error_nid_postfix();
}

using namespace GuestAllocations;

namespace {
template <class F>
bool Throws(F&& f) {
    try { f(); } catch (const std::exception&) { return true; }
    return false;
}
}  // namespace

TEST(allocations_add_find_protect_unmap) {
    const std::size_t page = 0x4000;
    void* base = GuestArena::GuestArenaAllocate_nid_postfix(4 * page, page);
    auto* p = static_cast<char*>(base);
    const auto generation = GuestAllocationsGeneration_nid_postfix();
    {
        Mutation m;
        m.Add(p, 4 * page, true, true, false);
        CHECK(m.Covers(p + page, page));
        CHECK(m.Overlaps(p + 3 * page, 2 * page));
        CHECK(Throws([&] { m.Add(p + page, page, true, true, false); }));  // overlapping
        CHECK(Throws([&] { m.Add(p + 5 * page, page, false, true, false); }));  // writable but not readable
        const auto r = m.Find(p);
        CHECK(r.address == reinterpret_cast<std::uintptr_t>(p) && r.bytes == 4 * page && r.releasable);
        bool applied = false;
        m.Protect(p + page, page, true, false, false, [&] { applied = true; });
        CHECK(applied);
    }
    CHECK(GuestAllocationsGeneration_nid_postfix() > generation);
    // Protect split the range in three; Lookup sees the read-only middle piece.
    auto mid = GuestAllocationsLookup_nid_postfix(reinterpret_cast<std::uintptr_t>(p + page) + 8, false);
    REQUIRE(mid != nullptr);
    CHECK(mid->address == reinterpret_cast<std::uintptr_t>(p + page) && mid->bytes == page && mid->readable && !mid->writable);
    CHECK(mid->allocationAddress == reinterpret_cast<std::uintptr_t>(p));
    mid.reset();
    {
        // Unmap the first two pages: the allocation survives (last=false), then the rest (last=true).
        Mutation m;
        std::vector<bool> lasts;
        m.Unmap(p, 2 * page, [&](const void*, std::size_t, const void* allocation, bool last) {
            CHECK(allocation == p);
            lasts.push_back(last);
        });
        CHECK(!lasts.empty() && !lasts.back());
        lasts.clear();
        m.Unmap(p + 2 * page, 2 * page, [&](const void*, std::size_t, const void*, bool last) { lasts.push_back(last); });
        CHECK(!lasts.empty() && lasts.back());
        CHECK(!m.Overlaps(p, 4 * page));
        CHECK(Throws([&] { m.Unmap(p, page, [](const void*, std::size_t, const void*, bool) {}); }));  // not registered
    }
    GuestArena::GuestArenaRelease_nid_postfix(base, 4 * page);
}

TEST(allocations_lease_pins_until_dropped) {
    const std::size_t page = 0x4000;
    void* base = GuestArena::GuestArenaAllocate_nid_postfix(page, page);
    { Mutation m; m.Add(base, page, true, true, true); }
    auto lease = GuestAllocationsAcquireAll_nid_postfix();
    bool found = false;
    for (const auto& r : lease) found = found || r->address == reinterpret_cast<std::uintptr_t>(base);
    CHECK(found);
    lease.clear();  // a held lease would make Remove wait (RequireUnpinned)
    { Mutation m; m.Remove(base); CHECK(!m.Overlaps(base, page)); }
    GuestArena::GuestArenaRelease_nid_postfix(base, page);
}

TEST(allocations_image_segments_registered_by_loader) {
    const std::size_t page = 0x4000;
    void* image = GuestArena::GuestArenaAllocate_nid_postfix(3 * page, page);
    auto* p = static_cast<char*>(image);
    {
        Mutation m;
        m.RegisterImage(image, p, page, true, false);              // text (guest-executable, read here)
        m.RegisterImage(image, p + page, 2 * page, true, true);    // data
        CHECK(Throws([&] { m.RegisterImage(image, p + page, page, true, true); }));
        CHECK(Throws([&] { (void)m.Find(image); }));                // not a releasable allocation
        CHECK(!m.Covers(p, page));                                  // Covers is for releasable ranges only
        m.Protect(p + page, page, true, false, false, [] {});       // mprotect of image data is allowed
        CHECK(Throws([&] { m.Unmap(p, page, [](const void*, std::size_t, const void*, bool) {}); }));
        m.UnregisterImage(image);
        CHECK(!m.Overlaps(p, 3 * page));
        CHECK(Throws([&] { m.UnregisterImage(image); }));
    }
    GuestArena::GuestArenaRelease_nid_postfix(image, 3 * page);
}

TEST(guest_heap_allocates_inside_arena_and_tracks) {
    void* a = GuestHeap::GuestHeapAllocate_nid_postfix(100);
    REQUIRE(a != nullptr);
    CHECK(GuestArena::GuestArenaContains_nid_postfix(a, 100));
    CHECK(reinterpret_cast<std::uintptr_t>(a) % 32 == 0);
    CHECK(GuestHeap::GuestHeapUsableSize_nid_postfix(a) == 100);
    std::memset(a, 0xAB, 100);
    void* b = GuestHeap::GuestHeapReallocate_nid_postfix(a, 300000);  // small -> large block
    REQUIRE(b != nullptr);
    CHECK(static_cast<unsigned char*>(b)[99] == 0xAB);
    CHECK(GuestArena::GuestArenaContains_nid_postfix(b, 300000));
    void* c = GuestHeap::GuestHeapAlign_nid_postfix(0x10000, 64);
    CHECK(reinterpret_cast<std::uintptr_t>(c) % 0x10000 == 0);
    auto range = GuestAllocationsLookup_nid_postfix(reinterpret_cast<std::uintptr_t>(c), false);
    REQUIRE(range != nullptr);
    CHECK(range->address == reinterpret_cast<std::uintptr_t>(c) && range->bytes == 64 && range->writable);
    range.reset();
    GuestHeap::GuestHeapFree_nid_postfix(b);
    GuestHeap::GuestHeapFree_nid_postfix(c);
    CHECK(GuestAllocationsLookup_nid_postfix(reinterpret_cast<std::uintptr_t>(c), false) == nullptr);
    CHECK(Throws([&] { GuestHeap::GuestHeapFree_nid_postfix(c); }));  // double free is loud
    CHECK(Throws([&] { (void)GuestHeap::GuestHeapAlign_nid_postfix(48, 8); }));  // invalid alignment
    // Freed large blocks are reused for the same size class.
    void* d = GuestHeap::GuestHeapAllocate_nid_postfix(300000);
    CHECK(GuestArena::GuestArenaContains_nid_postfix(d, 300000));
    GuestHeap::GuestHeapFree_nid_postfix(d);
    void* gpu = GuestHeap::GuestHeapAlignForGpu_nid_postfix(256, 4096);
    range = GuestAllocationsLookup_nid_postfix(reinterpret_cast<std::uintptr_t>(gpu), false);
    CHECK(range != nullptr && range->gpu);
    range.reset();
    GuestHeap::GuestHeapFree_nid_postfix(gpu);
}

TEST(mspace_carves_caller_memory) {
    std::vector<unsigned char> buffer(1 << 16);
    auto* aligned = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(buffer.data()) + 63) & ~std::uintptr_t{63});
    void* space = sceLibcMspaceCreate_nid_postfix("t", aligned, buffer.size() - 64, 0);
    REQUIRE(space != nullptr);
    void* a = sceLibcMspaceMalloc_nid_postfix(space, 1000);
    void* b = sceLibcMspaceMemalign_nid_postfix(space, 256, 100);
    REQUIRE(a != nullptr && b != nullptr);
    CHECK(reinterpret_cast<std::uintptr_t>(b) % 256 == 0);
    CHECK(sceLibcMspaceMallocUsableSize_nid_postfix(a) >= 1000);
    CHECK(sceLibcMspaceMalloc_nid_postfix(space, 1 << 20) == nullptr && *__error_nid_postfix() == 12);  // ENOMEM
    sceLibcMspaceFree_nid_postfix(space, a);
    sceLibcMspaceFree_nid_postfix(space, b);
    CHECK(sceLibcMspaceDestroy_nid_postfix(space) == 0);
}

namespace {
std::uint64_t g_mallocs = 0, g_frees = 0;
extern "C" std::uint64_t TestMalloc(std::uint64_t bytes) { ++g_mallocs; return reinterpret_cast<std::uintptr_t>(GuestHeap::GuestHeapAllocate_nid_postfix(bytes)); }
extern "C" std::uint64_t TestFree(std::uint64_t p) { ++g_frees; GuestHeap::GuestHeapFree_nid_postfix(reinterpret_cast<void*>(p)); return 0; }
extern "C" std::uint64_t TestCalloc(std::uint64_t n, std::uint64_t s) { void* p = GuestHeap::GuestHeapAllocate_nid_postfix(n * s); std::memset(p, 0, n * s); return reinterpret_cast<std::uintptr_t>(p); }
extern "C" std::uint64_t TestRealloc(std::uint64_t p, std::uint64_t s) { return reinterpret_cast<std::uintptr_t>(GuestHeap::GuestHeapReallocate_nid_postfix(reinterpret_cast<void*>(p), s)); }
extern "C" std::uint64_t TestAlign(std::uint64_t a, std::uint64_t s) { return reinterpret_cast<std::uintptr_t>(GuestHeap::GuestHeapAlign_nid_postfix(a, s)); }
std::uint64_t g_realigns = 0;
extern "C" std::uint64_t TestRealign(std::uint64_t p, std::uint64_t s, std::uint64_t a) { ++g_realigns; return reinterpret_cast<std::uintptr_t>(GuestHeap::GuestHeapRealign_nid_postfix(reinterpret_cast<void*>(p), s, a)); }
extern "C" std::uint64_t TestPosixAlign(std::uint64_t out, std::uint64_t a, std::uint64_t s) { *reinterpret_cast<void**>(out) = GuestHeap::GuestHeapAlign_nid_postfix(a, s); return 0; }
extern "C" std::uint64_t TestUsable(std::uint64_t p) { return GuestHeap::GuestHeapUsableSize_nid_postfix(reinterpret_cast<void*>(p)); }
}  // namespace

TEST(application_heap_calls_guest_allocator_through_bridge) {
    prxtest::EnsureNativeBridge();
    void* api[10] = {reinterpret_cast<void*>(TestMalloc), reinterpret_cast<void*>(TestFree), reinterpret_cast<void*>(TestCalloc),
                     reinterpret_cast<void*>(TestRealloc), reinterpret_cast<void*>(TestAlign), reinterpret_cast<void*>(TestRealign),
                     reinterpret_cast<void*>(TestPosixAlign), nullptr, nullptr, reinterpret_cast<void*>(TestUsable)};
    ApplicationHeapRegister_nid_no_patch(api);
    void* p = ApplicationHeapAllocate_nid_no_patch(40);
    CHECK(g_mallocs == 1 && GuestArena::GuestArenaContains_nid_postfix(p, 40));
    CHECK(ApplicationHeapUsableSize_nid_no_patch(p) == 40);
    void* q = ApplicationHeapRealign_nid_no_patch(p, 80, 128);
    CHECK(g_realigns == 1 && reinterpret_cast<std::uintptr_t>(q) % 128 == 0);
    void* r = nullptr;
    CHECK(ApplicationHeapPosixAlign_nid_no_patch(&r, 64, 16) == 0 && r != nullptr && reinterpret_cast<std::uintptr_t>(r) % 64 == 0);
    auto* z = static_cast<unsigned char*>(ApplicationHeapCalloc_nid_no_patch(4, 8));
    CHECK(z[0] == 0 && z[31] == 0);
    ApplicationHeapFree_nid_no_patch(q);
    ApplicationHeapFree_nid_no_patch(r);
    ApplicationHeapFree_nid_no_patch(z);
    CHECK(g_frees == 3);
    CHECK(Throws([&] { (void)ApplicationHeapStatsFast_nid_no_patch(nullptr); }));  // table has no stats entry
    void* incomplete[10] = {};
    incomplete[0] = reinterpret_cast<void*>(TestMalloc);
    CHECK(Throws([&] { ApplicationHeapRegister_nid_no_patch(incomplete); }));  // slots 0..6 are required
    void* other[10] = {reinterpret_cast<void*>(TestMalloc), reinterpret_cast<void*>(TestFree), reinterpret_cast<void*>(TestCalloc),
                       reinterpret_cast<void*>(TestRealloc), reinterpret_cast<void*>(TestAlign), reinterpret_cast<void*>(TestRealign),
                       reinterpret_cast<void*>(TestFree), nullptr, nullptr, nullptr};
    CHECK(Throws([&] { ApplicationHeapRegister_nid_no_patch(other); }));  // active allocator is not replaced
}
