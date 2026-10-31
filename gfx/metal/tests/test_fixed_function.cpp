// SPDX-License-Identifier: GPL-2.0-only
#include "Common.hpp"
#include "FixedFunction.hpp"
#include "TestMain.hpp"
#include <algorithm>
#include <cmath>
#include <string>

using namespace AgcDriver::Metal;

TEST(ff_enum_mappings) {
    for (std::uint32_t op = 0; op <= 7; ++op) CHECK_EQ(static_cast<std::uint32_t>(MapCompare(op)), op);
    CHECK_THROWS(MapCompare(8));
    CHECK_EQ(MapStencilOp(Vk::STENCIL_OP_INCREMENT_AND_WRAP), Mtl::StencilOperationIncrementWrap);
    CHECK_EQ(MapBlendFactor(Vk::BLEND_FACTOR_DST_COLOR), Mtl::BlendFactorDestinationColor);  // Vulkan 4 -> Metal 6
    CHECK_EQ(MapBlendFactor(Vk::BLEND_FACTOR_SRC_ALPHA), Mtl::BlendFactorSourceAlpha);       // Vulkan 6 -> Metal 4
    CHECK_EQ(MapBlendFactor(Vk::BLEND_FACTOR_CONSTANT_ALPHA), Mtl::BlendFactorBlendAlpha);
    CHECK_EQ(MapBlendFactor(Vk::BLEND_FACTOR_SRC_ALPHA_SATURATE), Mtl::BlendFactorSourceAlphaSaturated);
    CHECK_EQ(MapBlendFactor(Vk::BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA), Mtl::BlendFactorOneMinusSource1Alpha);
    CHECK_THROWS(MapBlendFactor(19));
    CHECK_EQ(MapBlendOp(Vk::BLEND_OP_MAX), Mtl::BlendOperationMax);
    CHECK_THROWS(MapBlendOp(1000148000));  // advanced blend ops have no Metal equivalent
    CHECK_EQ(MapColorWriteMask(0xf), static_cast<std::uint32_t>(Mtl::ColorWriteMaskAll));
    CHECK_EQ(MapColorWriteMask(Vk::COLOR_COMPONENT_R_BIT), static_cast<std::uint32_t>(Mtl::ColorWriteMaskRed));
    CHECK_EQ(MapColorWriteMask(Vk::COLOR_COMPONENT_A_BIT), static_cast<std::uint32_t>(Mtl::ColorWriteMaskAlpha));
    CHECK(MapCull(Vk::CULL_MODE_FRONT_AND_BACK).cullsAllTriangles);
    CHECK_EQ(MapCull(Vk::CULL_MODE_BACK_BIT).mode, Mtl::CullModeBack);
    CHECK_EQ(MapWinding(Vk::FRONT_FACE_CLOCKWISE), Mtl::WindingClockwise);
}

TEST(ff_topology_restart_and_index) {
    CHECK(MapTopology(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, false).path == TopologyPath::FanToList);
    CHECK(MapTopology(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST, false).path == TopologyPath::PatchList);
    CHECK(MapTopology(Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST, true).path == TopologyPath::RectList);
    const auto strip = MapTopology(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false);
    CHECK(strip.strip && strip.path == TopologyPath::Native);
    CHECK(RestartFor(strip, true, false) == RestartWork::ScanForAllOnes);
    CHECK(RestartFor(strip, true, true) == RestartWork::None);
    CHECK(RestartFor(strip, false, false) == RestartWork::None);
    const auto list = MapTopology(Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false);
    CHECK(RestartFor(list, true, true) == RestartWork::CompactList);
    CHECK(RestartFor(list, true, false) == RestartWork::None);
    CHECK(RestartFor(MapTopology(Vk::PRIMITIVE_TOPOLOGY_POINT_LIST, false), true, true) == RestartWork::None);
    CHECK(MapIndexType(1).widenFrom8);
    CHECK_EQ(MapIndexType(4).type, Mtl::IndexTypeUInt32);
    CHECK_THROWS(MapIndexType(3));
    CHECK_THROWS(MapTopology(99, false));
}

namespace {
double VulkanWindowY(const VulkanViewport& v, double yNdc) { return v.y + v.height / 2.0 + v.height / 2.0 * yNdc; }
double MetalWindowY(const MetalViewport& m, double yNdc) {
    const double y = m.negateY ? -yNdc : yNdc;
    return m.originY + m.height / 2.0 - m.height / 2.0 * y;
}
}

TEST(ff_viewport_reproduces_vulkan_window_coordinates) {
    // Typical PS5 title: negative Vulkan height (guest ys < 0) -> no shader flip.
    const VulkanViewport flipped{0, 1080, 1920, -1080, 0, 1};
    const auto a = MapViewport(flipped);
    CHECK(!a.negateY);
    CHECK(a.height > 0);
    // Positive height -> shader negation; both must reproduce Vulkan's window y exactly.
    const VulkanViewport upright{16, 8, 640, 360, 0.25f, 0.75f};
    const auto b = MapViewport(upright);
    CHECK(b.negateY);
    CHECK(b.height > 0);
    CHECK_EQ(b.znear, 0.25);
    for (double y = -1.0; y <= 1.0; y += 0.125) {
        CHECK(std::fabs(VulkanWindowY(flipped, y) - MetalWindowY(a, y)) < 1e-9);
        CHECK(std::fabs(VulkanWindowY(upright, y) - MetalWindowY(b, y)) < 1e-9);
    }
}

TEST(ff_depth_bounds_native) {
    auto b = MapDepthBounds(false, 0.3f, 0.2f);
    CHECK(b.minBound == 0.0f && b.maxBound == 1.0f);
    b = MapDepthBounds(true, 0.25f, 0.75f);
    CHECK(b.minBound == 0.25f && b.maxBound == 0.75f);
    CHECK_THROWS(MapDepthBounds(true, 0.8f, 0.2f));
}

TEST(ff_scissor_clamped_to_target) {
    auto s = ClampScissor(-10, 20, 100, 5000, 64, 480);
    CHECK_EQ(s.x, 0u);
    CHECK_EQ(s.width, 64u);
    CHECK_EQ(s.y, 20u);
    CHECK_EQ(s.height, 460u);
    s = ClampScissor(100, 100, 10, 10, 64, 64);
    CHECK_EQ(s.width, 0u);
}

TEST(ff_sampler_description) {
    SamplerInput in;
    in.minFilter = in.magFilter = Vk::FILTER_LINEAR;
    in.mipmapMode = Vk::SAMPLER_MIPMAP_MODE_LINEAR;
    in.addressU = Vk::SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    in.borderColor = Vk::BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    in.addressV = Vk::SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    in.maxAnisotropy = 16.7f;
    in.mipLodBias = 0.5f;
    auto d = DescribeSampler(in);
    CHECK_EQ(d.s, Mtl::SamplerAddressModeClampToZero);
    CHECK_EQ(d.mipFilter, Mtl::SamplerMipFilterLinear);
    CHECK_EQ(d.maxAnisotropy, 16u);
    CHECK_EQ(d.lodBias, 0.5f);
    CHECK_EQ(d.reductionMode, Mtl::SamplerReductionModeWeightedAverage);
    in.borderColor = Vk::BORDER_COLOR_INT_OPAQUE_WHITE;
    d = DescribeSampler(in);
    CHECK_EQ(d.s, Mtl::SamplerAddressModeClampToBorderColor);
    CHECK_EQ(d.borderColor, Mtl::SamplerBorderColorOpaqueWhite);
    in.reductionMode = Vk::SAMPLER_REDUCTION_MODE_MAX;
    in.compareEnable = true;
    in.compareOp = Vk::COMPARE_OP_LESS_OR_EQUAL;
    d = DescribeSampler(in);
    CHECK_EQ(d.reductionMode, Mtl::SamplerReductionModeMaximum);
    CHECK(d.compare);
    CHECK_EQ(d.compareFunction, Mtl::CompareFunctionLessEqual);
    SamplerInput px;
    px.unnormalizedCoordinates = true;
    px.mipmapsDisabled = true;
    CHECK(!DescribeSampler(px).normalizedCoordinates);
    px.mipmapsDisabled = false;
    px.minLod = 0;
    px.maxLod = 4;
    CHECK_THROWS(DescribeSampler(px));
}

// GX-TEX-MINLOD: the sampler fold reproduces VK_EXT_image_view_min_lod level selection for every lambda.
TEST(ff_sampler_view_min_lod_matches_vulkan_level_selection) {
    // Vulkan: lambda clamped to the sampler [minLod, maxLod], then d' = max(base + clamp(lambda, 0, q), minLodView).
    // Metal: d = base + clamp(lambda, lodMinClamp, lodMaxClamp), with the view's levels 0..q.
    const auto vulkan = [](float lambda, float sMin, float sMax, float base, float q, float minLodView) {
        const float l = std::clamp(lambda, sMin, std::max(sMin, sMax));
        return std::max(base + std::clamp(l, 0.0f, q), minLodView);
    };
    const auto metal = [](const SamplerDescription& d, float lambda, float base, float q) {
        return base + std::clamp(std::clamp(lambda, d.lodMinClamp, d.lodMaxClamp), 0.0f, q);
    };
    std::size_t cases = 0;
    for (float base : {0.0f, 1.0f, 3.0f})
        for (float above : {1.0f / 256.0f, 0.5f, 1.0f, 1.5f, 2.0f, 4.0f})
            for (float sMin : {0.0f, 0.25f, 1.0f, 3.0f})
                for (float sMax : {0.0f, 0.5f, 2.0f, 1000.0f}) {
                    const float q = 5.0f;  // levels above base in the view
                    if (above > q) continue;
                    SamplerInput in;
                    in.minFilter = in.magFilter = Vk::FILTER_LINEAR;
                    in.mipmapMode = Vk::SAMPLER_MIPMAP_MODE_LINEAR;
                    in.minLod = sMin;
                    in.maxLod = sMax;
                    const auto folded = ClampToViewMinLod(DescribeSampler(in), above);
                    CHECK(folded.lodMinClamp <= folded.lodMaxClamp);
                    for (float lambda = -3.0f; lambda <= 9.0f; lambda += 0.125f) {
                        ++cases;
                        const auto want = vulkan(lambda, sMin, sMax, base, q, base + above);
                        const auto got = metal(folded, lambda, base, q);
                        if (std::fabs(want - got) > 1e-6f) {
                            CHECK_EQ(want, got);
                        }
                    }
                }
    CHECK(cases > 10000);
    // No clamp: the sampler is unchanged (one Metal sampler object for both uses).
    SamplerInput in;
    in.mipmapMode = Vk::SAMPLER_MIPMAP_MODE_NEAREST;
    CHECK(ClampToViewMinLod(DescribeSampler(in), 0.0f) == DescribeSampler(in));
    CHECK(!(ClampToViewMinLod(DescribeSampler(in), 1.5f) == DescribeSampler(in)));
    // Unnormalized-coordinate samplers never select a mip: refused.
    in.unnormalizedCoordinates = true;
    CHECK_THROWS(ClampToViewMinLod(DescribeSampler(in), 1.0f));
    CHECK_THROWS(ClampToViewMinLod(DescribeSampler(SamplerInput{}), -1.0f));
}

TEST(ff_sampler_view_min_lods_per_sampler_and_shared_conflicts) {
    SamplerViewMinLods lods;
    lods.Note(2, 1.5f);
    lods.Note(2, 1.5f);  // the same clamp from two images
    lods.Note(0, 0.0f);
    lods.Note(0, 0.0f);
    CHECK_EQ(lods.For(2), 1.5f);
    CHECK_EQ(lods.For(0), 0.0f);
    CHECK_EQ(lods.For(1), 0.0f);   // paired with no image
    CHECK_EQ(lods.For(31), 0.0f);
    bool shared = false;
    try {
        lods.Note(2, 0.0f);  // also samples an image without a clamp
    } catch (const NotImplemented& e) {
        shared = std::string(e.item) == "GX-TEX-MINLOD-SHARED";
    }
    CHECK(shared);
    CHECK_THROWS(lods.Note(0, 2.0f));
}
