// SPDX-License-Identifier: GPL-2.0-only
#include "PipelineKeys.hpp"
#include "TestMain.hpp"
#include <string>

using namespace AgcDriver::Metal;

namespace {
RenderPipelineInput Base() {
    RenderPipelineInput in;
    in.vertexOrMesh = 0x1111;
    in.fragment = 0x2222;
    in.colorFormats[0] = Mtl::PixelFormatRGBA8Unorm;
    in.depthFormat = in.stencilFormat = Mtl::PixelFormatDepth32Float_Stencil8;
    in.topologyClass = Mtl::PrimitiveTopologyClassTriangle;
    return in;
}
}

TEST(pipeline_render_key_canonical_and_sensitive) {
    auto a = Base();
    auto b = Base();
    // Disabled blending: factor values must not change the key.
    b.blends[0].srcColor = Vk::BLEND_FACTOR_SRC_ALPHA;
    // Blend state of unused slots must not change the key.
    b.blends[5].enable = true;
    // Constant order must not matter.
    a.constants = {{3, 1}, {1, 7}};
    b.constants = {{1, 7}, {3, 1}};
    const auto ka = MakeRenderPipelineKey(a);
    const auto kb = MakeRenderPipelineKey(b);
    CHECK(ka == kb);
    CHECK_EQ(ka.hash, kb.hash);
    // Any PSO-relevant field changes it.
    auto c = Base();
    c.constants = a.constants;
    c.blends[0].enable = true;
    c.blends[0].srcColor = Vk::BLEND_FACTOR_SRC_ALPHA;
    c.blends[0].dstColor = Vk::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    const auto kc = MakeRenderPipelineKey(c);
    CHECK(!(kc == ka));
    CHECK_EQ(kc.blends[0].srcColor, static_cast<std::uint8_t>(Mtl::BlendFactorSourceAlpha));
    auto d = Base();
    d.constants = a.constants;
    d.sampleCount = 4;
    CHECK(!(MakeRenderPipelineKey(d) == ka));
    auto e = Base();
    e.constants = {{1, 7}, {3, 2}};
    CHECK(MakeRenderPipelineKey(e).hash != ka.hash);
    // Rasterisation off drops the fragment function from the key.
    auto f = Base();
    f.rasterizationEnabled = false;
    auto g = f;
    g.fragment = 0x9999;
    CHECK(MakeRenderPipelineKey(f) == MakeRenderPipelineKey(g));
}

TEST(pipeline_render_key_errors) {
    auto a = Base();
    a.constants = {{1, 1}, {1, 2}};
    CHECK_THROWS(MakeRenderPipelineKey(a));
    auto b = Base();
    b.sampleCount = 3;
    CHECK_THROWS(MakeRenderPipelineKey(b));
    auto c = Base();
    c.vertexOrMesh = 0;
    CHECK_THROWS(MakeRenderPipelineKey(c));
}

TEST(pipeline_compute_and_internal_keys) {
    const auto a = MakeComputePipelineKey(42, {{2, 5}, {0, 1}});
    const auto b = MakeComputePipelineKey(42, {{0, 1}, {2, 5}});
    CHECK(a == b);
    CHECK(!(MakeComputePipelineKey(43, {{0, 1}, {2, 5}}) == a));
    const auto k = InternalKernelKey("anyps5_texture_detile_buffer");
    CHECK((k >> 63) == 1);
    CHECK(k != InternalKernelKey("anyps5_texture_detile_texture"));
}

TEST(pipeline_depth_stencil_key) {
    DepthStencilInput in;
    in.depthTest = false;
    in.depthWrite = true;  // ignored without the test (Vulkan semantics)
    const auto off = MakeDepthStencilKey(in);
    CHECK(!off.depthWrite);
    CHECK_EQ(off.depthCompare, static_cast<std::uint8_t>(Mtl::CompareFunctionAlways));
    in.depthTest = true;
    in.depthCompare = Vk::COMPARE_OP_GREATER_OR_EQUAL;
    const auto on = MakeDepthStencilKey(in);
    CHECK(on.depthWrite);
    CHECK_EQ(on.depthCompare, static_cast<std::uint8_t>(Mtl::CompareFunctionGreaterEqual));
    CHECK(on.hash != off.hash);
    DepthStencilInput s1, s2;
    s1.front.passOp = Vk::STENCIL_OP_REPLACE;  // stencil test off: ops irrelevant
    CHECK(MakeDepthStencilKey(s1) == MakeDepthStencilKey(s2));
    s1.stencilTest = s2.stencilTest = true;
    CHECK(!(MakeDepthStencilKey(s1) == MakeDepthStencilKey(s2)));
}

TEST(pipeline_lru_cache) {
    LruCache<ComputePipelineKey, std::string> cache(2);
    const auto k1 = MakeComputePipelineKey(1, {});
    const auto k2 = MakeComputePipelineKey(2, {});
    const auto k3 = MakeComputePipelineKey(3, {});
    CHECK(!cache.Put(k1, "one"));
    CHECK(!cache.Put(k2, "two"));
    CHECK(cache.Get(k1) != nullptr);  // k2 becomes least recent
    const auto evicted = cache.Put(k3, "three");
    CHECK(evicted.has_value() && *evicted == "two");
    CHECK(cache.Get(k2) == nullptr);
    CHECK_EQ(cache.Size(), std::size_t(2));
}

// Review G-1: the runtime compared reflection types against "uint"/"int"/"float", but gfx/shaderc writes
// "uint32"/"int32"/"float32" (ShaderPipeline.cpp BaseTypeName), so every specialised pipeline with a
// non-bool constant aborted. The encoding now takes shaderc's names.
TEST(function_constant_encoding_uses_shaderc_type_names) {
    const auto u = EncodeFunctionConstant("uint32", 0x11223344u);
    CHECK_EQ(u.type, Mtl::DataTypeUInt);
    CHECK_EQ(u.size, 4u);
    CHECK_EQ(u.bytes[0], 0x44u);
    CHECK_EQ(u.bytes[3], 0x11u);
    CHECK_EQ(EncodeFunctionConstant("int32", 0xffffffffu).type, Mtl::DataTypeInt);
    const auto f = EncodeFunctionConstant("float32", 0x3f800000u);
    CHECK_EQ(f.type, Mtl::DataTypeFloat);
    CHECK_EQ(f.bytes[3], 0x3fu);
    const auto b = EncodeFunctionConstant("bool", 7);
    CHECK_EQ(b.type, Mtl::DataTypeBool);
    CHECK_EQ(b.size, 1u);
    CHECK_EQ(b.bytes[0], 1u);
    CHECK_EQ(EncodeFunctionConstant("bool", 0).bytes[0], 0u);
    const auto h = EncodeFunctionConstant("float16", 0x00003c00u);
    CHECK_EQ(h.type, Mtl::DataTypeHalf);
    CHECK_EQ(h.size, 2u);
    CHECK_EQ(h.bytes[1], 0x3cu);
    CHECK_EQ(EncodeFunctionConstant("uint16", 1).type, Mtl::DataTypeUShort);
    CHECK_EQ(EncodeFunctionConstant("int8", 1).type, Mtl::DataTypeChar);
    // The pre-fix spellings and 64-bit constants are refused loudly.
    CHECK_THROWS(EncodeFunctionConstant("uint", 1));
    CHECK_THROWS(EncodeFunctionConstant("uint64", 1));
}
