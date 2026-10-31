// Synthetic headless coverage for the native arm64 GuestMemory port. Never loads the game.
// SPDX-License-Identifier: GPL-2.0-only
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "platform/memory.hpp"
#include "driver_runtime_libc_fake.hpp"
#include "GuestGuardHooks.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

namespace {

using AgcDriver::GuestMemory::Compare;
using AgcDriver::GuestMemory::Accessible;
using AgcDriver::GuestMemory::CheckRange;
using AgcDriver::GuestMemory::CommittedRanges;
using AgcDriver::GuestMemory::CopyMapped;
using AgcDriver::GuestMemory::DescribeCommitted;
using AgcDriver::GuestMemory::Read;
using AgcDriver::GuestMemory::ReadCommitted;
using AgcDriver::GuestMemory::Write;
using AgcDriver::GuestMemory::WriteChanged;

TEST(driver_guest_memory_mapped_arena_page_cache) {
    // GuestMemory initializes its page cache on the first query. Keep this arena mapped for the
    // process lifetime so later tests continue to exercise the same cached span safely.
    const auto page = rt::platform::PageSize();
    constexpr std::size_t pages = 8;
    const auto bytes = page * pages;
    std::uint64_t address = 0;
    CHECK(rt::platform::Reserve(&address, bytes, rt::platform::Placement::Anywhere));
    CHECK(rt::platform::Commit(address, bytes, rt::platform::ProtReadWrite));
    DriverLibcFake::SetGuestArena(static_cast<std::uintptr_t>(address), bytes);
    auto* arena = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(address));
    std::fill(arena, arena + bytes, std::byte{0x3c});

    // The first query records all eight pages. The second starts at page zero and takes PageSpan's
    // aligned atomic_ref<uint64_t> fast path in runEnd rather than querying the platform again.
    CHECK(Accessible(arena, bytes, true));
    CHECK(Accessible(arena, bytes, true));
    CheckRange(arena, bytes, page, true);
    CHECK(arena[0] == std::byte{0x3c});
}

TEST(driver_guest_memory_read_write) {
    alignas(16) std::array<std::byte, 64> destination{};
    const std::array<std::byte, 8> source{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    CHECK(Accessible(destination.data(), destination.size(), true));
    CheckRange(destination.data(), destination.size(), alignof(std::byte), true);
    Write(reinterpret_cast<std::uintptr_t>(destination.data()), source, 1);
    std::array<std::byte, 8> copied{};
    Read(reinterpret_cast<std::uintptr_t>(destination.data()), copied, 1);
    CHECK(copied == source);
    CHECK_THROWS(CheckRange(destination.data() + 1, 4, 4));
    CHECK(!Accessible(nullptr, 1));
}

TEST(driver_guest_memory_changed_write_preserves_untouched_bytes) {
    std::array<std::byte, 48> destination{};
    std::array<std::byte, 48> original{};
    std::array<std::byte, 48> current = original;
    destination.fill(std::byte{0x7f});
    current[3] = std::byte{0x11};
    current[17] = std::byte{0x22};
    current[47] = std::byte{0x33};
    WriteChanged(reinterpret_cast<std::uintptr_t>(destination.data()), current, original);
    CHECK(destination[3] == std::byte{0x11});
    CHECK(destination[17] == std::byte{0x22});
    CHECK(destination[47] == std::byte{0x33});
    CHECK(destination[0] == std::byte{0x7f});
    CHECK(destination[16] == std::byte{0x7f});
}

TEST(driver_guest_memory_partial_commit_is_zero_filled) {
    const auto page = rt::platform::PageSize();
    std::uint64_t address = 0;
    CHECK(rt::platform::Reserve(&address, page * 2, rt::platform::Placement::Anywhere));
    CHECK(rt::platform::Commit(address, page, rt::platform::ProtReadWrite));
    auto* first = reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(address));
    std::fill(first, first + page, std::byte{0x5a});

    const auto commitment = DescribeCommitted(address, page * 2);
    CHECK(!commitment.whole);
    CHECK_EQ(commitment.ranges.size(), std::size_t{1});
    CHECK_EQ(commitment.ranges[0].first, address);
    CHECK_EQ(commitment.ranges[0].second, address + page);
    CHECK(!Accessible(first, page * 2));
    CHECK_EQ(AgcDriver::GuestMemory::CompareMapped(address, std::span<const std::byte>(first, page)), Compare::Equal);
    std::array<std::byte, 32> snapshot{};
    CHECK_EQ(CopyMapped(address + page - snapshot.size(), snapshot), Compare::Equal);
    CHECK(std::all_of(snapshot.begin(), snapshot.end(), [](std::byte value) { return value == std::byte{0x5a}; }));

    std::vector<std::byte> committed(page * 2, std::byte{0x7f});
    ReadCommitted(address, committed);
    CHECK(std::all_of(committed.begin(), committed.begin() + static_cast<std::ptrdiff_t>(page), [](std::byte value) { return value == std::byte{0x5a}; }));
    CHECK(std::all_of(committed.begin() + static_cast<std::ptrdiff_t>(page), committed.end(), [](std::byte value) { return value == std::byte{}; }));
    CHECK(rt::platform::Release(address, page * 2));
}

std::uint32_t unlockHookCalls = 0;
void CountUnlockHook() { ++unlockHookCalls; }

TEST(driver_guest_memory_recursive_gpu_mutex) {
    unlockHookCalls = 0;
    AgcDriver::GuestMemory::SetGpuUnlockHook(&CountUnlockHook);
    {
        std::lock_guard first(AgcDriver::GuestMemory::GpuMutex());
        CHECK(AgcDriver::GuestMemory::GpuMutex().HeldByThisThread());
        CHECK_EQ(AgcDriver::GuestMemory::GpuMutex().DepthOnThisThread(), 1u);
        {
            std::lock_guard second(AgcDriver::GuestMemory::GpuMutex());
            CHECK_EQ(AgcDriver::GuestMemory::GpuMutex().DepthOnThisThread(), 2u);
        }
        CHECK_EQ(unlockHookCalls, 0u);
    }
    AgcDriver::GuestMemory::SetGpuUnlockHook(nullptr);
    CHECK_EQ(unlockHookCalls, 1u);
}

std::uint32_t flushHookCalls = 0;
void CountFlush(std::uint64_t, std::size_t) { ++flushHookCalls; }

TEST(driver_guest_memory_hooks_and_unwatched_tracker) {
    std::array<std::byte, 8> bytes{};
    flushHookCalls = 0;
    AgcDriver::GuestMemory::SetFlushHook(&CountFlush);
    std::array<std::byte, 8> copy{};
    Read(reinterpret_cast<std::uintptr_t>(bytes.data()), copy);
    CHECK_EQ(flushHookCalls, 1u);
    AgcDriver::GuestMemory::SetFlushHook(nullptr);
    CHECK(!AgcDriver::GuestMemory::WriteWatched());
    CHECK_EQ(AgcDriver::GuestMemory::CollectWrites(reinterpret_cast<std::uintptr_t>(bytes.data()), bytes.size()), 0u);
    CHECK(!AgcDriver::GuestMemory::UnchangedSince(reinterpret_cast<std::uintptr_t>(bytes.data()), bytes.size(), 1));
}

// PAR-STEP2: a speculative reader (the draw run-ahead worker) neither lands GPU writes nor resolves a guarded page: it
// asks the guard's pure query and refuses the read; outside its scope reads go through both hooks as before.
std::uint32_t guardResolves = 0;
std::uintptr_t guardedPage = 0;
void CountGuard(std::uint64_t, std::size_t) { ++guardResolves; }
bool QueryGuarded(std::uintptr_t address, std::uintptr_t, bool* readable, bool* writable, std::uintptr_t* runEnd) {
    if ((address & ~std::uintptr_t{4095}) != guardedPage) return false;
    *readable = *writable = true;
    *runEnd = guardedPage + 4096;
    return true;
}

TEST(driver_guest_memory_speculative_reads) {
    alignas(4096) static std::array<std::byte, 3 * 4096> pages{};
    const auto base = reinterpret_cast<std::uintptr_t>(pages.data());
    guardedPage = base + 4096;
    guardResolves = 0;
    flushHookCalls = 0;
    AgcDriver::GuestMemory::SetFlushHook(&CountFlush);
    AgcDriver::GuestMemory::SetReadGuard(&CountGuard);
    AgcDriver::GuestMemory::SetGuardQueryHook(&QueryGuarded);
    std::array<std::byte, 16> copy{};
    {
        const AgcDriver::GuestMemory::SpeculativeReadScope speculative;
        Read(base, copy);  // an unguarded page: read raw
        CHECK_EQ(flushHookCalls, 0u);
        CHECK_EQ(guardResolves, 0u);
        CHECK_THROWS(Read(guardedPage + 32, copy));
        CHECK_THROWS(Read(guardedPage - 8, copy));  // a read that only reaches into the guarded page
        CHECK(AgcDriver::GuestMemory::CompareMapped(base, std::span<const std::byte>(copy)) == Compare::Equal);
        CHECK_EQ(guardResolves, 0u);
    }
    Read(guardedPage + 32, copy);  // the CP's read resolves the guard and lands GPU writes
    CHECK_EQ(guardResolves, 1u);
    CHECK_EQ(flushHookCalls, 1u);
    AgcDriver::GuestMemory::SetGuardQueryHook(nullptr);
    AgcDriver::GuestMemory::SetReadGuard(nullptr);
    AgcDriver::GuestMemory::SetFlushHook(nullptr);
}

}  // namespace
