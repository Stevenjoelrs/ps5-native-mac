// Render-target binding (GX-DRAW, sub-item GX-DRAW-RT): the CB/DB targets of a draw (AnyPS5
// Graphics::ColorTarget / DepthTarget as DecodeState produced them, Draw.cpp target bindings and
// Pipeline::Begin, rev 7181fe9) -> the host attachments of a Metal render pass, the RenderPassKey that
// decides pass reuse (EncoderPolicy), and the API-neutral image of the MTLRenderPassDescriptor the device
// fills (METAL_DESIGN §5.1, §5.2, §6.3).
// SPDX-License-Identifier: GPL-2.0-only
//
// What the plan decides:
//  - per colour slot (the fragment export index, as AnyPS5's colorSlots): the host surface the attachment
//    lives in (guest surface base, MTLPixelFormat, texture type, level-0 extent, mips, array length or 3D
//    depth) and the subresource the pass renders (level = CB mip, slice = array slice, depthPlane = 3D
//    slice). The host format must be the one the pipeline was planned with (DrawPlan::colorFormats);
//  - the depth and stencil attachments of the DB target: separate Depth16Unorm/Depth32Float + Stencil8
//    attachments over the guest's separate Z and stencil planes (METAL_DESIGN §6.3, review G-0), or one
//    packed texture in the fallback mapping;
//  - load intents: Load by default (AnyPS5 loads and stores every attachment); a guest fast clear (CMASK
//    cleared / uniform DCC clear keys, HTILE cleared) becomes a Clear load action with the exact clear value,
//    and the metadata the device must mark expanded in record order so the clear is applied once;
//  - store: always Store (MSAA resolves are GX-MSAA).
// The device reads the metadata (CMASK/DCC keys after their writers, ColorMetadata.hpp) and provides the
// host textures; it never chooses an action itself. State the binding does not express yet throws
// NotImplemented naming its tracker item; state AnyPS5 also refuses throws MetalBackendError. Nothing falls back.
#ifndef ANYPS5_GFX_METAL_CORE_RENDERTARGETS_HPP
#define ANYPS5_GFX_METAL_CORE_RENDERTARGETS_HPP

#include "ApiValues.hpp"
#include "DrawState.hpp"
#include "EncoderPolicy.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace AgcDriver::Metal {

// What the guest metadata of a colour target says its texels are (the device's reading of CMASK via
// ReadCmask and of the DCC keys via ClassifyDccKeys, after waiting for their writers).
enum class TargetContents : std::uint8_t {
    Stored,        // CMASK expanded / no CMASK, DCC keys uncompressed / no DCC: the stored texels
    FastCleared,   // the whole surface reads as `clearTexel` (CMASK cleared, or uniform DCC clear keys)
    PartlyCleared, // CMASK: some 8x8 tiles cleared, the rest stored
    Compressed     // DCC keys mixed / compressed (not a uniform clear)
};

// One Graphics::ColorTarget (fields copied by the device) plus its metadata reading.
struct ColorTargetInput {
    std::uint64_t address = 0;          // ColorTarget::address (the rendered level/slice)
    std::uint32_t width = 0, height = 0;  // ColorTarget::extent
    std::uint32_t vkFormat = 0;
    std::uint32_t elementBytes = 4;
    std::uint32_t exportIndex = 0;
    std::uint64_t surfaceAddress = 0;   // 0: the target is its own surface (address)
    std::uint32_t surfaceWidth = 0, surfaceHeight = 0;  // level-0 extent of the surface (0: extent)
    std::uint32_t mipCount = 1, mip = 0;
    bool mipTail = false;
    std::uint32_t depth = 1, depthSlice = 0;            // 3D surface
    std::uint64_t arrayAddress = 0;
    std::uint32_t arrayLastSlice = 0, arraySlice = 0;   // 2D array surface (arrayLastSlice != 0)
    std::uint32_t layers = 1;
    std::uint32_t samples = 1;
    bool proxied = false;               // AnyPS5 AttachmentProxyFormat != UNDEFINED
    std::uint64_t cmaskAddress = 0;
    std::uint64_t cmaskBytes = 0;
    std::uint64_t dccAddress = 0;
    std::uint64_t dccKeyBytes = 0;      // ColorTargetKeyCount over the target
    TargetContents contents = TargetContents::Stored;
    std::array<std::byte, 16> clearTexel{};  // FastCleared: ClearTexel(...) of the target, memory order
};

// One Graphics::DepthTarget plus its HTILE reading.
struct DepthTargetInput {
    std::uint64_t address = 0;          // Z plane (0 with a stencil-only S8 target)
    std::uint64_t stencilAddress = 0;   // stencil plane, 0 = none
    std::uint32_t width = 0, height = 0;
    std::uint32_t vkFormat = 0;
    std::uint32_t samples = 1;
    float clearDepth = 1.0f;            // DB_DEPTH_CLEAR
    std::uint8_t clearStencil = 0;      // DB_STENCIL_CLEAR
    std::uint64_t htileAddress = 0;
    bool depthCleared = false;          // HTILE says the Z plane is cleared
    bool stencilCleared = false;        // HTILE (htileStencil) says the stencil plane is cleared
};

struct RenderTargetInput {
    std::vector<ColorTargetInput> colors;   // Graphics::State::colors, in order
    std::optional<DepthTargetInput> depth;  // Graphics::State::depth
    std::uint32_t renderWidth = 0, renderHeight = 0, renderLayers = 1;  // State::renderExtent/renderLayers
    std::uint32_t samples = 1;
};

// The host texture an attachment lives in. Two attachments with equal descriptors are the same surface.
struct HostTargetDesc {
    std::uint64_t guestAddress = 0;     // guest surface base (identity of the host copy)
    Mtl::TextureType type = Mtl::TextureType2D;
    Mtl::PixelFormat format = Mtl::PixelFormatInvalid;
    std::uint32_t width = 0, height = 0, depth = 1, mipCount = 1, arrayLength = 1;
    std::uint32_t samples = 1;
    bool operator==(const HostTargetDesc&) const = default;
};

struct AttachmentPlan {
    HostTargetDesc target;
    std::uint32_t level = 0, slice = 0, depthPlane = 0;
    std::optional<ClearValue> clear;    // the pass that begins with this attachment clears it
};

// Metadata the device marks expanded (CMASK bytes to 0xff) / uncompressed (DCC keys to 0xff), recorded
// before the pass that applies the clear, so later draws read Stored and keep the pass (AnyPS5
// materializeCmaskClear / MarkDccUncompressed). The host texture is authoritative from then on.
struct MetadataExpand {
    std::uint32_t slot = 0;
    std::uint64_t cmaskAddress = 0, cmaskBytes = 0;
    std::uint64_t dccAddress = 0, dccKeyBytes = 0;
};

struct RenderTargetPlan {
    std::array<std::optional<AttachmentPlan>, MaxColorAttachments> colors{};  // by export slot
    std::optional<AttachmentPlan> depth;
    std::optional<AttachmentPlan> stencil;
    bool packedDepthStencil = false;    // depth and stencil are one texture (fallback mapping)
    std::vector<MetadataExpand> expand;
    std::uint32_t width = 0, height = 0, layers = 1, samples = 1;
};

// Exact Metal clear colour for one texel of `vkFormat` (memory order bytes): unorm v/(2^n-1), snorm
// v/(2^(n-1)-1), integers as integers, half/float/11-10-bit floats as their value; missing components 0,
// alpha 1. nullopt when no clear colour reproduces the texel bit-exactly after Metal's conversion: sRGB
// (the clear colour is linear and re-encoded), snorm minimum (-1.0 converts to -(2^(n-1)-1)), NaN and
// denormal floats, packed 16-bit, shared-exponent and depth formats.
std::optional<std::array<double, 4>> ClearColorForTexel(std::uint32_t vkFormat, const std::array<std::byte, 16>& texel);

// `draw`: the DrawPlan of the same draw (colorFormats / depthFormat must agree). Throws NotImplemented:
// GX-MSAA (samples > 1), GX-RT-LAYERED (layered rendering), GX-RT-MIPTAIL (packed mip tail), GX-RT-PROXY
// (AnyPS5 attachment proxy / format not colour-renderable on Metal), GX-RT-CLEAR-FORMAT (fast clear with no
// exact clear colour), GX-RT-CMASK-PARTIAL (partly cleared CMASK), GX-DCC-PASS (compressed DCC contents),
// GX-DEPTH-WIDENED (24-bit depth widened on the host); MetalBackendError for targets AnyPS5 refuses too.
RenderTargetPlan PlanRenderTargets(const RenderTargetInput& input, const DrawPlan& draw);

// Host texture handles of the plan's attachments: [0..7] colour by slot, [8] depth, [9] stencil (the
// depth handle again when packed). Every planned attachment needs a non-zero handle.
RenderPassKey MakeRenderPassKey(const RenderTargetPlan& plan, const std::array<std::uint64_t, 10>& handles);

// The clears of the plan as EncoderPolicy::NoteClear calls: (handle, value), depth and stencil merged
// into one value when packed. Note them before the draw's EncoderPolicy::Draw.
std::vector<std::pair<std::uint64_t, ClearValue>> PlannedClears(const RenderTargetPlan& plan, const std::array<std::uint64_t, 10>& handles);

// API-neutral MTLRenderPassDescriptor. `texture` values are handles; the device resolves them.
struct PassAttachmentDescriptor {
    bool used = false;
    std::uint64_t texture = 0;
    std::uint32_t level = 0, slice = 0, depthPlane = 0;
    Mtl::LoadAction load = Mtl::LoadActionLoad;
    Mtl::StoreAction store = Mtl::StoreActionStore;
    std::array<double, 4> clearColor{0.0, 0.0, 0.0, 1.0};  // MTLClearColor default
    double clearDepth = 1.0;
    std::uint32_t clearStencil = 0;
    std::uint64_t resolveTexture = 0;
};
struct RenderPassDescriptorPlan {
    std::array<PassAttachmentDescriptor, MaxColorAttachments> colors{};
    PassAttachmentDescriptor depth, stencil;
    std::uint32_t width = 0, height = 0, arrayLength = 1;
    std::uint32_t defaultRasterSampleCount = 0;  // set only for a pass without attachments (0: leave)
};
// The descriptor of the render encoder `step` begins for `key` (step.begin == Render). An attachment is
// used exactly when the key names a texture for it, and every used attachment has its actions.
RenderPassDescriptorPlan DescribeRenderPass(const RenderPassKey& key, const EncodeStep& step);

}

#endif
