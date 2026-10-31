// SPDX-License-Identifier: GPL-2.0-only
#include "DrawState.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <string>

namespace AgcDriver::Metal {

namespace {

bool TriangleClass(const TopologyMapping& t) { return t.topologyClass == Mtl::PrimitiveTopologyClassTriangle; }

BlendInput ToBlendInput(const VkBlendState& b, std::uint32_t writeMask) {
    BlendInput in;
    in.enable = b.enable;
    in.srcColor = b.srcColor;
    in.dstColor = b.dstColor;
    in.colorOp = b.colorOp;
    in.srcAlpha = b.srcAlpha;
    in.dstAlpha = b.dstAlpha;
    in.alphaOp = b.alphaOp;
    in.writeMask = writeMask;
    return in;
}

bool KeepsStencil(const StencilFaceState& face) {
    return face.writeMask == 0 || (face.failOp == Vk::STENCIL_OP_KEEP && face.passOp == Vk::STENCIL_OP_KEEP && face.depthFailOp == Vk::STENCIL_OP_KEEP);
}

std::uint32_t ReadIndex(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t i) {
    if (indexBytes == 2) {
        std::uint16_t v;
        std::memcpy(&v, indices + static_cast<std::size_t>(i) * 2, 2);
        return v;
    }
    std::uint32_t v;
    std::memcpy(&v, indices + static_cast<std::size_t>(i) * 4, 4);
    return v;
}

std::uint32_t AllOnes(std::uint32_t indexBytes) { return indexBytes == 2 ? 0xffffu : 0xffffffffu; }

}

DrawPlan PlanDraw(const DrawStateInput& in) {
    // Rect lists and ordinary patch lists use Metal's compute-control + patch-vertex
    // tessellation path. Geometry remains a separate mesh emulation path.
    if (in.path == DrawPath::Geometry) throw NotImplemented("GX-GS", "geometry-shader draws (Metal has no geometry stage; mesh-pipeline emulation)");
    if (in.conservativeRasterization) throw NotImplemented("GX-CONSERVATIVE", "conservative rasterisation (none on Apple GPUs; mesh-stage dilation emulation)");
    if (in.provokingVertexLast) throw NotImplemented("GX-PROVOKING-LAST", "last-vertex provoking mode (Metal flat shading uses the first vertex)");
    if (in.customSampleLocations) throw NotImplemented("GX-SAMPLE-LOCATIONS", "custom sample locations (MTLRenderPassDescriptor setSamplePositions; part of the pass key)");
    // AnyPS5 Pipeline::Pipeline requirements.
    Require(in.blends.size() == (in.colors.empty() ? 0u : in.colors.back().exportIndex + 1u) && in.colors.size() <= in.blends.size(), "blend states do not match decoded color state");
    Require(in.blends.size() <= MaxColorAttachments, "color targets exceed device attachment limits");
    Require(in.samples == 1 || in.samples == 2 || in.samples == 4 || in.samples == 8, "Metal supports 1, 2, 4 or 8 samples per pixel");
    // Apple GPUs: dual-source blending into one attachment (maxFragmentDualSrcAttachments = 1).
    Require(!in.dualSourceBlend || in.blends.size() <= 1, "device does not support dual-source blending into this many attachments");
    const bool depthBias = in.hasDepth && in.depthBias;
    const bool depthBounds = in.hasDepth && in.depthBoundsTest;
    Require(!in.depthBiasPerFace || (depthBias && in.cullMode == Vk::CULL_MODE_NONE), "per-face depth bias needs both faces rasterized");
    // Without VK_EXT_depth_range_unrestricted (Metal's viewport and depth-bounds ranges are [0, 1]).
    Require(!depthBounds || (in.minDepthBounds >= 0.0f && in.minDepthBounds <= 1.0f && in.maxDepthBounds >= 0.0f && in.maxDepthBounds <= 1.0f), "depth bounds outside [0, 1] require VK_EXT_depth_range_unrestricted");
    Require(std::isfinite(in.viewport.minDepth) && std::isfinite(in.viewport.maxDepth), "non-finite viewport depth range");
    Require(in.viewport.minDepth >= 0 && in.viewport.minDepth <= 1 && in.viewport.maxDepth >= 0 && in.viewport.maxDepth <= 1, "viewport depth outside [0, 1] requires VK_EXT_depth_range_unrestricted");
    Require(std::isfinite(in.viewport.x) && std::isfinite(in.viewport.y) && std::isfinite(in.viewport.width) && std::isfinite(in.viewport.height), "viewport arithmetic overflow");
    Require(in.renderWidth != 0 && in.renderHeight != 0 && in.renderLayers != 0, "framebuffer extent is empty");

    DrawPlan plan;
    plan.renderWidth = in.renderWidth;
    plan.renderHeight = in.renderHeight;
    plan.renderLayers = in.renderLayers;
    plan.patchInputControlPoints = in.patchInputControlPoints;
    plan.patchOutputControlPoints = in.patchOutputControlPoints;
    plan.sampleCount = in.samples;
    // AnyPS5 never enables pipeline alpha-to-coverage: the recompiler emulates it in the pixel program
    // (PixelStage alphaToCoverage / ditheredAlphaToCoverage request fields) by writing the coverage mask.
    plan.alphaToCoverage = false;

    // Viewport, scissor, clip.
    plan.viewport = MapViewport(in.viewport);
    if (plan.viewport.negateY) throw NotImplemented("GX-YFLIP-CONSTANT", "a viewport with positive Vulkan height (guest y scale > 0) needs the last pre-raster stage to negate y (function constant not emitted by shaderc yet)");
    plan.scissor = ClampScissor(in.scissorX, in.scissorY, in.scissorWidth, in.scissorHeight, in.renderWidth, in.renderHeight);
    plan.depthClip = in.depthClamp ? Mtl::DepthClipModeClamp : Mtl::DepthClipModeClip;
    plan.winding = MapWinding(in.frontFace);
    plan.blendColor = in.blendConstants;

    // Topology.
    if (in.path == DrawPath::Mesh) {
        plan.topology = TopologyMapping{TopologyPath::Native, Mtl::PrimitiveTypeTriangle, Mtl::PrimitiveTopologyClassUnspecified, false};
        plan.restart = RestartWork::None;
    } else {
        plan.topology = MapTopology(in.topology, in.rectList);
        if (plan.topology.path == TopologyPath::PatchList && in.path != DrawPath::Tessellation) throw NotImplemented("GX-TESS", "patch-list topology without a tessellation path");
        if (plan.topology.path == TopologyPath::Adjacency) throw NotImplemented("GX-GS", "adjacency topologies need the geometry-shader emulation");
        plan.restart = RestartFor(plan.topology, in.indexed, in.primitiveRestart);
    }

    // Depth/stencil (Pipeline: pDepthStencilState only with a depth target).
    if (in.hasDepth) {
        plan.depthFormat = MapDepthFormat(in.depthVkFormat, in.stencilPlane);
        plan.depthStencil.depthTest = in.depthTest;
        plan.depthStencil.depthWrite = in.depthWrite;
        plan.depthStencil.depthCompare = in.depthCompare;
        // A target without a stencil plane has no stencil aspect: Vulkan's test then always passes, which
        // is the disabled test on Metal (no stencil attachment).
        plan.depthStencil.stencilTest = in.stencilTest && plan.depthFormat.stencilFormat != Mtl::PixelFormatInvalid;
        const auto face = [](const StencilFaceState& s) {
            return StencilFaceInput{s.failOp, s.passOp, s.depthFailOp, s.compareOp, s.compareMask, s.writeMask};
        };
        plan.depthStencil.front = face(in.stencilFront);
        plan.depthStencil.back = face(in.stencilBack);
        plan.stencilFrontReference = in.stencilFront.reference & 0xffu;
        plan.stencilBackReference = in.stencilBack.reference & 0xffu;
    }
    plan.depthBoundsTest = depthBounds;
    plan.depthBounds = MapDepthBounds(depthBounds, in.minDepthBounds, in.maxDepthBounds);

    // Colour attachments and blends (maskedState, attachment proxies, then the alternate-alpha split).
    std::vector<VkBlendState> blends = in.blends;
    for (std::size_t slot = 0; slot < blends.size(); ++slot)
        if ((in.fragmentOutputs >> slot & 1u) == 0 && blends[slot].writeMask != 0) blends[slot].writeMask = 0;
    for (const auto& c : in.colors) {
        Require(c.exportIndex < MaxColorAttachments, "color export index exceeds the attachment limit");
        Require(c.pixelFormat != 0, "color attachment without a host format");
        plan.colorFormats[c.exportIndex] = c.pixelFormat;
        if (c.proxied) blends.at(c.exportIndex).writeMask &= Vk::COLOR_COMPONENT_R_BIT;
    }
    // SplitsAlternateAlpha (State.cpp) and the second-channel pipeline (Pipeline.cpp) index colors and blends
    // with the same position, as AnyPS5 does.
    bool alternateAlpha = false;
    for (std::size_t i = 0; i < in.colors.size() && i < blends.size(); ++i) {
        const auto& b = blends[i];
        if (in.colors[i].componentMapping != 0xecu || !b.enable) continue;
        if (b.srcColor != b.srcAlpha || b.dstColor != b.dstAlpha || b.colorOp != b.alphaOp) alternateAlpha = true;
    }
    if (alternateAlpha) {
        Require(!(in.hasDepth && (in.depthWrite || (in.stencilTest && (!KeepsStencil(in.stencilFront) || !KeepsStencil(in.stencilBack))))) && !in.depthBiasPerFace,
                "blending into an 8_8 color target with the alternate component order and a separate alpha blend from a draw that writes depth or stencil is not implemented");
    }

    // Raster: cull + depth bias per recording.
    const auto biasFor = [&](float constant, float slope) {
        DepthBiasPlan bias{};
        if (!depthBias) return bias;
        bias = PlanDepthBias(plan.depthFormat, constant, slope, in.depthBiasClamp);
        // Only a widened host depth format needs the clip-space term (never for AnyPS5's Z16/Z32F decode).
        if (bias.needsShaderOffset) throw NotImplemented("GX-DEPTHBIAS-OFFSET", "a constant depth bias on a depth format the host widens needs a clip-space offset in the last pre-raster stage");
        return bias;
    };
    Mtl::CullMode cull = Mtl::CullModeNone;
    if (in.depthBiasPerFace) {
        cull = Mtl::CullModeBack;
    } else {
        const auto mapped = MapCull(in.cullMode);
        cull = mapped.mode;
        // CULL_MODE_FRONT_AND_BACK culls every polygon but still runs the vertex work (its stores happen):
        // Metal's rasterisation-disabled pipeline is the exact equivalent. Points and lines are not culled.
        if (mapped.cullsAllTriangles) {
            cull = Mtl::CullModeNone;
            if (in.path == DrawPath::Mesh || TriangleClass(plan.topology)) plan.rasterizationEnabled = false;
        }
    }
    DrawPassState main;
    main.cull = cull;
    main.bias = biasFor(in.depthBiasConstant, in.depthBiasSlope);
    for (std::size_t slot = 0; slot < blends.size(); ++slot) {
        if (plan.colorFormats[slot] == 0) continue;
        main.blends[slot] = ToBlendInput(blends[slot], blends[slot].writeMask);
    }
    if (alternateAlpha) {
        DrawPassState second = main;
        for (std::size_t slot = 0; slot < MaxColorAttachments; ++slot) {
            if (plan.colorFormats[slot] == 0) continue;
            const bool split = slot < in.colors.size() && in.colors[slot].componentMapping == 0xecu && slot < blends.size() && blends[slot].enable;
            if (!split) {
                second.blends[slot].writeMask = 0;
                continue;
            }
            main.blends[slot].writeMask &= ~static_cast<std::uint32_t>(Vk::COLOR_COMPONENT_G_BIT);
            second.blends[slot].writeMask &= Vk::COLOR_COMPONENT_G_BIT;
            second.blends[slot].srcColor = blends[slot].srcAlpha;
            second.blends[slot].dstColor = blends[slot].dstAlpha;
            second.blends[slot].colorOp = blends[slot].alphaOp;
        }
        plan.passes.push_back(main);
        plan.passes.push_back(second);
    } else if (in.depthBiasPerFace) {
        DrawPassState back = main;
        back.cull = Mtl::CullModeFront;
        back.bias = biasFor(in.backDepthBiasConstant, in.backDepthBiasSlope);
        plan.passes.push_back(main);
        plan.passes.push_back(back);
    } else {
        plan.passes.push_back(main);
    }
    return plan;
}

std::optional<Mtl::VertexFormat> MapVertexFormat(std::uint32_t f) {
    switch (f) {
        case Vk::FORMAT_R8_UNORM: return Mtl::VertexFormatUCharNormalized;
        case Vk::FORMAT_R8_SNORM: return Mtl::VertexFormatCharNormalized;
        case Vk::FORMAT_R8_UINT: return Mtl::VertexFormatUChar;
        case Vk::FORMAT_R8_SINT: return Mtl::VertexFormatChar;
        case Vk::FORMAT_R8G8_UNORM: return Mtl::VertexFormatUChar2Normalized;
        case Vk::FORMAT_R8G8_SNORM: return Mtl::VertexFormatChar2Normalized;
        case Vk::FORMAT_R8G8_UINT: return Mtl::VertexFormatUChar2;
        case Vk::FORMAT_R8G8_SINT: return Mtl::VertexFormatChar2;
        case Vk::FORMAT_R8G8B8_UNORM: return Mtl::VertexFormatUChar3Normalized;
        case Vk::FORMAT_R8G8B8_SNORM: return Mtl::VertexFormatChar3Normalized;
        case Vk::FORMAT_R8G8B8_UINT: return Mtl::VertexFormatUChar3;
        case Vk::FORMAT_R8G8B8_SINT: return Mtl::VertexFormatChar3;
        case Vk::FORMAT_R8G8B8A8_UNORM: return Mtl::VertexFormatUChar4Normalized;
        case Vk::FORMAT_R8G8B8A8_SNORM: return Mtl::VertexFormatChar4Normalized;
        case Vk::FORMAT_R8G8B8A8_UINT: return Mtl::VertexFormatUChar4;
        case Vk::FORMAT_R8G8B8A8_SINT: return Mtl::VertexFormatChar4;
        case Vk::FORMAT_R16_UNORM: return Mtl::VertexFormatUShortNormalized;
        case Vk::FORMAT_R16_SNORM: return Mtl::VertexFormatShortNormalized;
        case Vk::FORMAT_R16_UINT: return Mtl::VertexFormatUShort;
        case Vk::FORMAT_R16_SINT: return Mtl::VertexFormatShort;
        case Vk::FORMAT_R16_SFLOAT: return Mtl::VertexFormatHalf;
        case Vk::FORMAT_R16G16_UNORM: return Mtl::VertexFormatUShort2Normalized;
        case Vk::FORMAT_R16G16_SNORM: return Mtl::VertexFormatShort2Normalized;
        case Vk::FORMAT_R16G16_UINT: return Mtl::VertexFormatUShort2;
        case Vk::FORMAT_R16G16_SINT: return Mtl::VertexFormatShort2;
        case Vk::FORMAT_R16G16_SFLOAT: return Mtl::VertexFormatHalf2;
        case Vk::FORMAT_R16G16B16_UNORM: return Mtl::VertexFormatUShort3Normalized;
        case Vk::FORMAT_R16G16B16_SNORM: return Mtl::VertexFormatShort3Normalized;
        case Vk::FORMAT_R16G16B16_UINT: return Mtl::VertexFormatUShort3;
        case Vk::FORMAT_R16G16B16_SINT: return Mtl::VertexFormatShort3;
        case Vk::FORMAT_R16G16B16_SFLOAT: return Mtl::VertexFormatHalf3;
        case Vk::FORMAT_R16G16B16A16_UNORM: return Mtl::VertexFormatUShort4Normalized;
        case Vk::FORMAT_R16G16B16A16_SNORM: return Mtl::VertexFormatShort4Normalized;
        case Vk::FORMAT_R16G16B16A16_UINT: return Mtl::VertexFormatUShort4;
        case Vk::FORMAT_R16G16B16A16_SINT: return Mtl::VertexFormatShort4;
        case Vk::FORMAT_R16G16B16A16_SFLOAT: return Mtl::VertexFormatHalf4;
        case Vk::FORMAT_R32_UINT: return Mtl::VertexFormatUInt;
        case Vk::FORMAT_R32_SINT: return Mtl::VertexFormatInt;
        case Vk::FORMAT_R32_SFLOAT: return Mtl::VertexFormatFloat;
        case Vk::FORMAT_R32G32_UINT: return Mtl::VertexFormatUInt2;
        case Vk::FORMAT_R32G32_SINT: return Mtl::VertexFormatInt2;
        case Vk::FORMAT_R32G32_SFLOAT: return Mtl::VertexFormatFloat2;
        case Vk::FORMAT_R32G32B32_UINT: return Mtl::VertexFormatUInt3;
        case Vk::FORMAT_R32G32B32_SINT: return Mtl::VertexFormatInt3;
        case Vk::FORMAT_R32G32B32_SFLOAT: return Mtl::VertexFormatFloat3;
        case Vk::FORMAT_R32G32B32A32_UINT: return Mtl::VertexFormatUInt4;
        case Vk::FORMAT_R32G32B32A32_SINT: return Mtl::VertexFormatInt4;
        case Vk::FORMAT_R32G32B32A32_SFLOAT: return Mtl::VertexFormatFloat4;
        // Both are x in the low bits, as Vulkan's A2B10G10R10 packs R lowest.
        case Vk::FORMAT_A2B10G10R10_UNORM_PACK32: return Mtl::VertexFormatUInt1010102Normalized;
        case Vk::FORMAT_A2B10G10R10_SNORM_PACK32: return Mtl::VertexFormatInt1010102Normalized;
        case Vk::FORMAT_B10G11R11_UFLOAT_PACK32: return Mtl::VertexFormatFloatRG11B10;
        default: return std::nullopt;  // USCALED/SSCALED, A2B10G10R10 UINT/SINT
    }
}

VertexLayoutPlan PlanVertexLayout(std::span<const VertexAttributeInput> attributes, std::span<const VertexFetchRange> ranges, std::uint32_t firstSlot, std::uint32_t lastSlot) {
    Require(ranges.size() == attributes.size(), "vertex fetch ranges do not match the attributes");
    VertexLayoutPlan plan;
    const auto slots = lastSlot - firstSlot + 1;
    // Group by (stride, step) and base within one stride (AnyPS5 PlanVertexCopies): order like it does.
    std::vector<std::size_t> order(attributes.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto& x = attributes[a];
        const auto& y = attributes[b];
        if (x.null != y.null) return !x.null;
        if (x.stride != y.stride) return x.stride < y.stride;
        if (x.perInstance != y.perInstance) return !x.perInstance;
        return ranges[a].begin < ranges[b].begin;
    });
    std::vector<VertexAttributeBinding> bound(attributes.size());
    std::vector<std::size_t> leadOf;  // binding -> attribute index that founded it
    for (const auto i : order) {
        const auto& a = attributes[i];
        const auto format = MapVertexFormat(a.vkFormat);
        if (!format) throw NotImplemented("GX-VERTEX-SCALED", "vertex format VkFormat " + std::to_string(a.vkFormat) + " (USCALED/SSCALED or 2_10_10_10 integer) has no Metal vertex format");
        VertexAttributeBinding attr;
        attr.location = a.location;
        attr.format = *format;
        if (a.null) {
            VertexBinding b;
            b.zero = true;
            b.copy = true;
            b.step = Mtl::VertexStepFunctionConstant;
            b.stride = 0;
            b.copyBytes = std::max<std::uint32_t>(a.formatBytes, 4);
            b.elementBytes = a.formatBytes;
            attr.binding = static_cast<std::uint32_t>(plan.bindings.size());
            plan.bindings.push_back(b);
            leadOf.push_back(i);
            bound[i] = attr;
            continue;
        }
        const auto& r = ranges[i];
        Require(r.begin < r.end && r.valid <= r.end - r.begin, "empty vertex fetch range");
        Require(a.address != 0 && r.begin >= a.address, "vertex fetch range starts before its V# base");
        // Join an existing binding: same stride/step, base within one stride, 4-byte attribute offset, no
        // zero padding involved (padded fetches get their own copy, AnyPS5 SoloZeroPaddedFetchIndices).
        bool joined = false;
        const bool padded = r.valid < r.end - r.begin;
        if (!padded && a.stride != 0 && !plan.bindings.empty()) {
            auto& b = plan.bindings.back();
            const auto& lead = attributes[leadOf.back()];
            if (!b.zero && !b.copy && lead.stride == a.stride && lead.perInstance == a.perInstance && a.address >= b.guestAddress && a.address - b.guestAddress < a.stride &&
                (a.address - b.guestAddress) % 4 == 0 && a.address - b.guestAddress + a.formatBytes <= a.stride) {
                attr.offset = static_cast<std::uint32_t>(a.address - b.guestAddress);
                b.guestEnd = std::max(b.guestEnd, r.end);
                attr.binding = static_cast<std::uint32_t>(plan.bindings.size() - 1);
                joined = true;
            }
        }
        if (!joined) {
            VertexBinding b;
            b.step = a.stride == 0 ? Mtl::VertexStepFunctionConstant : a.perInstance ? Mtl::VertexStepFunctionPerInstance : Mtl::VertexStepFunctionPerVertex;
            // Metal: buffer offsets and layout strides of vertex-descriptor buffers are multiples of 4 bytes.
            const bool aligned = a.address % 4 == 0 && a.stride % 4 == 0;
            if (aligned && !padded) {
                b.stride = a.stride;
                b.guestAddress = a.address;
                b.guestEnd = r.end;
            } else {
                // Host copy: the fetched records from the V# base (the shader indexes from the base), with the
                // stride rounded up to 4 and zeros past the valid bytes (AnyPS5 CopyZeroPaddedDrawInput).
                b.copy = true;
                b.sourceStride = a.stride;
                b.elementBytes = a.formatBytes;
                b.stride = a.stride == 0 ? 0 : static_cast<std::uint32_t>(AlignUp(a.stride, 4));
                b.copyBegin = a.address;
                b.copyValid = r.begin + r.valid - a.address;
                const auto span = r.end - a.address;
                b.copyRecords = a.stride == 0 ? 1 : (span + a.stride - 1) / a.stride;
                b.copyBytes = a.stride == 0 ? AlignUp(std::max<std::uint64_t>(span, a.formatBytes), 4) : b.copyRecords * b.stride;
                b.guestAddress = a.address;
                b.guestEnd = r.begin + r.valid;
            }
            attr.binding = static_cast<std::uint32_t>(plan.bindings.size());
            plan.bindings.push_back(b);
            leadOf.push_back(i);
        }
        bound[i] = attr;
    }
    if (plan.bindings.size() > slots) throw NotImplemented("GX-VERTEX-SLOTS", std::to_string(plan.bindings.size()) + " vertex buffer bindings exceed the " + std::to_string(slots) + " Metal buffer slots above the fixed ABI indices");
    for (std::size_t b = 0; b < plan.bindings.size(); ++b) plan.bindings[b].slot = firstSlot + static_cast<std::uint32_t>(b);
    plan.attributes = std::move(bound);
    return plan;
}

VertexDescriptorKey DescribeVertexLayout(const VertexLayoutPlan& plan) {
    VertexDescriptorKey k;
    for (const auto& a : plan.attributes) k.attributes.push_back({a.location, static_cast<std::uint32_t>(a.format), a.offset, plan.bindings.at(a.binding).slot});
    std::sort(k.attributes.begin(), k.attributes.end(), [](const auto& x, const auto& y) { return x.location < y.location; });
    for (const auto& b : plan.bindings) k.layouts.push_back({b.slot, b.stride, static_cast<std::uint32_t>(b.step)});
    return k;
}

bool ContainsAllOnes(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count) {
    Require(indexBytes == 2 || indexBytes == 4, "only uint16 and uint32 index buffers are supported");
    const auto ones = AllOnes(indexBytes);
    for (std::uint32_t i = 0; i < count; ++i)
        if (ReadIndex(indices, indexBytes, i) == ones) return true;
    return false;
}

std::vector<std::uint32_t> FanToList(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count, bool restart) {
    Require(indices == nullptr || indexBytes == 2 || indexBytes == 4, "only uint16 and uint32 index buffers are supported");
    std::vector<std::uint32_t> out;
    out.reserve(count >= 3 ? (static_cast<std::size_t>(count) - 2) * 3 : 0);
    const auto at = [&](std::uint32_t i) { return indices == nullptr ? i : ReadIndex(indices, indexBytes, i); };
    const auto ones = indices == nullptr ? 0u : AllOnes(indexBytes);
    std::uint32_t start = 0;
    while (start < count) {
        std::uint32_t end = start;
        if (indices != nullptr && restart) {
            while (end < count && at(end) != ones) ++end;
        } else {
            end = count;
        }
        for (std::uint32_t i = start + 2; i < end; ++i) {
            out.push_back(at(start));
            out.push_back(at(i - 1));
            out.push_back(at(i));
        }
        start = end + 1;
    }
    return out;
}

std::vector<std::uint32_t> StripToList(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count, bool triangles) {
    Require(indexBytes == 2 || indexBytes == 4, "only uint16 and uint32 index buffers are supported");
    std::vector<std::uint32_t> out;
    const auto at = [&](std::uint32_t i) { return ReadIndex(indices, indexBytes, i); };
    if (triangles) {
        // Vulkan strip order: triangle i = (v[i], v[i+1], v[i+2]) for even i, (v[i+1], v[i], v[i+2]) for odd i
        // (provoking vertex first, winding preserved).
        for (std::uint32_t i = 0; i + 2 < count; ++i) {
            if (i % 2 == 0) {
                out.push_back(at(i));
                out.push_back(at(i + 1));
            } else {
                out.push_back(at(i + 1));
                out.push_back(at(i));
            }
            out.push_back(at(i + 2));
        }
    } else {
        for (std::uint32_t i = 0; i + 1 < count; ++i) {
            out.push_back(at(i));
            out.push_back(at(i + 1));
        }
    }
    return out;
}

std::vector<std::uint32_t> CompactRestartList(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count, std::uint32_t vertices) {
    Require(indexBytes == 2 || indexBytes == 4, "only uint16 and uint32 index buffers are supported");
    Require(vertices >= 1 && vertices <= 3, "list primitives have 1, 2 or 3 vertices");
    const auto ones = AllOnes(indexBytes);
    std::vector<std::uint32_t> out;
    out.reserve(count);
    std::uint32_t pending[3];
    std::uint32_t have = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto v = ReadIndex(indices, indexBytes, i);
        if (v == ones) {
            have = 0;  // the incomplete primitive is dropped
            continue;
        }
        pending[have++] = v;
        if (have == vertices) {
            out.insert(out.end(), pending, pending + vertices);
            have = 0;
        }
    }
    return out;
}

}
