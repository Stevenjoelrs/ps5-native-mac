// SPDX-License-Identifier: GPL-2.0-only
#include "Common.hpp"
#include "GuestMemoryMap.hpp"
#include "TestMain.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace AgcDriver::Metal;
namespace BdaAbi = ShaderRecompiler::BdaAbi;

namespace {
constexpr std::uint64_t P = 16 * 1024;
constexpr std::uint64_t MiB = 1ull << 20;
GuestRange R(std::uint64_t a, std::uint64_t b, bool gpu = true, bool w = true) { return {a, b, true, w, gpu}; }
GuestWindowConfig Cfg(std::uint64_t stride = 64 * MiB) { return {1ull << 34, stride, P}; }
bool Has(const std::vector<std::uint64_t>& v, std::uint64_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }
}

TEST(guest_map_registration_wraps_nothing) {
    // Review G-0: mapping a 4 GiB pool must not make it resident or create a single wrap.
    GuestMemoryMap map(Cfg());
    std::vector<GuestRange> ranges{R(0x100000000ull, 4ull << 30), R(0x300000000ull, 8 * P, false)};
    const auto d = map.Update(ranges, 3);
    CHECK(d.dropped.empty() && d.refused.empty());
    CHECK(map.Windows().empty());
    CHECK_EQ(map.ResidentBytes(), 0ull);
    CHECK(map.IsGpuMapped(0x100000000ull + 123, 4));
    CHECK(!map.IsGpuMapped(0x300000000ull, 4));  // not GPU visible
    CHECK(!map.Reference(0x300000000ull, 4, 1).has_value());
    CHECK_EQ(map.Generation(), 3u);
}

TEST(guest_map_windows_are_lazy_canonical_and_shared) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x100000000ull;
    std::vector<GuestRange> ranges{R(base, 1ull << 30)};
    map.Update(ranges, 1);
    auto a = map.Reference(base + 70 * MiB + 100, 4096, 1);
    CHECK(a && a->created);
    const auto* w = map.Window(a->window);
    CHECK_EQ(w->guestBase, base + 64 * MiB);  // canonical: stride-aligned, 2 * stride long
    CHECK_EQ(w->bytes, 128 * MiB);
    CHECK_EQ(a->offset, 6 * MiB + 100);
    // A second access inside the same window reuses it.
    auto b = map.Reference(base + 100 * MiB, 64 * MiB, 2);
    CHECK(b && !b->created && b->window == a->window);
    CHECK_EQ(map.Window(a->window)->lastUse, 2ull);
    // Any access of at most `stride` bytes fits its canonical window, wherever it starts.
    for (std::uint64_t off = 0; off + 64 * MiB <= (1ull << 30); off += 37 * MiB + 4096) {
        const auto r = map.Reference(base + off, 64 * MiB, 3);
        CHECK(r.has_value());
        const auto* win = map.Window(r->window);
        CHECK(base + off >= win->guestBase && base + off + 64 * MiB <= win->guestBase + win->bytes);
        CHECK(win->bytes <= map.Config().maxBufferLength);
    }
    // Windows are clipped to the mapping (one VM region each).
    auto tail = map.Reference(base + (1ull << 30) - 8, 8, 4);
    const auto* tw = map.Window(tail->window);
    CHECK_EQ(tw->guestBase + tw->bytes, base + (1ull << 30));
    CHECK(!map.Reference(base + (1ull << 30) - 4, 8, 4).has_value());  // runs past the mapping
}

TEST(guest_map_dedicated_window_for_large_access) {
    GuestWindowConfig c{512 * MiB, 64 * MiB, P};
    GuestMemoryMap map(c);
    const std::uint64_t base = 0x200000000ull;
    std::vector<GuestRange> ranges{R(base, 1ull << 30)};
    map.Update(ranges, 1);
    auto big = map.Reference(base + 10 * MiB + 5, 300 * MiB, 1);
    CHECK(big && big->created);
    const auto* w = map.Window(big->window);
    CHECK_EQ(w->guestBase, base + 10 * MiB);  // page aligned around the access
    CHECK_EQ(w->bytes, AlignUp(10 * MiB + 5 + 300 * MiB, P) - 10 * MiB);
    CHECK_EQ(big->offset, 5ull);
    CHECK_THROWS(map.Reference(base, 600 * MiB, 1));  // beyond maxBufferLength: no silent copy
    CHECK_THROWS(GuestMemoryMap(GuestWindowConfig{100 * MiB, 64 * MiB, P}));
}

TEST(guest_map_residency_working_set_and_budget) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x100000000ull;
    std::vector<GuestRange> ranges{R(base, 4ull << 30)};
    map.Update(ranges, 1);
    // Batch 1 touches two windows.
    const auto w1 = map.Reference(base, 4096, 1)->window;
    const auto w2 = map.Reference(base + 1024 * MiB, 4096, 1)->window;
    auto plan = map.PlanResidency(1, 0, 0, 512 * MiB);
    CHECK(Has(plan.add, w1) && Has(plan.add, w2) && plan.remove.empty());
    CHECK_EQ(plan.residentBytes, 256 * MiB);
    // Batch 2 touches a third; batch 1 still in flight: nothing can leave yet.
    const auto w3 = map.Reference(base + 2048 * MiB, 4096, 2)->window;
    plan = map.PlanResidency(2, 0, 0, 256 * MiB);
    CHECK(Has(plan.add, w3));
    CHECK(plan.remove.empty());
    CHECK(plan.overBudget);  // 384 MiB resident: reported, never evicting in-flight windows
    // Batch 1 completed; batch 3 reuses w2: the LRU window (w1) leaves.
    map.Reference(base + 1024 * MiB + 8, 4, 3);
    plan = map.PlanResidency(3, 1, 0, 256 * MiB);
    CHECK(plan.add.empty());
    CHECK_EQ(plan.remove.size(), std::size_t(1));
    CHECK(Has(plan.remove, w1));
    CHECK(!plan.overBudget);
    CHECK(map.Window(w1) == nullptr);  // released
    // Idle eviction: everything unused since before serial 3 leaves once complete.
    plan = map.PlanResidency(4, 3, 3, 1ull << 40);
    CHECK(Has(plan.remove, w3));
    CHECK(!Has(plan.remove, w2));
    CHECK_EQ(map.ResidentBytes(), 128 * MiB);
    // Re-referencing a released range wraps it again.
    auto again = map.Reference(base, 4096, 5);
    CHECK(again->created && again->window != w1);
}

TEST(guest_map_unmap_and_permissions) {
    GuestMemoryMap map(Cfg());
    std::vector<GuestRange> ranges{R(0x100000000ull, 256 * MiB), R(0x200000000ull, 256 * MiB)};
    map.Update(ranges, 1);
    const auto a = map.Reference(0x100000000ull, 4, 1)->window;
    const auto b = map.Reference(0x200000000ull, 4, 1)->window;
    map.PlanResidency(1, 0, 0, 1ull << 40);
    std::vector<GuestRange> next{R(0x100000000ull, 256 * MiB, true, false)};
    auto d = map.Update(next, 2);
    CHECK_EQ(d.dropped.size(), std::size_t(1));
    CHECK_EQ(d.dropped[0].id, b);
    CHECK_EQ(d.dropped[0].lastUse, 1ull);  // the device releases it after batch 1 completes
    CHECK(Has(d.permissionsChanged, a));
    CHECK_EQ(map.Window(a)->permissions, BdaAbi::Read);
    CHECK_EQ(map.ResidentBytes(), 128 * MiB);
    // Remapping with a new length drops the old windows.
    std::vector<GuestRange> grown{R(0x100000000ull, 512 * MiB)};
    d = map.Update(grown, 3);
    CHECK_EQ(d.dropped.size(), std::size_t(1));
    CHECK_EQ(map.ResidentBytes(), 0ull);
    std::vector<GuestRange> bad{R(0x10001000, 4 * P), R(0x20000000, 0), R(0x30000000, 3 * P + 4096)};
    CHECK_EQ(map.Update(bad, 4).refused.size(), std::size_t(3));
    std::vector<GuestRange> overlap{R(0x10000000, 4 * P), R(0x10000000 + 2 * P, 4 * P)};
    CHECK_THROWS(map.Update(overlap, 5));
}

TEST(guest_map_bda_table_partitions_resident_windows) {
    GuestMemoryMap map(Cfg(64 * MiB));
    const std::uint64_t base = 0x100000000ull;
    std::vector<GuestRange> ranges{R(base, 1ull << 30)};
    map.Update(ranges, 1);
    // Overlapping canonical windows [0,128) and [64,192) MiB, plus a far one [512,640).
    const auto w0 = map.Reference(base + 4, 4, 1)->window;
    const auto w1 = map.Reference(base + 100 * MiB, 40 * MiB, 1)->window;  // not inside w0: canonical [64,192)
    const auto w2 = map.Reference(base + 520 * MiB, 4, 1)->window;
    // A window referenced but not yet wrapped blocks the table.
    map.PlanResidency(1, 0, 0, 1ull << 40);
    CHECK_THROWS(map.BdaTable(2));
    map.SetGpuAddress(w0, 0x1000000000ull);
    map.SetGpuAddress(w1, 0x2000000000ull);
    map.SetGpuAddress(w2, 0x3000000000ull);
    const auto table = map.BdaTable(2);
    CHECK_EQ(table.size(), std::size_t(3));
    // [0,64) from w0, [64,192) from w1 (the later-starting window serves the overlap), [512,640) from w2.
    CHECK_EQ(table[0].begin, base);
    CHECK_EQ(table[0].end, base + 64 * MiB);
    CHECK_EQ(table[0].deviceAddress, 0x1000000000ull);
    CHECK_EQ(table[1].begin, base + 64 * MiB);
    CHECK_EQ(table[1].end, base + 192 * MiB);
    CHECK_EQ(table[1].deviceAddress, 0x2000000000ull);
    CHECK_EQ(table[2].begin, base + 512 * MiB);
    CHECK_EQ(table[2].deviceAddress, 0x3000000000ull);
    for (std::size_t i = 1; i < table.size(); ++i) CHECK(table[i].begin >= table[i - 1].end);
    // Translation is consistent with the table for every entry.
    for (const auto& e : table) {
        const auto t = map.Translate(e.begin, 4);
        CHECK(t.has_value());
    }
    CHECK_THROWS(map.SetGpuAddress(999, 1));
    CHECK_THROWS(map.SetGpuAddress(w0, 0));
}

// Review G-1: an unmap + map at the same address and length (DirectMemory pools are recycled that way)
// kept the windows, whose NoCopy wraps still map the OLD pages. The mapping identity now drops them.
TEST(guest_map_remap_same_place_drops_windows) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x200000000ull;
    GuestRange first = R(base, 256 * MiB);
    first.identity = 11;
    map.Update(std::vector<GuestRange>{first}, 1);
    const auto a = map.Reference(base + 4096, 64, 1);
    CHECK(a && a->created);
    // Same mapping object, permissions unchanged: the window survives.
    auto d = map.Update(std::vector<GuestRange>{first}, 2);
    CHECK(d.dropped.empty());
    GuestRange again = first;
    again.identity = 12;  // remapped: same base and length, new memory
    d = map.Update(std::vector<GuestRange>{again}, 3);
    CHECK_EQ(d.dropped.size(), 1u);
    CHECK(map.Window(a->window) == nullptr);
    const auto b = map.Reference(base + 4096, 64, 4);
    CHECK(b && b->created && b->window != a->window);
}

// The texture cache validates host copies by mapping identity (a remap brings new pages without a guest
// write): MappingIdentity names the mapping holding the whole range, 0 outside one.
TEST(guest_map_mapping_identity) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x200000000ull;
    GuestRange first = R(base, 256 * MiB);
    first.identity = 21;
    map.Update(std::vector<GuestRange>{first}, 1);
    CHECK_EQ(map.MappingIdentity(base + 4096, 1 * MiB), 21u);
    CHECK_EQ(map.MappingIdentity(base + 256 * MiB - 16, 32), 0u);  // runs past the mapping
    CHECK_EQ(map.MappingIdentity(base - 4096, 16), 0u);
    GuestRange again = first;
    again.identity = 22;
    map.Update(std::vector<GuestRange>{again}, 2);
    CHECK_EQ(map.MappingIdentity(base + 4096, 1 * MiB), 22u);
}

// Boot b31: Silent Hill TSM maps its GPU pools piecewise (scattered physical pages at consecutive VAs) and
// places a 4 MiB VideoOut image across three mappings. Back-to-back mappings of equal permissions form
// one span: identity, coverage, Reference windows and MappingEnd see the whole run.
TEST(guest_map_span_of_back_to_back_mappings) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x8001f80000ull;
    GuestRange a = R(base, 0x2e0000), b = R(base + 0x2e0000, 0xf0000), c = R(base + 0x3d0000, 0x30000);
    a.identity = 1, b.identity = 2, c.identity = 3;
    map.Update(std::vector<GuestRange>{a, b, c}, 1);
    const std::uint64_t image = 0x400000;
    CHECK(map.IsGpuMapped(base, image));
    const auto id = map.MappingIdentity(base, image);
    CHECK(id != 0 && (id >> 63) == 1u);
    CHECK_EQ(map.MappingIdentity(base + 4096, 64), 1u);  // inside one mapping: its own identity
    CHECK_EQ(map.MappingIdentity(base, image + 1), 0u);   // runs past the run
    CHECK_EQ(map.MappingEnd(base + 16), base + image);
    const auto r = map.Reference(base, image, 1);
    CHECK(r && r->created);
    const auto* w = map.Window(r->window);
    CHECK(w->guestBase <= base && base + image <= w->guestBase + w->bytes);
    CHECK(map.Translate(base + 0x2e0000 - 8, 16).has_value());  // across a piece boundary
    // A large access across the pieces gets a dedicated window over the run.
    GuestMemoryMap small(GuestWindowConfig{1ull << 34, P * 8, P});
    small.Update(std::vector<GuestRange>{a, b, c}, 1);
    const auto big = small.Reference(base + 4, image - 4, 1);
    CHECK(big && small.Window(big->window)->guestBase == base && small.Window(big->window)->bytes == image);
    // Remapping one piece changes the span identity and drops the window over it.
    GuestRange b2 = b;
    b2.identity = 9;
    auto d = map.Update(std::vector<GuestRange>{a, b2, c}, 2);
    CHECK_EQ(d.dropped.size(), 1u);
    CHECK(map.MappingIdentity(base, image) != id);
    CHECK_EQ(map.MappingIdentity(base + 4096, 64), 1u);
    // A window over the first piece alone survives a change to a neighbour it does not cover.
    GuestMemoryMap one(Cfg(P * 4));  // canonical windows of 8 pages, inside piece a
    one.Update(std::vector<GuestRange>{a, b, c}, 1);
    const auto first = one.Reference(base + P, 64, 1);
    CHECK(first && one.Window(first->window)->guestBase + one.Window(first->window)->bytes <= base + 0x2e0000);
    CHECK(one.Update(std::vector<GuestRange>{a, b2, c}, 2).dropped.empty());
    // A gap or a permission change ends a run.
    map.Update(std::vector<GuestRange>{a, c}, 3);
    CHECK(!map.IsGpuMapped(base, image));
    CHECK_EQ(map.MappingEnd(base), base + 0x2e0000);
    CHECK(!map.Reference(base, image, 4).has_value());
    GuestRange readOnly = R(base + 0x2e0000, 0xf0000, true, false);
    map.Update(std::vector<GuestRange>{a, readOnly, c}, 4);
    CHECK(!map.IsGpuMapped(base, image));
    CHECK(map.IsGpuMapped(base + 0x2e0000, 0xf0000 + 0x30000) == false);
    CHECK(map.IsGpuMapped(base + 0x2e0000, 0xf0000));
}

// Review G-1: the device fed ImportGuestMemory's argument (only the ranges one mutation just GPU-mapped)
// to Update as the whole set, so the second GPU mmap unregistered every earlier mapping. The registry's
// full lease is the source now; the same Range object keeps its identity, a new one gets a new identity.
TEST(guest_registry_lease_is_the_whole_set_with_identities) {
    using GuestAllocations::Range;
    auto a = std::make_shared<const Range>(Range{0x100000000ull, 64 * MiB, true, true, 0x100000000ull, 64 * MiB, true, true});
    auto b = std::make_shared<const Range>(Range{0x200000000ull, 32 * MiB, true, true, 0x200000000ull, 32 * MiB, true, true});
    auto cpu = std::make_shared<const Range>(Range{0x300000000ull, P, true, true, 0x300000000ull, P, true, false});
    GuestRangeIdentities ids;
    GuestMemoryMap map(Cfg());
    // First GPU map: the observer would pass {a}; the lease holds a (and CPU-only memory).
    auto ranges = ids.Collect(GuestAllocations::Lease(std::make_shared<const GuestAllocations::Lease::Ranges>(GuestAllocations::Lease::Ranges{a, cpu})));
    CHECK_EQ(ranges.size(), 1u);
    map.Update(ranges, 1);
    const auto wa = map.Reference(a->address + 64, 64, 1);
    CHECK(wa.has_value());
    // Second GPU map: the observer would pass only {b}; Update({b}) dropped a. The lease has both.
    ranges = ids.Collect(GuestAllocations::Lease(std::make_shared<const GuestAllocations::Lease::Ranges>(GuestAllocations::Lease::Ranges{a, b, cpu})));
    CHECK_EQ(ranges.size(), 2u);
    const auto d = map.Update(ranges, 2);
    CHECK(d.dropped.empty());
    CHECK(map.IsGpuMapped(a->address, 4) && map.IsGpuMapped(b->address, 4));
    CHECK(map.Window(wa->window) != nullptr);
    // a remapped at the same place: a new Range object, a new identity, its window goes.
    auto a2 = std::make_shared<const Range>(*a);
    const auto oldIdentity = ranges[0].identity;
    ranges = ids.Collect(GuestAllocations::Lease(std::make_shared<const GuestAllocations::Lease::Ranges>(GuestAllocations::Lease::Ranges{a2, b})));
    CHECK(ranges[0].identity != oldIdentity);
    CHECK_EQ(map.Update(ranges, 3).dropped.size(), 1u);
    // Identities hold no strong reference (a lease pins its ranges against unmapping).
    CHECK_EQ(a2.use_count(), 1);
}

// Review G-1: UpdateGuestMappings removed dropped windows from the residency set at once, while batches
// that referenced them could still run, and a window created in the open batch was never made resident.
TEST(guest_map_dropped_window_stays_resident_for_its_batches) {
    GuestWindow w;
    w.resident = true;
    w.lastUse = 5;
    // Batch 5 in flight (completed 4), open batch 7.
    auto p = PlanDroppedWindow(w, 7, 4);
    CHECK(!p.addNow && p.removeAtOpenCompletion);
    // Batch 5 completed: remove now.
    p = PlanDroppedWindow(w, 7, 5);
    CHECK(!p.addNow && !p.removeAtOpenCompletion);
    // Created by the open batch, not resident yet: add now, remove when it completes.
    w.resident = false;
    w.lastUse = 7;
    p = PlanDroppedWindow(w, 7, 6);
    CHECK(p.addNow && p.removeAtOpenCompletion);
    // And the map does report such a window as dropped and non-resident.
    GuestMemoryMap map(Cfg());
    GuestRange r = R(0x100000000ull, 64 * MiB);
    r.identity = 1;
    map.Update(std::vector<GuestRange>{r}, 1);
    CHECK(map.Reference(0x100000000ull, 64, 7).has_value());
    const auto d = map.Update(std::vector<GuestRange>{}, 2);
    CHECK_EQ(d.dropped.size(), 1u);
    CHECK(!d.dropped[0].resident && d.dropped[0].lastUse == 7u);
    CHECK(PlanDroppedWindow(d.dropped[0], 7, 6).addNow);
}

// Review G-1: the BDA table listed resident windows only (a window first referenced by the open batch is
// resident only after its Submit), and did not count as a reference, so the batch's own PlanResidency
// could evict and release an idle/LRU window that its BDA dispatch reaches.
TEST(guest_map_bda_table_covers_open_batch_and_pins_listed_windows) {
    GuestMemoryMap map(Cfg(64 * MiB));
    const std::uint64_t base = 0x100000000ull;
    map.Update(std::vector<GuestRange>{R(base, 1ull << 30)}, 1);
    const auto old = map.Reference(base, 4, 1)->window;
    map.SetGpuAddress(old, 0x1000000000ull);
    map.PlanResidency(1, 0, 0, 1ull << 40);  // resident since batch 1
    // Batch 9 (8 completed): references a new window, then a BDA dispatch builds its table.
    const auto fresh = map.Reference(base + 520 * MiB, 4, 9)->window;
    map.SetGpuAddress(fresh, 0x2000000000ull);
    const auto table = map.BdaTable(9);
    CHECK_EQ(table.size(), std::size_t(2));  // the open batch's new window is reachable too
    // Idle threshold and a zero budget would evict batch 1's window; the BDA reference keeps it.
    const auto plan = map.PlanResidency(9, 8, 9, 0);
    CHECK(plan.remove.empty());
    CHECK(map.Window(old) != nullptr && map.Window(old)->resident);
    CHECK(map.Window(fresh)->resident);
}

// item GX-BDA-RESIDENCY: BdaPointerCollector (pointers hiding in constant data) and MappingRun/GpuBounds.
namespace {
struct Cand { std::uint64_t base, bytes; };
std::vector<Cand> Collect(const GuestMemoryMap& map, const std::vector<std::uint32_t>& dw, std::uint64_t cap = 64 * MiB, std::size_t maxDwords = 1024, bool* truncated = nullptr) {
    const auto [lo, hi] = map.GpuBounds();
    BdaPointerCollector c(lo, hi, cap, maxDwords);
    std::vector<Cand> out;
    c.Scan(dw, [&](std::uint64_t v) { return map.MappingEnd(v); }, [&](std::uint64_t b, std::uint64_t n) { out.push_back({b, n}); });
    if (truncated) *truncated = c.Truncated();
    return out;
}
std::uint32_t Lo(std::uint64_t v) { return static_cast<std::uint32_t>(v); }
std::uint32_t Hi(std::uint64_t v) { return static_cast<std::uint32_t>(v >> 32); }
}

TEST(bda_collect_finds_pointer_pairs_unaligned_and_clamps_to_mapping_end) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x8000000000ull;
    map.Update(std::vector<GuestRange>{R(base, 10 * MiB), R(base + 20 * MiB, 200 * MiB)}, 1);
    const std::uint64_t p = base + 6 * MiB + 0x48;  // 4 MiB + 0x.. from the end of the first mapping
    // Dword offset 1 (not 8-byte aligned): [junk, lo, hi, junk]
    auto out = Collect(map, {0x12345u, Lo(p), Hi(p), 7u});
    CHECK_EQ(out.size(), std::size_t(1));
    CHECK_EQ(out[0].base, p);
    CHECK_EQ(out[0].bytes, base + 10 * MiB - p);  // clamped to the mapping end
    // Cap: a pointer into the 200 MiB mapping reaches only `cap`.
    const std::uint64_t q = base + 20 * MiB + 0x1000;
    out = Collect(map, {Lo(q), Hi(q)}, 64 * MiB);
    CHECK_EQ(out.size(), std::size_t(1));
    CHECK_EQ(out[0].bytes, 64 * MiB);
    out = Collect(map, {Lo(q), Hi(q)}, 0x800);
    CHECK_EQ(out[0].bytes, std::uint64_t(0x800));
}

TEST(bda_collect_rejects_zero_outside_gap_and_neighbours_of_pointers) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x8000000000ull;
    map.Update(std::vector<GuestRange>{R(base, 10 * MiB), R(base + 20 * MiB, 10 * MiB)}, 1);
    CHECK(Collect(map, {}).empty());
    CHECK(Collect(map, {0u}).empty());
    CHECK(Collect(map, {0u, 0u, 0u, 0u}).empty());
    const std::uint64_t end = base + 10 * MiB, gap = base + 15 * MiB, below = base - 1, after = base + 30 * MiB;
    CHECK(Collect(map, {Lo(end), Hi(end)}).empty());      // one past the end
    CHECK(Collect(map, {Lo(gap), Hi(gap)}).empty());      // between mappings (inside the bounds)
    CHECK(Collect(map, {Lo(below), Hi(below)}).empty());  // just below
    CHECK(Collect(map, {Lo(after), Hi(after)}).empty());  // at the top bound
    const std::uint64_t last = end - 1;
    const auto out = Collect(map, {Lo(last), Hi(last)});
    CHECK_EQ(out.size(), std::size_t(1));
    CHECK_EQ(out[0].bytes, std::uint64_t(1));
    // A lone dword at the end never pairs; a small integer is not a pointer.
    CHECK(Collect(map, {Lo(base), 5u}).empty());
    // No mappings at all: nothing.
    GuestMemoryMap empty(Cfg());
    CHECK(Collect(empty, {1u, 2u, 3u}).empty());
}

TEST(bda_collect_dedupes_pages_and_bounds_the_scan) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x8000000000ull;
    map.Update(std::vector<GuestRange>{R(base, 64 * MiB)}, 1);
    const std::uint64_t a = base + 0x100, b = base + 0x200, c = base + 3 * P;  // a, b share a 16 KiB page
    const auto out = Collect(map, {Lo(a), Hi(a), Lo(b), Hi(b), Lo(c), Hi(c), Lo(a), Hi(a)});
    CHECK_EQ(out.size(), std::size_t(2));  // (Lo(a),Hi(a)) page, then page of c; (Hi(a),Lo(b)) and others are rejected
    // Budget: only the first 4 dwords are examined; the pointer after them is missed and Truncated() says so.
    bool truncated = false;
    const auto cut = Collect(map, {0u, 0u, 0u, 0u, Lo(a), Hi(a)}, 64 * MiB, 4, &truncated);
    CHECK(cut.empty());
    CHECK(truncated);
    const auto fits = Collect(map, {0u, 0u, 0u, 0u, Lo(a), Hi(a)}, 64 * MiB, 6, &truncated);
    CHECK_EQ(fits.size(), std::size_t(1));
    CHECK(!truncated);
}

TEST(guest_map_mapping_run_and_bounds) {
    GuestMemoryMap map(Cfg());
    CHECK(!map.MappingRun(0x1000).has_value());
    CHECK_EQ(map.GpuBounds().second, std::uint64_t(0));
    const std::uint64_t base = 0x8000000000ull;
    map.Update(std::vector<GuestRange>{R(base, 4 * MiB), R(base + 4 * MiB, 4 * MiB), R(base + 16 * MiB, 4 * MiB, true, false), R(0x300000000ull, 8 * P, false)}, 1);
    const auto run = map.MappingRun(base + 5 * MiB);
    CHECK(run.has_value());
    CHECK_EQ(run->begin, base);
    CHECK_EQ(run->end, base + 8 * MiB);
    CHECK(!map.MappingRun(base + 8 * MiB).has_value());
    CHECK(!map.MappingRun(base - 1).has_value());
    const auto ro = map.MappingRun(base + 16 * MiB);
    CHECK(ro.has_value() && (ro->permissions & BdaAbi::Write) == 0);
    CHECK_EQ(map.GpuBounds().first, base);
    CHECK_EQ(map.GpuBounds().second, base + 20 * MiB);
}

// GX-MAP-RUN-INDEX: MappingEnd / MappingRun / the Reference window clip read the run indexed at Update. Checked against
// a node-by-node walk (the pre-index algorithm) over random maps: gaps, permission changes, remaps keeping the set.
namespace {
struct RefMapping {
    std::uint64_t a, b;
    std::uint32_t perm;
};
std::uint32_t PermOf(const GuestRange& r) { return (r.readable ? BdaAbi::Read : 0u) | (r.writable ? BdaAbi::Write : 0u); }
std::uint64_t RefEnd(const std::vector<RefMapping>& m, std::uint64_t x) {
    for (std::size_t i = 0; i < m.size(); ++i) {
        if (x < m[i].a || x >= m[i].a + m[i].b) continue;
        auto end = m[i].a + m[i].b;
        for (std::size_t j = i + 1; j < m.size() && m[j].a == end && m[j].perm == m[i].perm; ++j) end += m[j].b;
        return end;
    }
    return 0;
}
std::uint64_t RefBegin(const std::vector<RefMapping>& m, std::uint64_t x) {
    for (std::size_t i = 0; i < m.size(); ++i) {
        if (x < m[i].a || x >= m[i].a + m[i].b) continue;
        auto begin = m[i].a;
        for (std::size_t j = i; j > 0 && m[j - 1].a + m[j - 1].b == begin && m[j - 1].perm == m[i].perm; --j) begin = m[j - 1].a;
        return begin;
    }
    return 0;
}
}  // namespace

TEST(guest_map_run_index_matches_a_walk) {
    std::uint64_t seed = 0x1234567;
    const auto rnd = [&] {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return seed >> 33;
    };
    for (int round = 0; round < 40; ++round) {
        GuestMemoryMap map(Cfg(4 * MiB));
        std::vector<GuestRange> ranges;
        std::uint64_t at = 1ull << 32;
        const int n = 1 + static_cast<int>(rnd() % 60);
        for (int i = 0; i < n; ++i) {
            if (rnd() % 4 == 0) at += P * (1 + rnd() % 3);  // a gap
            const std::uint64_t bytes = P * (1 + rnd() % 8);
            ranges.push_back(R(at, bytes, rnd() % 8 != 0, rnd() % 5 != 0));
            at += bytes;
        }
        for (std::size_t i = 0; i < ranges.size(); ++i) ranges[i].identity = 100 + i;
        map.Update(ranges, 1 + round);
        std::vector<RefMapping> ref;
        for (const auto& r : ranges)
            if (r.gpu) ref.push_back({r.address, r.bytes, PermOf(r)});
        for (int probe = 0; probe < 400; ++probe) {
            const std::uint64_t x = (1ull << 32) - P + rnd() % (at - (1ull << 32) + 2 * P);
            CHECK_EQ(map.MappingEnd(x), RefEnd(ref, x));
            const auto run = map.MappingRun(x);
            CHECK_EQ(run.has_value(), RefEnd(ref, x) != 0);
            if (run) {
                CHECK_EQ(run->begin, RefBegin(ref, x));
                CHECK_EQ(run->end, RefEnd(ref, x));
            }
            // a small reference's window is its canonical 2-stride window clipped to the run (runAround)
            if (RefEnd(ref, x) != 0 && x + 64 <= RefEnd(ref, x)) {
                const auto got = map.Reference(x, 64, 1);
                CHECK(got.has_value());
                const auto* w = map.Window(got->window);
                CHECK(w != nullptr);
                CHECK(w->guestBase <= x && x + 64 <= w->guestBase + w->bytes);
                CHECK(w->guestBase >= RefBegin(ref, x) && w->guestBase + w->bytes <= RefEnd(ref, x));
                CHECK(w->bytes <= 2 * 4 * MiB);
            }
        }
        // the same set again (GX-MAP-UPDATE-UNCHANGED shortcut) keeps the index
        map.Update(ranges, 100 + round);
        for (int probe = 0; probe < 50; ++probe) {
            const std::uint64_t x = (1ull << 32) + rnd() % (at - (1ull << 32));
            CHECK_EQ(map.MappingEnd(x), RefEnd(ref, x));
        }
    }
}

// APS5_MAP_BENCH=1: MappingEnd / MappingIdentity / Reference over 4096 back-to-back 64 KiB mappings (a pooled title).
TEST(guest_map_run_index_bench) {
    if (std::getenv("APS5_MAP_BENCH") == nullptr) return;
    GuestMemoryMap map(Cfg(64 * MiB));
    std::vector<GuestRange> ranges;
    const std::uint64_t base = 1ull << 36;
    for (std::uint64_t i = 0; i < 4096; ++i) ranges.push_back({base + i * 65536, 65536, true, true, true, 1 + i});
    map.Update(ranges, 1);
    const auto time = [](const char* what, auto&& f) {
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t sink = 0;
        constexpr int N = 200000;
        for (int i = 0; i < N; ++i) sink += f(i);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / N;
        std::printf("[map-bench] %s: %.1f ns/call (%llu)\n", what, ns, static_cast<unsigned long long>(sink & 1));
    };
    time("MappingEnd", [&](int i) { return map.MappingEnd(base + (std::uint64_t(i) * 7919 % 4096) * 65536 + 64); });
    time("MappingIdentity 4 KiB", [&](int i) { return map.MappingIdentity(base + (std::uint64_t(i) * 7919 % 4095) * 65536 + 64, 4096); });
    time("MappingIdentity 1 MiB (17 pieces)", [&](int i) { return map.MappingIdentity(base + (std::uint64_t(i) * 7919 % 4000) * 65536 + 64, MiB); });
    time("Reference 256 B", [&](int i) { return map.Reference(base + (std::uint64_t(i) * 7919 % 4095) * 65536 + 64, 256, 1)->offset; });
}

// GX-RT-NATIVE: a window whose wrap failed is forgotten, so the next reference of its bytes creates (and wraps) a new one
// instead of finding a window without a buffer (gpuAddress 0: label stores into it were skipped silently).
TEST(guest_map_forget_unwrapped_window) {
    GuestMemoryMap map(Cfg());
    const std::uint64_t base = 0x100000000ull;
    std::vector<GuestRange> ranges{R(base, 256 * MiB)};
    map.Update(ranges, 1);
    const auto a = map.Reference(base + 4096, 64, 1);
    CHECK(a && a->created && a->gpuAddress == 0);
    CHECK(map.ForgetUnwrapped(a->window));
    CHECK(!map.Window(a->window));
    CHECK(!map.Translate(base + 4096, 64).has_value());
    const auto b = map.Reference(base + 4096, 64, 1);
    CHECK(b && b->created && b->window != a->window);
    map.SetGpuAddress(b->window, 0x1000000);
    CHECK(!map.ForgetUnwrapped(b->window));  // wrapped: kept
    CHECK(!map.ForgetUnwrapped(9999));       // unknown
    const auto c = map.Reference(base + 8192, 64, 2);
    CHECK(c && !c->created && c->window == b->window && c->gpuAddress == 0x1000000 + 8192);
}
