// SPDX-License-Identifier: GPL-2.0-only
#include "RenderTargets.hpp"
#include "Common.hpp"
#include "Formats.hpp"
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

namespace AgcDriver::Metal {

namespace {

using namespace Vk;

template <typename T>
T Load(const std::array<std::byte, 16>& texel, std::size_t offset) {
    T v;
    std::memcpy(&v, texel.data() + offset, sizeof(T));
    return v;
}

// Unsigned float with `mantissa` bits and a 5-bit exponent (bias 15): half without sign (11/10-bit
// floats of B10G11R11) or with the sign handled by the caller. nullopt for NaN and denormals.
std::optional<double> SmallFloat(std::uint32_t exponent, std::uint32_t mantissa, std::uint32_t mantissaBits, bool negative) {
    if (exponent == 31) {
        if (mantissa != 0) return std::nullopt;  // NaN: no exact payload through a clear
        return negative ? -INFINITY : INFINITY;
    }
    if (exponent == 0) {
        if (mantissa != 0) return std::nullopt;  // denormal: flush behaviour of the conversion is not specified
        return negative ? -0.0 : 0.0;
    }
    const double v = std::ldexp(1.0 + std::ldexp(static_cast<double>(mantissa), -static_cast<int>(mantissaBits)), static_cast<int>(exponent) - 15);
    return negative ? -v : v;
}
std::optional<double> Half(std::uint16_t h) { return SmallFloat(h >> 10 & 0x1fu, h & 0x3ffu, 10, (h & 0x8000u) != 0); }
std::optional<double> Float(std::uint32_t bits) {
    const auto exponent = bits >> 23 & 0xffu;
    const auto mantissa = bits & 0x7fffffu;
    if (exponent == 0xff && mantissa != 0) return std::nullopt;
    if (exponent == 0 && mantissa != 0) return std::nullopt;
    return static_cast<double>(std::bit_cast<float>(bits));
}

enum class Kind { Unorm, Snorm, Uint, Sint, Half, Float };

std::optional<double> Component(Kind kind, const std::array<std::byte, 16>& texel, std::uint32_t bytes, std::uint32_t index) {
    const std::size_t at = static_cast<std::size_t>(index) * bytes;
    switch (kind) {
        case Kind::Unorm:
            if (bytes == 1) return Load<std::uint8_t>(texel, at) / 255.0;
            return Load<std::uint16_t>(texel, at) / 65535.0;
        case Kind::Snorm:
            if (bytes == 1) {
                const auto v = Load<std::int8_t>(texel, at);
                if (v == -128) return std::nullopt;
                return v / 127.0;
            } else {
                const auto v = Load<std::int16_t>(texel, at);
                if (v == -32768) return std::nullopt;
                return v / 32767.0;
            }
        case Kind::Uint:
            if (bytes == 1) return Load<std::uint8_t>(texel, at);
            if (bytes == 2) return Load<std::uint16_t>(texel, at);
            return Load<std::uint32_t>(texel, at);
        case Kind::Sint:
            if (bytes == 1) return Load<std::int8_t>(texel, at);
            if (bytes == 2) return Load<std::int16_t>(texel, at);
            return Load<std::int32_t>(texel, at);
        case Kind::Half: return Half(Load<std::uint16_t>(texel, at));
        case Kind::Float: return Float(Load<std::uint32_t>(texel, at));
    }
    return std::nullopt;
}

struct Layout {
    Kind kind;
    std::uint32_t bytes;       // per component
    std::uint32_t components;
    bool bgra = false;         // memory order B, G, R, A
};
std::optional<Layout> LayoutOf(std::uint32_t vk) {
    switch (vk) {
        case FORMAT_R8_UNORM: return Layout{Kind::Unorm, 1, 1};
        case FORMAT_R8_SNORM: return Layout{Kind::Snorm, 1, 1};
        case FORMAT_R8_UINT: return Layout{Kind::Uint, 1, 1};
        case FORMAT_R8_SINT: return Layout{Kind::Sint, 1, 1};
        case FORMAT_R8G8_UNORM: return Layout{Kind::Unorm, 1, 2};
        case FORMAT_R8G8_SNORM: return Layout{Kind::Snorm, 1, 2};
        case FORMAT_R8G8_UINT: return Layout{Kind::Uint, 1, 2};
        case FORMAT_R8G8_SINT: return Layout{Kind::Sint, 1, 2};
        case FORMAT_R8G8B8A8_UNORM: return Layout{Kind::Unorm, 1, 4};
        case FORMAT_R8G8B8A8_SNORM: return Layout{Kind::Snorm, 1, 4};
        case FORMAT_R8G8B8A8_UINT: return Layout{Kind::Uint, 1, 4};
        case FORMAT_R8G8B8A8_SINT: return Layout{Kind::Sint, 1, 4};
        case FORMAT_B8G8R8A8_UNORM: return Layout{Kind::Unorm, 1, 4, true};
        case FORMAT_R16_UNORM: return Layout{Kind::Unorm, 2, 1};
        case FORMAT_R16_SNORM: return Layout{Kind::Snorm, 2, 1};
        case FORMAT_R16_UINT: return Layout{Kind::Uint, 2, 1};
        case FORMAT_R16_SINT: return Layout{Kind::Sint, 2, 1};
        case FORMAT_R16_SFLOAT: return Layout{Kind::Half, 2, 1};
        case FORMAT_R16G16_UNORM: return Layout{Kind::Unorm, 2, 2};
        case FORMAT_R16G16_SNORM: return Layout{Kind::Snorm, 2, 2};
        case FORMAT_R16G16_UINT: return Layout{Kind::Uint, 2, 2};
        case FORMAT_R16G16_SINT: return Layout{Kind::Sint, 2, 2};
        case FORMAT_R16G16_SFLOAT: return Layout{Kind::Half, 2, 2};
        case FORMAT_R16G16B16A16_UNORM: return Layout{Kind::Unorm, 2, 4};
        case FORMAT_R16G16B16A16_SNORM: return Layout{Kind::Snorm, 2, 4};
        case FORMAT_R16G16B16A16_UINT: return Layout{Kind::Uint, 2, 4};
        case FORMAT_R16G16B16A16_SINT: return Layout{Kind::Sint, 2, 4};
        case FORMAT_R16G16B16A16_SFLOAT: return Layout{Kind::Half, 2, 4};
        case FORMAT_R32_UINT: return Layout{Kind::Uint, 4, 1};
        case FORMAT_R32_SINT: return Layout{Kind::Sint, 4, 1};
        case FORMAT_R32_SFLOAT: return Layout{Kind::Float, 4, 1};
        case FORMAT_R32G32_UINT: return Layout{Kind::Uint, 4, 2};
        case FORMAT_R32G32_SINT: return Layout{Kind::Sint, 4, 2};
        case FORMAT_R32G32_SFLOAT: return Layout{Kind::Float, 4, 2};
        case FORMAT_R32G32B32A32_UINT: return Layout{Kind::Uint, 4, 4};
        case FORMAT_R32G32B32A32_SINT: return Layout{Kind::Sint, 4, 4};
        case FORMAT_R32G32B32A32_SFLOAT: return Layout{Kind::Float, 4, 4};
        default: return std::nullopt;
    }
}

std::uint32_t LevelExtent(std::uint32_t extent, std::uint32_t level) { return std::max(1u, extent >> level); }

}

std::optional<std::array<double, 4>> ClearColorForTexel(std::uint32_t vk, const std::array<std::byte, 16>& texel) {
    std::array<double, 4> out{0.0, 0.0, 0.0, 1.0};
    if (vk == FORMAT_R8G8B8A8_SRGB || vk == FORMAT_B8G8R8A8_SRGB) {
        const auto decode = [](std::uint8_t value) {
            const double encoded = static_cast<double>(value) / 255.0;
            return encoded <= 0.04045 ? encoded / 12.92 : std::pow((encoded + 0.055) / 1.055, 2.4);
        };
        const auto r = static_cast<std::uint8_t>(texel[0]);
        const auto g = static_cast<std::uint8_t>(texel[1]);
        const auto b = static_cast<std::uint8_t>(texel[2]);
        out[0] = decode(vk == FORMAT_B8G8R8A8_SRGB ? b : r);
        out[1] = decode(g);
        out[2] = decode(vk == FORMAT_B8G8R8A8_SRGB ? r : b);
        out[3] = static_cast<double>(static_cast<std::uint8_t>(texel[3])) / 255.0;
        return out;
    }
    // Packed 32-bit formats (Vulkan names from the most significant bit).
    if (vk == FORMAT_A2B10G10R10_UNORM_PACK32 || vk == FORMAT_A2R10G10B10_UNORM_PACK32 || vk == FORMAT_A2B10G10R10_UINT_PACK32) {
        const auto w = Load<std::uint32_t>(texel, 0);
        const double low = w & 0x3ffu, mid = w >> 10 & 0x3ffu, high = w >> 20 & 0x3ffu, a = w >> 30;
        const bool uint = vk == FORMAT_A2B10G10R10_UINT_PACK32;
        const double r = vk == FORMAT_A2R10G10B10_UNORM_PACK32 ? high : low;
        const double b = vk == FORMAT_A2R10G10B10_UNORM_PACK32 ? low : high;
        if (uint) return std::array<double, 4>{r, mid, b, a};
        return std::array<double, 4>{r / 1023.0, mid / 1023.0, b / 1023.0, a / 3.0};
    }
    if (vk == FORMAT_B10G11R11_UFLOAT_PACK32) {
        const auto w = Load<std::uint32_t>(texel, 0);
        const auto r = SmallFloat(w >> 6 & 0x1fu, w & 0x3fu, 6, false);
        const auto g = SmallFloat(w >> 17 & 0x1fu, w >> 11 & 0x3fu, 6, false);
        const auto b = SmallFloat(w >> 27 & 0x1fu, w >> 22 & 0x1fu, 5, false);
        if (!r || !g || !b) return std::nullopt;
        return std::array<double, 4>{*r, *g, *b, 1.0};
    }
    const auto layout = LayoutOf(vk);
    if (!layout) return std::nullopt;
    for (std::uint32_t i = 0; i < layout->components; ++i) {
        const auto v = Component(layout->kind, texel, layout->bytes, i);
        if (!v) return std::nullopt;
        out[i] = *v;
    }
    if (layout->bgra) std::swap(out[0], out[2]);
    return out;
}

RenderTargetPlan PlanRenderTargets(const RenderTargetInput& in, const DrawPlan& draw) {
    Require(in.renderWidth != 0 && in.renderHeight != 0 && in.renderLayers != 0, "framebuffer extent is empty");
    if (in.samples != 1) throw NotImplemented("GX-MSAA", "multisampled render targets (" + std::to_string(in.samples) + " samples; MultisampleTarget images and StoreAndMultisampleResolve)");
    // GX-RT-LAYERED: AnyPS5 State.cpp renders layered only into 3D colour targets (CB slice range of a
    // volume, every target with the same layer count, no depth target) through a 2D-array view of the
    // depth slices (Texture.cpp AttachmentView). On Metal the 3D texture itself is the attachment and the
    // pass renders renderTargetArrayLength = layers depth planes, selected per primitive by the
    // [[render_target_array_index]] the mesh/vertex stage exports (the layer export). Base plane 0 only:
    // a layered pass over planes [s, s+n) with s != 0 is refused (no 3D->2D-array views in Metal).
    if (in.renderLayers != 1 && in.depth) throw MetalBackendError("layered rendering with a depth target (AnyPS5 refuses it too)");
    Require(draw.sampleCount == in.samples && draw.renderWidth == in.renderWidth && draw.renderHeight == in.renderHeight, "render targets do not match the draw plan's framebuffer");

    RenderTargetPlan plan;
    plan.width = in.renderWidth;
    plan.height = in.renderHeight;
    plan.layers = in.renderLayers;
    plan.samples = in.samples;

    for (const auto& c : in.colors) {
        Require(c.exportIndex < MaxColorAttachments, "color export index exceeds the attachment limit");
        Require(!plan.colors[c.exportIndex], "two color targets share one export slot");
        if (c.samples != 1) throw NotImplemented("GX-MSAA", "multisampled color target");
        if (c.proxied) throw NotImplemented("GX-RT-PROXY", "color target VkFormat " + std::to_string(c.vkFormat) + " uses an AnyPS5 attachment proxy (red-only proxy view of the resident image)");
        // APS5_MIPTAIL_RT=1 (gfx-bugs, EXPERIMENTAL, default off): plan a draw into a packed mip tail like an
        // ordinary mip. GuestImage.cpp already plans surfaceRetiles for every level of a surface including the
        // tail (the detile/retile kernels carry tail/tailX/tailY), so the batch-end write-back can place the
        // level. The draws that this stops dropping are the 5 sRGB probe-chain draws per frame (vs 0d562e10c7b2e53f
        // / ps 294a04b4ddb16ecc into 0x80b30f0000 and 0x807cfb0000, 64x64..2x2).
        static const bool allowTail = [] {
            const char* v = std::getenv("APS5_MIPTAIL_RT");
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        }();
        if (c.mipTail && !allowTail) throw NotImplemented("GX-RT-MIPTAIL", "rendering into a packed mip tail (host level must be written back into the tail's packed layout)");
        Require(c.layers != 0, "color target without layers");
        if (c.layers != in.renderLayers) throw MetalBackendError("color target layer count " + std::to_string(c.layers) + " differs from the framebuffer's " + std::to_string(in.renderLayers) + " (AnyPS5 refuses it too)");
        if (c.layers != 1) {
            if (c.depth <= 1) throw NotImplemented("GX-RT-LAYERED", "layered rendering into a 2D or 2D-array color target (" + std::to_string(c.layers) + " layers; AnyPS5 renders layered only into 3D targets)");
            if (c.mip != 0) throw NotImplemented("GX-RT-LAYERED", "layered rendering into mip " + std::to_string(c.mip) + " of a 3D color target");
            if (c.depthSlice != 0) throw NotImplemented("GX-RT-LAYERED", "layered rendering into depth planes [" + std::to_string(c.depthSlice) + ", " + std::to_string(c.depthSlice + c.layers) + ") of a 3D color target (base plane must be 0 on Metal)");
            Require(c.depthSlice + c.layers <= c.depth, "layered color target planes outside its 3D surface");
        }
        const auto info = MapFormat(c.vkFormat);
        if (!info) throw MetalBackendError("color target format: " + FormatGapReason(c.vkFormat));
        Require(!info->compressed && !info->depth && !info->stencil, "a block-compressed or depth format cannot be a color attachment");
        if (!info->colorRenderable) throw NotImplemented("GX-RT-PROXY", "color target VkFormat " + std::to_string(c.vkFormat) + " is not colour-renderable on Metal (needs a proxy attachment)");
        Require(draw.colorFormats[c.exportIndex] == static_cast<std::uint32_t>(info->format), "color target format differs from the pipeline's attachment format");
        Require(c.width != 0 && c.height != 0, "color target extent is empty");

        AttachmentPlan a;
        HostTargetDesc& t = a.target;
        t.format = info->format;
        t.samples = 1;
        t.mipCount = std::max(1u, c.mipCount);
        Require(c.mip < t.mipCount, "color target mip outside its surface");
        t.width = c.surfaceWidth != 0 ? c.surfaceWidth : c.width;
        t.height = c.surfaceHeight != 0 ? c.surfaceHeight : c.height;
        Require(LevelExtent(t.width, c.mip) == c.width && LevelExtent(t.height, c.mip) == c.height, "color target extent differs from its surface level");
        t.guestAddress = c.surfaceAddress != 0 ? c.surfaceAddress : c.address;
        a.level = c.mip;
        if (c.arrayLastSlice != 0) {
            // Draw.cpp: a slice of a 2D array target renders into the resident array image.
            Require(c.depth == 1, "a color target cannot be both a 3D and an array surface");
            Require(c.dccAddress == 0 && c.cmaskAddress == 0, "a slice of a 2D array color target with DCC, CMASK or an attachment proxy has no resident array image");
            Require(c.arraySlice <= c.arrayLastSlice, "color target slice outside its array");
            t.type = Mtl::TextureType2DArray;
            t.arrayLength = c.arrayLastSlice + 1;
            t.guestAddress = c.arrayAddress;
            a.slice = c.arraySlice;
        } else if (c.depth > 1) {
            Require(c.depthSlice < LevelExtent(c.depth, c.mip), "color target depth slice outside its 3D level");
            t.type = Mtl::TextureType3D;
            t.depth = c.depth;
            a.depthPlane = c.depthSlice;
        } else {
            Require(c.arraySlice == 0 && c.depthSlice == 0, "a slice of a single-layer color target");
        }
        Require(t.guestAddress != 0, "color target without a guest surface");
        // Metal: renderTargetWidth/Height may not exceed the smallest attachment.
        Require(c.width >= in.renderWidth && c.height >= in.renderHeight, "color target is smaller than the render area");

        switch (c.contents) {
            case TargetContents::Stored: break;
            case TargetContents::FastCleared: {
                const auto colour = ClearColorForTexel(c.vkFormat, c.clearTexel);
                if (!colour) throw NotImplemented("GX-RT-CLEAR-FORMAT", "fast clear of VkFormat " + std::to_string(c.vkFormat) + " has no exact Metal clear colour (sRGB, snorm minimum, NaN/denormal float or packed format)");
                ClearValue v;
                v.color = *colour;
                a.clear = v;
                Require(c.cmaskAddress != 0 || c.dccAddress != 0, "a fast-cleared color target without CMASK or DCC metadata");
                plan.expand.push_back({c.exportIndex, c.cmaskAddress, c.cmaskBytes, c.dccAddress, c.dccKeyBytes});
                break;
            }
            case TargetContents::PartlyCleared: throw NotImplemented("GX-RT-CMASK-PARTIAL", "a color target whose CMASK clears only some tiles (per-tile clear before the pass)");
            case TargetContents::Compressed: throw NotImplemented("GX-DCC-PASS", "a color target with compressed (non-uniform) DCC keys");
        }
        plan.colors[c.exportIndex] = a;
    }
    for (std::size_t slot = 0; slot < MaxColorAttachments; ++slot)
        Require((draw.colorFormats[slot] != 0) == plan.colors[slot].has_value(), "the pipeline's color attachments differ from the bound color targets");

    if (in.depth) {
        const auto& d = *in.depth;
        if (d.samples != 1) throw NotImplemented("GX-MSAA", "multisampled depth target");
        // The draw plan chose the mapping (separate planes by default, packed only as the GX-VERIFY-SEPARATE-STENCIL
        // fallback); the targets follow it.
        const auto host = MapDepthFormat(d.vkFormat, d.stencilAddress != 0, !draw.depthFormat.packed);
        if (host.widened) throw NotImplemented("GX-DEPTH-WIDENED", "24-bit depth target widened to Depth32Float (upload/write-back conversion)");
        Require(host.depthFormat == draw.depthFormat.depthFormat && host.stencilFormat == draw.depthFormat.stencilFormat && host.packed == draw.depthFormat.packed, "depth target format differs from the draw plan's depth format");
        Require(d.width >= in.renderWidth && d.height >= in.renderHeight, "depth target is smaller than the render area");
        Require(std::isfinite(d.clearDepth) && d.clearDepth >= 0.0f && d.clearDepth <= 1.0f, "depth clear value outside [0, 1] requires VK_EXT_depth_range_unrestricted");
        const auto make = [&](std::uint64_t address, Mtl::PixelFormat format) {
            AttachmentPlan a;
            a.target.guestAddress = address;
            a.target.format = format;
            a.target.width = d.width;
            a.target.height = d.height;
            Require(address != 0, "depth/stencil attachment without a guest plane");
            return a;
        };
        ClearValue clear;
        clear.depth = d.clearDepth;
        clear.stencil = d.clearStencil;
        if (host.packed) {
            Require(host.depthFormat != Mtl::PixelFormatInvalid, "packed depth/stencil without depth");
            plan.packedDepthStencil = true;
            plan.depth = make(d.address, host.depthFormat);
            plan.stencil = plan.depth;
            // One texture carrying both aspects; Metal still takes one load action per attachment.
            if (d.depthCleared) plan.depth->clear = clear;
            if (d.stencilCleared) plan.stencil->clear = clear;
        } else {
            if (host.depthFormat != Mtl::PixelFormatInvalid) {
                plan.depth = make(d.address, host.depthFormat);
                if (d.depthCleared) plan.depth->clear = clear;
            }
            if (host.stencilFormat != Mtl::PixelFormatInvalid) {
                plan.stencil = make(d.stencilAddress != 0 ? d.stencilAddress : d.address, host.stencilFormat);
                if (d.stencilCleared) plan.stencil->clear = clear;
            }
        }
        Require(!d.depthCleared || plan.depth, "HTILE depth clear without a depth plane");
        Require(!d.stencilCleared || plan.stencil, "HTILE stencil clear without a stencil plane");
        Require(!(d.depthCleared || d.stencilCleared) || d.htileAddress != 0, "a cleared depth target without HTILE");
    } else {
        Require(draw.depthFormat.depthFormat == Mtl::PixelFormatInvalid && draw.depthFormat.stencilFormat == Mtl::PixelFormatInvalid, "the draw plan has a depth format but no depth target is bound");
    }
    return plan;
}

RenderPassKey MakeRenderPassKey(const RenderTargetPlan& plan, const std::array<std::uint64_t, 10>& handles) {
    RenderPassKey key;
    const auto ref = [&](const AttachmentPlan& a, std::uint64_t handle) {
        Require(handle != 0, "a planned attachment without a host texture");
        AttachmentRef r;
        r.texture = handle;
        r.level = a.level;
        r.slice = a.slice;
        r.depthPlane = a.depthPlane;
        return r;
    };
    for (std::size_t slot = 0; slot < MaxColorAttachments; ++slot)
        if (plan.colors[slot]) key.colors[slot] = ref(*plan.colors[slot], handles[slot]);
    if (plan.depth) key.depth = ref(*plan.depth, handles[8]);
    if (plan.stencil) key.stencil = ref(*plan.stencil, plan.packedDepthStencil ? handles[8] : handles[9]);
    // Two attachments in one texture subresource would make the pass undefined (Metal validation error).
    for (std::size_t i = 0; i < MaxColorAttachments; ++i)
        for (std::size_t j = i + 1; j < MaxColorAttachments; ++j)
            Require(key.colors[i].texture == 0 || !(key.colors[i] == key.colors[j]), "two color slots render into the same texture subresource");
    key.width = plan.width;
    key.height = plan.height;
    key.layers = plan.layers;
    key.samples = plan.samples;
    return key;
}

std::vector<std::pair<std::uint64_t, ClearValue>> PlannedClears(const RenderTargetPlan& plan, const std::array<std::uint64_t, 10>& handles) {
    std::vector<std::pair<std::uint64_t, ClearValue>> out;
    for (std::size_t slot = 0; slot < MaxColorAttachments; ++slot)
        if (plan.colors[slot] && plan.colors[slot]->clear) out.emplace_back(handles[slot], *plan.colors[slot]->clear);
    if (plan.packedDepthStencil) {
        // EncoderPolicy keys clears by texture: one texture carries both aspects, so a clear of one aspect
        // alone cannot be expressed through it (the other aspect would be cleared too).
        const bool d = plan.depth && plan.depth->clear, s = plan.stencil && plan.stencil->clear;
        if (d != s) throw NotImplemented("GX-DEPTH-PACKED-CLEAR", "a clear of one aspect of a packed depth/stencil texture");
        if (d) out.emplace_back(handles[8], *plan.depth->clear);
        return out;
    }
    if (plan.depth && plan.depth->clear) out.emplace_back(handles[8], *plan.depth->clear);
    if (plan.stencil && plan.stencil->clear) out.emplace_back(handles[9], *plan.stencil->clear);
    return out;
}

RenderPassDescriptorPlan DescribeRenderPass(const RenderPassKey& key, const EncodeStep& step) {
    Require(step.begin == EncoderKind::Render, "a render pass descriptor for a step that begins no render encoder");
    RenderPassDescriptorPlan out;
    const auto fill = [&](PassAttachmentDescriptor& d, const AttachmentRef& a, const std::optional<AttachmentActions>& act) {
        Require(act.has_value() == (a.texture != 0), "render pass attachment actions do not match the pass key");
        if (a.texture == 0) return;
        d.used = true;
        d.texture = a.texture;
        d.level = a.level;
        d.slice = a.slice;
        d.depthPlane = a.depthPlane;
        d.load = act->load;
        d.store = act->store;
        d.resolveTexture = a.resolve;
        Require(act->clear.has_value() == (act->load == Mtl::LoadActionClear), "a clear load action without its clear value");
        if (act->clear) {
            d.clearColor = act->clear->color;
            d.clearDepth = act->clear->depth;
            d.clearStencil = act->clear->stencil;
        }
        Require(a.resolve == 0 || act->store == Mtl::StoreActionStoreAndMultisampleResolve || act->store == Mtl::StoreActionMultisampleResolve, "a resolve target without a resolving store action");
    };
    for (std::size_t i = 0; i < MaxColorAttachments; ++i) fill(out.colors[i], key.colors[i], step.actions[i]);
    fill(out.depth, key.depth, step.actions[8]);
    fill(out.stencil, key.stencil, step.actions[9]);
    out.width = key.width;
    out.height = key.height;
    out.arrayLength = key.layers;
    bool any = out.depth.used || out.stencil.used;
    for (const auto& c : out.colors) any = any || c.used;
    if (!any) out.defaultRasterSampleCount = key.samples;
    return out;
}

}
