// Guest address-space arena (prx/libc/src/GuestArena.cpp) on runtime/platform.
#include <csignal>
#include <cstring>
#include <stdexcept>

#include "minitest.hpp"
#include "platform/memory.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"

using namespace GuestArena;

TEST(arena_reserved_range_and_allocation) {
    REQUIRE(GuestArenaAvailable_nid_postfix());
    std::uintptr_t base = 0;
    std::size_t bytes = 0;
    GuestArenaRange_nid_postfix(&base, &bytes);
    CHECK((base & 0xFFFFFFFFFFull) == 0x200000000ull);  // PS5 application area start (+ sanitizer offset)
    CHECK(bytes == 0xFC00000000ull - 0x200000000ull);
    const std::size_t page = rt::platform::PageSize();
    void* p = GuestArenaAllocate_nid_postfix(4 * page, 0x10000);
    REQUIRE(p != nullptr);
    CHECK(reinterpret_cast<std::uintptr_t>(p) % 0x10000 == 0);
    CHECK(GuestArenaContains_nid_postfix(p, 4 * page));
    CHECK(!GuestArenaContains_nid_postfix(reinterpret_cast<void*>(base - page), page));
    // Reserved, not yet committed: committing makes it read/write and zero-filled.
    GuestArenaCommit_nid_postfix(p, 4 * page, 0x04, page);
    auto* bytesp = static_cast<unsigned char*>(p);
    CHECK(bytesp[0] == 0 && bytesp[4 * page - 1] == 0);
    std::memset(p, 0x5A, 4 * page);
    // Read-only protection faults on write.
    GuestArenaSetProtection_nid_postfix(reinterpret_cast<std::uintptr_t>(p), page, 0x02);
    CHECK(bytesp[1] == 0x5A);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { bytesp[0] = 1; })));
    // Reset drops contents and access.
    GuestArenaReset_nid_postfix(p, 4 * page);
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { volatile unsigned char x = bytesp[page]; (void)x; })));
    GuestArenaRelease_nid_postfix(p, 4 * page);
    // The released range is handed out again.
    void* q = GuestArenaAllocateAtOrAbove_nid_postfix(reinterpret_cast<std::uintptr_t>(p), 4 * page, 0x10000);
    CHECK(q == p);
    GuestArenaRelease_nid_postfix(q, 4 * page);
}

TEST(arena_fixed_mappings_must_not_overlap) {
    const std::size_t page = rt::platform::PageSize();
    void* p = GuestArenaAllocate_nid_postfix(2 * page, page);
    bool threw = false;
    try { GuestArenaMarkUsed_nid_postfix(static_cast<char*>(p) + page, 2 * page); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { GuestArenaCommit_nid_postfix(reinterpret_cast<void*>(0x1000), page, 0x04, page); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);  // outside the arena
    threw = false;
    try { GuestArenaCommit_nid_postfix(p, 2 * page, 0x99, page); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);  // unknown protection
    GuestArenaRelease_nid_postfix(p, 2 * page);
    CHECK(GuestArenaHighestFree_nid_no_patch(page, page) != 0);
}

TEST(arena_write_watch_is_reported_unavailable_and_register_aborts) {
    CHECK(!GuestWriteWatch::GuestWriteWatchAvailable_nid_postfix());
    CHECK(!GuestWriteWatch::GuestWriteWatchCovers_nid_postfix(0x200000000ull, 4096));
    std::uintptr_t end = 0;
    CHECK(GuestWriteWatch::GuestWriteWatchProtection_nid_postfix(0x1000, 0x5000, &end) == -1 && end == 0x5000);
    CHECK(minitest::ChildSignal([] { GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(nullptr, 1); }) == SIGABRT);
    const std::size_t page = rt::platform::PageSize();
    void* p = GuestArenaAllocate_nid_postfix(page, page);
    GuestArenaCommit_nid_postfix(p, page, 0x04, page);
    { const HostWrite w(p, page); CHECK(w.Open()); std::memset(p, 1, page); }
    GuestArenaReset_nid_postfix(p, page);
    GuestArenaRelease_nid_postfix(p, page);
}
