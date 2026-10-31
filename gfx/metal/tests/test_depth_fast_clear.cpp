// SPDX-License-Identifier: GPL-2.0-only
// DepthFastClear (GX-DRAW-HTILE-CLEAR): AnyPS5 DepthSurface HTILE bookkeeping -> pass load actions.
#include "ApiValues.hpp"
#include "Common.hpp"
#include "DepthFastClear.hpp"
#include "DrawState.hpp"
#include "EncoderPolicy.hpp"
#include "Formats.hpp"
#include "RenderTargets.hpp"
#include "TestMain.hpp"
#include <cstring>
#include <string>
#include <vector>

using namespace AgcDriver::Metal;

namespace {

template <typename F>
std::string ItemOf(F&& f) {
    try {
        f();
    } catch (const NotImplemented& e) {
        return e.item;
    } catch (const MetalBackendError&) {
        return "backend";
    } catch (...) {
        return "other";
    }
    return "none";
}

// A guest HTILE buffer the tracker's first sight reads.
struct Guest {
    std::uint64_t base = 0;
    std::vector<std::byte> bytes;
    int reads = 0;
    void Fill(std::uint64_t address, std::uint64_t n, std::uint32_t word) {
        for (std::uint64_t at = 0; at < n; at += 4) std::memcpy(bytes.data() + (address - base) + at, &word, 4);
    }
    DepthClearTracker::ReadGuest Reader() {
        return [this](std::uint64_t address, std::uint64_t n) -> std::optional<std::span<const std::byte>> {
            ++reads;
            if (address < base || address + n > base + bytes.size()) return std::nullopt;
            return std::span<const std::byte>(bytes.data() + (address - base), static_cast<std::size_t>(n));
        };
    }
};

HtileTarget Target(std::uint64_t htile, bool stencil, float clearDepth = 1.0f, std::uint8_t clearStencil = 0) {
    HtileTarget t;
    t.htileAddress = htile;
    t.width = 1920;
    t.height = 1080;
    t.htileStencil = stencil;
    t.hasDepth = true;
    t.hasStencil = stencil;
    t.clearDepth = clearDepth;
    t.clearStencil = clearStencil;
    return t;
}

constexpr std::uint64_t Htile = 0x100000;
const std::uint64_t HtileBytes1080 = HtileMetadataBytes(1920, 1080);

}

TEST(depth_fast_clear_anyps5_helpers) {
    // HtileFillClears returns VkImageAspectFlags in AnyPS5: VK_IMAGE_ASPECT_DEPTH_BIT 2, STENCIL_BIT 4.
    CHECK_EQ(HtileAspectDepth, 2u);
    CHECK_EQ(HtileAspectStencil, 4u);
    // AnyPS5 tests/Graphics.cpp HtileFillClears cases.
    CHECK_EQ(HtileFillClears(0x0003fff0u, false), HtileAspectDepth);
    CHECK_EQ(HtileFillClears(0x000000f0u, true), HtileAspectDepth | HtileAspectStencil);
    CHECK_EQ(HtileFillClears(0x000003f0u, true), HtileAspectDepth);
    CHECK_EQ(HtileFillClears(0xfffff0ffu, true), HtileAspectStencil);
    CHECK_EQ(HtileFillClears(0xffffffffu, true), 0u);
    CHECK_EQ(HtileFillClears(0xffffffffu, false), 0u);
    // 1920x1080: 2x3 blocks of 1024x512 pixels, 32 KiB each.
    CHECK_EQ(HtileBytes1080, 6ull * 32768);
    CHECK_EQ(HtileMetadataBytes(1024, 512), 32768ull);
    CHECK(HtileFillCovers(Htile, 1920, 1080, Htile, HtileBytes1080));
    CHECK(HtileFillCovers(Htile, 1920, 1080, Htile - 0x1000, HtileBytes1080 + 0x1000));
    CHECK(!HtileFillCovers(Htile, 1920, 1080, Htile, HtileBytes1080 - 4));
    CHECK(!HtileFillCovers(Htile, 1920, 1080, Htile + 4, HtileBytes1080));
    CHECK(!HtileFillCovers(0, 1920, 1080, 0, HtileBytes1080));
}

TEST(depth_fast_clear_kernel_matchers) {
    const std::vector<std::uint32_t> mask{0xd7460000u, 0x04010c06u, 0x34000084u, 0xdc388000u, 0x04020000u, 0xbf8c3f70u, 0xd7710008u, 0x00120805u, 0xd7710009u, 0x00120a05u, 0xd771000au, 0x00120c05u, 0xd771000bu, 0x00120e05u, 0xdc788000u, 0x00020800u, 0xbf810000u};
    std::vector<std::uint32_t> user{0, 0, 0x00100000u, 0x2u, 0xfffffff0u, 0x00000000u};
    CHECK_EQ(HtileDepthClearAddress(mask, user, {64, 1, 1}), 0x200100000ull);
    CHECK_EQ(HtileDepthClearAddress(mask, user, {32, 1, 1}), 0ull);  // other wave layout
    user[5] = 0x3u;                                                 // writes a non-zero ZMask
    CHECK_EQ(HtileDepthClearAddress(mask, user, {64, 1, 1}), 0ull);
    user[5] = 0;
    user[4] = 0xffffffffu;                                          // keeps the old ZMask
    CHECK_EQ(HtileDepthClearAddress(mask, user, {64, 1, 1}), 0ull);
    auto other = mask;
    other[2] ^= 1u;
    user[4] = 0xfffffff0u;
    CHECK_EQ(HtileDepthClearAddress(other, user, {64, 1, 1}), 0ull);

    const std::vector<std::uint32_t> fill{0xd7460000u, 0x04010c08u, 0xf4201a82u, 0xfa000000u, 0xbf8cc07fu, 0x7e02026au, 0xe0102000u, 0x80000100u, 0xbf810000u};
    // V# dst: base 0x1_0010_0000, stride 4, num_records 0x3000 dwords, format 20 (32_UINT range); value V#
    // at 0x2000 with 4-byte records.
    std::vector<std::uint32_t> v{0x00100000u, 0x1u | (4u << 16u), 0x3000u, (20u << 12u), 0x2000u, (4u << 16u), 1u, 0u};
    auto m = MatchMemoryValueFill(fill, v, {64, 1, 1}, {0x40, 1, 1});
    CHECK(m.has_value());
    CHECK_EQ(m->address, 0x100100000ull);
    CHECK_EQ(m->bytes, 0x40ull * 64 * 4);  // groups * 64 dwords, below num_records
    CHECK_EQ(m->valueAddress, 0x2000ull);
    m = MatchMemoryValueFill(fill, v, {64, 1, 1}, {0x100, 1, 1});
    CHECK(m && m->bytes == 0x3000ull * 4);  // clamped to num_records
    CHECK(!MatchMemoryValueFill(fill, v, {64, 1, 1}, {0x40, 2, 1}));
    v[1] = 0x1u | (8u << 16u);  // stride 8
    CHECK(!MatchMemoryValueFill(fill, v, {64, 1, 1}, {0x40, 1, 1}));
}

TEST(depth_fast_clear_read_htile_words) {
    std::vector<std::byte> words(64);
    const auto put = [&](std::size_t i, std::uint32_t w) { std::memcpy(words.data() + 4 * i, &w, 4); };
    for (std::size_t i = 0; i < 16; ++i) put(i, 0xfffffc00u);  // ZMask 0, SMem 0
    auto p = ReadHtile(words, true);
    CHECK(p.depth == PlaneClear::Cleared && p.stencil == PlaneClear::Cleared);
    for (std::size_t i = 0; i < 16; ++i) put(i, 0xffffffffu);  // expanded
    p = ReadHtile(words, true);
    CHECK(p.depth == PlaneClear::Data && p.stencil == PlaneClear::Data);
    put(3, 0xfffffcf0u);  // one tile cleared
    p = ReadHtile(words, true);
    CHECK(p.depth == PlaneClear::Partial && p.stencil == PlaneClear::Partial);
    p = ReadHtile(words, false);
    CHECK(p.depth == PlaneClear::Partial && p.stencil == PlaneClear::Data);  // stencil not in HTILE
    CHECK(ReadHtile({}, true).depth == PlaneClear::Unknown);
    CHECK(ReadHtile(std::span<const std::byte>(words).first(6), true).depth == PlaneClear::Unknown);
}

TEST(depth_fast_clear_first_sight_reads_guest_htile) {
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080)};
    g.Fill(Htile, HtileBytes1080, 0x00000000u);  // a fill before the surface was ever bound
    DepthClearTracker tracker;
    auto t = Target(Htile, true, 0.0f, 0x80);  // reversed Z
    CHECK(tracker.NeedsGuestRead(t) && !tracker.NeedsGuestRead(Target(0, true)));
    auto load = tracker.Plan(t, g.Reader());
    CHECK(load.fromGuestBytes && load.depthClear && load.stencilClear);
    CHECK_EQ(load.clearDepth, 0.0f);
    CHECK_EQ(static_cast<int>(load.clearStencil), 0x80);
    CHECK_EQ(g.reads, 1);
    CHECK(tracker.Surfaces() == 0u);  // Plan never changes state
    tracker.Commit(t, load);
    const auto* r = tracker.Find(Htile);
    CHECK(r != nullptr && r->planes.depth == PlaneClear::Data && r->planes.stencil == PlaneClear::Data);
    CHECK(!r->bytesCurrent);  // the guest words still say "cleared"
    CHECK_EQ(r->clearDepth, 0.0f);
    // Second pass: Load, no guest read (the record is authoritative now).
    CHECK(!tracker.NeedsGuestRead(t));
    load = tracker.Plan(t, g.Reader());
    CHECK(!load.fromGuestBytes && !load.depthClear && !load.stencilClear);
    CHECK_EQ(g.reads, 1);
    tracker.Commit(t, load);

    // Expanded HTILE on first sight: the planes hold data (Load; HostTargets decides about the upload).
    Guest e{0x400000, std::vector<std::byte>(HtileBytes1080)};
    e.Fill(0x400000, HtileBytes1080, 0xffffffffu);
    auto t2 = Target(0x400000, false);
    load = tracker.Plan(t2, e.Reader());
    CHECK(load.fromGuestBytes && !load.depthClear && !load.stencilClear);
    tracker.Commit(t2, load);
    CHECK(tracker.Find(0x400000)->bytesCurrent);
}

TEST(depth_fast_clear_fills_follow_anyps5) {
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080)};
    g.Fill(Htile, HtileBytes1080, 0xffffffffu);
    DepthClearTracker tracker;
    auto t = Target(Htile, true, 1.0f, 0);
    auto load = tracker.Plan(t, g.Reader());
    tracker.Commit(t, load);
    // DMA_DATA fill (CP DMA) of ZMask 0, SMem 3: Z cleared, stencil keeps its data.
    tracker.NoteFill(Htile, HtileBytes1080, 0x000003f0u);
    t.clearDepth = 0.5f;  // the register of the drawing pass is the clear value (AnyPS5 DepthSurfaceView)
    load = tracker.Plan(t, g.Reader());
    CHECK(load.depthClear && !load.stencilClear && load.clearDepth == 0.5f);
    CHECK_EQ(g.reads, 1);  // the record decides, not the (unchanged) guest words
    tracker.Commit(t, load);
    CHECK_EQ(tracker.Find(Htile)->clearDepth, 0.5f);
    // A larger fill around the HTILE clears both aspects.
    tracker.NoteFill(Htile - 0x10000, HtileBytes1080 + 0x20000, 0u);
    load = tracker.Plan(t, g.Reader());
    CHECK(load.depthClear && load.stencilClear);
    // An expanding fill before the pass cancels the pending clear.
    tracker.NoteFill(Htile, HtileBytes1080, 0xffffffffu);
    load = tracker.Plan(t, g.Reader());
    CHECK(!load.depthClear && !load.stencilClear);
    tracker.Commit(t, load);
    // A fill elsewhere changes nothing.
    tracker.NoteFill(Htile + HtileBytes1080, 0x1000, 0u);
    CHECK(!tracker.Plan(t, g.Reader()).depthClear);
    // Without stencil in HTILE the fill writes only Z, and the stencil is never fast cleared.
    auto s = Target(0x800000, false);
    s.hasStencil = true;
    Guest h{0x800000, std::vector<std::byte>(HtileBytes1080)};
    h.Fill(0x800000, HtileBytes1080, 0u);
    load = tracker.Plan(s, h.Reader());
    CHECK(load.depthClear && !load.stencilClear);
    tracker.Commit(s, load);
    tracker.NoteFill(0x800000, HtileBytes1080, 0u);
    load = tracker.Plan(s, h.Reader());
    CHECK(load.depthClear && !load.stencilClear);
}

TEST(depth_fast_clear_mask_kernel) {
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080)};
    g.Fill(Htile, HtileBytes1080, 0xffffffffu);
    DepthClearTracker tracker;
    auto t = Target(Htile, true);
    tracker.NoteMaskClear(Htile);  // no record yet: the kernel's own stores are what the first sight reads
    CHECK(tracker.Surfaces() == 0u);
    tracker.Commit(t, tracker.Plan(t, g.Reader()));
    tracker.NoteMaskClear(Htile);  // AnyPS5 NoteHtileDepthClear: Z only
    auto load = tracker.Plan(t, g.Reader());
    CHECK(load.depthClear && !load.stencilClear);
    tracker.Commit(t, load);
    tracker.NoteMaskClear(Htile + 0x40);  // another HTILE base
    CHECK(!tracker.Plan(t, g.Reader()).depthClear);
}

TEST(depth_fast_clear_partial_and_unknown_refuse) {
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080)};
    g.Fill(Htile, HtileBytes1080, 0xffffffffu);
    DepthClearTracker tracker;
    auto t = Target(Htile, true);
    tracker.Commit(t, tracker.Plan(t, g.Reader()));
    // Part of the HTILE filled (AnyPS5 ignores it): refused, not guessed.
    tracker.NoteFill(Htile + 0x1000, 0x2000, 0u);
    CHECK_EQ(ItemOf([&] { tracker.Plan(t, g.Reader()); }), std::string("GX-DRAW-HTILE-PARTIAL"));
    // A pass that binds neither aspect is not refused.
    auto none = t;
    none.hasDepth = none.hasStencil = false;
    CHECK_EQ(ItemOf([&] { tracker.Plan(none, g.Reader()); }), std::string("none"));
    // A full-cover fill makes the state exact again.
    tracker.NoteFill(Htile, HtileBytes1080, 0u);
    CHECK(tracker.Plan(t, g.Reader()).depthClear);

    // First sight with mixed guest tiles.
    Guest m{0x400000, std::vector<std::byte>(HtileBytes1080)};
    m.Fill(0x400000, HtileBytes1080, 0xffffffffu);
    m.Fill(0x400000, 4, 0u);
    CHECK_EQ(ItemOf([&] { tracker.Plan(Target(0x400000, false), m.Reader()); }), std::string("GX-DRAW-HTILE-PARTIAL"));
    // Unreadable HTILE.
    CHECK_EQ(ItemOf([&] { tracker.Plan(Target(0x900000, false), m.Reader()); }), std::string("GX-DRAW-HTILE-UNKNOWN"));
    CHECK_EQ(ItemOf([&] { tracker.Plan(Target(0x900000, false), nullptr); }), std::string("GX-DRAW-HTILE-UNKNOWN"));
}

TEST(depth_fast_clear_stale_guest_words) {
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080 * 2)};
    g.Fill(Htile, HtileBytes1080 * 2, 0u);  // guest says cleared everywhere
    DepthClearTracker tracker;
    auto t = Target(Htile, false);
    tracker.Commit(t, tracker.Plan(t, g.Reader()));  // clear consumed; the guest words are stale now
    // The same HTILE re-bound as a smaller surface: its words would wrongly say "cleared".
    auto small = t;
    small.width = 1024;
    small.height = 512;
    CHECK_EQ(ItemOf([&] { tracker.Plan(small, g.Reader()); }), std::string("GX-DRAW-HTILE-UNKNOWN"));
    // A surface whose HTILE starts inside the stale range: refused too.
    CHECK_EQ(ItemOf([&] { tracker.Plan(Target(Htile + 0x8000, false), g.Reader()); }), std::string("GX-DRAW-HTILE-UNKNOWN"));
    // A surface right after it reads its own (current) words.
    auto after = Target(Htile + HtileBytes1080, false);
    CHECK(tracker.Plan(after, g.Reader()).depthClear);
    // A full-cover fill refreshes the words: the new geometry reads them and replaces the old record.
    tracker.NoteFill(Htile, HtileBytes1080, 0u);
    CHECK(tracker.Find(Htile)->bytesCurrent);
    auto load = tracker.Plan(small, g.Reader());
    CHECK(load.fromGuestBytes && load.depthClear);
    tracker.Commit(small, load);
    CHECK_EQ(tracker.Find(Htile)->width, 1024u);
    CHECK_EQ(tracker.Surfaces(), 1u);
    // Commit checks it got the Plan of the current state.
    CHECK_EQ(ItemOf([&] { tracker.Commit(small, load); }), std::string("backend"));
}

TEST(depth_fast_clear_invalidate) {
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080)};
    g.Fill(Htile, HtileBytes1080, 0u);
    Guest e{0x400000, std::vector<std::byte>(HtileBytes1080)};
    e.Fill(0x400000, HtileBytes1080, 0xffffffffu);
    DepthClearTracker tracker;
    auto t = Target(Htile, false);
    auto u = Target(0x400000, false);
    tracker.Commit(t, tracker.Plan(t, g.Reader()));  // stale words
    tracker.Commit(u, tracker.Plan(u, e.Reader()));  // current words
    tracker.Invalidate();
    CHECK(tracker.Find(0x400000) == nullptr);  // forgotten: read again on the next sight
    CHECK_EQ(ItemOf([&] { tracker.Plan(t, g.Reader()); }), std::string("GX-DRAW-HTILE-UNKNOWN"));
    tracker.NoteFill(Htile, HtileBytes1080, 0u);
    CHECK(tracker.Plan(t, g.Reader()).depthClear);
    // No HTILE: Load, nothing recorded.
    auto plain = Target(0, false);
    const auto load = tracker.Plan(plain, nullptr);
    CHECK(!load.depthClear && !load.stencilClear);
    tracker.Commit(plain, load);
    CHECK_EQ(tracker.Surfaces(), 1u);
}

TEST(depth_fast_clear_drives_render_target_load_actions) {
    // The tracker's decision becomes the DB attachments' MTLLoadActionClear with the exact register values.
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080)};
    g.Fill(Htile, HtileBytes1080, 0x000000f0u);  // Z and stencil cleared
    DepthClearTracker tracker;
    auto t = Target(Htile, true, 0.25f, 0x3c);
    const auto load = tracker.Plan(t, g.Reader());
    RenderTargetInput in;
    in.renderWidth = 1920;
    in.renderHeight = 1080;
    DepthTargetInput d;
    d.address = 0x8000000;
    d.stencilAddress = 0x9000000;
    d.width = 1920;
    d.height = 1080;
    d.vkFormat = Vk::FORMAT_D32_SFLOAT;
    d.clearDepth = load.clearDepth;
    d.clearStencil = load.clearStencil;
    d.htileAddress = Htile;
    d.depthCleared = load.depthClear;
    d.stencilCleared = load.stencilClear;
    in.depth = d;
    DrawPlan draw;
    draw.renderWidth = 1920;
    draw.renderHeight = 1080;
    draw.depthFormat = MapDepthFormat(Vk::FORMAT_D32_SFLOAT, true);
    const auto plan = PlanRenderTargets(in, draw);
    CHECK(plan.depth && plan.depth->clear && plan.depth->clear->depth == 0.25);
    CHECK(plan.stencil && plan.stencil->clear && plan.stencil->clear->stencil == 0x3cu);
    const std::array<std::uint64_t, 10> handles{0, 0, 0, 0, 0, 0, 0, 0, 2, 3};
    EncoderPolicy policy;
    const auto key = MakeRenderPassKey(plan, handles);
    for (const auto& [h, v] : PlannedClears(plan, handles)) policy.NoteClear(h, v);
    const auto desc = DescribeRenderPass(key, policy.Draw(key, {}));
    CHECK_EQ(desc.depth.load, Mtl::LoadActionClear);
    CHECK_EQ(desc.depth.clearDepth, 0.25);
    CHECK_EQ(desc.stencil.load, Mtl::LoadActionClear);
    CHECK_EQ(desc.stencil.clearStencil, 0x3cu);
    // The next pass over the committed surface loads.
    tracker.Commit(t, load);
    const auto next = tracker.Plan(t, g.Reader());
    CHECK(!next.depthClear && !next.stencilClear);
}

TEST(depth_fast_clear_review_stale_words_survive_replacement) {
    // Review of 4b0ae53/a95dd17: (1) a first sight refused for stale overlap whose pass binds no HTILE plane must
    // commit (Plan and Commit agree on "first sight", not on "read the guest words"); (2) replacing a record whose
    // clear the host consumed must keep its guest words marked stale.
    Guest g{Htile, std::vector<std::byte>(HtileBytes1080 * 2)};
    g.Fill(Htile, HtileBytes1080 * 2, 0u);  // guest says cleared everywhere
    DepthClearTracker tracker;
    auto a = Target(Htile, false);
    tracker.Commit(a, tracker.Plan(a, g.Reader()));  // A's clear consumed: its words are stale
    CHECK(!tracker.Find(Htile)->bytesCurrent);
    // B overlaps A's tail and binds no HTILE plane (stencil outside HTILE): planned without a refusal, committed.
    auto b = Target(Htile + 0x20000, false);
    b.hasDepth = false;
    b.hasStencil = true;
    const auto loadB = tracker.Plan(b, g.Reader());
    CHECK(loadB.firstSight && !loadB.fromGuestBytes && !loadB.depthClear && !loadB.stencilClear);
    CHECK_EQ(ItemOf([&] { tracker.Commit(b, loadB); }), std::string("none"));
    CHECK(tracker.Find(Htile) == nullptr);  // A replaced by B
    CHECK(tracker.StaleBytes(Htile, 0x20000));
    // C lies in A's old range but not in B's: its guest words are A's stale "cleared" words - refused, not cleared.
    auto c = Target(Htile, false);
    c.width = 1024;
    c.height = 512;
    CHECK_EQ(ItemOf([&] { tracker.Plan(c, g.Reader()); }), std::string("GX-DRAW-HTILE-UNKNOWN"));
    // A full-cover fill over C's words makes them current again: C reads them.
    tracker.NoteFill(Htile, HtileMetadataBytes(1024, 512), 0u);
    CHECK(!tracker.StaleBytes(Htile, HtileMetadataBytes(1024, 512)));
    CHECK(tracker.StaleBytes(Htile + HtileMetadataBytes(1024, 512), 4));  // the rest of A's range stays stale
    const auto loadC = tracker.Plan(c, g.Reader());
    CHECK(loadC.firstSight && loadC.fromGuestBytes && loadC.depthClear);
    tracker.Commit(c, loadC);
    // Invalidate keeps the stale ranges (the guest words do not change with the device).
    tracker.Invalidate();
    CHECK(tracker.StaleBytes(Htile + 0x10000, 4));
}
