// Aliasing tests: one backing object mapped at several fixed addresses (PS5 direct memory model).
#include <cstdint>
#include <cstring>
#include <utility>

#include "minitest.hpp"
#include "platform/memory.hpp"

using namespace rt::platform;

namespace {

volatile std::uint32_t* U32(std::uint64_t a) {
    return reinterpret_cast<volatile std::uint32_t*>(static_cast<std::uintptr_t>(a));
}

}  // namespace

TEST(shared_memory_views_alias) {
    const std::uint64_t page = PageSize();
    SharedMemory mem;
    REQUIRE(SharedMemory::Create(8 * page, &mem).ok());
    CHECK(mem.valid());
    CHECK(mem.size() == 8 * page);

    // Reserve a window and place two views of the same object inside it, plus one view elsewhere.
    std::uint64_t window = 0;
    REQUIRE(Reserve(&window, 32 * page, Placement::Anywhere, 64 * 1024).ok());
    std::uint64_t a = window;
    std::uint64_t b = window + 16 * page;
    REQUIRE(mem.Map(0, 8 * page, &a, Placement::FixedReplace, ProtReadWrite).ok());
    REQUIRE(mem.Map(0, 8 * page, &b, Placement::FixedReplace, ProtReadWrite).ok());
    CHECK(a == window && b == window + 16 * page);
    std::uint64_t c = 0;
    REQUIRE(mem.Map(4 * page, 2 * page, &c, Placement::Anywhere, ProtRead).ok());

    // Fresh object is zero.
    CHECK(*U32(a) == 0 && *U32(b + 7 * page) == 0);

    *U32(a) = 0x11223344u;
    CHECK(*U32(b) == 0x11223344u);
    *U32(b + 4 * page + 12) = 0xCAFEF00Du;
    CHECK(*U32(a + 4 * page + 12) == 0xCAFEF00Du);
    CHECK(*U32(c + 12) == 0xCAFEF00Du);  // offset view sees the same physical page

    // Read-only view faults on write while the RW alias stays writable.
    CHECK(minitest::IsFaultSignal(minitest::ChildSignal([&] { *U32(c) = 1; })));

    // Protect one alias only.
    REQUIRE(Protect(a, page, ProtRead).ok());
    *U32(b) = 0x55u;
    CHECK(*U32(a) == 0x55u);
    REQUIRE(Protect(a, page, ProtReadWrite).ok());

    // Unmapping one view keeps the data reachable through the others.
    CHECK(SharedMemory::Unmap(a, 8 * page).ok());
    CHECK(*U32(b + 4 * page + 12) == 0xCAFEF00Du);
    CHECK(SharedMemory::Unmap(b, 8 * page).ok());
    CHECK(SharedMemory::Unmap(c, 2 * page).ok());
    CHECK(Release(window, 32 * page).ok());
}

TEST(shared_memory_rejects_bad_views) {
    const std::uint64_t page = PageSize();
    SharedMemory mem;
    REQUIRE(SharedMemory::Create(4 * page, &mem).ok());
    std::uint64_t a = 0;
    CHECK(mem.Map(0, 0, &a, Placement::Anywhere, ProtRead).err == Err::Invalid);
    CHECK(mem.Map(1, page, &a, Placement::Anywhere, ProtRead).err == Err::Unaligned);
    CHECK(mem.Map(0, page + 1, &a, Placement::Anywhere, ProtRead).err == Err::Unaligned);
    CHECK(mem.Map(4 * page, page, &a, Placement::Anywhere, ProtRead).err == Err::Invalid);  // past end
    CHECK(mem.Map(2 * page, 4 * page, &a, Placement::Anywhere, ProtRead).err == Err::Invalid);
    CHECK(mem.Map(0, page, nullptr, Placement::Anywhere, ProtRead).err == Err::Invalid);
    CHECK(mem.Map(0, page, &a, Placement::Anywhere, static_cast<Prot>(4)).err == Err::Invalid);
    SharedMemory empty;
    CHECK(empty.Map(0, page, &a, Placement::Anywhere, ProtRead).err == Err::Invalid);
    CHECK(SharedMemory::Create(page + 1, &empty).err == Err::Unaligned);
}

TEST(shared_memory_fixed_no_replace_respects_existing_mappings) {
    const std::uint64_t page = PageSize();
    SharedMemory mem;
    REQUIRE(SharedMemory::Create(2 * page, &mem).ok());
    std::uint64_t window = 0;
    REQUIRE(Reserve(&window, 4 * page, Placement::Anywhere).ok());
    std::uint64_t a = window;
    CHECK(mem.Map(0, 2 * page, &a, Placement::FixedNoReplace, ProtReadWrite).err == Err::NoSpace);
    CHECK(mem.Map(0, 2 * page, &a, Placement::FixedReplace, ProtReadWrite).ok());
    CHECK(Release(window, 4 * page).ok());
}

TEST(shared_memory_move_transfers_ownership) {
    const std::uint64_t page = PageSize();
    SharedMemory first;
    REQUIRE(SharedMemory::Create(page, &first).ok());
    SharedMemory second(std::move(first));
    CHECK(!first.valid());  // NOLINT(bugprone-use-after-move): checking the moved-from state is the test
    CHECK(second.valid() && second.size() == page);
    SharedMemory third;
    third = std::move(second);
    CHECK(third.valid() && !second.valid());  // NOLINT(bugprone-use-after-move)
    std::uint64_t a = 0;
    REQUIRE(third.Map(0, page, &a, Placement::Anywhere, ProtReadWrite).ok());
    *U32(a) = 3;
    CHECK(*U32(a) == 3);
    CHECK(SharedMemory::Unmap(a, page).ok());
}

TEST(shared_memory_large_object_is_lazily_backed) {
    // PS5 direct memory is 13.5 GiB; creating and mapping a large object must not commit it.
    const std::uint64_t size = 4ull << 30;  // 4 GiB (kept below RLIMIT_AS-limited CI defaults)
    SharedMemory mem;
    const Status s = SharedMemory::Create(size, &mem);
    REQUIRE(s.ok());
    std::uint64_t a = 0;
    REQUIRE(mem.Map(0, size, &a, Placement::Anywhere, ProtReadWrite).ok());
    *U32(a + size - 4096) = 42;  // touch one page at the far end
    CHECK(*U32(a + size - 4096) == 42);
    CHECK(SharedMemory::Unmap(a, size).ok());
}

TEST(shared_memory_chunked_views_cross_chunk_boundaries) {
    // Small chunks so a view crosses several of them, as a >1 GiB direct-memory view does on macOS.
    const std::uint64_t page = PageSize();
    SharedMemory mem;
    REQUIRE(SharedMemory::Create(10 * page, &mem, 4 * page).ok());
    CHECK(mem.chunk_count() == 3);  // 4 + 4 + 2 pages
    CHECK(mem.chunk_size() == 4 * page);

    std::uint64_t whole = 0;
    REQUIRE(mem.Map(0, 10 * page, &whole, Placement::Anywhere, ProtReadWrite).ok());
    // Mark every page through the whole-object view.
    for (std::uint64_t i = 0; i < 10; ++i) *U32(whole + i * page + 8) = 0xA000u + static_cast<std::uint32_t>(i);

    // A view from page 3 to page 9 (crosses both boundaries) at a fixed address inside a reservation.
    std::uint64_t window = 0;
    REQUIRE(Reserve(&window, 16 * page, Placement::Anywhere).ok());
    std::uint64_t cross = window + page;
    REQUIRE(mem.Map(3 * page, 6 * page, &cross, Placement::FixedReplace, ProtReadWrite).ok());
    CHECK(cross == window + page);
    bool same = true;
    for (std::uint64_t i = 0; i < 6; ++i) same = same && *U32(cross + i * page + 8) == 0xA000u + 3 + i;
    CHECK(same);
    // Writes through the cross-chunk view land in the right chunk.
    *U32(cross + 5 * page) = 0xBEEFu;  // object page 8 = chunk 2, page 0
    CHECK(*U32(whole + 8 * page) == 0xBEEFu);

    // FixedNoReplace over an occupied range fails and leaves the existing mapping intact.
    std::uint64_t clash = window + page;
    CHECK(mem.Map(2 * page, 4 * page, &clash, Placement::FixedNoReplace, ProtReadWrite).err == Err::NoSpace);
    CHECK(*U32(cross + 8) == 0xA003u);

    // FixedNoReplace into free space works across chunks.
    std::uint64_t fresh = window + 8 * page;
    REQUIRE(Release(fresh, 8 * page).ok());
    REQUIRE(mem.Map(2 * page, 8 * page, &fresh, Placement::FixedNoReplace, ProtRead).ok());
    CHECK(*U32(fresh + 6 * page) == 0xBEEFu);

    CHECK(SharedMemory::Unmap(fresh, 8 * page).ok());
    CHECK(SharedMemory::Unmap(cross, 6 * page).ok());
    CHECK(Release(window, 8 * page).ok());
    CHECK(SharedMemory::Unmap(whole, 10 * page).ok());
}

TEST(shared_memory_chunk_size_validation) {
    const std::uint64_t page = PageSize();
    SharedMemory mem;
    CHECK(SharedMemory::Create(4 * page, &mem, page + 1).err == Err::Unaligned);
    REQUIRE(SharedMemory::Create(4 * page, &mem, 64 * page).ok());  // larger than the object: one chunk
    CHECK(mem.chunk_count() == 1);
    CHECK(mem.chunk_size() == 4 * page);
}

TEST(shared_memory_create_rejects_sizes_whose_chunk_count_overflows) {
    // Review R-0: (size + chunk_size - 1) / chunk_size wrapped for sizes near 2^64, so Create returned Ok
    // with zero chunks (an object that cannot be mapped, whose Map would index an empty chunk table).
    const std::uint64_t page = PageSize();
    const std::uint64_t huge = ~0ull & ~(page - 1);
    SharedMemory mem;
    CHECK(!SharedMemory::Create(huge, &mem).ok());
    CHECK(!mem.valid());
    CHECK(!SharedMemory::Create(huge, &mem, 1ull << 63).ok());
    CHECK(!mem.valid());
    // A size with more chunks than a vector can hold must fail cleanly, not throw.
    CHECK(!SharedMemory::Create(huge, &mem, page).ok());
    CHECK(!mem.valid());
    std::uint64_t a = 0;
    CHECK(mem.Map(0, page, &a, Placement::Anywhere, ProtReadWrite).err == Err::Invalid);
}
