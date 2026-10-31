// SPDX-License-Identifier: GPL-2.0-only
#include "FixedFunction.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cmath>

namespace AgcDriver::Metal {

Mtl::CompareFunction MapCompare(std::uint32_t op) {
    // VkCompareOp and MTLCompareFunction enumerate the same eight functions in the same order.
    Require(op <= Vk::COMPARE_OP_ALWAYS, "invalid VkCompareOp " + std::to_string(op));
    static constexpr Mtl::CompareFunction table[] = {Mtl::CompareFunctionNever, Mtl::CompareFunctionLess, Mtl::CompareFunctionEqual, Mtl::CompareFunctionLessEqual, Mtl::CompareFunctionGreater, Mtl::CompareFunctionNotEqual, Mtl::CompareFunctionGreaterEqual, Mtl::CompareFunctionAlways};
    return table[op];
}

Mtl::StencilOperation MapStencilOp(std::uint32_t op) {
    switch (op) {
        case Vk::STENCIL_OP_KEEP: return Mtl::StencilOperationKeep;
        case Vk::STENCIL_OP_ZERO: return Mtl::StencilOperationZero;
        case Vk::STENCIL_OP_REPLACE: return Mtl::StencilOperationReplace;
        case Vk::STENCIL_OP_INCREMENT_AND_CLAMP: return Mtl::StencilOperationIncrementClamp;
        case Vk::STENCIL_OP_DECREMENT_AND_CLAMP: return Mtl::StencilOperationDecrementClamp;
        case Vk::STENCIL_OP_INVERT: return Mtl::StencilOperationInvert;
        case Vk::STENCIL_OP_INCREMENT_AND_WRAP: return Mtl::StencilOperationIncrementWrap;
        case Vk::STENCIL_OP_DECREMENT_AND_WRAP: return Mtl::StencilOperationDecrementWrap;
        default: throw MetalBackendError("invalid VkStencilOp " + std::to_string(op));
    }
}

Mtl::BlendFactor MapBlendFactor(std::uint32_t f) {
    switch (f) {
        case Vk::BLEND_FACTOR_ZERO: return Mtl::BlendFactorZero;
        case Vk::BLEND_FACTOR_ONE: return Mtl::BlendFactorOne;
        case Vk::BLEND_FACTOR_SRC_COLOR: return Mtl::BlendFactorSourceColor;
        case Vk::BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return Mtl::BlendFactorOneMinusSourceColor;
        case Vk::BLEND_FACTOR_DST_COLOR: return Mtl::BlendFactorDestinationColor;
        case Vk::BLEND_FACTOR_ONE_MINUS_DST_COLOR: return Mtl::BlendFactorOneMinusDestinationColor;
        case Vk::BLEND_FACTOR_SRC_ALPHA: return Mtl::BlendFactorSourceAlpha;
        case Vk::BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return Mtl::BlendFactorOneMinusSourceAlpha;
        case Vk::BLEND_FACTOR_DST_ALPHA: return Mtl::BlendFactorDestinationAlpha;
        case Vk::BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return Mtl::BlendFactorOneMinusDestinationAlpha;
        case Vk::BLEND_FACTOR_CONSTANT_COLOR: return Mtl::BlendFactorBlendColor;
        case Vk::BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return Mtl::BlendFactorOneMinusBlendColor;
        case Vk::BLEND_FACTOR_CONSTANT_ALPHA: return Mtl::BlendFactorBlendAlpha;
        case Vk::BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return Mtl::BlendFactorOneMinusBlendAlpha;
        case Vk::BLEND_FACTOR_SRC_ALPHA_SATURATE: return Mtl::BlendFactorSourceAlphaSaturated;
        case Vk::BLEND_FACTOR_SRC1_COLOR: return Mtl::BlendFactorSource1Color;
        case Vk::BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return Mtl::BlendFactorOneMinusSource1Color;
        case Vk::BLEND_FACTOR_SRC1_ALPHA: return Mtl::BlendFactorSource1Alpha;
        case Vk::BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return Mtl::BlendFactorOneMinusSource1Alpha;
        default: throw MetalBackendError("invalid VkBlendFactor " + std::to_string(f));
    }
}

Mtl::BlendOperation MapBlendOp(std::uint32_t op) {
    switch (op) {
        case Vk::BLEND_OP_ADD: return Mtl::BlendOperationAdd;
        case Vk::BLEND_OP_SUBTRACT: return Mtl::BlendOperationSubtract;
        case Vk::BLEND_OP_REVERSE_SUBTRACT: return Mtl::BlendOperationReverseSubtract;
        case Vk::BLEND_OP_MIN: return Mtl::BlendOperationMin;
        case Vk::BLEND_OP_MAX: return Mtl::BlendOperationMax;
        default: throw MetalBackendError("VkBlendOp " + std::to_string(op) + " has no Metal blend operation");
    }
}

std::uint32_t MapColorWriteMask(std::uint32_t vk) {
    std::uint32_t m = Mtl::ColorWriteMaskNone;
    if (vk & Vk::COLOR_COMPONENT_R_BIT) m |= Mtl::ColorWriteMaskRed;
    if (vk & Vk::COLOR_COMPONENT_G_BIT) m |= Mtl::ColorWriteMaskGreen;
    if (vk & Vk::COLOR_COMPONENT_B_BIT) m |= Mtl::ColorWriteMaskBlue;
    if (vk & Vk::COLOR_COMPONENT_A_BIT) m |= Mtl::ColorWriteMaskAlpha;
    return m;
}

CullMapping MapCull(std::uint32_t vk) {
    switch (vk) {
        case Vk::CULL_MODE_NONE: return {Mtl::CullModeNone, false};
        case Vk::CULL_MODE_FRONT_BIT: return {Mtl::CullModeFront, false};
        case Vk::CULL_MODE_BACK_BIT: return {Mtl::CullModeBack, false};
        case Vk::CULL_MODE_FRONT_AND_BACK: return {Mtl::CullModeNone, true};
        default: throw MetalBackendError("invalid VkCullModeFlags " + std::to_string(vk));
    }
}

Mtl::Winding MapWinding(std::uint32_t vk) {
    switch (vk) {
        case Vk::FRONT_FACE_COUNTER_CLOCKWISE: return Mtl::WindingCounterClockwise;
        case Vk::FRONT_FACE_CLOCKWISE: return Mtl::WindingClockwise;
        default: throw MetalBackendError("invalid VkFrontFace " + std::to_string(vk));
    }
}

TopologyMapping MapTopology(std::uint32_t vk, bool rectList) {
    using P = Mtl::PrimitiveType;
    using C = Mtl::PrimitiveTopologyClass;
    if (rectList) return {TopologyPath::RectList, P::PrimitiveTypeTriangle, C::PrimitiveTopologyClassTriangle, false};
    switch (vk) {
        case Vk::PRIMITIVE_TOPOLOGY_POINT_LIST: return {TopologyPath::Native, P::PrimitiveTypePoint, C::PrimitiveTopologyClassPoint, false};
        case Vk::PRIMITIVE_TOPOLOGY_LINE_LIST: return {TopologyPath::Native, P::PrimitiveTypeLine, C::PrimitiveTopologyClassLine, false};
        case Vk::PRIMITIVE_TOPOLOGY_LINE_STRIP: return {TopologyPath::Native, P::PrimitiveTypeLineStrip, C::PrimitiveTopologyClassLine, true};
        case Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: return {TopologyPath::Native, P::PrimitiveTypeTriangle, C::PrimitiveTopologyClassTriangle, false};
        case Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return {TopologyPath::Native, P::PrimitiveTypeTriangleStrip, C::PrimitiveTopologyClassTriangle, true};
        case Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return {TopologyPath::FanToList, P::PrimitiveTypeTriangle, C::PrimitiveTopologyClassTriangle, false};
        case Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST: return {TopologyPath::PatchList, P::PrimitiveTypeTriangle, C::PrimitiveTopologyClassTriangle, false};
        case Vk::PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
        case Vk::PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return {TopologyPath::Adjacency, P::PrimitiveTypeLine, C::PrimitiveTopologyClassLine, false};
        case Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
        case Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return {TopologyPath::Adjacency, P::PrimitiveTypeTriangle, C::PrimitiveTopologyClassTriangle, false};
        default: throw MetalBackendError("invalid VkPrimitiveTopology " + std::to_string(vk));
    }
}

RestartWork RestartFor(const TopologyMapping& topology, bool indexed, bool restartEnabled) {
    if (!indexed || topology.path != TopologyPath::Native) return RestartWork::None;
    if (topology.strip) return restartEnabled ? RestartWork::None : RestartWork::ScanForAllOnes;
    if (restartEnabled && topology.primitive != Mtl::PrimitiveTypePoint) return RestartWork::CompactList;
    return RestartWork::None;
}

IndexMapping MapIndexType(std::uint32_t bytes) {
    switch (bytes) {
        case 1: return {Mtl::IndexTypeUInt16, 2, true};
        case 2: return {Mtl::IndexTypeUInt16, 2, false};
        case 4: return {Mtl::IndexTypeUInt32, 4, false};
        default: throw MetalBackendError("invalid index size " + std::to_string(bytes));
    }
}

MetalViewport MapViewport(const VulkanViewport& v) {
    MetalViewport m{};
    m.originX = v.x;
    m.width = v.width;
    m.znear = v.minDepth;
    m.zfar = v.maxDepth;
    if (v.height < 0.0f) {
        m.height = -static_cast<double>(v.height);
        m.originY = static_cast<double>(v.y) + v.height;
        m.negateY = false;
    } else {
        m.height = v.height;
        m.originY = v.y;
        m.negateY = true;
    }
    return m;
}

ScissorRect ClampScissor(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height, std::uint32_t tw, std::uint32_t th) {
    const auto clamp = [](std::int64_t begin, std::int64_t extent, std::uint32_t limit, std::uint32_t& outBegin, std::uint32_t& outExtent) {
        const auto b = std::clamp<std::int64_t>(begin, 0, limit);
        const auto e = std::clamp<std::int64_t>(begin + extent, 0, limit);
        outBegin = static_cast<std::uint32_t>(b);
        outExtent = static_cast<std::uint32_t>(std::max<std::int64_t>(e - b, 0));
    };
    ScissorRect r{};
    clamp(x, width, tw, r.x, r.width);
    clamp(y, height, th, r.y, r.height);
    return r;
}

DepthBounds MapDepthBounds(bool enabled, float minBound, float maxBound) {
    if (!enabled) return {0.0f, 1.0f};
    Require(minBound <= maxBound, "depth bounds with min > max");
    return {std::clamp(minBound, 0.0f, 1.0f), std::clamp(maxBound, 0.0f, 1.0f)};
}

namespace {
Mtl::SamplerAddressMode MapAddress(std::uint32_t vk, std::uint32_t border) {
    switch (vk) {
        case Vk::SAMPLER_ADDRESS_MODE_REPEAT: return Mtl::SamplerAddressModeRepeat;
        case Vk::SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: return Mtl::SamplerAddressModeMirrorRepeat;
        case Vk::SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE: return Mtl::SamplerAddressModeClampToEdge;
        case Vk::SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: return Mtl::SamplerAddressModeMirrorClampToEdge;
        case Vk::SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
            // Transparent black is ClampToZero; the opaque presets need ClampToBorderColor
            // (MTLSamplerDescriptor.borderColor, available on Apple Silicon macOS).
            return border == Vk::BORDER_COLOR_FLOAT_TRANSPARENT_BLACK || border == Vk::BORDER_COLOR_INT_TRANSPARENT_BLACK ? Mtl::SamplerAddressModeClampToZero : Mtl::SamplerAddressModeClampToBorderColor;
        default: throw MetalBackendError("invalid VkSamplerAddressMode " + std::to_string(vk));
    }
}
}

SamplerDescription DescribeSampler(const SamplerInput& in) {
    SamplerDescription d{};
    d.minFilter = in.minFilter == Vk::FILTER_LINEAR ? Mtl::SamplerMinMagFilterLinear : Mtl::SamplerMinMagFilterNearest;
    d.magFilter = in.magFilter == Vk::FILTER_LINEAR ? Mtl::SamplerMinMagFilterLinear : Mtl::SamplerMinMagFilterNearest;
    d.mipFilter = in.mipmapsDisabled ? Mtl::SamplerMipFilterNotMipmapped : in.mipmapMode == Vk::SAMPLER_MIPMAP_MODE_LINEAR ? Mtl::SamplerMipFilterLinear : Mtl::SamplerMipFilterNearest;
    d.s = MapAddress(in.addressU, in.borderColor);
    d.t = MapAddress(in.addressV, in.borderColor);
    d.r = MapAddress(in.addressW, in.borderColor);
    // MTLSamplerDescriptor.maxAnisotropy is an integer in 1..16.
    d.maxAnisotropy = static_cast<std::uint32_t>(std::clamp<long>(std::lround(in.maxAnisotropy), 1L, 16L));
    d.compare = in.compareEnable;
    d.compareFunction = in.compareEnable ? MapCompare(in.compareOp) : Mtl::CompareFunctionNever;
    d.lodMinClamp = std::max(in.minLod, 0.0f);
    d.lodMaxClamp = std::max(in.maxLod, d.lodMinClamp);
    switch (in.borderColor) {
        case Vk::BORDER_COLOR_FLOAT_TRANSPARENT_BLACK:
        case Vk::BORDER_COLOR_INT_TRANSPARENT_BLACK: d.borderColor = Mtl::SamplerBorderColorTransparentBlack; break;
        case Vk::BORDER_COLOR_FLOAT_OPAQUE_BLACK:
        case Vk::BORDER_COLOR_INT_OPAQUE_BLACK: d.borderColor = Mtl::SamplerBorderColorOpaqueBlack; break;
        case Vk::BORDER_COLOR_FLOAT_OPAQUE_WHITE:
        case Vk::BORDER_COLOR_INT_OPAQUE_WHITE: d.borderColor = Mtl::SamplerBorderColorOpaqueWhite; break;
        default: throw MetalBackendError("invalid VkBorderColor " + std::to_string(in.borderColor));
    }
    d.normalizedCoordinates = !in.unnormalizedCoordinates;
    if (in.unnormalizedCoordinates) {
        // Pixel-coordinate samplers: no mips, no anisotropy (same rule as Vulkan unnormalizedCoordinates).
        Require(d.mipFilter == Mtl::SamplerMipFilterNotMipmapped || in.minLod == in.maxLod, "an unnormalised-coordinate sampler cannot use mipmaps");
        d.mipFilter = Mtl::SamplerMipFilterNotMipmapped;
        d.maxAnisotropy = 1;
    }
    // Vulkan clamps mipLodBias to maxSamplerLodBias; AMD's S# LOD_BIAS field spans [-16, 16).
    d.lodBias = std::clamp(in.mipLodBias, -16.0f, 15.996f);
    switch (in.reductionMode) {
        case Vk::SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE: d.reductionMode = Mtl::SamplerReductionModeWeightedAverage; break;
        case Vk::SAMPLER_REDUCTION_MODE_MIN: d.reductionMode = Mtl::SamplerReductionModeMinimum; break;
        case Vk::SAMPLER_REDUCTION_MODE_MAX: d.reductionMode = Mtl::SamplerReductionModeMaximum; break;
        default: throw MetalBackendError("invalid VkSamplerReductionMode " + std::to_string(in.reductionMode));
    }
    return d;
}

SamplerDescription ClampToViewMinLod(SamplerDescription d, float viewMinLod) {
    Require(viewMinLod >= 0.0f && viewMinLod <= 16.0f, "view minimum LOD outside the mip range");
    if (viewMinLod == 0.0f) return d;
    // Mip selection is what the clamp acts on: a sampler that never selects a mip (unnormalized coordinates)
    // would read the view's base level, not the clamp level.
    Require(d.mipFilter != Mtl::SamplerMipFilterNotMipmapped, "a texture with a minimum LOD clamp is sampled through a sampler without mip selection (unnormalized coordinates)");
    d.lodMinClamp = std::max(d.lodMinClamp, viewMinLod);
    d.lodMaxClamp = std::max(d.lodMaxClamp, d.lodMinClamp);
    return d;
}

void SamplerViewMinLods::Note(std::uint32_t sampler, float viewMinLod) {
    if (sampler >= lods.size()) lods.resize(sampler + 1u);
    auto& slot = lods[sampler];
    if (!slot) {
        slot = viewMinLod;
        return;
    }
    if (*slot != viewMinLod)
        throw NotImplemented("GX-TEX-MINLOD-SHARED", "sampler element " + std::to_string(sampler) + " samples textures with different minimum LOD clamps (" + std::to_string(*slot) + " and " + std::to_string(viewMinLod) + " levels above their base): one Metal sampler cannot carry both");
}

float SamplerViewMinLods::For(std::uint32_t sampler) const {
    return sampler < lods.size() && lods[sampler] ? *lods[sampler] : 0.0f;
}

}
