// SPDX-License-Identifier: GPL-2.0-only
// Render-target binding (GX-DRAW-RT): CB/DB targets -> host attachments, pass key, descriptor; pass reuse
// through EncoderPolicy.
#include "Common.hpp"
#include "DrawState.hpp"
#include "EncoderPolicy.hpp"
#include "RenderTargets.hpp"
#include "TestMain.hpp"
#include <cmath>
#include <cstring>
#include <string>

using namespace AgcDriver::Metal;

namespace {

ColorTargetInput Rgba8(std::uint32_t slot, std::uint64_t address) {
    ColorTargetInput c;
    c.address = address;
    c.width = 1920;
    c.height = 1080;
    c.vkFormat = Vk::FORMAT_R8G8B8A8_UNORM;
    c.exportIndex = slot;
    return c;
}

RenderTargetInput Input() {
    RenderTargetInput in;
    in.renderWidth = 1920;
    in.renderHeight = 1080;
    in.colors.push_back(Rgba8(0, 0x10000000));
    return in;
}

// The DrawPlan PlanDraw produces for these targets (only the fields the binding checks).
DrawPlan PlanFor(const RenderTargetInput& in, bool packed = false) {
    DrawPlan p;
    p.renderWidth = in.renderWidth;
    p.renderHeight = in.renderHeight;
    p.renderLayers = in.renderLayers;
    p.sampleCount = in.samples;
    for (const auto& c : in.colors)
        if (const auto f = MapFormat(c.vkFormat); f && c.exportIndex < MaxColorAttachments) p.colorFormats[c.exportIndex] = f->format;
    if (in.depth) p.depthFormat = MapDepthFormat(in.depth->vkFormat, in.depth->stencilAddress != 0, !packed);
    return p;
}

template <typename F>
const char* ItemOf(F&& f) {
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

std::array<std::byte, 16> Texel(const void* bytes, std::size_t n) {
    std::array<std::byte, 16> t{};
    std::memcpy(t.data(), bytes, n);
    return t;
}

}

TEST(render_targets_color_attachment_and_key) {
    auto in = Input();
    in.colors.push_back(Rgba8(2, 0x20000000));
    in.colors.back().vkFormat = Vk::FORMAT_R16G16B16A16_SFLOAT;
    const auto plan = PlanRenderTargets(in, PlanFor(in));
    CHECK(plan.colors[0].has_value());
    CHECK(!plan.colors[1].has_value());
    CHECK(plan.colors[2].has_value());
    CHECK_EQ(plan.colors[0]->target.format, Mtl::PixelFormatRGBA8Unorm);
    CHECK_EQ(plan.colors[2]->target.format, Mtl::PixelFormatRGBA16Float);
    CHECK_EQ(plan.colors[0]->target.guestAddress, 0x10000000ull);
    CHECK_EQ(plan.colors[0]->target.type, Mtl::TextureType2D);
    CHECK(!plan.colors[0]->clear.has_value());
    CHECK(plan.expand.empty());
    CHECK(!plan.depth && !plan.stencil);
    const auto key = MakeRenderPassKey(plan, {11, 0, 12, 0, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(key.colors[0].texture, 11ull);
    CHECK_EQ(key.colors[1].texture, 0ull);
    CHECK_EQ(key.colors[2].texture, 12ull);
    CHECK_EQ(key.width, 1920u);
    CHECK_EQ(key.height, 1080u);
    CHECK_EQ(key.samples, 1u);
    CHECK_THROWS(MakeRenderPassKey(plan, {11, 0, 0, 0, 0, 0, 0, 0, 0, 0}));  // slot 2 has no texture
}

TEST(render_targets_mip_array_3d_subresources) {
    auto in = Input();
    auto& c = in.colors[0];
    c.surfaceAddress = 0x30000000;
    c.surfaceWidth = 3840;
    c.surfaceHeight = 2160;
    c.mipCount = 4;
    c.mip = 1;
    c.address = 0x30800000;
    auto plan = PlanRenderTargets(in, PlanFor(in));
    CHECK_EQ(plan.colors[0]->level, 1u);
    CHECK_EQ(plan.colors[0]->target.width, 3840u);
    CHECK_EQ(plan.colors[0]->target.mipCount, 4u);
    CHECK_EQ(plan.colors[0]->target.guestAddress, 0x30000000ull);

    // Array slice: the resident array image, slice = arraySlice.
    in = Input();
    in.colors[0].arrayAddress = 0x40000000;
    in.colors[0].arrayLastSlice = 5;
    in.colors[0].arraySlice = 3;
    plan = PlanRenderTargets(in, PlanFor(in));
    CHECK_EQ(plan.colors[0]->target.type, Mtl::TextureType2DArray);
    CHECK_EQ(plan.colors[0]->target.arrayLength, 6u);
    CHECK_EQ(plan.colors[0]->slice, 3u);
    CHECK_EQ(plan.colors[0]->target.guestAddress, 0x40000000ull);
    in.colors[0].cmaskAddress = 0x1000;  // AnyPS5 refuses: no resident array image with CMASK
    CHECK_EQ(std::string(ItemOf([&] { PlanRenderTargets(in, PlanFor(in)); })), std::string("backend"));

    // 3D: depthPlane = depthSlice.
    in = Input();
    in.colors[0].depth = 8;
    in.colors[0].depthSlice = 7;
    plan = PlanRenderTargets(in, PlanFor(in));
    CHECK_EQ(plan.colors[0]->target.type, Mtl::TextureType3D);
    CHECK_EQ(plan.colors[0]->depthPlane, 7u);
    in.colors[0].depthSlice = 8;
    CHECK_THROWS(PlanRenderTargets(in, PlanFor(in)));

    // Layered 3D (GX-RT-LAYERED): a 64^3 LUT rendered one quad per plane; the attachment is the 3D texture
    // from plane 0 and the pass spans renderTargetArrayLength = 64 planes.
    in = Input();
    in.renderWidth = in.renderHeight = 64;
    in.renderLayers = 64;
    in.colors[0].width = in.colors[0].height = 64;
    in.colors[0].depth = 64;
    in.colors[0].layers = 64;
    plan = PlanRenderTargets(in, PlanFor(in));
    CHECK_EQ(plan.colors[0]->target.type, Mtl::TextureType3D);
    CHECK_EQ(plan.colors[0]->target.depth, 64u);
    CHECK_EQ(plan.colors[0]->depthPlane, 0u);
    CHECK_EQ(plan.layers, 64u);
    const auto key = MakeRenderPassKey(plan, {1, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(key.layers, 64u);
}

TEST(render_targets_refusals_are_explicit) {
    const auto item = [](auto mutate) {
        auto in = Input();
        mutate(in);
        return std::string(ItemOf([&] { PlanRenderTargets(in, PlanFor(in)); }));
    };
    CHECK_EQ(item([](RenderTargetInput& in) { in.samples = 4; in.colors[0].samples = 4; }), std::string("GX-MSAA"));
    // Layered rendering: only into 3D targets, base plane 0, mip 0, layer counts agreeing (AnyPS5 State.cpp).
    CHECK_EQ(item([](RenderTargetInput& in) { in.renderLayers = 2; }), std::string("backend"));            // target has 1 layer
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].layers = 2; }), std::string("backend"));        // framebuffer has 1
    CHECK_EQ(item([](RenderTargetInput& in) { in.renderLayers = 2; in.colors[0].layers = 2; }), std::string("GX-RT-LAYERED"));  // 2D
    CHECK_EQ(item([](RenderTargetInput& in) { in.renderLayers = 2; in.colors[0].layers = 2; in.colors[0].depth = 8; in.colors[0].depthSlice = 4; }), std::string("GX-RT-LAYERED"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.renderLayers = 4; in.colors[0].layers = 4; in.colors[0].depth = 8; }), std::string("none"));
    CHECK_EQ(item([](RenderTargetInput& in) {
                 in.renderLayers = 4; in.colors[0].layers = 4; in.colors[0].depth = 8;
                 in.depth = DepthTargetInput{}; in.depth->address = 0x9000; in.depth->width = 1920; in.depth->height = 1080; in.depth->vkFormat = Vk::FORMAT_D32_SFLOAT;
             }),
             std::string("backend"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].mipTail = true; }), std::string("GX-RT-MIPTAIL"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].proxied = true; }), std::string("GX-RT-PROXY"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].vkFormat = Vk::FORMAT_E5B9G9R9_UFLOAT_PACK32; }), std::string("GX-RT-PROXY"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].vkFormat = Vk::FORMAT_R32G32B32_SFLOAT; }), std::string("backend"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].contents = TargetContents::PartlyCleared; }), std::string("GX-RT-CMASK-PARTIAL"));
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].contents = TargetContents::Compressed; }), std::string("GX-DCC-PASS"));
    CHECK_EQ(item([](RenderTargetInput& in) {
                 in.colors[0].vkFormat = Vk::FORMAT_R8G8B8A8_SRGB;
                 in.colors[0].cmaskAddress = 0x1000;
                 in.colors[0].contents = TargetContents::FastCleared;
             }),
             std::string("none"));  // sRGB fast clears have an exact clear colour now (ClearColorForTexel decodes sRGB)
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors[0].width = 1280; }), std::string("backend"));  // smaller than the render area
    CHECK_EQ(item([](RenderTargetInput& in) { in.colors.push_back(Rgba8(0, 0x5000)); }), std::string("backend"));  // shared slot
    CHECK_EQ(item([](RenderTargetInput& in) {
                 in.depth = DepthTargetInput{};
                 in.depth->address = 0x9000;
                 in.depth->width = 1920;
                 in.depth->height = 1080;
                 in.depth->vkFormat = Vk::FORMAT_X8_D24_UNORM_PACK32;
             }),
             std::string("GX-DEPTH-WIDENED"));
    // A target whose host format differs from the pipeline's attachment format is refused, never re-viewed.
    auto in = Input();
    auto draw = PlanFor(in);
    draw.colorFormats[0] = Mtl::PixelFormatBGRA8Unorm;
    CHECK_THROWS(PlanRenderTargets(in, draw));
    draw = PlanFor(in);
    draw.colorFormats[1] = Mtl::PixelFormatRGBA8Unorm;  // pipeline expects a target that is not bound
    CHECK_THROWS(PlanRenderTargets(in, draw));
}

TEST(render_targets_fast_clear_colours_exact) {
    const std::uint8_t rgba8[4] = {0, 128, 255, 51};
    auto c = ClearColorForTexel(Vk::FORMAT_R8G8B8A8_UNORM, Texel(rgba8, 4));
    CHECK(c.has_value());
    CHECK_EQ((*c)[1], 128.0 / 255.0);
    CHECK_EQ((*c)[3], 51.0 / 255.0);
    c = ClearColorForTexel(Vk::FORMAT_B8G8R8A8_UNORM, Texel(rgba8, 4));  // memory B, G, R, A
    CHECK_EQ((*c)[0], 1.0);
    CHECK_EQ((*c)[2], 0.0);
    const std::uint16_t half[4] = {0x3c00, 0xc000, 0x7c00, 0x3800};  // 1, -2, +inf, 0.5
    c = ClearColorForTexel(Vk::FORMAT_R16G16B16A16_SFLOAT, Texel(half, 8));
    CHECK(c.has_value());
    CHECK_EQ((*c)[0], 1.0);
    CHECK_EQ((*c)[1], -2.0);
    CHECK(std::isinf((*c)[2]));
    CHECK_EQ((*c)[3], 0.5);
    const std::uint16_t halfNan[1] = {0x7e00}, halfDenormal[1] = {0x0001};
    CHECK(!ClearColorForTexel(Vk::FORMAT_R16_SFLOAT, Texel(halfNan, 2)));
    CHECK(!ClearColorForTexel(Vk::FORMAT_R16_SFLOAT, Texel(halfDenormal, 2)));
    const float f[2] = {0.25f, -3.5f};
    c = ClearColorForTexel(Vk::FORMAT_R32G32_SFLOAT, Texel(f, 8));
    CHECK_EQ((*c)[1], -3.5);
    CHECK_EQ((*c)[2], 0.0);
    CHECK_EQ((*c)[3], 1.0);  // missing alpha
    const std::uint32_t u[1] = {0xffffffffu};
    c = ClearColorForTexel(Vk::FORMAT_R32_UINT, Texel(u, 4));
    CHECK_EQ((*c)[0], 4294967295.0);
    const std::int8_t sn[2] = {-127, -128};
    CHECK(!ClearColorForTexel(Vk::FORMAT_R8G8_SNORM, Texel(sn, 2)));  // -128 is not a clear colour
    c = ClearColorForTexel(Vk::FORMAT_R8_SNORM, Texel(sn, 1));
    CHECK_EQ((*c)[0], -1.0);
    // A2B10G10R10: R in the low bits; A2R10G10B10: B in the low bits.
    const std::uint32_t packed = 1023u | (512u << 10) | (0u << 20) | (2u << 30);
    c = ClearColorForTexel(Vk::FORMAT_A2B10G10R10_UNORM_PACK32, Texel(&packed, 4));
    CHECK_EQ((*c)[0], 1.0);
    CHECK_EQ((*c)[1], 512.0 / 1023.0);
    CHECK_EQ((*c)[3], 2.0 / 3.0);
    c = ClearColorForTexel(Vk::FORMAT_A2R10G10B10_UNORM_PACK32, Texel(&packed, 4));
    CHECK_EQ((*c)[2], 1.0);
    CHECK_EQ((*c)[0], 0.0);
    // B10G11R11: r = 1.0 (exp 15, mantissa 0), g = 2.0 (exp 16), b = 0.5 (exp 14).
    const std::uint32_t rg11b10 = (15u << 6) | (16u << 17) | (14u << 27);
    c = ClearColorForTexel(Vk::FORMAT_B10G11R11_UFLOAT_PACK32, Texel(&rg11b10, 4));
    CHECK(c.has_value());
    CHECK_EQ((*c)[0], 1.0);
    CHECK_EQ((*c)[1], 2.0);
    CHECK_EQ((*c)[2], 0.5);
    c = ClearColorForTexel(Vk::FORMAT_R8G8B8A8_SRGB, Texel(rgba8, 4));
    CHECK(c.has_value());
    CHECK((*c)[0] < 0.001 && (*c)[1] > 0.2 && (*c)[2] > 0.9);
    CHECK(!ClearColorForTexel(Vk::FORMAT_R5G6B5_UNORM_PACK16, Texel(rgba8, 2)));
}

TEST(render_targets_fast_clear_becomes_clear_load_then_load) {
    auto in = Input();
    auto& c = in.colors[0];
    c.cmaskAddress = 0x7000;
    c.cmaskBytes = 256;
    c.contents = TargetContents::FastCleared;
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    c.vkFormat = Vk::FORMAT_R32G32B32A32_SFLOAT;
    c.clearTexel = Texel(red, 16);
    auto plan = PlanRenderTargets(in, PlanFor(in));
    CHECK(plan.colors[0]->clear.has_value());
    CHECK_EQ(plan.colors[0]->clear->color[0], 1.0);
    CHECK_EQ(plan.expand.size(), 1u);
    CHECK_EQ(plan.expand[0].cmaskAddress, 0x7000ull);
    CHECK_EQ(plan.expand[0].cmaskBytes, 256ull);

    const std::array<std::uint64_t, 10> handles{5, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    EncoderPolicy policy;
    const auto key = MakeRenderPassKey(plan, handles);
    for (const auto& [handle, value] : PlannedClears(plan, handles)) policy.NoteClear(handle, value);
    auto step = policy.Draw(key, {});
    CHECK(step.begin == EncoderKind::Render);
    auto desc = DescribeRenderPass(key, step);
    CHECK(desc.colors[0].used);
    CHECK_EQ(desc.colors[0].texture, 5ull);
    CHECK_EQ(desc.colors[0].load, Mtl::LoadActionClear);
    CHECK_EQ(desc.colors[0].store, Mtl::StoreActionStore);
    CHECK_EQ(desc.colors[0].clearColor[0], 1.0);
    CHECK_EQ(desc.colors[0].clearColor[1], 0.0);
    CHECK(!desc.colors[1].used);
    CHECK_EQ(desc.defaultRasterSampleCount, 0u);

    // The device marked the metadata expanded: the next draw reads Stored, same key, same encoder.
    c.contents = TargetContents::Stored;
    plan = PlanRenderTargets(in, PlanFor(in));
    CHECK(PlannedClears(plan, handles).empty());
    CHECK(MakeRenderPassKey(plan, handles) == key);
    step = policy.Draw(MakeRenderPassKey(plan, handles), {});
    CHECK(step.begin == EncoderKind::None);
    CHECK(!step.endCurrent);
    CHECK_THROWS(DescribeRenderPass(key, step));  // no encoder begins: nothing to describe

    // A changed target (another texture in slot 0) ends the pass; the new pass loads.
    step = policy.Draw(MakeRenderPassKey(plan, {6, 0, 0, 0, 0, 0, 0, 0, 0, 0}), {});
    CHECK(step.endCurrent);
    CHECK(step.begin == EncoderKind::Render);
    desc = DescribeRenderPass(MakeRenderPassKey(plan, {6, 0, 0, 0, 0, 0, 0, 0, 0, 0}), step);
    CHECK_EQ(desc.colors[0].load, Mtl::LoadActionLoad);
    // So does another subresource of the same texture (mip level).
    auto other = MakeRenderPassKey(plan, {6, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    other.colors[0].level = 1;
    step = policy.Draw(other, {});
    CHECK(step.begin == EncoderKind::Render);
}

TEST(render_targets_depth_stencil_separate_and_packed) {
    auto in = Input();
    in.depth = DepthTargetInput{};
    auto& d = *in.depth;
    d.address = 0x8000000;
    d.stencilAddress = 0x9000000;
    d.width = 1920;
    d.height = 1080;
    d.vkFormat = Vk::FORMAT_D32_SFLOAT;
    d.clearDepth = 0.0f;  // reversed Z
    d.clearStencil = 0x80;
    d.htileAddress = 0xa000;
    d.depthCleared = true;
    auto plan = PlanRenderTargets(in, PlanFor(in));
    CHECK(plan.depth.has_value() && plan.stencil.has_value());
    CHECK(!plan.packedDepthStencil);
    CHECK_EQ(plan.depth->target.format, Mtl::PixelFormatDepth32Float);
    CHECK_EQ(plan.stencil->target.format, Mtl::PixelFormatStencil8);
    CHECK_EQ(plan.depth->target.guestAddress, 0x8000000ull);
    CHECK_EQ(plan.stencil->target.guestAddress, 0x9000000ull);
    CHECK(plan.depth->clear.has_value());
    CHECK(!plan.stencil->clear.has_value());

    std::array<std::uint64_t, 10> handles{1, 0, 0, 0, 0, 0, 0, 0, 2, 3};
    EncoderPolicy policy;
    auto key = MakeRenderPassKey(plan, handles);
    CHECK_EQ(key.depth.texture, 2ull);
    CHECK_EQ(key.stencil.texture, 3ull);
    for (const auto& [h, v] : PlannedClears(plan, handles)) policy.NoteClear(h, v);
    auto step = policy.Draw(key, {});
    auto desc = DescribeRenderPass(key, step);
    CHECK(desc.depth.used && desc.stencil.used);
    CHECK_EQ(desc.depth.load, Mtl::LoadActionClear);
    CHECK_EQ(desc.depth.clearDepth, 0.0);
    CHECK_EQ(desc.stencil.load, Mtl::LoadActionLoad);
    CHECK_EQ(desc.depth.store, Mtl::StoreActionStore);
    CHECK_EQ(desc.stencil.store, Mtl::StoreActionStore);

    // Packed fallback (GX-VERIFY-SEPARATE-STENCIL failed): one texture, both aspects.
    d.stencilCleared = true;
    plan = PlanRenderTargets(in, PlanFor(in, true));
    CHECK(plan.packedDepthStencil);
    CHECK_EQ(plan.depth->target.format, Mtl::PixelFormatDepth32Float_Stencil8);
    handles = {1, 0, 0, 0, 0, 0, 0, 0, 4, 0};
    key = MakeRenderPassKey(plan, handles);
    CHECK_EQ(key.stencil.texture, 4ull);
    const auto clears = PlannedClears(plan, handles);
    CHECK_EQ(clears.size(), 1u);
    CHECK_EQ(clears[0].second.stencil, 0x80u);
    EncoderPolicy packedPolicy;
    for (const auto& [h, v] : clears) packedPolicy.NoteClear(h, v);
    step = packedPolicy.Draw(key, {});
    desc = DescribeRenderPass(key, step);
    CHECK_EQ(desc.depth.load, Mtl::LoadActionClear);
    CHECK_EQ(desc.stencil.load, Mtl::LoadActionClear);
    CHECK_EQ(desc.stencil.clearStencil, 0x80u);
    d.stencilCleared = false;  // one aspect of a packed texture: refused
    plan = PlanRenderTargets(in, PlanFor(in, true));
    CHECK_EQ(std::string(ItemOf([&] { PlannedClears(plan, handles); })), std::string("GX-DEPTH-PACKED-CLEAR"));

    // Depth format disagreeing with the draw plan, and a clear value outside [0, 1].
    auto draw = PlanFor(in);
    draw.depthFormat.depthFormat = Mtl::PixelFormatDepth16Unorm;
    CHECK_THROWS(PlanRenderTargets(in, draw));
    d.clearDepth = 2.0f;
    CHECK_THROWS(PlanRenderTargets(in, PlanFor(in)));
}

TEST(render_targets_attachmentless_and_depth_only_passes) {
    RenderTargetInput in;
    in.renderWidth = 64;
    in.renderHeight = 64;
    auto plan = PlanRenderTargets(in, PlanFor(in));
    auto key = MakeRenderPassKey(plan, {});
    EncoderPolicy policy;
    auto step = policy.Draw(key, {});
    auto desc = DescribeRenderPass(key, step);
    CHECK_EQ(desc.defaultRasterSampleCount, 1u);  // no attachments: Metal needs the raster sample count
    CHECK_EQ(desc.width, 64u);

    in.depth = DepthTargetInput{};
    in.depth->address = 0x1000000;
    in.depth->width = 64;
    in.depth->height = 64;
    in.depth->vkFormat = Vk::FORMAT_D16_UNORM;
    plan = PlanRenderTargets(in, PlanFor(in));
    CHECK(plan.depth.has_value());
    CHECK(!plan.stencil.has_value());  // no stencil plane: no stencil attachment
    key = MakeRenderPassKey(plan, {0, 0, 0, 0, 0, 0, 0, 0, 9, 0});
    step = policy.Draw(key, {});
    CHECK(step.endCurrent);
    desc = DescribeRenderPass(key, step);
    CHECK(desc.depth.used);
    CHECK(!desc.stencil.used);
    CHECK_EQ(desc.defaultRasterSampleCount, 0u);
    // Depth target bound but the draw plan has none (and vice versa) is refused.
    auto draw = PlanFor(in);
    draw.depthFormat = {};
    CHECK_THROWS(PlanRenderTargets(in, draw));
}

TEST(render_targets_descriptor_rejects_inconsistent_steps) {
    auto in = Input();
    const auto plan = PlanRenderTargets(in, PlanFor(in));
    const auto key = MakeRenderPassKey(plan, {3, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    EncodeStep step;
    step.begin = EncoderKind::Render;
    CHECK_THROWS(DescribeRenderPass(key, step));  // colour 0 without actions
    step.actions[0] = AttachmentActions{Mtl::LoadActionClear, Mtl::StoreActionStore, std::nullopt};
    CHECK_THROWS(DescribeRenderPass(key, step));  // Clear without a value
    step.actions[0] = AttachmentActions{Mtl::LoadActionLoad, Mtl::StoreActionStore, std::nullopt};
    step.actions[1] = AttachmentActions{Mtl::LoadActionLoad, Mtl::StoreActionStore, std::nullopt};
    CHECK_THROWS(DescribeRenderPass(key, step));  // actions for an unbound slot
    step.actions[1].reset();
    const auto desc = DescribeRenderPass(key, step);
    CHECK_EQ(desc.colors[0].load, Mtl::LoadActionLoad);
    CHECK_EQ(desc.colors[0].clearColor[3], 1.0);  // MTLClearColor default left alone
}
