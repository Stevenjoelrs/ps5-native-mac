// SPDX-License-Identifier: GPL-2.0-only
#include "TextureCache.hpp"
#include "UntrackedHash.hpp"
#include "TestMain.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <vector>

using namespace AgcDriver::Metal;

namespace {
// A model of AnyPS5's write tracker (GuestMemory.cpp): one global generation clock that every collect
// and every store advances; stores stamp the 64 KiB blocks they touch with the clock's new value;
// UnchangedSince(range, g) holds while no block of the range carries a stamp newer than g.
struct Tracker {
    std::uint64_t clock = 0;
    std::map<std::uint64_t, std::uint64_t> stamps;  // block index -> newest stamp
    std::uint64_t Collect() { return ++clock; }
    std::uint64_t Store(std::uint64_t begin, std::uint64_t end) {
        ++clock;
        for (auto b = begin / 65536; b <= (end - 1) / 65536; ++b) stamps[b] = clock;
        return clock;
    }
    bool UnchangedSince(std::uint64_t begin, std::uint64_t end, std::uint64_t g) const {
        for (auto b = begin / 65536; b <= (end - 1) / 65536; ++b)
            if (const auto it = stamps.find(b); it != stamps.end() && it->second > g) return false;
        return true;
    }
    TextureCache::UnchangedSince Range(std::uint64_t begin, std::uint64_t end) const {
        return [this, begin, end](std::uint64_t g) { return UnchangedSince(begin, end, g); };
    }
};
// Validation against a tracker in which nothing ever changed after `newest` (the old tests' model).
TextureCache::UnchangedSince UnchangedAfter(std::uint64_t newest) {
    return [newest](std::uint64_t g) { return g >= newest; };
}
TextureKey K(std::uint64_t address, std::uint32_t w = 256) {
    TextureKey k;
    k.address = address;
    k.vkFormat = 37;
    k.width = w;
    k.height = w;
    return k;
}
}

TEST(texture_cache_hit_miss_and_validation) {
    TextureCache cache(1 << 20);
    CHECK(cache.Find(K(0x1000), 0, UnchangedAfter(0)).entry == nullptr);
    cache.Insert(K(0x1000), 1, 256 * 1024, 0x1000, 0x41000, 5);
    auto hit = cache.Find(K(0x1000), 7, UnchangedAfter(5));
    CHECK(hit.entry && !hit.needsUpload);
    hit = cache.Find(K(0x1000), 7, UnchangedAfter(6));  // guest bytes stamped after the upload
    CHECK(hit.needsUpload);
    CHECK(cache.Find(K(0x1000), 0, UnchangedAfter(0)).needsUpload);  // not write-watched: always re-upload
    cache.MarkUploaded(1, 6);
    CHECK(!cache.Find(K(0x1000), 8, UnchangedAfter(6)).needsUpload);
    CHECK(cache.Find(K(0x1000, 128), 8, UnchangedAfter(6)).entry == nullptr);  // different key
    CHECK_THROWS(cache.Insert(K(0x1000), 2, 1, 0, 1, 0));
    CHECK_THROWS(cache.Insert(K(0x2000), 1, 1, 0, 1, 0));
}

TEST(texture_cache_invalidation_and_authoritative_conflicts) {
    TextureCache cache(1 << 30);
    cache.Insert(K(0x10000), 1, 100, 0x10000, 0x20000, 1);
    cache.Insert(K(0x30000), 2, 100, 0x30000, 0x40000, 1);
    cache.MarkAuthoritative(2);
    auto conflicts = cache.InvalidateRange(0x18000, 0x38000);
    CHECK_EQ(conflicts.size(), std::size_t(1));
    CHECK_EQ(conflicts[0], 2ull);
    CHECK(cache.Find(K(0x10000), 2, UnchangedAfter(1)).needsUpload);   // stale
    CHECK(!cache.Find(K(0x30000), 9, UnchangedAfter(9)).needsUpload);  // authoritative: never re-uploaded over GPU results
    CHECK_THROWS(cache.MarkUploaded(2, 9));
    CHECK_THROWS(cache.Remove(2));
    cache.MarkWrittenBack(2, 10);
    CHECK(!cache.Find(K(0x30000), 11, UnchangedAfter(10)).needsUpload);
    cache.Remove(2);
    CHECK_EQ(cache.Size(), std::size_t(1));
    CHECK_EQ(cache.Overlapping(0, 0x15000).size(), std::size_t(1));
}

TEST(texture_cache_lru_eviction_respects_busy_and_authoritative) {
    TextureCache cache(300);
    for (std::uint64_t i = 1; i <= 5; ++i) cache.Insert(K(i * 0x10000), i, 100, i * 0x10000, i * 0x10000 + 0x100, 1);
    CHECK_EQ(cache.ResidentBytes(), 500ull);
    cache.Touch(1, 10, 50);    // most recent and still in flight until serial 50
    cache.MarkAuthoritative(2);
    auto plan = cache.PlanEviction(UINT64_MAX, 40);  // target = budget 300
    // LRU order (oldest first): 2 (authoritative -> write back), 3, 4 dropped; 5 kept, 1 busy.
    CHECK_EQ(plan.writeBack.size(), std::size_t(1));
    CHECK_EQ(plan.writeBack[0], 2ull);
    CHECK_EQ(plan.drop.size(), std::size_t(2));
    CHECK(std::find(plan.drop.begin(), plan.drop.end(), 3ull) != plan.drop.end());
    CHECK(std::find(plan.drop.begin(), plan.drop.end(), 4ull) != plan.drop.end());
    CHECK_EQ(plan.bytesAfter, 300ull);
    plan = cache.PlanEviction(0, 40);
    CHECK(std::find(plan.drop.begin(), plan.drop.end(), 1ull) == plan.drop.end());  // busy
    plan = cache.PlanEviction(0, 60);
    CHECK(std::find(plan.drop.begin(), plan.drop.end(), 1ull) != plan.drop.end());
    for (auto h : plan.drop) cache.Remove(h);
    CHECK_EQ(cache.ResidentBytes(), 100ull);  // only the authoritative one remains
}

// Review G-2: CollectWrites returns the tracker's global clock, so an upload generation older than it says
// nothing about this surface. Stores and collects elsewhere must not force a re-detile (they did: every
// dispatch's MarkWritten re-uploaded every bound texture); a store over the surface (or a block it shares)
// must.
TEST(texture_cache_validates_by_unchanged_since_not_by_clock) {
    Tracker tracker;
    TextureCache cache(1 << 30);
    const std::uint64_t begin = 0x100000, end = 0x140000;  // four 64 KiB blocks
    auto collected = tracker.Collect();
    cache.Insert(K(begin), 1, 4096, begin, end, collected);
    // Unrelated traffic: a GPU store elsewhere, other surfaces collected.
    tracker.Store(0x900000, 0x910000);
    tracker.Collect();
    collected = tracker.Collect();
    auto hit = cache.Find(K(begin), collected, tracker.Range(begin, end));
    CHECK(hit.entry != nullptr);
    CHECK(!hit.needsUpload);
    // A store into the surface's last block.
    tracker.Store(end - 16, end);
    collected = tracker.Collect();
    hit = cache.Find(K(begin), collected, tracker.Range(begin, end));
    CHECK(hit.needsUpload);
    cache.MarkUploaded(1, collected);
    tracker.Store(0x900000, 0x900010);
    CHECK(!cache.Find(K(begin), tracker.Collect(), tracker.Range(begin, end)).needsUpload);
    // The surface's own write-back: its host copy stays current at the store's generation.
    const auto own = tracker.Store(begin, end);
    cache.MarkUploaded(1, own);
    CHECK(!cache.Find(K(begin), tracker.Collect(), tracker.Range(begin, end)).needsUpload);
    // A store sharing a 64 KiB block with the surface (block-granular stamps) is a change.
    tracker.Store(begin - 16, begin + 1);
    CHECK(cache.Find(K(begin), tracker.Collect(), tracker.Range(begin, end)).needsUpload);
}

// GX-RT-RESIDENT: a discarded authoritative target is a stale clean copy (re-detiles, never retiled); a host-only
// plane may keep its copy. Eviction with countWriteBacks plans only as many write-backs as the pool is over budget.
TEST(texture_cache_discard_and_counted_write_backs) {
    TextureCache cache(1 << 30);
    cache.Insert(K(0x100000), 1, 4096, 0x100000, 0x110000, 0);
    cache.MarkAuthoritative(1);
    cache.Discard(1);
    CHECK(!cache.Entry(1)->authoritative);
    CHECK(cache.Entry(1)->stale);
    CHECK(cache.PendingWriteBacks().empty());
    CHECK(cache.AuthoritativeOverlapping(0x100000, 0x110000, nullptr).empty());
    cache.Remove(1);  // clean: droppable
    cache.Insert(K(0x200000), 2, 4096, 0x200000, 0x210000, 0);
    cache.MarkAuthoritative(2);
    cache.MarkHostOnly(2);
    cache.Discard(2, false);
    CHECK(!cache.Entry(2)->authoritative && !cache.Entry(2)->stale);
    // InvalidateRange keeping host-only planes.
    cache.Insert(K(0x204000), 3, 4096, 0x204000, 0x208000, 0);
    CHECK(cache.InvalidateRange(0x200000, 0x210000, true).empty());
    CHECK(!cache.Entry(2)->stale && cache.Entry(3)->stale);
    // Three idle authoritative targets of 4 KiB in a 4 KiB target pool: two write-backs (counted as freed), not three.
    TextureCache pool(1 << 30);
    for (std::uint64_t h = 10; h < 13; ++h) {
        pool.Insert(K(h << 20), h, 4096, h << 20, (h << 20) + 0x1000, 0);
        pool.MarkAuthoritative(h);
    }
    CHECK_EQ(pool.PlanEvictionSplit(UINT64_MAX, 4096, 100, true).writeBack.size(), std::size_t{2});
    CHECK_EQ(pool.PlanEvictionSplit(UINT64_MAX, 4096, 100, false).writeBack.size(), std::size_t{3});
}

// GX-PREPARE-MEMO: Mutations() moves with every change a Prepare could observe and stays put for LRU traffic and for
// re-marking a rendered target (the per-draw ProvisionTargets case), so a bind replay's quiet Prepare outcome survives
// draws that change nothing.
TEST(texture_cache_mutations_track_observable_changes) {
    TextureCache c(1ull << 30);
    auto m = c.Mutations();
    const auto moved = [&] {
        const bool changed = c.Mutations() != m;
        m = c.Mutations();
        return changed;
    };
    c.Insert(K(0x10000), 1, 4096, 0x10000, 0x20000, 5);
    CHECK(moved());
    c.Touch(1, 3, 3);
    CHECK(c.Find(K(0x10000), 6, UnchangedAfter(5)).entry != nullptr);
    CHECK(!moved());
    c.MarkUploaded(1, 5);  // same generation, not stale: nothing changed
    CHECK(!moved());
    c.MarkUploaded(1, 7);
    CHECK(moved());
    c.InvalidateRange(0x30000, 0x40000);  // no overlap
    CHECK(!moved());
    c.InvalidateRange(0x18000, 0x19000);
    CHECK(moved());
    c.InvalidateRange(0x18000, 0x19000);  // already stale
    CHECK(!moved());
    c.MarkAuthoritative(1);
    CHECK(moved());
    c.MarkAuthoritative(1);  // a target rendered again
    CHECK(!moved());
    CHECK_EQ(c.InvalidateRange(0x10000, 0x11000).size(), std::size_t{1});  // a conflict is a change too
    CHECK(moved());
    c.NoteWriteBack(1, 9);
    CHECK(moved());
    c.MarkHostOnly(1);
    CHECK(moved());
    c.MarkHostOnly(1);
    CHECK(!moved());
    c.Remove(1);
    CHECK(moved());
}

// GX-HASH-BACKOFF (core/UntrackedHash.hpp): every byte of an image up to 1 MiB reaches the hash (a one-byte glyph write
// in a font atlas), and above 1 MiB the first 64 bytes of every 4 KiB page (a whole-tile update of the VT pool).
TEST(untracked_hash_sees_every_byte_and_every_sampled_page) {
    for (const std::size_t bytes : {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{100}, std::size_t{4096}, std::size_t{65536 + 17}, std::size_t{1} << 20}) {
        std::vector<std::uint8_t> a(bytes);
        for (std::size_t i = 0; i < bytes; ++i) a[i] = static_cast<std::uint8_t>(i * 131 + (i >> 9));
        const auto base = HashImageBytes(a.data(), bytes);
        CHECK(HashImageBytes(a.data(), bytes) == base);  // deterministic
        std::set<std::uint64_t> seen{base};
        const std::size_t step = bytes > 4096 ? 997 : 1;
        for (std::size_t i = 0; i < bytes; i += step) {
            a[i] ^= 0x01;
            const auto h = HashImageBytes(a.data(), bytes);
            CHECK(h != base);
            a[i] ^= 0x01;
        }
        // single-bit changes in every byte position of one stripe, and a high bit
        for (std::size_t i = 0; i < std::min<std::size_t>(bytes, 64); ++i) {
            a[i] ^= 0x80;
            CHECK(HashImageBytes(a.data(), bytes) != base);
            a[i] ^= 0x80;
        }
        CHECK(HashImageBytes(a.data(), bytes) == base);
    }
    // swapping two dwords of a stripe changes the hash (the accumulate is position dependent)
    std::vector<std::uint8_t> b(256);
    for (std::size_t i = 0; i < b.size(); ++i) b[i] = static_cast<std::uint8_t>(i);
    const auto hb = HashImageBytes(b.data(), b.size());
    std::swap_ranges(b.begin(), b.begin() + 4, b.begin() + 4);
    CHECK(HashImageBytes(b.data(), b.size()) != hb);
    // the length is part of the hash
    std::vector<std::uint8_t> z(128, 0);
    CHECK(HashImageBytes(z.data(), 64) != HashImageBytes(z.data(), 128));
    // sampled above 1 MiB: a change in the first 64 bytes of any page is seen, the rest of the page is not read
    const std::size_t big = (std::size_t{1} << 20) + 8 * 4096;
    std::vector<std::uint8_t> v(big, 0x5a);
    const auto hv = HashImageBytes(v.data(), big);
    for (std::size_t page = 0; page + 64 <= big; page += 4096 * 7) {
        v[page + 63] ^= 0xff;
        CHECK(HashImageBytes(v.data(), big) != hv);
        v[page + 63] ^= 0xff;
        v[page + 64] ^= 0xff;
        CHECK(HashImageBytes(v.data(), big) == hv);
        v[page + 64] ^= 0xff;
    }
}

TEST(untracked_hash_backoff_intervals) {
    const UntrackedHashPolicy policy{8};
    // a static image: hashed at flips 0 (first, "changed"), 1, then intervals 2, 4, then at most 8 (phase 0)
    UntrackedHashState s;
    std::vector<std::uint64_t> hashedAt;
    for (std::uint64_t epoch = 0; epoch < 64; ++epoch) {
        if (!policy.Due(s, epoch)) continue;
        hashedAt.push_back(epoch);
        policy.Note(s, epoch, epoch == 0, epoch == 0, false, 0);
    }
    CHECK(hashedAt.size() >= 9 && hashedAt.size() <= 12);
    CHECK(hashedAt[0] == 0 && hashedAt[1] == 1 && hashedAt[2] == 3 && hashedAt[3] == 7);
    for (std::size_t i = 1; i < hashedAt.size(); ++i) CHECK(hashedAt[i] - hashedAt[i - 1] <= 8);
    CHECK(!s.dynamic);
    // a change after the first hash: dynamic, every flip from then on
    policy.Note(s, 64, true, false, false, 0);
    CHECK(s.dynamic && s.interval == 1 && s.nextEpoch == 65);
    for (std::uint64_t epoch = 65; epoch < 80; ++epoch) {
        CHECK(policy.Due(s, epoch));
        policy.Note(s, epoch, false, false, false, 0);
    }
    // exact (the font-atlas class): every flip whatever its history
    UntrackedHashState e;
    for (std::uint64_t epoch = 0; epoch < 20; ++epoch) {
        CHECK(policy.Due(e, epoch));
        policy.Note(e, epoch, epoch == 0, epoch == 0, true, 12345);
    }
    // the cap of 1 restores the per-flip hash of every image
    const UntrackedHashPolicy off{1};
    UntrackedHashState o;
    for (std::uint64_t epoch = 0; epoch < 20; ++epoch) {
        CHECK(off.Due(o, epoch));
        off.Note(o, epoch, epoch == 0, epoch == 0, false, 999);
    }
    // phases spread images first seen together: the long-run hash flips differ, all within [interval / 2 + 1, interval]
    std::set<std::uint64_t> next;
    for (std::uint64_t phase = 0; phase < 8; ++phase) {
        UntrackedHashState p;
        p.interval = 8;
        policy.Note(p, 100, false, false, false, phase);
        CHECK(p.nextEpoch >= 105 && p.nextEpoch <= 108);
        next.insert(p.nextEpoch);
    }
    CHECK(next.size() >= 3);
}

// GX-HASH-BACKOFF: whole 64-byte stripes (or sampled pages) swapped or rotated change the hash (the stripe index salts it)
TEST(untracked_hash_depends_on_stripe_order) {
    std::vector<std::uint8_t> a(64 * 64);
    for (std::size_t i = 0; i < a.size(); ++i) a[i] = static_cast<std::uint8_t>(i * 7 + (i >> 6) * 13);
    const auto h = HashImageBytes(a.data(), a.size());
    auto b = a;
    std::swap_ranges(b.begin(), b.begin() + 64, b.begin() + 64 * 5);
    CHECK(HashImageBytes(b.data(), b.size()) != h);
    auto c = a;
    std::rotate(c.begin(), c.begin() + 64, c.end());
    CHECK(HashImageBytes(c.data(), c.size()) != h);
    const std::size_t big = (std::size_t{1} << 20) + 16 * 4096;
    std::vector<std::uint8_t> v(big);
    for (std::size_t i = 0; i < big; ++i) v[i] = static_cast<std::uint8_t>((i >> 12) * 31 + (i & 63));
    const auto hv = HashImageBytes(v.data(), big);
    auto w = v;
    std::swap_ranges(w.begin(), w.begin() + 4096, w.begin() + 4096 * 3);
    CHECK(HashImageBytes(w.data(), big) != hv);
}

// GX-HASH-FULL4M: with the 4 MiB full-coverage limit (uncompressed images) a one-byte change anywhere in a 2 MiB or
// 4 MiB image is seen, including outside the 64-byte page samples the 1 MiB limit reads; above the limit the image is
// sampled as before.
TEST(untracked_hash_full_coverage_up_to_limit) {
    constexpr std::size_t kFull = std::size_t{4} << 20;
    for (const std::size_t bytes : {(std::size_t{2} << 20) + 4096, kFull}) {
        std::vector<std::uint8_t> a(bytes);
        for (std::size_t i = 0; i < bytes; ++i) a[i] = static_cast<std::uint8_t>(i * 131 + (i >> 9));
        const auto base = HashImageBytes(a.data(), bytes, kFull);
        for (std::size_t i = 64 + 17; i < bytes; i += 4096 * 5 + 333) {
            if (i % 4096 < 64) continue;  // only offsets the 1 MiB rule never reads
            a[i] ^= 0x10;
            CHECK(HashImageBytes(a.data(), bytes, kFull) != base);
            const auto sampledBefore = HashImageBytes(a.data(), bytes);
            a[i] ^= 0x10;
            CHECK(HashImageBytes(a.data(), bytes) == sampledBefore);  // the old rule misses it (review-texcache #1)
        }
        CHECK(HashImageBytes(a.data(), bytes, kFull) == base);
    }
    // above the limit: sampled (bytes past the first 64 of a page are not read)
    const std::size_t big = kFull + 8 * 4096;
    std::vector<std::uint8_t> v(big, 0x33);
    const auto hv = HashImageBytes(v.data(), big, kFull);
    v[4096 * 3 + 100] ^= 0xff;
    CHECK(HashImageBytes(v.data(), big, kFull) == hv);
    v[4096 * 3 + 10] ^= 0xff;
    CHECK(HashImageBytes(v.data(), big, kFull) != hv);
}

// GX-HASH-FULL4M: an image bound again after `idleFlips` flips without a bind is due at once, whatever its interval;
// one bound every flip keeps its backoff.
TEST(untracked_hash_idle_recheck) {
    const UntrackedHashPolicy policy{4, 2};
    UntrackedHashState s;
    policy.Note(s, 0, true, true, false, 0);
    policy.Use(s, 0);
    for (std::uint64_t epoch = 1; epoch < 40; ++epoch) {  // bound every flip: hashes follow the backoff only
        if (policy.Due(s, epoch)) {
            CHECK(!policy.IdleRecheck(s, epoch));
            policy.Note(s, epoch, false, false, false, 0);
        }
        policy.Use(s, epoch);
    }
    CHECK(s.interval == 4);
    const auto next = s.nextEpoch;
    CHECK(next > 40);
    // not bound at flips 40, 41: bound again at 42 -> due now (before `next`)
    CHECK(policy.Due(s, 42) && policy.IdleRecheck(s, 42));
    // a gap of one flip is not idle
    UntrackedHashState t = s;
    policy.Use(t, 40);
    CHECK(!policy.IdleRecheck(t, 41));
    // idleFlips 0 disables
    const UntrackedHashPolicy noIdle{4, 0};
    CHECK(!noIdle.IdleRecheck(s, 42) && noIdle.Due(s, 42) == (42 >= next));
    // never used: not an idle recheck
    UntrackedHashState fresh;
    fresh.nextEpoch = 100;
    CHECK(!policy.IdleRecheck(fresh, 50));
}

// GX-HASH-FULL4M cost (microbenchmark, printed): what one hash of each image class costs on this Mac, so the CP cost of
// the 4 MiB full-coverage class can be read off the [tex-prepare] counters (full >1MiB images x this).
TEST(untracked_hash_cost_microbenchmark) {
    const auto measure = [](std::size_t bytes, std::uint64_t fullUpTo) {
        std::vector<std::uint8_t> a(bytes);
        for (std::size_t i = 0; i < bytes; ++i) a[i] = static_cast<std::uint8_t>(i * 2654435761u >> 13);
        std::uint64_t sink = 0;
        const int reps = bytes > (std::size_t{16} << 20) ? 20 : 200;
        sink += HashImageBytes(a.data(), bytes, fullUpTo);  // warm
        const auto t0 = std::chrono::steady_clock::now();
        for (int r = 0; r < reps; ++r) {
            a[static_cast<std::size_t>(r) * 64 % bytes] ^= 1;
            sink += HashImageBytes(a.data(), bytes, fullUpTo);
        }
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / reps;
        std::printf("  [hash-bench] %8zu KiB %-7s %9.1f us/hash %6.1f GB/s of image\n", bytes >> 10, bytes > fullUpTo ? "sampled" : "full", us,
                    static_cast<double>(bytes) / (us * 1e3));
        return sink;
    };
    std::uint64_t s = 0;
    s += measure(std::size_t{1} << 20, kUntrackedHashSampledAbove);
    s += measure(std::size_t{2} << 20, kUntrackedHashSampledAbove);
    s += measure(std::size_t{2} << 20, std::size_t{4} << 20);
    s += measure(std::size_t{4} << 20, kUntrackedHashSampledAbove);
    s += measure(std::size_t{4} << 20, std::size_t{4} << 20);
    s += measure(std::size_t{64} << 20, std::size_t{4} << 20);
    CHECK(s != 1);
}
