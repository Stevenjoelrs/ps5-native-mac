// SPDX-License-Identifier: GPL-2.0-only
// RHI-P3d: the binder's dword learner and the cross-frame pass-context keys (device/RhiNativeKeys.hpp), headless.
#include "RhiNativeKeys.hpp"
#include "TestMain.hpp"

#include <algorithm>
#include <cstdint>
#include <unordered_map>

using namespace AgcDriver::Metal;
using namespace AgcDriver::Metal::RhiShadow;

namespace {

// A table with UB 0's V# and a few SH registers present.
ValueTable Table(std::uint32_t ub0w0, std::uint32_t sh4, std::uint32_t sh5) {
    Aps5RhiDraw d{};
    d.ubMask = 1;
    d.ub[0][0] = ub0w0;
    d.ub[0][1] = 0x1234;
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    sh[4] = sh4;
    sh[5] = sh5;
    present.set(4);
    present.set(5);
    ValueTable t;
    FillTable(t, d, sh.data(), &present);
    return t;
}
constexpr int kSh = kUbDwords + kSrvDwords;

DrawPlan Plan() {
    DrawPlan p;
    p.passes.resize(1);
    p.depthFormat.depthFormat = Mtl::PixelFormatDepth32Float;
    p.viewport = MetalViewport{0, 0, 1280, 720, 0, 1, false};
    p.scissor = ScissorRect{0, 0, 1280, 720};
    p.stencilFrontReference = p.stencilBackReference = 0;
    return p;
}

RenderTargetPlan Targets(std::uint64_t depthAddress) {
    RenderTargetPlan p;
    AttachmentPlan a;
    a.target.guestAddress = depthAddress;
    a.target.format = Mtl::PixelFormatDepth32Float;
    a.target.width = 1280;
    a.target.height = 720;
    p.depth = a;
    p.width = 1280;
    p.height = 720;
    return p;
}

}  // namespace

TEST(rhi_learn_dword_tracks_the_source_that_varies_with_it) {
    Dw dw;
    // learn 1: the dword equals ub0.0 and, by coincidence, sh 5
    LearnDw(dw, 100, Table(100, 7, 100), true);
    CHECK(!dw.varied);
    CHECK_EQ(dw.cands.size(), std::size_t(2));
    // learn 2: same value (constant so far)
    LearnDw(dw, 100, Table(100, 7, 100), false);
    CHECK(!dw.varied);
    // learn 3: it moves with ub0.0, sh 5 stays: the coincidental candidate is dropped, the source is ub0.0
    LearnDw(dw, 200, Table(200, 7, 100), false);
    CHECK(dw.varied);
    CHECK_EQ(dw.cands.size(), std::size_t(1));
    CHECK_EQ(dw.source, 0);
    std::uint32_t out = 0;
    CHECK(ResolveDw(dw, Table(300, 7, 100), out));
    CHECK_EQ(out, 300u);
}

TEST(rhi_learn_dword_from_user_data_and_constants) {
    Dw user, constant;
    LearnDw(user, 0xabc, Table(1, 0xabc, 2), true);
    LearnDw(constant, 0x55, Table(1, 0xabc, 2), true);
    LearnDw(user, 0xdef, Table(1, 0xdef, 2), false);
    LearnDw(constant, 0x55, Table(1, 0xdef, 2), false);
    CHECK(user.varied);
    CHECK_EQ(user.source, kSh + 4);
    CHECK(!constant.varied);
    std::uint32_t out = 0;
    CHECK(ResolveDw(constant, Table(9, 9, 9), out));
    CHECK_EQ(out, 0x55u);
    // the source register absent in this draw: no value (the native draw falls back)
    Aps5RhiDraw d{};
    ValueTable empty;
    FillTable(empty, d, nullptr);
    CHECK(!ResolveDw(user, empty, out));
}

TEST(rhi_learn_dword_without_a_source_has_none) {
    Dw dw;
    LearnDw(dw, 1, Table(1, 0, 0), true);
    LearnDw(dw, 77, Table(1, 0, 0), false);  // varied, nothing in the table followed it
    CHECK(dw.varied);
    CHECK_EQ(dw.source, -1);
    std::uint32_t out = 0;
    CHECK(!ResolveDw(dw, Table(1, 0, 0), out));
}

TEST(rhi_fixed_function_signature_follows_the_encoded_state) {
    const auto base = FixedFunctionSig(Plan(), Mtl::PrimitiveTypeTriangle);
    CHECK_EQ(base, FixedFunctionSig(Plan(), Mtl::PrimitiveTypeTriangle));
    auto p = Plan();
    p.viewport.width = 640;
    CHECK(FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle) != base);
    p = Plan();
    p.stencilFrontReference = 3;  // without a stencil test the reference cannot matter (P3e: benign)
    CHECK_EQ(FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle), base);
    p.depthStencil.stencilTest = true;
    const auto stencil = FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle);
    p.stencilFrontReference = 4;
    CHECK(FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle) != stencil);
    p = Plan();
    p.passes[0].cull = Mtl::CullModeBack;
    CHECK(FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle) != base);
    p = Plan();
    p.passes[0].bias.slopeScale = 2.0f;
    CHECK(FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle) != base);
    p = Plan();
    p.depthStencil.depthTest = true;  // (a depth write without the test is no write: same key)
    p.depthStencil.depthWrite = true;
    CHECK(FixedFunctionSig(p, Mtl::PrimitiveTypeTriangle) != base);
    CHECK(FixedFunctionSig(Plan(), Mtl::PrimitiveTypeTriangleStrip) != base);
}

TEST(rhi_target_signature_ignores_clears_and_expands) {
    const auto base = TargetSig(Targets(0x100000));
    auto cleared = Targets(0x100000);
    cleared.depth->clear = ClearValue{};
    cleared.expand.push_back(MetadataExpand{});
    CHECK_EQ(TargetSig(cleared), base);
    CHECK(TargetSig(Targets(0x200000)) != base);
    auto slice = Targets(0x100000);
    slice.depth->slice = 1;
    CHECK(TargetSig(slice) != base);
}

TEST(rhi_opened_passes_need_the_same_attachments_and_age_out) {
    OpenedPasses opened(4);
    CHECK(!opened.Opened(1, 0xa));
    CHECK(opened.Note(1, 0xa));
    CHECK(opened.Opened(1, 0xa));
    CHECK(!opened.Opened(1, 0xb));  // the context's attachments differ from what the PM4 path drew into
    CHECK(!opened.Note(1, 0xb));     // another attachment set of the same pass instance (not a new instance)
    CHECK(opened.Opened(1, 0xb));
    CHECK(opened.Opened(1, 0xa));    // P3f: every set a PM4 draw of the instance opened stays open
    CHECK(opened.Seen(1));
    CHECK(!opened.Seen(2));
    for (std::uint64_t seq = 2; seq <= 5; ++seq) opened.Note(seq, 0xa);
    CHECK(!opened.Opened(1, 0xb));  // evicted (capacity 4)
    CHECK(!opened.Seen(1));
    CHECK(opened.Opened(5, 0xa));
    CHECK_EQ(opened.Size(), std::size_t(4));
}

TEST(rhi_continuation_stores_mirror_the_noeffect_rule) {
    auto plan = Plan();
    auto cont = Targets(0x100000);
    CHECK(!ContinuationStores(plan, cont));  // depth test only: retired like GX-NOEFFECT-DRAW
    plan.depthStencil.depthWrite = true;
    CHECK(ContinuationStores(plan, cont));
    plan = Plan();
    cont.depth->clear = ClearValue{};  // a pending clear stores
    CHECK(ContinuationStores(plan, cont));
    cont = Targets(0x100000);
    cont.stencil = cont.depth;
    plan.depthStencil.stencilTest = true;
    plan.depthStencil.front.writeMask = 0;
    plan.depthStencil.back.writeMask = 0;
    CHECK(!ContinuationStores(plan, cont));  // stencil test without a write mask
    plan.depthStencil.back.writeMask = 0x1;
    CHECK(ContinuationStores(plan, cont));
    plan = Plan();
    cont = Targets(0x100000);
    cont.expand.push_back(MetadataExpand{});
    CHECK(ContinuationStores(plan, cont));
}

TEST(rhi_fixed_function_benign_fields_and_named_changes) {
    // blend colour: only with an enabled constant-factor blend into a colour attachment
    auto p = Plan();
    const auto base = FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle);
    p.blendColor = {0.5f, 0.5f, 0.5f, 1.0f};
    CHECK(FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle) == base);  // depth-only: no attachment blends
    p.colorFormats[0] = 70;
    p.passes[0].blends[0].enable = true;
    p.passes[0].blends[0].srcColor = Vk::BLEND_FACTOR_CONSTANT_COLOR;
    const auto blended = FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle);
    CHECK(!(blended == FixedFunctionFields([&] { auto q = p; q.blendColor = {}; return q; }(), Mtl::PrimitiveTypeTriangle)));
    p.passes[0].blends[0].srcColor = Vk::BLEND_FACTOR_SRC_ALPHA;  // enabled, no constant factor: benign again
    CHECK_EQ(FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle).blendColor[0], 0.0f);
    // depth bounds values without the test
    p = Plan();
    p.depthBounds = {0.25f, 0.75f};
    CHECK(FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle) == base);
    p.depthBoundsTest = true;
    CHECK(!(FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle) == base));
    // a change names the field with both values
    p = Plan();
    p.viewport.znear = 0.5;
    p.passes[0].cull = Mtl::CullModeBack;
    const auto diff = DiffFixedFunction(base, FixedFunctionFields(p, Mtl::PrimitiveTypeTriangle));
    CHECK(diff.find("viewport [0 0 1280 720 0 1] -> [0 0 1280 720 0.5 1]") != std::string::npos);
    CHECK(diff.find("cull 0 -> 2") != std::string::npos);
    CHECK(diff.find("scissor") == std::string::npos);
    CHECK(DiffFixedFunction(base, base).empty());
}

namespace {
FfRegs Regs(std::initializer_list<std::pair<std::uint16_t, std::uint32_t>> values) {
    FfRegs r;
    for (const auto& [offset, value] : values) {
        const int i = FfRegIndex(offset);
        if (i < 0) continue;
        r.v[i] = value;
        r.present.set(i);
    }
    FfRegKey(r);
    return r;
}
}  // namespace

TEST(rhi_ff_register_key_reads_what_the_decode_reads) {
    CHECK_EQ(kFfRegCount, std::size_t(64));
    CHECK_EQ(FfRegIndex(0x31c + 7 * 0xf), 55);
    CHECK_EQ(FfRegIndex(0x31d + 7 * 0xf), 63);
    CHECK_EQ(FfRegIndex(0x123), -1);
    // a depth-only draw (no export) with the depth test on, viewport 1280x720
    const auto depthOnly = Regs({{0x200, 0x2}, {0x10f, 0x44200000}, {0x111, 0xc3b40000}, {0x08e, 0xf}, {0x08f, 0x0}});
    CHECK(depthOnly.valid);
    // the pass's clearing first draw (DB_RENDER_CONTROL depth clear) is another key: the decode forces its state
    const auto clearing = Regs({{0x000, 0x1}, {0x200, 0x2}, {0x10f, 0x44200000}, {0x111, 0xc3b40000}, {0x08e, 0xf}, {0x08f, 0x0}});
    CHECK(clearing.key != depthOnly.key);
    // stale state of disabled features does not split: stencil refs without the stencil test, bounds without the
    // bounds test, bias without an enable, blend / colour registers of slots nothing exports to
    const auto stale = Regs({{0x200, 0x2}, {0x10f, 0x44200000}, {0x111, 0xc3b40000}, {0x08e, 0xf}, {0x08f, 0x0}, {0x10c, 0xff01}, {0x008, 0x3f000000},
                             {0x2e0, 0x41800000}, {0x105, 0x3f800000}, {0x1e0, 0x40000000}, {0x31c, 0x10000}});
    CHECK_EQ(stale.key, depthOnly.key);
    const auto staleMask = Regs({{0x200, 0x2}, {0x10f, 0x44200000}, {0x111, 0xc3b40000}, {0x08e, 0xff}, {0x08f, 0x0}, {0x202, 0xcc0010}});
    CHECK_EQ(staleMask.key, depthOnly.key);  // no export: the target mask and colour control are not read
    CHECK(DiffFfRegs(depthOnly, stale).empty());
    // ... but they do once the feature is on
    const auto stencilOn = Regs({{0x200, 0x3}, {0x10f, 0x44200000}, {0x111, 0xc3b40000}, {0x10c, 0xff01}});
    const auto stencilOn2 = Regs({{0x200, 0x3}, {0x10f, 0x44200000}, {0x111, 0xc3b40000}, {0x10c, 0xff02}});
    CHECK(stencilOn.key != stencilOn2.key);
    CHECK_EQ(DiffFfRegs(stencilOn, stencilOn2), std::string("0x10c 0xff01 -> 0xff02"));
    // blend constants with an enabled blend of an exported, written slot
    const auto blendA = Regs({{0x08e, 0xf}, {0x08f, 0xf}, {0x1e0, 0x40000000}, {0x105, 0x3f800000}});
    const auto blendB = Regs({{0x08e, 0xf}, {0x08f, 0xf}, {0x1e0, 0x40000000}, {0x105, 0x3f000000}});
    CHECK(blendA.key != blendB.key);
    // a viewport change and an unset register are differences
    const auto moved = Regs({{0x200, 0x2}, {0x10f, 0x43a00000}, {0x111, 0xc3b40000}, {0x08e, 0xf}, {0x08f, 0x0}});
    CHECK(moved.key != depthOnly.key);
    std::uint64_t mask = 0;
    CHECK_EQ(DiffFfRegs(depthOnly, moved, &mask), std::string("0x10f 0x44200000 -> 0x43a00000"));
    CHECK_EQ(mask, 1ull << FfRegIndex(0x10f));
    const auto unset = Regs({{0x200, 0x2}, {0x111, 0xc3b40000}, {0x08e, 0xf}, {0x08f, 0x0}});
    CHECK(unset.key != depthOnly.key);
    CHECK_EQ(DiffFfRegs(depthOnly, unset), std::string("0x10f 0x44200000 -> -"));
}

TEST(rhi_cohere_run_sources_a_vsharp_from_one_place) {
    // the true V# is in the user data (sh 8..11, the AgcRHI's per-draw constant buffer); UB 0's dword 1 happens to equal
    // the V#'s dword 1 on every learn draw and comes first in table order, so per-dword sourcing would mix the two
    const auto table = [](std::uint32_t base, std::uint32_t hi) {
        Aps5RhiDraw d{};
        d.ubMask = 1;
        d.ub[0][1] = hi;
        std::array<std::uint32_t, kShRegs> sh{};
        std::bitset<kShRegs> present;
        sh[8] = base;
        sh[9] = hi;
        sh[10] = 0x169;
        sh[11] = base ^ 0x5a5a;
        for (int r = 8; r < 12; ++r) present.set(r);
        ValueTable t;
        FillTable(t, d, sh.data(), &present);
        return t;
    };
    std::array<Dw, 4> w;
    bool first = true;
    const std::pair<std::uint32_t, std::uint32_t> draws[] = {{0x241f2010u, 0x00100080u}, {0x2578df10u, 0x00100081u}, {0x41045220u, 0x00100080u}};
    for (const auto& [base, hi] : draws) {
        const auto t = table(base, hi);
        for (int k = 0; k < 4; ++k) LearnDw(w[k], t.v[kSh + 8 + k], t, first);
        first = false;
    }
    CHECK(w[1].varied);
    CHECK_EQ(w[1].source, 1);  // per dword: UB 0 dword 1 (the coincidence)
    CHECK(CohereRun(w.data(), 4));
    CHECK_EQ(w[0].source, kSh + 8);
    CHECK_EQ(w[1].source, kSh + 9);
    CHECK_EQ(w[3].source, kSh + 11);
    CHECK(!w[2].varied);  // a constant dword does not constrain the base
    // no common base: unchanged
    std::array<Dw, 2> pair;
    LearnDw(pair[0], 1, Table(1, 0, 0), true);
    LearnDw(pair[1], 7, Table(1, 7, 0), true);
    LearnDw(pair[0], 2, Table(2, 0, 0), false);
    LearnDw(pair[1], 8, Table(2, 8, 0), false);
    CHECK(!CohereRun(pair.data(), 2));  // ub0.0 and sh 4 are not adjacent entries
    CHECK_EQ(pair[1].source, kSh + 4);
}

namespace {
// A fake guest: two resource tables at 0x7000_0000_1000 / 0x7000_0000_9000 (48-bit), readable up to their ends.
struct FakeGuest {
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> tables;
    bool Read(std::uint64_t address, std::uint32_t* out, std::size_t n) const {
        for (const auto& [base, words] : tables)
            if (address >= base && address + n * 4 <= base + words.size() * 4) {
                std::copy_n(words.begin() + static_cast<std::ptrdiff_t>((address - base) / 4), n, out);
                return true;
            }
        return false;
    }
    bool Mapped(std::uint64_t address) const {
        for (const auto& [base, words] : tables)
            if (address >= base && address < base + words.size() * 4) return true;
        return false;
    }
};
ValueTable PointerTable(std::uint64_t p1, std::uint64_t p2) {
    Aps5RhiDraw d{};
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    sh[0x0c] = static_cast<std::uint32_t>(p1);  // SPI_SHADER_USER_DATA_PS_0/1: a pointer pair
    sh[0x0d] = static_cast<std::uint32_t>(p1 >> 32);
    sh[0x10] = static_cast<std::uint32_t>(p2);
    sh[0x11] = static_cast<std::uint32_t>(p2 >> 32);
    sh[0x20] = 0x12345;  // a lone value (its pair is absent): not a pointer
    for (int r : {0x0c, 0x0d, 0x10, 0x11, 0x20}) present.set(r);
    ValueTable t;
    FillTable(t, d, sh.data(), &present);
    return t;
}
}  // namespace

TEST(rhi_memory_sources_find_descriptors_in_resource_tables) {
    constexpr std::uint64_t A = 0x700000001000ull, B = 0x700000009000ull;
    FakeGuest g;
    g.tables[A] = std::vector<std::uint32_t>(64, 0);
    g.tables[B] = std::vector<std::uint32_t>(16, 0);
    const std::array<std::uint32_t, 8> tex1{0x11110000, 0x00200041, 0x3ff3ff, 0x90, 0, 0, 0, 0};
    std::copy(tex1.begin(), tex1.end(), g.tables[A].begin() + 8);  // T# at dword 8 of table A
    const auto read = [&g](std::uint64_t a, std::uint32_t* o, std::size_t n) { return g.Read(a, o, n); };
    const auto mapped = [&g](std::uint64_t a) { return g.Mapped(a); };
    auto t = PointerTable(A, B);
    const auto pointers = PointerRegs(t, mapped);
    CHECK_EQ(pointers.size(), std::size_t(2));
    CHECK_EQ(pointers[0].first, 0x0c);
    CHECK_EQ(pointers[0].second, A);
    std::vector<MemCand> cands;
    bool searched = false;
    const auto windows = [&] { return ScanWindows(pointers, read, mapped); };
    LearnMem(cands, searched, std::span<const std::uint32_t>(tex1), t, windows, read);
    CHECK(searched);
    CHECK_EQ(cands.size(), std::size_t(1));
    CHECK(cands[0] == (MemCand{0x0c, 8, kNoVia}));
    // next draw: another table (the AgcRHI's per-draw allocation) holding another texture at the same offset
    constexpr std::uint64_t A2 = 0x700000004000ull;
    g.tables[A2] = std::vector<std::uint32_t>(64, 0);
    const std::array<std::uint32_t, 8> tex2{0x22220000, 0x00200041, 0x3ff3ff, 0x90, 0, 0, 0, 0};
    std::copy(tex2.begin(), tex2.end(), g.tables[A2].begin() + 8);
    t = PointerTable(A2, B);
    const auto none = [] { return std::vector<MemWindow>{}; };
    LearnMem(cands, searched, std::span<const std::uint32_t>(tex2), t, none, read);
    CHECK_EQ(cands.size(), std::size_t(1));
    std::array<std::uint32_t, 8> got{};
    CHECK(ResolveMem(cands, t, read, got.data(), got.size()));
    CHECK(got == tex2);
    // the table moved the texture: the candidate does not hold it any more and is dropped
    std::array<std::uint32_t, 8> tex3 = tex2;
    tex3[0] = 0x33330000;
    LearnMem(cands, searched, std::span<const std::uint32_t>(tex3), t, none, read);
    CHECK(cands.empty());
    CHECK(!ResolveMem(cands, t, read, got.data(), got.size()));
}

TEST(rhi_memory_sources_skip_null_descriptors_and_clip_reads) {
    constexpr std::uint64_t A = 0x700000001000ull;
    FakeGuest g;
    g.tables[A] = std::vector<std::uint32_t>(40, 0);  // shorter than the 4 KiB scan: the read is clipped
    const auto read = [&g](std::uint64_t a, std::uint32_t* o, std::size_t n) { return g.Read(a, o, n); };
    const auto mapped = [&g](std::uint64_t a) { return g.Mapped(a); };
    const auto t = PointerTable(A, 0);
    const auto pointers = PointerRegs(t, mapped);
    CHECK_EQ(pointers.size(), std::size_t(1));  // the second pair is null: not mapped
    std::vector<MemCand> cands;
    bool searched = false;
    const std::array<std::uint32_t, 4> null{};
    const auto windows = [&] { return ScanWindows(pointers, read, mapped); };
    LearnMem(cands, searched, std::span<const std::uint32_t>(null), t, windows, read);
    CHECK(!searched);  // zeros match everywhere: not searched yet
    CHECK(cands.empty());
    g.tables[A][36] = 0xabc;
    g.tables[A][37] = 0x1;
    const std::array<std::uint32_t, 4> sampler{0xabc, 0x1, 0, 0};
    LearnMem(cands, searched, std::span<const std::uint32_t>(sampler), t, windows, read);
    CHECK(searched);
    CHECK_EQ(cands.size(), std::size_t(1));
    CHECK_EQ(cands[0].offset, 36);
}

TEST(rhi_value_table_holds_the_pixel_stage_sources) {
    Aps5RhiDraw d{};
    d.psUbMask = 1u << 3;
    d.psUb[3][0] = 0xdead;
    d.psSrvMask = 1u << 1;
    d.psSrv[1][2] = 0xbeef;
    ValueTable t;
    FillTable(t, d, nullptr);
    CHECK(t.valid.test(kPsUbBase + 12));
    CHECK_EQ(t.v[kPsUbBase + 12], 0xdeadu);
    CHECK(t.valid.test(kPsSrvBase + 6));
    CHECK_EQ(t.v[kPsSrvBase + 6], 0xbeefu);
    CHECK(!t.valid.test(kPsUbBase));
    Dw dw;
    LearnDw(dw, 0xdead, t, true);
    CHECK_EQ(dw.cands.size(), std::size_t(1));
    CHECK_EQ(int(dw.cands[0]), kPsUbBase + 12);
}

TEST(rhi_record_matches_the_packets_programs) {
    Aps5RhiDraw d{};
    d.vsCode = 0x1002345600ull;
    d.psCode = 0x1002347800ull;
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    CHECK(RecordMatchesPrograms(d, sh.data(), present));  // no program registers: nothing to hold against it
    sh[0xc8] = static_cast<std::uint32_t>(d.vsCode >> 8);
    sh[0xc9] = static_cast<std::uint32_t>(d.vsCode >> 40);
    sh[0x008] = static_cast<std::uint32_t>(d.psCode >> 8);
    sh[0x009] = static_cast<std::uint32_t>(d.psCode >> 40);
    for (int r : {0xc8, 0xc9, 0x008, 0x009}) present.set(r);
    CHECK(RecordMatchesPrograms(d, sh.data(), present));
    sh[0xc8] += 1;  // 256 bytes into the registered code (an entry inside it)
    CHECK(RecordMatchesPrograms(d, sh.data(), present));
    sh[0xc8] += 0x20;  // past the code: another program
    CHECK(!RecordMatchesPrograms(d, sh.data(), present));
    sh[0xc8] = static_cast<std::uint32_t>(d.vsCode >> 8);
    sh[0x008] = static_cast<std::uint32_t>(0x1002999900ull >> 8);  // another pixel shader (the prepass record of a base-pass draw)
    CHECK(!RecordMatchesPrograms(d, sh.data(), present));
    d.psCode = 0;  // a record without a PS (depth-only): the pixel registers are not checked
    CHECK(RecordMatchesPrograms(d, sh.data(), present));
}

// ---- P3f ----

TEST(rhi_cohere_run_pins_the_constant_dwords_of_a_vsharp) {
    // rhi3e-1: "V# pm4 1fd8f58c 00100081 .. rhi 1fd8f58c 00100080": dword 1 (address high byte + stride) never varied while
    // learning and was a constant; the next draw's buffer was 4 GiB higher. Sourced next to dword 0 it follows the UB.
    const auto table = [](std::uint32_t lo, std::uint32_t hi, std::uint32_t size) {
        Aps5RhiDraw d{};
        d.ubMask = 1u << 2;
        d.ub[2][0] = lo;
        d.ub[2][1] = hi;
        d.ub[2][2] = size;
        d.ub[2][3] = 0x24;
        ValueTable t;
        FillTable(t, d, nullptr);
        return t;
    };
    std::array<Dw, 4> w;
    bool first = true;
    for (const std::uint32_t lo : {0x1fd8f58cu, 0x2090f3fcu, 0x2102c480u}) {
        const auto t = table(lo, 0x00100080u, 4);
        for (int k = 0; k < 4; ++k) LearnDw(w[k], t.v[8 + k], t, first);
        first = false;
    }
    CHECK(w[0].varied);
    CHECK(!w[1].varied);
    CHECK(CohereRun(w.data(), 4));
    CHECK(w[1].pinned);
    CHECK_EQ(w[1].source, 9);
    CHECK(w[2].pinned);
    std::uint32_t out = 0;
    const auto next = table(0x1fd8f58cu, 0x00100081u, 1);
    CHECK(ResolveDw(w[1], next, out));
    CHECK_EQ(out, 0x00100081u);  // the high byte follows the RHI's V#
    CHECK(ResolveDw(w[2], next, out));
    CHECK_EQ(out, 1u);
    // the UB is not bound in a draw: a pinned dword falls back to its constant (as before P3f), a varied one to no value
    ValueTable empty;
    CHECK(ResolveDw(w[1], empty, out));
    CHECK_EQ(out, 0x00100080u);
    CHECK(!ResolveDw(w[0], empty, out));
    // the next learn clears the pins (CohereRun sets them again)
    const auto t = table(0x3000u, 0x00100080u, 4);
    LearnDw(w[1], t.v[9], t, false);
    CHECK(!w[1].pinned);
    // in a pair of SH registers only an address high half is pinned
    std::array<Dw, 2> pair;
    const auto sh = [](std::uint32_t r4, std::uint32_t r5) { return Table(0x777, r4, r5); };
    LearnDw(pair[0], 0x100, sh(0x100, 0x55aa55aa), true);
    LearnDw(pair[1], 0x55aa55aa, sh(0x100, 0x55aa55aa), true);
    LearnDw(pair[0], 0x200, sh(0x200, 0x55aa55aa), false);
    LearnDw(pair[1], 0x55aa55aa, sh(0x200, 0x55aa55aa), false);
    CHECK(CohereRun(pair.data(), 2));
    CHECK(!pair[1].pinned);  // 0x55aa55aa is no address high half: adjacent user data need not belong together
}

TEST(rhi_resolve_falls_back_to_another_candidate_and_ambiguity) {
    // the dword equals ub0.0 and sh 4 on every learn draw; the draw without UB 0 takes sh 4 (rhi3e-1: "push dword 8 source
    // ub0.0 not present in this draw")
    Dw dw;
    LearnDw(dw, 10, Table(10, 10, 0), true);
    LearnDw(dw, 11, Table(11, 11, 0), false);
    CHECK(dw.varied);
    CHECK_EQ(dw.cands.size(), std::size_t(2));
    CHECK(Ambiguous(dw));
    Aps5RhiDraw d{};
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    sh[4] = 12;
    present.set(4);
    ValueTable t;
    FillTable(t, d, sh.data(), &present);
    std::uint32_t out = 0;
    CHECK(ResolveDw(dw, t, out));
    CHECK_EQ(out, 12u);
    LearnDw(dw, 13, Table(13, 0, 0), false);  // the coincidence ends
    CHECK(!Ambiguous(dw));
}

TEST(rhi_value_table_holds_the_draw_parameters) {
    Aps5RhiDraw d{};
    d.indexed = 1;
    d.indexAddress = 0x10044f46102ull;
    d.indexCount = 99;
    d.index32 = 0;
    d.baseVertex = -3;
    d.firstInstance = 2;
    d.numInstances = 0;
    ValueTable t;
    FillTable(t, d, nullptr);
    CHECK_EQ(t.v[kDrawBase + 0], 0x44f46102u);
    CHECK_EQ(t.v[kDrawBase + 1], 0x100u);
    CHECK_EQ(t.v[kDrawBase + 2], 200u);  // 99 * 2 rounded up to 4 (MeshIndexBufferDescriptor)
    CHECK_EQ(t.v[kDrawBase + 3], 99u);
    CHECK_EQ(t.v[kDrawBase + 4], 0xfffffffdu);
    CHECK_EQ(t.v[kDrawBase + 5], 2u);
    CHECK_EQ(t.v[kDrawBase + 6], 1u);
    CHECK_EQ(t.v[kDrawBase + 7], 2u);
    CHECK(t.valid.test(kDrawBase + 7));
    d.indexed = 0;
    ValueTable u;
    FillTable(u, d, nullptr);
    CHECK(!u.valid.test(kDrawBase));
}

TEST(rhi_memory_sources_through_two_pointer_levels) {
    // SRT (user-data pointer A) -> at dword 6 a V# whose base is heap H -> the T# at heap dword 40
    constexpr std::uint64_t A = 0x700000001000ull, H = 0x700000020000ull, H2 = 0x700000030000ull;
    FakeGuest g;
    g.tables[A] = std::vector<std::uint32_t>(32, 0);
    g.tables[H] = std::vector<std::uint32_t>(128, 0);
    g.tables[H2] = std::vector<std::uint32_t>(128, 0);
    const auto vsharp = [](std::uint64_t base) { return std::array<std::uint32_t, 4>{static_cast<std::uint32_t>(base), static_cast<std::uint32_t>(base >> 32) | (16u << 16), 0x1000, 0x24}; };
    std::copy_n(vsharp(H).begin(), 4, g.tables[A].begin() + 6);
    const std::array<std::uint32_t, 8> tex1{0x11110000, 0x00200041, 0x3ff3ff, 0x90, 1, 2, 3, 4};
    std::copy(tex1.begin(), tex1.end(), g.tables[H].begin() + 40);
    const auto read = [&g](std::uint64_t a, std::uint32_t* o, std::size_t n) { return g.Read(a, o, n); };
    const auto mapped = [&g](std::uint64_t a) { return g.Mapped(a); };
    auto t = PointerTable(A, 0);
    const auto windows = ScanWindows(PointerRegs(t, mapped), read, mapped);
    CHECK_EQ(windows.size(), std::size_t(2));  // A, and H through A's dword 6
    CHECK_EQ(windows[1].at.via, 6);
    std::vector<MemCand> cands;
    bool searched = false;
    LearnMem(cands, searched, std::span<const std::uint32_t>(tex1), t, [&]() -> const std::vector<MemWindow>& { return windows; }, read);
    CHECK_EQ(cands.size(), std::size_t(1));
    CHECK(cands[0] == (MemCand{0x0c, 40, 6}));
    // next draw: the SRT points at another heap holding another texture at the same position
    std::copy_n(vsharp(H2).begin(), 4, g.tables[A].begin() + 6);
    const std::array<std::uint32_t, 8> tex2{0x22220000, 0x00200041, 0x3ff3ff, 0x90, 1, 2, 3, 4};
    std::copy(tex2.begin(), tex2.end(), g.tables[H2].begin() + 40);
    const auto none = [] { return std::vector<MemWindow>{}; };
    LearnMem(cands, searched, std::span<const std::uint32_t>(tex2), t, none, read);
    CHECK_EQ(cands.size(), std::size_t(1));
    std::array<std::uint32_t, 8> got{};
    CHECK(ResolveMem(cands, t, read, got.data(), got.size()));
    CHECK(got == tex2);
    // the second-level pointer is gone (null V#): nothing to read
    std::fill_n(g.tables[A].begin() + 6, 4, 0u);
    CHECK(!ResolveMem(cands, t, read, got.data(), got.size()));
    // a single dword alone in memory (a flattened SRT dword)
    g.tables[A][20] = 0xabcdef;
    const std::array<std::uint32_t, 1> one{0xabcdef};
    const auto w2 = ScanWindows(PointerRegs(t, mapped), read, mapped);
    const auto found = FindInWindows(std::span<const std::uint32_t>(one), w2);
    CHECK_EQ(found.size(), std::size_t(1));
    CHECK(found[0] == (MemCand{0x0c, 20, kNoVia}));
}

TEST(rhi_shader_data_dwords_copy_descriptor_elements) {
    // shader data image metadata: {binding, firstElement, elementCount, flags, T# x8}; the T# is element 1's words
    std::vector<std::vector<std::uint32_t>> sources{{0xa, 0xb, 0xc, 0xd}, {0x11110000, 0x00200041, 0x3ff3ff, 0x90, 0, 0, 0, 0}, {}};
    std::vector<CopyCand> c0, c1;
    LearnCopy(c0, true, 0x11110000, sources);
    LearnCopy(c1, true, 0, sources);
    CHECK_EQ(c0.size(), std::size_t(1));
    CHECK(c0[0] == (CopyCand{1, 0}));
    CHECK_EQ(c1.size(), std::size_t(4));  // zeros: every zero word, filtered by later draws
    sources[1][0] = 0x22220000;
    sources[1][5] = 7;
    LearnCopy(c0, false, 0x22220000, sources);
    LearnCopy(c1, false, 0, sources);
    CHECK_EQ(c0.size(), std::size_t(1));
    CHECK_EQ(c1.size(), std::size_t(3));
    LearnCopy(c0, false, 0x5, sources);  // no longer a copy
    CHECK(c0.empty());
}

// P3g: the context key's vertex-stream order (the PM4 vertex layout follows the streams' address order per stride)
TEST(rhi_stream_order_sig_follows_the_address_order) {
    Aps5RhiDraw a{};
    a.nStreams = 3;
    a.streams[0] = {0x10000, 12, 100};
    a.streams[1] = {0x20000, 12, 100};
    a.streams[2] = {0x30000, 8, 100};
    Aps5RhiDraw b = a;  // other buffers, same order: same key
    b.streams[0].va = 0x50000;
    b.streams[1].va = 0x60000;
    b.streams[2].va = 0x1000;
    CHECK_EQ(AgcDriver::Metal::RhiShadow::StreamOrderSig(a), AgcDriver::Metal::RhiShadow::StreamOrderSig(b));
    Aps5RhiDraw c = a;  // the two stride-12 streams swap their address order: another layout
    c.streams[0].va = 0x70000;
    CHECK(AgcDriver::Metal::RhiShadow::StreamOrderSig(a) != AgcDriver::Metal::RhiShadow::StreamOrderSig(c));
    Aps5RhiDraw d = a;  // within one stride of its neighbour: a possible join
    d.streams[1].va = 0x10004;
    CHECK(AgcDriver::Metal::RhiShadow::StreamOrderSig(a) != AgcDriver::Metal::RhiShadow::StreamOrderSig(d));
    Aps5RhiDraw e = a;  // a null stream
    e.streams[2].records = 0;
    CHECK(AgcDriver::Metal::RhiShadow::StreamOrderSig(a) != AgcDriver::Metal::RhiShadow::StreamOrderSig(e));
    int x = 0, y = 0;
    CHECK(AgcDriver::Metal::RhiShadow::VariantId(&x, &y) != AgcDriver::Metal::RhiShadow::VariantId(&y, &x));
    CHECK(AgcDriver::Metal::RhiShadow::VariantId(&x, nullptr) != AgcDriver::Metal::RhiShadow::VariantId(&x, &y));
}

// P3g: the native pick among variant recipes: the one ready recipe that accepts while every other refuses
TEST(rhi_variant_pick_needs_every_other_variant_to_refuse) {
    using AgcDriver::Metal::RhiShadow::PickAmong;
    using AgcDriver::Metal::RhiShadow::kPickAmbiguous;
    using AgcDriver::Metal::RhiShadow::kPickRefused;
    const auto pick = [](std::initializer_list<std::uint8_t> b, std::initializer_list<bool> r) {
        const std::vector<std::uint8_t> builds(b);
        const std::array<bool, 4> ready = [&] {
            std::array<bool, 4> a{};
            std::size_t i = 0;
            for (const bool x : r) a[i++] = x;
            return a;
        }();
        return PickAmong(std::span<const std::uint8_t>(builds), std::span<const bool>(ready.data(), builds.size()));
    };
    CHECK_EQ(pick({1, 0}, {true, true}), 0);
    CHECK_EQ(pick({0, 1, 0}, {true, true, false}), 1);
    CHECK_EQ(pick({1, 1}, {true, true}), kPickAmbiguous);     // both accept
    CHECK_EQ(pick({1, 2}, {true, false}), kPickAmbiguous);    // the other cannot tell (not capable)
    CHECK_EQ(pick({0, 1}, {true, false}), kPickAmbiguous);    // the accepting variant still learns
    CHECK_EQ(pick({0, 0}, {true, true}), kPickRefused);
}

// P3h: an ambiguous dword resolves only while its candidates agree (rhi3g-1: a ready recipe drew with the wrong one of two
// V# slots that had matched on every learn draw)
TEST(rhi_ambiguous_dword_resolves_only_when_its_candidates_agree) {
    Dw dw;
    LearnDw(dw, 10, Table(10, 10, 0), true);
    LearnDw(dw, 11, Table(11, 11, 0), false);
    CHECK(Ambiguous(dw));
    std::uint32_t out = 0;
    CHECK(ResolveDwChecked(dw, Table(20, 20, 0), out));  // both slots hold 20
    CHECK_EQ(out, 20u);
    CHECK(!ResolveDwChecked(dw, Table(20, 21, 0), out));  // they disagree: the native draw falls back
    CHECK(ResolveDw(dw, Table(20, 21, 0), out));          // (the unchecked resolve would have taken the first)
    // only the candidates present in the draw count: sh 4 absent, ub0.0 alone decides
    Aps5RhiDraw d{};
    d.ubMask = 1;
    d.ub[0][0] = 30;
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    ValueTable t;
    FillTable(t, d, sh.data(), &present);
    CHECK(ResolveDwChecked(dw, t, out));
    CHECK_EQ(out, 30u);
    // not ambiguous: as ResolveDw
    Dw one;
    LearnDw(one, 10, Table(10, 0, 0), true);
    LearnDw(one, 11, Table(11, 0, 0), false);
    CHECK(!Ambiguous(one));
    CHECK(ResolveDwChecked(one, Table(40, 41, 0), out));
    CHECK_EQ(out, 40u);
}

// P3h: the fields AnyPS5's preparedBindingPlan specialises on: a T#'s or V#'s base address (and a V#'s record count beyond
// presence) select no variant; formats, sizes, swizzles, sampler words and presence do.
TEST(rhi_specialisation_fields_ignore_addresses) {
    const std::array<std::uint32_t, 8> t0{0x80106c00u, 0x00f00012u, 0x1ff7fc00u, 0x90500facu, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u};
    auto t1 = t0;
    t1[0] = 0x8066b400u;               // another texture
    t1[1] = (t0[1] & ~0xffu) | 0x13u;  // address bits 47:40
    CHECK(SameSpecialisation(DescKind::Image, t0, t1));
    auto t2 = t0;
    t2[2] ^= 0x10u;  // dimensions
    CHECK(!SameSpecialisation(DescKind::Image, t0, t2));
    auto t3 = t0;
    t3[1] ^= 0x100u;  // format bits in dword 1 above the address byte
    CHECK(!SameSpecialisation(DescKind::Image, t0, t3));
    std::array<std::uint32_t, 8> null{};
    null[2] = t0[2];
    null[3] = t0[3];
    null[1] = t0[1] & ~0xffu;
    CHECK(!SameSpecialisation(DescKind::Image, t0, null));  // presence
    const std::array<std::uint32_t, 4> v0{0xe130fc00u, 0x00100081u, 0x00048000u, 0x00005204u};
    auto v1 = v0;
    v1[0] = 0xe130ea80u;
    v1[1] = 0x00100082u;
    v1[2] = 0x00024000u;
    CHECK(SameSpecialisation(DescKind::Buffer, v0, v1));
    auto v2 = v1;
    v2[0] = 0xe130ea82u;  // alignment (dword 0 & 3)
    CHECK(!SameSpecialisation(DescKind::Buffer, v0, v2));
    auto v3 = v0;
    v3[2] = 0;  // no records: not present
    CHECK(!SameSpecialisation(DescKind::Buffer, v0, v3));
    auto v4 = v0;
    v4[3] ^= 0x1000u;  // format
    CHECK(!SameSpecialisation(DescKind::Buffer, v0, v4));
    const std::array<std::uint32_t, 4> s0{1, 2, 3, 4};
    auto s1 = s0;
    s1[0] = 5;
    CHECK(!SameSpecialisation(DescKind::Sampler, s0, s1));
    // the selector follows the same fields
    const auto sel = [](DescKind k, std::span<const std::uint32_t> w) {
        std::uint64_t h = 7;
        MixSelector(h, k, w);
        return h;
    };
    CHECK_EQ(sel(DescKind::Image, t0), sel(DescKind::Image, t1));
    CHECK(sel(DescKind::Image, t0) != sel(DescKind::Image, t2));
    CHECK(sel(DescKind::Image, t0) != sel(DescKind::Image, null));
    CHECK_EQ(sel(DescKind::Buffer, v0), sel(DescKind::Buffer, v1));
    CHECK(sel(DescKind::Buffer, v0) != sel(DescKind::Buffer, v4));
    CHECK(sel(DescKind::Sampler, s0) != sel(DescKind::Sampler, s1));
    CHECK(sel(DescKind::Image, t0) != sel(DescKind::Sampler, std::span<const std::uint32_t>(t0.data(), 4)));
}

// P3h: the pick by selector: the one ready variant that drew this selector on the PM4 path, when every other variant
// refuses or is ruled out
TEST(rhi_variant_pick_by_selector) {
    const auto pick = [](std::initializer_list<std::uint8_t> b, std::initializer_list<bool> c, std::initializer_list<bool> r, bool ruled) {
        const std::vector<std::uint8_t> builds(b);
        const std::vector<char> cv(c.begin(), c.end()), rv(r.begin(), r.end());
        std::array<bool, 4> claims{}, ready{};
        for (std::size_t i = 0; i < cv.size(); ++i) claims[i] = cv[i];
        for (std::size_t i = 0; i < rv.size(); ++i) ready[i] = rv[i];
        return PickBySelector(std::span<const std::uint8_t>(builds), std::span<const bool>(claims.data(), builds.size()), std::span<const bool>(ready.data(), builds.size()),
                              [ruled](std::size_t, std::size_t) { return ruled; });
    };
    CHECK_EQ(pick({1, 1}, {true, false}, {true, true}, true), 0);    // both accept, one drew the selector, the other is ruled out
    CHECK_EQ(pick({1, 1}, {true, false}, {true, true}, false), -2);  // the other is not comparable
    CHECK_EQ(pick({1, 1}, {true, true}, {true, true}, true), -2);    // both drew it (not a function: PM4 decides)
    CHECK_EQ(pick({1, 2}, {true, false}, {true, false}, true), 0);   // the other cannot build but never drew the selector
    CHECK_EQ(pick({1, 2}, {true, false}, {true, false}, false), -2);
    CHECK_EQ(pick({0, 1}, {false, true}, {true, false}, true), -2);  // the claimant still learns
    CHECK_EQ(pick({1, 0}, {false, false}, {true, true}, true), -2);  // nobody drew it yet: PM4 draws it (and teaches it)
    CHECK_EQ(pick({0, 0}, {false, false}, {true, true}, true), -1);
    CHECK_EQ(pick({0, 1, 0}, {false, true, false}, {true, true, true}, false), 1);  // refusals need no ruling
}

TEST(rhi_address_high_half_follows_the_low_16_bits_of_its_neighbour) {
    // RHI-P3i: wholeprof "push dword 1: pm4 0x00100081 rhi 0x00100080" (pso 0x70e1312880 reset twice, then DISABLED): the
    // push block's V# was built from a 64-bit pointer in user data (sh 4 = low, sh 5 = high 0x80); dword 1 is the stride
    // (0x0010 << 16) over the address bits 47:32, constant while learning. Its low half follows sh 5, its high half stays.
    std::array<Dw, 2> pair;
    bool first = true;
    for (const std::uint32_t lo : {0x10000100u, 0x10000700u, 0x10002300u}) {
        const auto t = Table(0x777, lo, 0x80);
        LearnDw(pair[0], lo, t, first);
        LearnDw(pair[1], 0x00100080u, t, first);
        first = false;
    }
    CHECK(pair[0].varied);
    CHECK(!pair[1].varied);
    CHECK(!pair[1].lo16.empty());
    CHECK(CohereRun(pair.data(), 2));
    CHECK(!pair[1].pinned);
    CHECK(pair[1].pinnedLo16);
    CHECK_EQ(pair[1].source, kSh + 5);
    CHECK(!Ambiguous(pair[1]));
    std::uint32_t out = 0;
    CHECK(ResolveDw(pair[1], Table(0x777, 0x10000000u, 0x81), out));
    CHECK_EQ(out, 0x00100081u);  // the ring crossed 0x81_0000_0000
    ValueTable empty;
    CHECK(ResolveDw(pair[1], empty, out));
    CHECK_EQ(out, 0x00100080u);  // the neighbour absent: the learned constant
    // a constant that is no address high half keeps no lo16 candidates (adjacent user data need not belong together)
    Dw other;
    LearnDw(other, 0x55aa0080u, Table(0x777, 1, 0x80), true);
    CHECK(!other.lo16.empty());  // 0x0080 low half, 0x55aa high half: shaped like one ...
    Dw plain;
    LearnDw(plain, 0x00000080u, Table(0x777, 1, 0x80), true);
    CHECK(plain.lo16.empty());  // ... a plain 0x80 is matched in full instead
    CHECK(!plain.cands.empty());
    // a low half that stops matching on a learn draw drops the candidate
    Dw hi;
    LearnDw(hi, 0x00100080u, Table(0x777, 1, 0x80), true);
    LearnDw(hi, 0x00100080u, Table(0x777, 1, 0x81), false);
    CHECK(std::find(hi.lo16.begin(), hi.lo16.end(), static_cast<std::uint16_t>(kSh + 5)) == hi.lo16.end());
}

TEST(rhi_learn_keeps_candidates_that_are_absent_in_a_draw) {
    // RHI-P3i: recipes ready after ~2000 learns turned NOT CAPABLE on one draw whose record lacked the source slot.
    Dw dw;
    LearnDw(dw, 100, Table(100, 7, 0), true);
    LearnDw(dw, 200, Table(200, 7, 0), false);
    CHECK(dw.varied);
    CHECK_EQ(dw.source, 0);  // ub0.0
    Aps5RhiDraw none{};       // no UB bound, no user data
    ValueTable absent;
    FillTable(absent, none, nullptr);
    LearnDw(dw, 300, absent, false);
    CHECK_EQ(dw.source, 0);  // kept: the draw says nothing about ub0.0
    std::uint32_t out = 0;
    CHECK(!ResolveDw(dw, absent, out));  // a native build of such a draw refuses
    LearnDw(dw, 400, Table(401, 7, 0), false);  // present and different: dropped
    CHECK_EQ(dw.source, -1);
}

TEST(rhix_hi_pin_takes_an_address_high_half_held_whole_in_the_next_register) {
    // prof30: VS 0b7b17be's push block copies a V# from user data; SH 5 holds the whole dword 1 (stride 0x10 over address
    // bits 47:32), constant 0x00100080 while learning, then 0x00100081 (the ring crossed 0x81_0000_0000). P3i's lo16
    // pin only looked at entries that differed from the dword; this one equals it, so dword 1 stayed a constant.
    const auto learn = [](bool hiPin) {
        std::array<Dw, 2> pair;
        bool first = true;
        for (const std::uint32_t lo : {0x10000100u, 0x10000700u, 0x10002300u}) {
            const auto t = Table(0x777, lo, 0x00100080u);
            LearnDw(pair[0], lo, t, first);
            LearnDw(pair[1], 0x00100080u, t, first);
            first = false;
        }
        CHECK(CohereRun(pair.data(), 2, hiPin));
        return pair;
    };
    const auto on = learn(true);
    CHECK(on[1].pinned);
    CHECK_EQ(on[1].source, kSh + 5);
    std::uint32_t out = 0;
    CHECK(ResolveDw(on[1], Table(0x777, 0x10000000u, 0x00100081u), out));
    CHECK_EQ(out, 0x00100081u);
    const auto off = learn(false);  // APS5_RHI_HI_PIN=0: as ff6b6f7, a constant
    CHECK(!off[1].pinned);
    CHECK(!off[1].pinnedLo16);
    CHECK(ResolveDw(off[1], Table(0x777, 0x10000000u, 0x00100081u), out));
    CHECK_EQ(out, 0x00100080u);
    // a plain constant that is no address high half is still not pinned in an SH pair
    std::array<Dw, 2> other;
    bool first = true;
    for (const std::uint32_t lo : {0x100u, 0x200u}) {
        const auto t = Table(0x777, lo, 0x55aa55aau);
        LearnDw(other[0], lo, t, first);
        LearnDw(other[1], 0x55aa55aau, t, first);
        first = false;
    }
    CHECK(CohereRun(other.data(), 2, true));
    CHECK(!other[1].pinned);
}

TEST(rhix_cohere_run_prefers_the_base_that_sources_the_constants_too) {
    // the varied low half equals ub0.0 by coincidence on every learn draw (first candidate) and sh 4; only at sh 4 does
    // the constant high half have a candidate next to it: that base wins (P3e took the first base)
    std::array<Dw, 2> pair;
    bool first = true;
    for (const std::uint32_t lo : {0x10000100u, 0x10000700u, 0x10002300u}) {
        const auto t = Table(lo, lo, 0x00100080u);  // ub0.0 == sh4 == lo; ub0.1 is 0x1234
        LearnDw(pair[0], lo, t, first);
        LearnDw(pair[1], 0x00100080u, t, first);
        first = false;
    }
    CHECK(pair[0].cands.size() == 2u);
    CHECK(CohereRun(pair.data(), 2, true));
    CHECK_EQ(pair[0].source, kSh + 4);
    CHECK(pair[1].pinned);
    CHECK_EQ(pair[1].source, kSh + 5);
    std::array<Dw, 2> old;
    first = true;
    for (const std::uint32_t lo : {0x10000100u, 0x10000700u, 0x10002300u}) {
        const auto t = Table(lo, lo, 0x00100080u);
        LearnDw(old[0], lo, t, first);
        LearnDw(old[1], 0x00100080u, t, first);
        first = false;
    }
    CHECK(CohereRun(old.data(), 2, false));
    CHECK_EQ(old[0].source, 0);  // ff6b6f7: the first candidate (ub0.0)
    CHECK(!old[1].pinned);
}

TEST(rhix_program_signature_picks_the_variant_that_drew_it) {
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    const auto sig = [&](std::uint32_t ps, std::uint32_t vs, const FfRegs& ff) {
        sh[0x008] = ps;
        sh[0x009] = 0x80;
        sh[0x0c8] = vs;
        sh[0x0c9] = 0x80;
        for (const int r : {0x008, 0x009, 0x0c8, 0x0c9}) present.set(r);
        sh[0x100] += 1;  // other user data does not enter
        present.set(0x100);
        return ProgramSig(sh.data(), PresentWords(present), ff);
    };
    FfRegs ff;
    ff.present.set(FfRegIndex(0x08e));
    ff.present.set(FfRegIndex(0x08f));
    ff.v[FfRegIndex(0x08e)] = 0xf;
    ff.v[FfRegIndex(0x08f)] = 0xf;
    FfRegKey(ff);
    const auto a = sig(0x1000, 0x2000, ff), a2 = sig(0x1000, 0x2000, ff), b = sig(0x1100, 0x2000, ff), c = sig(0x1000, 0x2100, ff);
    CHECK_EQ(a, a2);
    CHECK(a != b);
    CHECK(a != c);
    FfRegs masked = ff;  // no export into a written target: the pixel stage may be skipped (another decode)
    masked.v[FfRegIndex(0x08f)] = 0xf0;
    FfRegKey(masked);
    CHECK(sig(0x1000, 0x2000, masked) != a);
    // with SPI_SHADER_Z_FORMAT / DB_SHADER_CONTROL handed over: a skipped pixel stage ignores the pixel address, a
    // depth export or a pixel-stage side effect keeps it running (AnyPS5 PixelProgramSkipped)
    PixelSkipRegs px;
    px.valid = true;
    px.present = {true, true};
    px.v = {0, 0};
    const auto words = PresentWords(present);
    CHECK_EQ(PixelSkipped(sh.data(), words, masked, px), 1);
    CHECK_EQ(PixelSkipped(sh.data(), words, ff, px), 0);
    sh[0x008] = 0x1000;
    const auto skipA = ProgramSig(sh.data(), words, masked, px);
    sh[0x008] = 0x1100;
    CHECK_EQ(ProgramSig(sh.data(), words, masked, px), skipA);
    px.v[1] = 0x40;  // DB_SHADER_CONTROL kill enable: the pixel program runs
    CHECK_EQ(PixelSkipped(sh.data(), words, masked, px), 0);
    CHECK(ProgramSig(sh.data(), words, masked, px) != skipA);
    px.v[1] = 0;
    px.v[0] = 1;  // a depth export
    CHECK_EQ(PixelSkipped(sh.data(), words, masked, px), 0);
    CHECK_EQ(PixelSkipped(sh.data(), words, masked, PixelSkipRegs{}), -1);  // not handed over: undecided
    // two variant recipes of one key: each drew its own programs
    ProgramSigSet va, vb;
    va.Insert(a);
    vb.Insert(b);
    std::array<std::uint8_t, 2> has{va.Has(a), vb.Has(a)};
    CHECK_EQ(PickByProgram(has), 0);
    has = {va.Has(b), vb.Has(b)};
    CHECK_EQ(PickByProgram(has), 1);
    has = {va.Has(c), vb.Has(c)};
    CHECK_EQ(PickByProgram(has), kPgmUnknown);  // nobody drew it: PM4 draws it and records it
    vb.Insert(a);  // both drew a: the program does not decide (P3g / P3h rules among those)
    has = {va.Has(a), vb.Has(a)};
    CHECK_EQ(PickByProgram(has), kPgmSeveral);
    // an overflowed set may hold anything: it is never excluded
    ProgramSigSet full;
    for (std::uint64_t k = 0; k < ProgramSigSet::kMax + 1; ++k) full.Insert(0x1000 + k);
    CHECK(full.overflow);
    CHECK_EQ(full.Has(0x99999), std::uint8_t{2});
    has = {va.Has(b), full.Has(b)};
    CHECK_EQ(PickByProgram(has), kPgmSeveral);  // only "may have": no evidence for a pick
    has = {va.Has(a), full.Has(a)};
    CHECK_EQ(PickByProgram(has), kPgmSeveral);
    has = {va.Has(c), full.Has(c)};
    CHECK_EQ(PickByProgram(has), kPgmSeveral);
}

TEST(rhix_vertex_stream_candidates_survive_shared_bases_and_offsets) {
    Aps5RhiDraw d{};
    d.nStreams = 4;
    d.streams[0] = {0x10000, 12, 100};
    d.streams[1] = {0x20000, 0, 1};   // stride 0 (a null colour buffer shared by two streams)
    d.streams[2] = {0x20000, 0, 1};
    d.streams[3] = {0x30000, 16, 100};
    // learn draw: slot 16 = stream 0, slot 17 = the shared base, slot 18 = stream 3's attribute at +4
    std::vector<VbSlot> stored{VbCandidates(d, 16, 0x10000), VbCandidates(d, 17, 0x20000), VbCandidates(d, 18, 0x30004)};
    CHECK_EQ(stored[0].delta[0], 0);
    CHECK_EQ(stored[1].delta[1], 0);
    CHECK_EQ(stored[1].delta[2], 0);  // both shared-base streams are candidates
    CHECK_EQ(stored[2].delta[3], 4);  // past the stream base by the attribute offset (P3d: not placeable)
    CHECK(stored[2].any());
    std::uint64_t end = 0;
    auto a = ResolveVbSlot(stored[1], d, end);
    CHECK(a.has_value());
    CHECK_EQ(*a, 0x20000ull);
    CHECK_EQ(end, 0x20000ull + 16);  // stride 0: the 16-byte minimum extent
    // next draw: the two stride-0 streams have other bases; slot 17 was stream 2's: P3d called this a changed map
    Aps5RhiDraw e = d;
    e.streams[0].va = 0x11000;
    e.streams[1].va = 0x21000;
    e.streams[2].va = 0x22000;
    e.streams[3].va = 0x31000;
    // before the check refines it, the native draw sees disagreeing candidates and falls back
    CHECK(!ResolveVbSlot(stored[1], e, end).has_value());
    std::vector<VbSlot> now{VbCandidates(e, 16, 0x11000), VbCandidates(e, 17, 0x22000), VbCandidates(e, 18, 0x31004)};
    CHECK(IntersectVbSlots(stored, now));  // agrees: the candidates left are stream 2 for slot 17
    CHECK_EQ(stored[1].delta[1], -1);
    CHECK_EQ(stored[1].delta[2], 0);
    a = ResolveVbSlot(stored[1], e, end);
    CHECK(a.has_value());
    CHECK_EQ(*a, 0x22000ull);
    a = ResolveVbSlot(stored[2], e, end);
    CHECK(a.has_value());
    CHECK_EQ(*a, 0x31004ull);
    CHECK_EQ(end, 0x31000ull + 16 * 100);  // the stream's V# extent, from its base
    // a real change: slot 16 now reads stream 3
    std::vector<VbSlot> moved{VbCandidates(e, 16, 0x31000), VbCandidates(e, 17, 0x22000), VbCandidates(e, 18, 0x31004)};
    const auto before = stored;
    CHECK(!IntersectVbSlots(stored, moved));
    CHECK(stored == before);  // unchanged on a disagreement (the context is relearned)
    // other slot lists never agree
    std::vector<VbSlot> fewer{VbCandidates(e, 16, 0x11000)};
    CHECK(!IntersectVbSlots(stored, fewer));
    // an address below every stream (or a stream null in this draw) has no candidate
    CHECK(!VbCandidates(e, 19, 0x100).any());
    Aps5RhiDraw nullStream = e;
    nullStream.streams[2].va = 0;
    CHECK(!ResolveVbSlot(stored[1], nullStream, end).has_value());
    // two agreeing candidates of different extents: the larger one (a stride-0 stream next to a real one at one base)
    Aps5RhiDraw f{};
    f.nStreams = 2;
    f.streams[0] = {0x50000, 0, 1};
    f.streams[1] = {0x50000, 32, 1000};
    const auto both = VbCandidates(f, 16, 0x50000);
    a = ResolveVbSlot(both, f, end);
    CHECK(a.has_value());
    CHECK_EQ(end, 0x50000ull + 32 * 1000);
}

TEST(rhix_word_table_fill_equals_the_bit_by_bit_fill) {
    Aps5RhiDraw d{};
    d.indexed = 1;
    d.indexAddress = 0x8012345678ull;
    d.indexCount = 300;
    d.numInstances = 2;
    d.ubMask = 0x80005;
    d.srvMask = 0x80000001u;
    d.psUbMask = 0x3;
    d.psSrvMask = 0x10;
    for (int i = 0; i < APS5_RHI_MAX_UBS; ++i)
        for (int k = 0; k < 4; ++k) d.ub[i][k] = 0x1000u * i + k, d.psUb[i][k] = 0x3000u * i + k;
    for (int j = 0; j < APS5_RHI_MAX_SRVS; ++j)
        for (int k = 0; k < 4; ++k) d.srv[j][k] = 0x2000u * j + k, d.psSrv[j][k] = 0x4000u * j + k;
    std::array<std::uint32_t, kShRegs> sh{};
    std::bitset<kShRegs> present;
    for (int r = 0; r < kShRegs; r += 3) {
        present.set(r);
        sh[r] = 0x5000u + r;
    }
    present.set(63), present.set(64), present.set(511);
    sh[63] = 1, sh[64] = 2, sh[511] = 3;
    ValueTable a, b;
    FillTable(a, d, sh.data(), &present);
    FillTable(b, d, sh.data(), PresentWords(present));
    for (int e = 0; e < kTable; ++e) {
        CHECK_EQ(a.valid.test(e), b.valid.test(e));
        if (a.valid.test(e)) CHECK_EQ(a.v[e], b.v[e]);
    }
    b.valid.reset();
    for (int e = 0; e < kTable; ++e) CHECK(!b.valid.test(e));
    // a run across a word boundary
    TableBits bits;
    bits.setRun(60, 0xff, 8);
    for (int e = 56; e < 72; ++e) CHECK_EQ(bits.test(e), e >= 60 && e < 68);
}

TEST(rhix_copy_runs_pin_whole_copied_descriptors) {
    // shader data dwords 2..9 copied a T# (element 3 words 0..7) on every learn draw; dword 2 also equals element 1 word 6
    // by coincidence; dwords 11..12 copy two words only (no run)
    std::vector<std::vector<CopyCand>> copies(14);
    for (std::uint16_t w = 0; w < 8; ++w) copies[2 + w].push_back(CopyCand{3, w});
    copies[2].insert(copies[2].begin(), CopyCand{1, 6});
    copies[11].push_back(CopyCand{4, 0});
    copies[12].push_back(CopyCand{4, 1});
    std::vector<int> pinned;
    CopyRuns(std::span<const std::vector<CopyCand>>(copies.data(), copies.size()), pinned);
    CHECK_EQ(pinned[2], 1);  // the T#'s word 0, not the coincidence at index 0
    for (int k = 3; k < 10; ++k) CHECK_EQ(pinned[k], 0);
    CHECK_EQ(pinned[11], -1);
    CHECK_EQ(pinned[12], -1);
    CHECK_EQ(pinned[0], -1);
}

TEST(rhix_memory_spans_serve_runs_from_one_read) {
    // SH 4/5 point at a table: [0x1000 + i] = i; dword 10/11 of it a second-level pointer to 0x9000
    std::unordered_map<std::uint64_t, std::uint32_t> mem;
    for (std::uint32_t i = 0; i < 64; ++i) mem[0x1000 + i * 4] = i;
    mem[0x1000 + 40] = 0x9000;
    mem[0x1000 + 44] = 0;
    for (std::uint32_t i = 0; i < 32; ++i) mem[0x9000 + i * 4] = 0x100 + i;
    int reads = 0;
    const auto read = [&](std::uint64_t a, std::uint32_t* out, std::size_t n) {
        ++reads;
        for (std::size_t i = 0; i < n; ++i) {
            const auto it = mem.find(a + i * 4);
            if (it == mem.end()) return false;
            out[i] = it->second;
        }
        return true;
    };
    const auto t = Table(0, 0x1000, 0);
    MemSpans spans;
    spans.Reset();
    spans.Need(4, kNoVia, 20 + 8);
    spans.Need(4, kNoVia, 2 + 4);
    spans.Need(4, 10, 6 + 4);
    std::array<std::uint32_t, 8> out{};
    CHECK(spans.Get(MemCand{4, 20, kNoVia}, 0, out.data(), 8, t, read));
    CHECK_EQ(out[0], 20u);
    CHECK_EQ(out[7], 27u);
    CHECK(spans.Get(MemCand{4, 2, kNoVia}, 1, out.data(), 1, t, read));
    CHECK_EQ(out[0], 3u);
    CHECK(spans.Get(MemCand{4, 6, 10}, 0, out.data(), 4, t, read));
    CHECK_EQ(out[0], 0x106u);
    CHECK_EQ(reads, 2);  // one read per span
    // a run past its span (not declared) falls back to its own read, with the same result
    CHECK(spans.Get(MemCand{4, 40, kNoVia}, 4, out.data(), 2, t, read));
    CHECK_EQ(out[0], 44u);
    // a span that cannot be read whole: per-read access still works for what is readable
    MemSpans tail;
    tail.Reset();
    tail.Need(4, kNoVia, 100);
    CHECK(tail.Get(MemCand{4, 3, kNoVia}, 0, out.data(), 2, t, read));
    CHECK_EQ(out[1], 4u);
    CHECK(!tail.Get(MemCand{4, 70, kNoVia}, 0, out.data(), 2, t, read));
}

TEST(rhix3_constant_address_words_are_checked_against_their_sources) {
    // a V# address word constant while learning, held by ub0.0 every time: a draw whose ub0.0 moved is refused
    Dw dw;
    LearnDw(dw, 0x1000, Table(0x1000, 7, 0), true);
    LearnDw(dw, 0x1000, Table(0x1000, 8, 0), false);
    CHECK(!dw.varied);
    CHECK(!dw.cands.empty());
    CHECK(ConstStillHolds(dw, Table(0x1000, 9, 0)));
    CHECK(!ConstStillHolds(dw, Table(0x2000, 9, 0)));  // the buffer moved
    Aps5RhiDraw none{};
    ValueTable absent;
    FillTable(absent, none, nullptr);
    CHECK(ConstStillHolds(dw, absent));  // no candidate present: nothing to tell
    // a constant no entry ever held: unverifiable when not null
    Dw lonely;
    LearnDw(lonely, 0x12345678u, Table(1, 2, 3), true);
    CHECK(lonely.cands.empty());
    CHECK(UnsourcedConstant(lonely, true));
    CHECK(!UnsourcedConstant(lonely, false));
    CHECK(!UnsourcedConstant(dw, true));
    // plain pointer high dwords count as address high halves
    CHECK(AddressHighLike(0x80u, 0x10002300u));
    CHECK(AddressHighLike(0x00100081u, 0x7u));  // (stride bits: the shape alone)
    CHECK(!AddressHighLike(0x80u, 0x10002301u));  // an unaligned low half: no pointer
    CHECK(!AddressHighLike(0x3u, 0x10002300u));   // a small count after an address
    CHECK(!AddressHighLike(0x100u, 0x10002300u));
    CHECK(!AddressHighLike(0u, 0x10002300u));
}
