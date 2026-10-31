// SPDX-License-Identifier: GPL-2.0-only
// GX-DRAW-DISPATCH core: Pm4::DrawParameters of DRAW_INDEX_AUTO / DRAW_INDEX_2 / DRAW_INDEX_OFFSET_2 ->
// Metal draw calls, index translation (16/32 in place, 8-bit widening, fan/strip/restart rewrites,
// unaligned copies) and the primitive refusals.
#include "Common.hpp"
#include "DrawDispatch.hpp"
#include "TestMain.hpp"
#include <cstring>
#include <initializer_list>
#include <string>

using namespace AgcDriver::Metal;

namespace {

template <typename F>
const char* ItemOf(F&& f) {
    try {
        f();
    } catch (const NotImplemented& e) {
        return e.item;
    } catch (const MetalBackendError&) {
        return "error";
    } catch (...) {
        return "other";
    }
    return "none";
}

DrawPlan PlanFor(std::uint32_t topology, bool indexed, bool restart) {
    DrawPlan p;
    p.topology = MapTopology(topology, false);
    p.restart = RestartFor(p.topology, indexed, restart);
    return p;
}

template <typename T>
std::vector<std::byte> Raw(std::initializer_list<T> v) {
    std::vector<std::byte> out(v.size() * sizeof(T));
    std::size_t i = 0;
    for (const auto x : v) std::memcpy(out.data() + sizeof(T) * i++, &x, sizeof(T));
    return out;
}

std::vector<std::uint32_t> U32(const HostIndices& h) {
    std::vector<std::uint32_t> out(h.count);
    CHECK_EQ(h.bytes.size(), static_cast<std::size_t>(h.count) * 4);
    std::memcpy(out.data(), h.bytes.data(), h.bytes.size());
    return out;
}
std::vector<std::uint16_t> U16(const HostIndices& h) {
    std::vector<std::uint16_t> out(h.count);
    CHECK_EQ(h.bytes.size(), static_cast<std::size_t>(h.count) * 2);
    std::memcpy(out.data(), h.bytes.data(), h.bytes.size());
    return out;
}

DrawCallInput Auto(std::uint32_t count, std::uint32_t first = 0, std::uint32_t instances = 1, std::uint32_t firstInstance = 0) {
    DrawCallInput c;
    c.indexed = false;
    c.count = count;
    c.firstVertex = first;
    c.instanceCount = instances;
    c.firstInstance = firstInstance;
    return c;
}
DrawCallInput Indexed(std::uint64_t address, std::uint32_t count, std::uint32_t size, std::uint32_t baseVertex = 0, std::uint32_t instances = 1) {
    DrawCallInput c;
    c.indexed = true;
    c.indexAddress = address;
    c.count = count;
    c.indexSize = size;
    c.firstVertex = baseVertex;
    c.instanceCount = instances;
    return c;
}

}

TEST(draw_dispatch_auto_draw_is_draw_primitives) {
    // DRAW_INDEX_AUTO: vkCmdDraw(count, instances, firstVertex = GE_INDX_OFFSET, firstInstance).
    const auto p = PlanDrawCommand(Auto(36, 12, 3, 5), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false), false, false);
    CHECK(!p.nothing);
    CHECK(!p.indexedCall);
    CHECK_EQ(p.primitive, Mtl::PrimitiveTypeTriangle);
    CHECK_EQ(p.vertexStart, 12u);
    CHECK_EQ(p.vertexCount, 36u);
    CHECK_EQ(p.instanceCount, 3u);
    CHECK_EQ(p.baseInstance, 5u);
    CHECK(!TranslateIndices(p, {}).has_value());
    // Strips map natively; restart is meaningless without indices.
    const auto s = PlanDrawCommand(Auto(4), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, true), true, false);
    CHECK_EQ(s.primitive, Mtl::PrimitiveTypeTriangleStrip);
    CHECK(!s.indexedCall);
    const auto l = PlanDrawCommand(Auto(4), PlanFor(Vk::PRIMITIVE_TOPOLOGY_LINE_STRIP, false, false), false, false);
    CHECK_EQ(l.primitive, Mtl::PrimitiveTypeLineStrip);
}

TEST(draw_dispatch_empty_draws_record_nothing) {
    CHECK(PlanDrawCommand(Auto(0), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false), false, false).nothing);
    CHECK(PlanDrawCommand(Auto(3, 0, 0), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false), false, false).nothing);
    CHECK(PlanDrawCommand(Indexed(0x1000, 0, 2), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false), false, false).nothing);
}

TEST(draw_dispatch_indexed_in_place_16_and_32) {
    // DRAW_INDEX_2 / DRAW_INDEX_OFFSET_2 resolve to the same parameters (offset folded into the address).
    const auto p16 = PlanDrawCommand(Indexed(0x10000, 6, 2, 100, 2), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false), false, false);
    CHECK(p16.indexedCall);
    CHECK(p16.inPlace);
    CHECK_EQ(p16.inPlaceType, Mtl::IndexTypeUInt16);
    CHECK_EQ(p16.indexAddress, 0x10000u);
    CHECK_EQ(p16.indexBytes, 12u);
    CHECK_EQ(p16.baseVertex, 100);
    CHECK_EQ(p16.instanceCount, 2u);
    CHECK_EQ(p16.rewrite, IndexRewrite::None);
    CHECK(!TranslateIndices(p16, Raw<std::uint16_t>({0, 1, 2, 2, 1, 3})).has_value());
    const auto p32 = PlanDrawCommand(Indexed(0x10004, 3, 4), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false), false, false);
    CHECK(p32.inPlace);
    CHECK_EQ(p32.inPlaceType, Mtl::IndexTypeUInt32);
    // GE_INDX_OFFSET above 2^31 is a negative vertexOffset, as AnyPS5's int32 cast.
    const auto neg = PlanDrawCommand(Indexed(0x10000, 3, 2, 0xfffffff0u), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false), false, false);
    CHECK_EQ(neg.baseVertex, -16);
}

TEST(draw_dispatch_unaligned_index_offset_is_copied) {
    // A 16-bit buffer at a 2-byte (not 4-byte) aligned address: Metal's offset rule -> host copy.
    const auto p = PlanDrawCommand(Indexed(0x10002, 3, 2), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false), false, false);
    CHECK(!p.inPlace);
    CHECK_EQ(p.rewrite, IndexRewrite::Copy);
    const auto guest = Raw<std::uint16_t>({7, 8, 9});
    const auto host = TranslateIndices(p, guest);
    CHECK(host.has_value());
    CHECK_EQ(host->type, Mtl::IndexTypeUInt16);
    CHECK(U16(*host) == (std::vector<std::uint16_t>{7, 8, 9}));
}

TEST(draw_dispatch_8bit_indices_widened) {
    // Restart disabled: 0xff is a vertex (0x00ff after widening, never a Metal restart).
    const auto p = PlanDrawCommand(Indexed(0x10001, 5, 1, 4), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, false), false, false);
    CHECK_EQ(p.rewrite, IndexRewrite::Widen8);
    CHECK(!p.scanAllOnes);
    CHECK_EQ(p.baseVertex, 4);
    const auto host = TranslateIndices(p, Raw<std::uint8_t>({0, 1, 0xff, 2, 3}));
    CHECK(host.has_value());
    CHECK_EQ(host->type, Mtl::IndexTypeUInt16);
    CHECK(U16(*host) == (std::vector<std::uint16_t>{0, 1, 0x00ff, 2, 3}));
    // Restart enabled on a strip: 0xff is the restart value -> 0xffff, Metal's strip restart.
    const auto r = PlanDrawCommand(Indexed(0x10000, 5, 1), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, true), true, false);
    const auto rh = TranslateIndices(r, Raw<std::uint8_t>({0, 1, 0xff, 2, 3}));
    CHECK(U16(*rh) == (std::vector<std::uint16_t>{0, 1, 0xffff, 2, 3}));
    CHECK(WidenIndices8(std::vector<std::uint8_t>{0xfe, 0xff}, false) == (std::vector<std::uint16_t>{0xfe, 0xff}));
    CHECK(WidenIndices8(std::vector<std::uint8_t>{0xfe, 0xff}, true) == (std::vector<std::uint16_t>{0xfe, 0xffff}));
}

TEST(draw_dispatch_8bit_list_with_restart_compacted) {
    // AMD: the incomplete triangle before a restart index is dropped.
    const auto p = PlanDrawCommand(Indexed(0x10000, 7, 1), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, true), true, false);
    CHECK_EQ(p.rewrite, IndexRewrite::CompactList);
    CHECK_EQ(p.listVertices, 3u);
    const auto host = TranslateIndices(p, Raw<std::uint8_t>({0, 1, 0xff, 2, 3, 4, 5}));
    CHECK_EQ(host->type, Mtl::IndexTypeUInt32);
    CHECK(U32(*host) == (std::vector<std::uint32_t>{2, 3, 4}));
}

TEST(draw_dispatch_fans_become_lists) {
    // Non-indexed fan: generated 0..n-1, firstVertex as base vertex.
    const auto a = PlanDrawCommand(Auto(5, 10), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, false, false), false, false);
    CHECK(a.indexedCall);
    CHECK(a.generatedFan);
    CHECK_EQ(a.primitive, Mtl::PrimitiveTypeTriangle);
    CHECK_EQ(a.baseVertex, 10);
    const auto ah = TranslateIndices(a, {});
    CHECK(U32(*ah) == (std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3, 0, 3, 4}));
    // Indexed fan with restart (16-bit).
    const auto i = PlanDrawCommand(Indexed(0x10000, 7, 2), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, true, true), true, false);
    CHECK_EQ(i.rewrite, IndexRewrite::FanToList);
    const auto ih = TranslateIndices(i, Raw<std::uint16_t>({5, 6, 7, 0xffff, 1, 2, 3}));
    CHECK(U32(*ih) == (std::vector<std::uint32_t>{5, 6, 7, 1, 2, 3}));
    // 8-bit fan: widened then rewritten.
    const auto b = PlanDrawCommand(Indexed(0x10000, 4, 1), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, true, false), false, false);
    const auto bh = TranslateIndices(b, Raw<std::uint8_t>({9, 0xff, 1, 2}));
    CHECK(U32(*bh) == (std::vector<std::uint32_t>{9, 0xff, 1, 9, 1, 2}));
}

TEST(draw_dispatch_strip_without_restart_scans_for_all_ones) {
    const auto p = PlanDrawCommand(Indexed(0x10000, 4, 2), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, false), false, false);
    CHECK(p.scanAllOnes);
    CHECK(p.inPlace);
    CHECK(p.triangles);
    // No all-ones: drawn in place.
    CHECK(!TranslateIndices(p, Raw<std::uint16_t>({0, 1, 2, 3})).has_value());
    // All-ones present: rewritten to a list, the 0xffff vertex kept (32-bit, never a restart).
    const auto host = TranslateIndices(p, Raw<std::uint16_t>({0, 0xffff, 2, 3}));
    CHECK_EQ(host->type, Mtl::IndexTypeUInt32);
    CHECK(U32(*host) == (std::vector<std::uint32_t>{0, 0xffff, 2, 2, 0xffff, 3}));
    // Unaligned strip without all-ones: copied unchanged.
    const auto u = PlanDrawCommand(Indexed(0x10002, 4, 2), PlanFor(Vk::PRIMITIVE_TOPOLOGY_LINE_STRIP, true, false), false, false);
    CHECK(u.scanAllOnes);
    CHECK_EQ(u.rewrite, IndexRewrite::Copy);
    const auto uh = TranslateIndices(u, Raw<std::uint16_t>({4, 5, 6, 7}));
    CHECK_EQ(uh->type, Mtl::IndexTypeUInt16);
    CHECK_EQ(uh->count, 4u);
    // Unaligned line strip holding all-ones: line list.
    const auto ul = TranslateIndices(u, Raw<std::uint16_t>({4, 0xffff, 6, 7}));
    CHECK(U32(*ul) == (std::vector<std::uint32_t>{4, 0xffff, 0xffff, 6, 6, 7}));
}

TEST(draw_dispatch_list_with_restart_compacted_32) {
    const auto p = PlanDrawCommand(Indexed(0x10000, 5, 4), PlanFor(Vk::PRIMITIVE_TOPOLOGY_LINE_LIST, true, true), true, false);
    CHECK_EQ(p.rewrite, IndexRewrite::CompactList);
    CHECK_EQ(p.listVertices, 2u);
    const auto host = TranslateIndices(p, Raw<std::uint32_t>({1, 0xffffffffu, 2, 3, 4}));
    CHECK(U32(*host) == (std::vector<std::uint32_t>{2, 3}));
    // A strip WITH restart is native (Metal restarts strips at all-ones).
    const auto s = PlanDrawCommand(Indexed(0x10000, 5, 4), PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, true), true, false);
    CHECK(s.inPlace);
    CHECK(!s.scanAllOnes);
    CHECK_EQ(s.rewrite, IndexRewrite::None);
}

TEST(draw_dispatch_refusals) {
    CHECK_EQ(GuestPrimitiveTopology(0x11), static_cast<std::uint32_t>(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST));
    CHECK_EQ(GuestPrimitiveTopology(0x07), static_cast<std::uint32_t>(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST));
    CHECK_EQ(std::string(ItemOf([] { (void)GuestPrimitiveTopology(0x13); })), "GX-QUADS");
    CHECK_EQ(std::string(ItemOf([] { (void)GuestPrimitiveTopology(0x14); })), "GX-QUADS");
    CHECK_EQ(GuestPrimitiveTopology(0x09), static_cast<std::uint32_t>(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST));
    CHECK_EQ(std::string(ItemOf([] { (void)GuestPrimitiveTopology(0x0c); })), "GX-GS");
    CHECK_EQ(std::string(ItemOf([] { (void)GuestPrimitiveTopology(0x15); })), "error");
    CHECK_EQ(GuestPrimitiveTopology(0x04), static_cast<std::uint32_t>(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
    CHECK_EQ(GuestPrimitiveTopology(0x05), static_cast<std::uint32_t>(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN));
    const auto list = PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false);
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Auto(3), list, false, true); })), "GX-DRAW-MESH");
    auto indirect = Auto(3);
    indirect.indirect = true;
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(indirect, list, false, false); })), "GX-DRAW-INDIRECT");
    DrawPlan rect;
    rect.topology = MapTopology(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST, true);
    rect.patchInputControlPoints = 3;
    const auto rectangles = PlanDrawCommand(Auto(8, 4, 2, 7), rect, false, false);
    CHECK_EQ(rectangles.patchCount, 2u);
    CHECK_EQ(rectangles.patchControlPoints, 3u);
    CHECK_EQ(rectangles.vertexCount, 6u);
    CHECK_EQ(rectangles.vertexStart, 4u);
    CHECK_EQ(rectangles.instanceCount, 2u);
    CHECK_EQ(rectangles.baseInstance, 7u);
    CHECK(PlanDrawCommand(Auto(2), rect, false, false).nothing);
    DrawPlan patch;
    patch.topology = MapTopology(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST, false);
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Auto(3), patch, false, false); })), "error");
    patch.patchInputControlPoints = 4;
    const auto patches = PlanDrawCommand(Indexed(0x10000, 11, 2), patch, false, false);
    CHECK_EQ(patches.patchCount, 2u);
    CHECK_EQ(patches.guestIndexCount, 8u);
    CHECK_EQ(patches.indexBytes, 16u);
    DrawPlan adj;
    adj.topology = MapTopology(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, false);
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Auto(6), adj, false, false); })), "GX-GS");
    // AnyPS5 contracts: modifiers, index sizes, misaligned base, auto draw with an index buffer, overflow.
    auto mod = Indexed(0x10000, 3, 2);
    mod.flags = 0x20;
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(mod, list, false, false); })), "error");
    auto autoMod = Auto(3);
    autoMod.flags = 0x20;  // allowed on auto draws
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(autoMod, list, false, false); })), "none");
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Indexed(0x10000, 3, 3), list, false, false); })), "error");
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Indexed(0x10001, 3, 2), list, false, false); })), "error");
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Indexed(0, 3, 2), list, false, false); })), "error");
    auto withIndex = Auto(3);
    withIndex.indexSize = 2;
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(withIndex, list, false, false); })), "error");
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Auto(16, 0xfffffff8u), list, false, false); })), "error");
    CHECK_EQ(std::string(ItemOf([&] { (void)PlanDrawCommand(Auto(3, 0, 4, 0xfffffffeu), list, false, false); })), "error");
    // Index bytes of the wrong length.
    const auto p = PlanDrawCommand(Indexed(0x10002, 3, 2), list, false, false);
    CHECK_EQ(std::string(ItemOf([&] { (void)TranslateIndices(p, Raw<std::uint16_t>({1, 2})); })), "error");
}

TEST(draw_dispatch_highest_index) {
    CHECK(!HighestIndex({}, 2, false).has_value());
    CHECK_EQ(*HighestIndex(Raw<std::uint16_t>({3, 0xffff, 7}), 2, true), 7u);
    CHECK_EQ(*HighestIndex(Raw<std::uint16_t>({3, 0xffff, 7}), 2, false), 0xffffu);
    CHECK_EQ(*HighestIndex(Raw<std::uint8_t>({3, 0xff, 9}), 1, true), 9u);
    CHECK_EQ(*HighestIndex(Raw<std::uint32_t>({3, 0xffffffffu, 70000}), 4, true), 70000u);
    CHECK(!HighestIndex(Raw<std::uint32_t>({0xffffffffu}), 4, true).has_value());
    CHECK_EQ(std::string(ItemOf([] { (void)HighestIndex({}, 3, false); })), "error");
}

TEST(draw_dispatch_mesh_plan) {
    // AnyPS5 Graphics/tests meshArgumentTests vectors (limits there: 1000 groups, 600 instances, 4000 total; the
    // Metal path applies none and chunks instead).
    const MeshPlanConfig points{1, 1}, triangles{4, 32}, strip{6, 8}, fan{5, 8};
    const auto plan = [](const MeshPlanConfig& m, std::uint32_t indexCount, std::uint32_t count, std::uint32_t inst, std::uint32_t first) { return PlanMeshDraw(m, indexCount, {count, inst, first}); };
    CHECK(plan(points, 1, 1, 512, 0) == (MeshDrawArgs{1, 512, 1, 1, 0}));
    CHECK(plan(points, 1, 1, 0, 0) == (MeshDrawArgs{0, 0, 0, 1, 0}));
    CHECK(plan(points, 1, 0, 4, 0) == (MeshDrawArgs{0, 0, 0, 0, 0}));
    CHECK(plan(triangles, 300, 96, 2, 0) == (MeshDrawArgs{1, 2, 1, 96, 0}));
    CHECK(plan(triangles, 300, 99, 2, 0) == (MeshDrawArgs{2, 2, 1, 99, 0}));
    CHECK(plan(triangles, 300, 200, 3, 150) == (MeshDrawArgs{2, 3, 1, 150, 150}));
    CHECK(plan(triangles, 300, 9, 1, 300) == (MeshDrawArgs{0, 0, 0, 0, 300}));
    CHECK(plan(triangles, 300, 2, 1, 0) == (MeshDrawArgs{0, 0, 0, 2, 0}));
    CHECK(plan(strip, 64, 10, 1, 0) == (MeshDrawArgs{1, 1, 1, 10, 0}));
    CHECK(plan(strip, 64, 11, 1, 0) == (MeshDrawArgs{2, 1, 1, 11, 0}));
    CHECK(plan(fan, 64, 10, 1, 0) == (MeshDrawArgs{1, 1, 1, 10, 0}));
    CHECK(plan(fan, 64, 11, 1, 0) == (MeshDrawArgs{2, 1, 1, 11, 0}));
    CHECK(plan(points, 0xffffffffu, 0xffffffffu, 1, 0xfffffff0u) == (MeshDrawArgs{15, 1, 1, 15, 0xfffffff0u}));
    // The explicit group limit draws nothing past it.
    CHECK(PlanMeshDraw(triangles, 96 * 7, {96 * 7, 1, 0}, 6) == (MeshDrawArgs{0, 0, 0, 96 * 7, 0}));
    CHECK(PlanMeshDraw(triangles, 96 * 6, {96 * 6, 1, 0}, 6) == (MeshDrawArgs{6, 1, 1, 96 * 6, 0}));
}

TEST(draw_dispatch_mesh_direct_matches_old_formula) {
    // The formula MetalDevice::Draw used before PlanMeshDraw (direct draws, record {indexCount, instances, 0}).
    for (const std::uint32_t prim : {1u, 2u, 4u, 5u, 6u}) {
        for (const std::uint32_t ppg : {1u, 8u, 32u, 96u}) {
            for (const std::uint32_t count : {3u, 4u, 5u, 31u, 96u, 97u, 1000u, 4000u}) {
                const MeshPlanConfig mc{prim, ppg};
                const auto inputSize = prim == 1 ? 1u : prim == 2 ? 2u : 3u;
                const auto step = prim == 5 || prim == 6 ? 1u : inputSize;
                const auto primitives = (count - inputSize) / step + 1u;
                const auto groups = (primitives - 1u) / ppg + 1u;
                const auto a = PlanMeshDraw(mc, count, {count, 7, 0});
                CHECK_EQ(a.groups, groups);
                CHECK_EQ(a.instances, 7u);
                CHECK_EQ(a.indexCount, count);
            }
        }
    }
}

TEST(draw_dispatch_mesh_chunks) {
    const MeshPlanConfig tri{4, 32};
    const auto whole = PlanMeshDraw(tri, 120000, {120000, 2, 0});  // 40000 primitives -> 1250 groups
    CHECK_EQ(whole.groups, 1250u);
    CHECK_EQ(MeshChunkCount(whole, 1250), 1u);
    CHECK(PlanMeshChunk(tri, whole, 1250, 0) == whole);
    CHECK_EQ(MeshChunkCount(whole, 500), 3u);
    std::uint32_t total = 0, expectedFirst = 0;
    for (std::uint32_t c = 0; c < 3; ++c) {
        const auto k = PlanMeshChunk(tri, whole, 500, c);
        CHECK_EQ(k.firstIndex, expectedFirst);
        CHECK_EQ(k.indexCount, 120000u - expectedFirst);
        CHECK_EQ(k.instances, 2u);
        CHECK_EQ(k.layers, 1u);
        total += k.groups;
        expectedFirst += 500 * 32 * 3;
    }
    CHECK_EQ(total, 1250u);
    CHECK_EQ(PlanMeshChunk(tri, whole, 500, 2).groups, 250u);
    CHECK_EQ(MeshChunkCount(MeshDrawArgs{}, 4), 0u);
    // Strips step one index per primitive: a chunk consumes groups * primitivesPerGroup indices.
    const MeshPlanConfig strip{6, 8};
    const auto sw = PlanMeshDraw(strip, 82, {82, 1, 5});  // first 5, count clamped to 77: 75 prims -> 10 groups
    CHECK_EQ(sw.groups, 10u);
    const auto s1 = PlanMeshChunk(strip, sw, 4, 1);
    CHECK_EQ(s1.groups, 4u);
    CHECK_EQ(s1.firstIndex, 5u + 32u);
    CHECK_EQ(s1.indexCount, 77u - 32u);
}

// GX-DRAW-INDIRECT: CPU expansion of classic-path indirect records with the driver's rules.
namespace {
template <std::size_t N>
std::vector<std::byte> Words(const std::uint32_t (&w)[N]) {
    std::vector<std::byte> out(N * 4);
    std::memcpy(out.data(), w, N * 4);
    return out;
}
}

TEST(draw_dispatch_indirect_indexed_rules) {
    IndirectDrawInput in;
    in.indexed = true;
    in.recordBytes = 20;
    in.stride = 24;  // multi form: a pad dword between records
    in.count = 3;
    in.indexAddress = 0x10000;
    in.indexCount = 100;
    in.indexSize = 2;
    // {count, instances, firstIndex, vertexOffset, firstInstance} x3, stride 24.
    const std::uint32_t w[] = {30, 2, 6, 0xfffffff0u, 7, 0xdead, 0, 1, 0, 0, 0, 0xdead, 50, 1, 90, 5, 3};
    const auto bytes = Words(w);
    CHECK_EQ(IndirectRangeBytes(in, 3), 68u);
    CHECK_EQ(IndirectRecordCount(in, std::nullopt), 3u);
    CHECK_EQ(IndirectRecordCount(in, 2u), 2u);
    CHECK_EQ(IndirectRecordCount(in, 9u), 3u);
    // InPlace: the record's vertexOffset / firstInstance.
    in.vertexInPlace = in.instanceInPlace = true;
    auto calls = ExpandIndirectDraw(in, bytes, 3);
    CHECK_EQ(calls.size(), 2u);  // record 1 has zero count
    CHECK(calls[0].indexed && !calls[0].indirect);
    CHECK_EQ(calls[0].indexAddress, 0x10000u + 12u);
    CHECK_EQ(calls[0].count, 30u);
    CHECK_EQ(calls[0].instanceCount, 2u);
    CHECK_EQ(static_cast<std::int32_t>(calls[0].firstVertex), -16);
    CHECK_EQ(calls[0].firstInstance, 7u);
    CHECK_EQ(calls[0].indexSize, 2u);
    // Clamped to INDEX_BUFFER_SIZE: first 90, count 50 -> 10.
    CHECK_EQ(calls[1].indexAddress, 0x10000u + 180u);
    CHECK_EQ(calls[1].count, 10u);
    CHECK_EQ(calls[1].firstVertex, 5u);
    CHECK_EQ(calls[1].firstInstance, 3u);
    // Constant: the record's values ignored.
    in.vertexInPlace = in.instanceInPlace = false;
    in.vertexConstant = 11;
    in.instanceConstant = 4;
    calls = ExpandIndirectDraw(in, bytes, 3);
    CHECK_EQ(calls.size(), 2u);
    CHECK_EQ(calls[0].firstVertex, 11u);
    CHECK_EQ(calls[0].firstInstance, 4u);
    CHECK_EQ(calls[1].firstVertex, 11u);
    // A first index at or past INDEX_BUFFER_SIZE draws nothing.
    in.indexCount = 90;
    CHECK_EQ(ExpandIndirectDraw(in, bytes, 3).size(), 1u);
    // Records past the read range are refused.
    CHECK_EQ(std::string(ItemOf([&] { ExpandIndirectDraw(in, std::span(bytes).first(40), 3); })), std::string("error"));
    // The expanded draw plans like a direct indexed draw.
    const auto plan = PlanDrawCommand(calls[0], PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, false), false, false);
    CHECK(plan.indexedCall && plan.inPlace);
    CHECK_EQ(plan.indexAddress, 0x1000cu);
    CHECK_EQ(plan.indexBytes, 60u);
    CHECK_EQ(plan.baseVertex, 11);
    CHECK_EQ(plan.baseInstance, 4u);
}

TEST(draw_dispatch_indirect_auto_rules) {
    IndirectDrawInput in;  // DRAW_INDIRECT: {count, instances, firstVertex, firstInstance}
    const std::uint32_t w[] = {36, 1, 120, 2};
    const auto bytes = Words(w);
    in.vertexInPlace = in.instanceInPlace = true;
    auto calls = ExpandIndirectDraw(in, bytes, 1);
    CHECK_EQ(calls.size(), 1u);
    CHECK(!calls[0].indexed);
    CHECK_EQ(calls[0].count, 36u);
    CHECK_EQ(calls[0].firstVertex, 120u);
    CHECK_EQ(calls[0].firstInstance, 2u);
    CHECK_EQ(calls[0].indexAddress, 0u);
    const auto plan = PlanDrawCommand(calls[0], PlanFor(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false), false, false);
    CHECK(!plan.indexedCall);
    CHECK_EQ(plan.vertexStart, 120u);
    CHECK_EQ(plan.vertexCount, 36u);
    CHECK_EQ(plan.baseInstance, 2u);
    // Constant (GE_INDX_OFFSET + folded user word): the record's start vertex is not a vertex id offset.
    in.vertexInPlace = in.instanceInPlace = false;
    in.vertexConstant = 8;
    calls = ExpandIndirectDraw(in, bytes, 1);
    CHECK_EQ(calls[0].firstVertex, 8u);
    CHECK_EQ(calls[0].firstInstance, 0u);
    // Zero instances: nothing. A record size not matching the kind is refused.
    const std::uint32_t none[] = {36, 0, 0, 0};
    CHECK_EQ(ExpandIndirectDraw(in, Words(none), 1).size(), 0u);
    CHECK_EQ(ExpandIndirectDraw(in, bytes, 0).size(), 0u);
    in.recordBytes = 20;
    CHECK_EQ(std::string(ItemOf([&] { IndirectRangeBytes(in, 1); })), std::string("error"));
}
