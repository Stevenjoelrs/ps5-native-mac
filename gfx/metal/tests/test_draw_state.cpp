// SPDX-License-Identifier: GPL-2.0-only
#include "Common.hpp"
#include "DrawState.hpp"
#include "TestMain.hpp"
#include <cstring>

using namespace AgcDriver::Metal;

namespace {

DrawStateInput Basic() {
    DrawStateInput in;
    in.colors.push_back({0, Mtl::PixelFormatRGBA8Unorm, 0, false});
    in.blends.push_back({});
    in.viewport = {0, 1080, 1920, -1080, 0, 1};  // guest ys < 0: Metal height > 0, no y negation
    in.scissorWidth = 1920;
    in.scissorHeight = 1080;
    in.renderWidth = 1920;
    in.renderHeight = 1080;
    return in;
}

template <typename F>
const char* ItemOf(F&& f) {
    try {
        f();
    } catch (const NotImplemented& e) {
        return e.item;
    } catch (...) {
        return "other";
    }
    return "none";
}

std::vector<std::byte> Indices16(std::initializer_list<std::uint16_t> v) {
    std::vector<std::byte> out(v.size() * 2);
    std::size_t i = 0;
    for (const auto x : v) std::memcpy(out.data() + 2 * i++, &x, 2);
    return out;
}

}

TEST(draw_state_basic_plan) {
    auto in = Basic();
    in.cullMode = Vk::CULL_MODE_BACK_BIT;
    in.frontFace = Vk::FRONT_FACE_CLOCKWISE;
    in.blendConstants = {0.25f, 0.5f, 0.75f, 1.0f};
    const auto plan = PlanDraw(in);
    CHECK_EQ(plan.passes.size(), 1u);
    CHECK_EQ(plan.passes[0].cull, Mtl::CullModeBack);
    CHECK_EQ(plan.winding, Mtl::WindingClockwise);
    CHECK_EQ(plan.colorFormats[0], static_cast<std::uint32_t>(Mtl::PixelFormatRGBA8Unorm));
    CHECK_EQ(plan.colorFormats[1], 0u);
    CHECK(!plan.viewport.negateY);
    CHECK_EQ(plan.scissor.width, 1920u);
    CHECK(plan.rasterizationEnabled);
    CHECK(!plan.alphaToCoverage);  // the recompiler emulates A2C in the pixel program, as AnyPS5
    CHECK_EQ(plan.blendColor[2], 0.75f);
    CHECK_EQ(plan.depthFormat.depthFormat, Mtl::PixelFormatInvalid);
    CHECK(plan.topology.path == TopologyPath::Native);
}

TEST(draw_state_refusals_name_their_board_items) {
    auto r = [](auto mutate) {
        auto in = Basic();
        mutate(in);
        return std::string(ItemOf([&] { PlanDraw(in); }));
    };
    CHECK_EQ(r([](DrawStateInput& in) { in.rectList = true; }), std::string("none"));
    CHECK_EQ(r([](DrawStateInput& in) { in.path = DrawPath::Tessellation; }), std::string("none"));
    CHECK_EQ(r([](DrawStateInput& in) { in.path = DrawPath::Geometry; }), std::string("GX-GS"));
    CHECK_EQ(r([](DrawStateInput& in) { in.conservativeRasterization = true; }), std::string("GX-CONSERVATIVE"));
    CHECK_EQ(r([](DrawStateInput& in) { in.provokingVertexLast = true; }), std::string("GX-PROVOKING-LAST"));
    CHECK_EQ(r([](DrawStateInput& in) { in.customSampleLocations = true; }), std::string("GX-SAMPLE-LOCATIONS"));
    CHECK_EQ(r([](DrawStateInput& in) { in.negativeOneToOne = true; }), std::string("GFX-CLIPSPACE-VARIANT"));
    CHECK_EQ(r([](DrawStateInput& in) { in.viewport = {0, 0, 1920, 1080, 0, 1}; }), std::string("GX-YFLIP-CONSTANT"));
    CHECK_EQ(r([](DrawStateInput& in) { in.topology = Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST; }), std::string("GX-TESS"));
    CHECK_EQ(r([](DrawStateInput& in) { in.topology = Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; }), std::string("GX-GS"));
    // AnyPS5's own refusals stay errors (not tracked items).
    CHECK_EQ(r([](DrawStateInput& in) { in.blends.push_back({}); }), std::string("other"));
    CHECK_EQ(r([](DrawStateInput& in) { in.samples = 16; }), std::string("other"));
    CHECK_EQ(r([](DrawStateInput& in) { in.viewport.maxDepth = 2.0f; }), std::string("other"));
    CHECK_EQ(r([](DrawStateInput& in) {
                 in.hasDepth = true;
                 in.depthVkFormat = Vk::FORMAT_D32_SFLOAT;
                 in.depthBiasPerFace = true;
             }),
             std::string("other"));
}

TEST(draw_state_fragment_outputs_mask_unwritten_slots_and_proxies) {
    auto in = Basic();
    in.colors.push_back({1, Mtl::PixelFormatR32Float, 0, true});
    in.blends.push_back({});
    in.fragmentOutputs = 0x2;  // the pixel program writes slot 1 only
    const auto plan = PlanDraw(in);
    CHECK_EQ(plan.passes[0].blends[0].writeMask, 0u);
    CHECK_EQ(plan.passes[0].blends[1].writeMask, static_cast<std::uint32_t>(Vk::COLOR_COMPONENT_R_BIT));  // proxy: red only
}

TEST(draw_state_alternate_alpha_split_matches_anyps5_second_channel) {
    auto in = Basic();
    in.colors[0].componentMapping = 0xec;
    in.colors[0].pixelFormat = Mtl::PixelFormatRG8Unorm;
    in.blends[0] = {true, Vk::BLEND_FACTOR_SRC_ALPHA, Vk::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, Vk::BLEND_OP_ADD, Vk::BLEND_FACTOR_ONE, Vk::BLEND_FACTOR_ZERO, Vk::BLEND_OP_MAX, 0xf};
    const auto plan = PlanDraw(in);
    CHECK_EQ(plan.passes.size(), 2u);
    CHECK_EQ(plan.passes[0].blends[0].writeMask, 0xfu & ~static_cast<std::uint32_t>(Vk::COLOR_COMPONENT_G_BIT));
    CHECK_EQ(plan.passes[1].blends[0].writeMask, static_cast<std::uint32_t>(Vk::COLOR_COMPONENT_G_BIT));
    CHECK_EQ(plan.passes[1].blends[0].srcColor, static_cast<std::uint32_t>(Vk::BLEND_FACTOR_ONE));
    CHECK_EQ(plan.passes[1].blends[0].colorOp, static_cast<std::uint32_t>(Vk::BLEND_OP_MAX));
    // Same factors for colour and alpha: no split.
    in.blends[0].srcAlpha = in.blends[0].srcColor;
    in.blends[0].dstAlpha = in.blends[0].dstColor;
    in.blends[0].alphaOp = in.blends[0].colorOp;
    CHECK_EQ(PlanDraw(in).passes.size(), 1u);
    // A split draw that writes depth is refused like AnyPS5.
    in.blends[0].alphaOp = Vk::BLEND_OP_MAX;
    in.hasDepth = true;
    in.depthVkFormat = Vk::FORMAT_D32_SFLOAT;
    in.depthTest = in.depthWrite = true;
    CHECK_THROWS(PlanDraw(in));
}

TEST(draw_state_depth_stencil_bias_bounds) {
    auto in = Basic();
    in.hasDepth = true;
    in.depthVkFormat = Vk::FORMAT_D16_UNORM_S8_UINT;
    in.stencilPlane = true;
    in.depthTest = in.depthWrite = true;
    in.depthCompare = Vk::COMPARE_OP_GREATER_OR_EQUAL;
    in.stencilTest = true;
    in.stencilFront = {Vk::STENCIL_OP_KEEP, Vk::STENCIL_OP_REPLACE, Vk::STENCIL_OP_KEEP, Vk::COMPARE_OP_ALWAYS, 0xff, 0x0f, 0x1ab};
    in.depthBias = true;
    in.depthBiasConstant = 4.0f;
    in.depthBiasSlope = 1.5f;
    in.depthBiasClamp = 0.01f;
    in.depthBoundsTest = true;
    in.minDepthBounds = 0.25f;
    in.maxDepthBounds = 0.75f;
    in.depthClamp = true;
    const auto plan = PlanDraw(in);
    CHECK_EQ(plan.depthFormat.depthFormat, Mtl::PixelFormatDepth16Unorm);
    CHECK_EQ(plan.depthFormat.stencilFormat, Mtl::PixelFormatStencil8);
    CHECK(plan.depthStencil.stencilTest);
    CHECK_EQ(plan.stencilFrontReference, 0xabu);  // 8-bit reference
    CHECK_EQ(plan.passes[0].bias.encoderConstant, 4.0f);
    CHECK_EQ(plan.passes[0].bias.slopeScale, 1.5f);
    CHECK(plan.depthBoundsTest);
    CHECK_EQ(plan.depthBounds.minBound, 0.25f);
    CHECK_EQ(plan.depthClip, Mtl::DepthClipModeClamp);
    // No stencil plane: Vulkan's stencil test passes; Metal gets no stencil attachment and no test.
    in.stencilPlane = false;
    in.depthVkFormat = Vk::FORMAT_D32_SFLOAT;
    const auto noStencil = PlanDraw(in);
    CHECK(!noStencil.depthStencil.stencilTest);
    CHECK_EQ(noStencil.depthFormat.stencilFormat, Mtl::PixelFormatInvalid);
    // Without a depth target nothing of the depth state applies (Pipeline: no pDepthStencilState).
    in.hasDepth = false;
    const auto none = PlanDraw(in);
    CHECK(!none.depthStencil.depthTest && !none.depthBoundsTest);
    CHECK_EQ(none.passes[0].bias.encoderConstant, 0.0f);
}

TEST(draw_state_per_face_bias_and_cull_all) {
    auto in = Basic();
    in.hasDepth = true;
    in.depthVkFormat = Vk::FORMAT_D32_SFLOAT;
    in.depthBias = true;
    in.depthBiasPerFace = true;
    in.depthBiasConstant = 1.0f;
    in.backDepthBiasConstant = 3.0f;
    in.backDepthBiasSlope = 2.0f;
    const auto plan = PlanDraw(in);
    CHECK_EQ(plan.passes.size(), 2u);
    CHECK_EQ(plan.passes[0].cull, Mtl::CullModeBack);
    CHECK_EQ(plan.passes[0].bias.encoderConstant, 1.0f);
    CHECK_EQ(plan.passes[1].cull, Mtl::CullModeFront);
    CHECK_EQ(plan.passes[1].bias.encoderConstant, 3.0f);
    CHECK_EQ(plan.passes[1].bias.slopeScale, 2.0f);
    // FRONT_AND_BACK: triangles produce no fragments but the vertex work runs -> rasterisation off.
    auto cull = Basic();
    cull.cullMode = Vk::CULL_MODE_FRONT_AND_BACK;
    CHECK(!PlanDraw(cull).rasterizationEnabled);
    cull.topology = Vk::PRIMITIVE_TOPOLOGY_LINE_LIST;  // lines are never culled
    CHECK(PlanDraw(cull).rasterizationEnabled);
}

TEST(draw_state_topologies_and_restart) {
    auto in = Basic();
    in.indexed = true;
    in.topology = Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    CHECK(PlanDraw(in).restart == RestartWork::ScanForAllOnes);
    in.primitiveRestart = true;
    CHECK(PlanDraw(in).restart == RestartWork::None);
    in.topology = Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    CHECK(PlanDraw(in).restart == RestartWork::CompactList);
    in.topology = Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    CHECK(PlanDraw(in).topology.path == TopologyPath::FanToList);
    in.path = DrawPath::Mesh;
    CHECK_EQ(PlanDraw(in).topology.topologyClass, Mtl::PrimitiveTopologyClassUnspecified);
}

TEST(draw_state_index_rewrites) {
    // Fan (non-indexed, 5 vertices) -> 3 triangles around vertex 0.
    const auto fan = FanToList(nullptr, 0, 5, false);
    CHECK((fan == std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3, 0, 3, 4}));
    // Indexed fan with a restart: two fans.
    const auto fi = Indices16({7, 8, 9, 10, 0xffff, 1, 2, 3});
    const auto fan2 = FanToList(fi.data(), 2, 8, true);
    CHECK((fan2 == std::vector<std::uint32_t>{7, 8, 9, 7, 9, 10, 1, 2, 3}));
    // Restart disabled: 0xffff is a vertex.
    const auto fan3 = FanToList(fi.data(), 2, 5, false);
    CHECK_EQ(fan3.size(), 9u);
    CHECK_EQ(fan3.back(), 0xffffu);
    // Strip without restart holding 0xffff: list with the alternating winding of Vulkan strips.
    const auto si = Indices16({0, 1, 0xffff, 3});
    CHECK(ContainsAllOnes(si.data(), 2, 4));
    const auto strip = StripToList(si.data(), 2, 4, true);
    CHECK((strip == std::vector<std::uint32_t>{0, 1, 0xffff, 0xffff, 1, 3}));
    const auto lines = StripToList(si.data(), 2, 3, false);
    CHECK((lines == std::vector<std::uint32_t>{0, 1, 1, 0xffff}));
    // List with restart: the incomplete triangle before the restart is dropped.
    const auto li = Indices16({0, 1, 2, 3, 4, 0xffff, 5, 6, 7});
    const auto compact = CompactRestartList(li.data(), 2, 9, 3);
    CHECK((compact == std::vector<std::uint32_t>{0, 1, 2, 5, 6, 7}));
    CHECK(!ContainsAllOnes(li.data(), 2, 5));
}

TEST(draw_state_vertex_formats) {
    CHECK(MapVertexFormat(Vk::FORMAT_R32G32B32_SFLOAT) == Mtl::VertexFormatFloat3);
    CHECK(MapVertexFormat(Vk::FORMAT_R8G8B8A8_UNORM) == Mtl::VertexFormatUChar4Normalized);
    CHECK(MapVertexFormat(Vk::FORMAT_R16G16B16_SFLOAT) == Mtl::VertexFormatHalf3);
    CHECK(MapVertexFormat(Vk::FORMAT_A2B10G10R10_SNORM_PACK32) == Mtl::VertexFormatInt1010102Normalized);
    CHECK(MapVertexFormat(Vk::FORMAT_B10G11R11_UFLOAT_PACK32) == Mtl::VertexFormatFloatRG11B10);
    CHECK(!MapVertexFormat(Vk::FORMAT_R8G8B8A8_USCALED));
    CHECK(!MapVertexFormat(Vk::FORMAT_R16_SSCALED));
    CHECK(!MapVertexFormat(Vk::FORMAT_A2B10G10R10_UINT_PACK32));
}

TEST(draw_state_vertex_layout_zero_copy_join_and_copies) {
    // Interleaved position (float3 @0) + uv (half2 @12), stride 16, one buffer: one zero-copy binding.
    std::vector<VertexAttributeInput> attrs{
        {0, Vk::FORMAT_R32G32B32_SFLOAT, 12, 0x10000, 16, 100, false, false},
        {1, Vk::FORMAT_R16G16_SFLOAT, 4, 0x1000c, 16, 100, false, false},
        // Instance colour, separate buffer.
        {2, Vk::FORMAT_R8G8B8A8_UNORM, 4, 0x20000, 4, 10, true, false},
        // Unaligned stride 6 (R16G16B16): host copy repacked to stride 8.
        {3, Vk::FORMAT_R16G16B16_SFLOAT, 6, 0x30000, 6, 50, false, false},
        // Null descriptor: zero constant.
        {4, Vk::FORMAT_R32G32B32A32_SFLOAT, 16, 0, 0, 0, false, true},
    };
    std::vector<VertexFetchRange> ranges{
        {0x10000, 0x10000 + 16 * 99 + 12, 16 * 99 + 12},
        {0x1000c, 0x1000c + 16 * 99 + 4, 16 * 99 + 4},
        {0x20000, 0x20000 + 40, 40},
        {0x30000, 0x30000 + 6 * 49 + 6, 6 * 49 + 6},
        {},
    };
    const auto plan = PlanVertexLayout(attrs, ranges, 16, 30);
    CHECK_EQ(plan.bindings.size(), 4u);
    const auto& pos = plan.attributes[0];
    const auto& uv = plan.attributes[1];
    CHECK_EQ(pos.binding, uv.binding);
    CHECK_EQ(uv.offset, 12u);
    const auto& shared = plan.bindings[pos.binding];
    CHECK(!shared.copy && shared.guestAddress == 0x10000 && shared.stride == 16);
    CHECK_EQ(shared.step, Mtl::VertexStepFunctionPerVertex);
    CHECK_EQ(plan.bindings[plan.attributes[2].binding].step, Mtl::VertexStepFunctionPerInstance);
    const auto& repacked = plan.bindings[plan.attributes[3].binding];
    CHECK(repacked.copy && repacked.stride == 8 && repacked.sourceStride == 6 && repacked.copyRecords == 50);
    CHECK_EQ(repacked.copyBytes, 400u);
    const auto& zero = plan.bindings[plan.attributes[4].binding];
    CHECK(zero.zero && zero.step == Mtl::VertexStepFunctionConstant);
    for (std::size_t b = 0; b < plan.bindings.size(); ++b) CHECK_EQ(plan.bindings[b].slot, 16u + b);
    const auto key = DescribeVertexLayout(plan);
    CHECK_EQ(key.attributes.size(), 5u);
    CHECK_EQ(key.attributes[1].offset, 12u);
    // A zero-padded fetch (valid < range) gets a host copy of its own.
    auto padded = ranges;
    padded[2].valid = 20;
    const auto p2 = PlanVertexLayout(attrs, padded, 16, 30);
    const auto& pb = p2.bindings[p2.attributes[2].binding];
    CHECK(pb.copy && pb.copyValid == 20 && pb.copyBytes == 40);
    // Unsupported formats and slot exhaustion are tracked refusals.
    attrs[0].vkFormat = Vk::FORMAT_R8G8B8A8_USCALED;
    CHECK_EQ(std::string(ItemOf([&] { PlanVertexLayout(attrs, ranges, 16, 30); })), std::string("GX-VERTEX-SCALED"));
    attrs[0].vkFormat = Vk::FORMAT_R32G32B32_SFLOAT;
    CHECK_EQ(std::string(ItemOf([&] { PlanVertexLayout(attrs, ranges, 16, 18); })), std::string("GX-VERTEX-SLOTS"));
}

TEST(draw_state_pipeline_key_includes_vertex_descriptor) {
    RenderPipelineInput in;
    in.vertexOrMesh = 1;
    in.fragment = 2;
    in.colorFormats[0] = Mtl::PixelFormatRGBA8Unorm;
    in.vertex.attributes.push_back({0, Mtl::VertexFormatFloat3, 0, 16});
    in.vertex.layouts.push_back({16, 12, Mtl::VertexStepFunctionPerVertex});
    const auto a = MakeRenderPipelineKey(in);
    in.vertex.layouts[0].stride = 16;
    const auto b = MakeRenderPipelineKey(in);
    CHECK(!(a == b));
    CHECK(a.hash != b.hash);
    in.kind = PipelineKind::Mesh;  // mesh pipelines have no vertex descriptor
    const auto m1 = MakeRenderPipelineKey(in);
    in.vertex.layouts[0].stride = 12;
    CHECK(MakeRenderPipelineKey(in) == m1);
}
