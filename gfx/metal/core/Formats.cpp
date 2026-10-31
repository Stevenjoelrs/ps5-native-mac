// SPDX-License-Identifier: GPL-2.0-only
#include "Formats.hpp"
#include "Common.hpp"
#include <cmath>

namespace AgcDriver::Metal {

namespace {

using namespace Vk;
using P = Mtl::PixelFormat;

struct Entry {
    std::uint32_t vk;
    P mtl;
    std::uint32_t bytes;
    bool compressed;
    bool srgb;
    bool integer;
    bool renderable;
    bool writable;
};

// Packed-format bit orders: Vulkan names list components from the most significant bit, Metal
// names from the least significant (MTLPixelFormatRGB10A2Unorm == VK_FORMAT_A2B10G10R10_UNORM_PACK32),
// so R5G6B5 <-> B5G6R5, R5G5B5A1 <-> A1BGR5, A1R5G5B5 <-> BGR5A1, R4G4B4A4 <-> ABGR4 (as MoltenVK).
// Renderable/writable columns follow the Metal feature set tables for Apple7+ GPUs (M1 and later):
// all uncompressed colour formats listed here are colour-renderable except RGB9E5 (not
// renderable on macOS); shader write is not available for sRGB, packed 16-bit and RGB9E5 formats.
constexpr Entry kEntries[] = {
    {FORMAT_R8_UNORM, P::PixelFormatR8Unorm, 1, false, false, false, true, true},
    {FORMAT_R8_SNORM, P::PixelFormatR8Snorm, 1, false, false, false, true, true},
    {FORMAT_R8_UINT, P::PixelFormatR8Uint, 1, false, false, true, true, true},
    {FORMAT_R8_SINT, P::PixelFormatR8Sint, 1, false, false, true, true, true},
    {FORMAT_R8_SRGB, P::PixelFormatR8Unorm_sRGB, 1, false, true, false, true, false},
    {FORMAT_R8G8_UNORM, P::PixelFormatRG8Unorm, 2, false, false, false, true, true},
    {FORMAT_R8G8_SNORM, P::PixelFormatRG8Snorm, 2, false, false, false, true, true},
    {FORMAT_R8G8_UINT, P::PixelFormatRG8Uint, 2, false, false, true, true, true},
    {FORMAT_R8G8_SINT, P::PixelFormatRG8Sint, 2, false, false, true, true, true},
    {FORMAT_R8G8_SRGB, P::PixelFormatRG8Unorm_sRGB, 2, false, true, false, true, false},
    {FORMAT_R16_UNORM, P::PixelFormatR16Unorm, 2, false, false, false, true, true},
    {FORMAT_R16_SNORM, P::PixelFormatR16Snorm, 2, false, false, false, true, true},
    {FORMAT_R16_UINT, P::PixelFormatR16Uint, 2, false, false, true, true, true},
    {FORMAT_R16_SINT, P::PixelFormatR16Sint, 2, false, false, true, true, true},
    {FORMAT_R16_SFLOAT, P::PixelFormatR16Float, 2, false, false, false, true, true},
    {FORMAT_R5G6B5_UNORM_PACK16, P::PixelFormatB5G6R5Unorm, 2, false, false, false, true, false},
    {FORMAT_R5G5B5A1_UNORM_PACK16, P::PixelFormatA1BGR5Unorm, 2, false, false, false, true, false},
    {FORMAT_A1R5G5B5_UNORM_PACK16, P::PixelFormatBGR5A1Unorm, 2, false, false, false, true, false},
    {FORMAT_R4G4B4A4_UNORM_PACK16, P::PixelFormatABGR4Unorm, 2, false, false, false, true, false},
    {FORMAT_B4G4R4A4_UNORM_PACK16, P::PixelFormatABGR4Unorm, 2, false, false, false, true, false},
    {FORMAT_R32_UINT, P::PixelFormatR32Uint, 4, false, false, true, true, true},
    {FORMAT_R32_SINT, P::PixelFormatR32Sint, 4, false, false, true, true, true},
    {FORMAT_R32_SFLOAT, P::PixelFormatR32Float, 4, false, false, false, true, true},
    {FORMAT_R16G16_UNORM, P::PixelFormatRG16Unorm, 4, false, false, false, true, true},
    {FORMAT_R16G16_SNORM, P::PixelFormatRG16Snorm, 4, false, false, false, true, true},
    {FORMAT_R16G16_UINT, P::PixelFormatRG16Uint, 4, false, false, true, true, true},
    {FORMAT_R16G16_SINT, P::PixelFormatRG16Sint, 4, false, false, true, true, true},
    {FORMAT_R16G16_SFLOAT, P::PixelFormatRG16Float, 4, false, false, false, true, true},
    {FORMAT_R8G8B8A8_UNORM, P::PixelFormatRGBA8Unorm, 4, false, false, false, true, true},
    {FORMAT_R8G8B8A8_SNORM, P::PixelFormatRGBA8Snorm, 4, false, false, false, true, true},
    {FORMAT_R8G8B8A8_UINT, P::PixelFormatRGBA8Uint, 4, false, false, true, true, true},
    {FORMAT_R8G8B8A8_SINT, P::PixelFormatRGBA8Sint, 4, false, false, true, true, true},
    {FORMAT_R8G8B8A8_SRGB, P::PixelFormatRGBA8Unorm_sRGB, 4, false, true, false, true, false},
    {FORMAT_B8G8R8A8_UNORM, P::PixelFormatBGRA8Unorm, 4, false, false, false, true, true},
    {FORMAT_B8G8R8A8_SRGB, P::PixelFormatBGRA8Unorm_sRGB, 4, false, true, false, true, false},
    {FORMAT_A2B10G10R10_UNORM_PACK32, P::PixelFormatRGB10A2Unorm, 4, false, false, false, true, true},
    {FORMAT_A2B10G10R10_UINT_PACK32, P::PixelFormatRGB10A2Uint, 4, false, false, true, true, true},
    {FORMAT_A2R10G10B10_UNORM_PACK32, P::PixelFormatBGR10A2Unorm, 4, false, false, false, true, true},
    {FORMAT_B10G11R11_UFLOAT_PACK32, P::PixelFormatRG11B10Float, 4, false, false, false, true, true},
    {FORMAT_E5B9G9R9_UFLOAT_PACK32, P::PixelFormatRGB9E5Float, 4, false, false, false, false, false},
    {FORMAT_R32G32_UINT, P::PixelFormatRG32Uint, 8, false, false, true, true, true},
    {FORMAT_R32G32_SINT, P::PixelFormatRG32Sint, 8, false, false, true, true, true},
    {FORMAT_R32G32_SFLOAT, P::PixelFormatRG32Float, 8, false, false, false, true, true},
    {FORMAT_R16G16B16A16_UNORM, P::PixelFormatRGBA16Unorm, 8, false, false, false, true, true},
    {FORMAT_R16G16B16A16_SNORM, P::PixelFormatRGBA16Snorm, 8, false, false, false, true, true},
    {FORMAT_R16G16B16A16_UINT, P::PixelFormatRGBA16Uint, 8, false, false, true, true, true},
    {FORMAT_R16G16B16A16_SINT, P::PixelFormatRGBA16Sint, 8, false, false, true, true, true},
    {FORMAT_R16G16B16A16_SFLOAT, P::PixelFormatRGBA16Float, 8, false, false, false, true, true},
    {FORMAT_R32G32B32A32_UINT, P::PixelFormatRGBA32Uint, 16, false, false, true, true, true},
    {FORMAT_R32G32B32A32_SINT, P::PixelFormatRGBA32Sint, 16, false, false, true, true, true},
    {FORMAT_R32G32B32A32_SFLOAT, P::PixelFormatRGBA32Float, 16, false, false, false, true, true},
    // BC formats are supported for sampling on Apple Silicon macOS (supportsBCTextureCompression).
    {FORMAT_BC1_RGB_UNORM_BLOCK, P::PixelFormatBC1_RGBA, 8, true, false, false, false, false},
    {FORMAT_BC1_RGB_SRGB_BLOCK, P::PixelFormatBC1_RGBA_sRGB, 8, true, true, false, false, false},
    {FORMAT_BC1_RGBA_UNORM_BLOCK, P::PixelFormatBC1_RGBA, 8, true, false, false, false, false},
    {FORMAT_BC1_RGBA_SRGB_BLOCK, P::PixelFormatBC1_RGBA_sRGB, 8, true, true, false, false, false},
    {FORMAT_BC2_UNORM_BLOCK, P::PixelFormatBC2_RGBA, 16, true, false, false, false, false},
    {FORMAT_BC2_SRGB_BLOCK, P::PixelFormatBC2_RGBA_sRGB, 16, true, true, false, false, false},
    {FORMAT_BC3_UNORM_BLOCK, P::PixelFormatBC3_RGBA, 16, true, false, false, false, false},
    {FORMAT_BC3_SRGB_BLOCK, P::PixelFormatBC3_RGBA_sRGB, 16, true, true, false, false, false},
    {FORMAT_BC4_UNORM_BLOCK, P::PixelFormatBC4_RUnorm, 8, true, false, false, false, false},
    {FORMAT_BC4_SNORM_BLOCK, P::PixelFormatBC4_RSnorm, 8, true, false, false, false, false},
    {FORMAT_BC5_UNORM_BLOCK, P::PixelFormatBC5_RGUnorm, 16, true, false, false, false, false},
    {FORMAT_BC5_SNORM_BLOCK, P::PixelFormatBC5_RGSnorm, 16, true, false, false, false, false},
    {FORMAT_BC6H_UFLOAT_BLOCK, P::PixelFormatBC6H_RGBUfloat, 16, true, false, false, false, false},
    {FORMAT_BC6H_SFLOAT_BLOCK, P::PixelFormatBC6H_RGBFloat, 16, true, false, false, false, false},
    {FORMAT_BC7_UNORM_BLOCK, P::PixelFormatBC7_RGBAUnorm, 16, true, false, false, false, false},
    {FORMAT_BC7_SRGB_BLOCK, P::PixelFormatBC7_RGBAUnorm_sRGB, 16, true, true, false, false, false},
};

}

std::optional<PixelFormatInfo> MapFormat(std::uint32_t vkFormat) {
    switch (vkFormat) {
        case FORMAT_D16_UNORM: return PixelFormatInfo{P::PixelFormatDepth16Unorm, 2, 1, 1, false, true, false, false, false, false, false};
        case FORMAT_D32_SFLOAT: return PixelFormatInfo{P::PixelFormatDepth32Float, 4, 1, 1, false, true, false, false, false, false, false};
        case FORMAT_S8_UINT: return PixelFormatInfo{P::PixelFormatStencil8, 1, 1, 1, false, false, true, false, true, false, false};
        case FORMAT_D32_SFLOAT_S8_UINT: return PixelFormatInfo{P::PixelFormatDepth32Float_Stencil8, 8, 1, 1, false, true, true, false, false, false, false};
        default: break;
    }
    for (const auto& e : kEntries) {
        if (e.vk != vkFormat) continue;
        PixelFormatInfo info;
        info.format = e.mtl;
        info.bytesPerElement = e.bytes;
        info.blockWidth = e.compressed ? 4u : 1u;
        info.blockHeight = e.compressed ? 4u : 1u;
        info.compressed = e.compressed;
        info.srgb = e.srgb;
        info.integer = e.integer;
        info.colorRenderable = e.renderable;
        info.shaderWritable = e.writable;
        if (vkFormat == FORMAT_B4G4R4A4_UNORM_PACK16) info.swizzle = {Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleRed, Mtl::TextureSwizzleAlpha};
        // BC1 without alpha decodes the 1-bit punch-through as opaque; Metal only has BC1_RGBA.
        if (vkFormat == FORMAT_BC1_RGB_UNORM_BLOCK || vkFormat == FORMAT_BC1_RGB_SRGB_BLOCK) info.swizzle[3] = Mtl::TextureSwizzleOne;
        return info;
    }
    return std::nullopt;
}

std::string FormatGapReason(std::uint32_t vkFormat) {
    switch (vkFormat) {
        case FORMAT_R32G32B32_UINT:
        case FORMAT_R32G32B32_SINT:
        case FORMAT_R32G32B32_SFLOAT: return "Metal has no 96-bit RGB32 texture format (guest formats 72-74); a texture of it needs an expand-to-RGBA32 conversion pass [GX-FMT-RGB32]";
        case FORMAT_A2B10G10R10_SNORM_PACK32:
        case FORMAT_A2B10G10R10_SINT_PACK32: return "Metal has no signed RGB10A2 format (guest formats 51/55); needs a conversion pass [GX-FMT-RGB10A2S]";
        case FORMAT_D16_UNORM_S8_UINT:
        case FORMAT_D24_UNORM_S8_UINT:
        case FORMAT_X8_D24_UNORM_PACK32: return "combined depth formats are mapped by MapDepthFormat, not MapFormat";
        default: return "VkFormat " + std::to_string(vkFormat) + " has no Metal mapping";
    }
}

HostDepthFormat MapDepthFormat(std::uint32_t vk, bool stencil, bool separateStencil) {
    HostDepthFormat host;
    const bool guestStencil = stencil || vk == FORMAT_D16_UNORM_S8_UINT || vk == FORMAT_D24_UNORM_S8_UINT || vk == FORMAT_D32_SFLOAT_S8_UINT;
    switch (vk) {
        case FORMAT_D16_UNORM:
        case FORMAT_D16_UNORM_S8_UINT:
            host.depthFormat = P::PixelFormatDepth16Unorm;
            host.guestBiasUnit = std::ldexp(1.0, -16);
            break;
        case FORMAT_D32_SFLOAT:
        case FORMAT_D32_SFLOAT_S8_UINT:
            host.depthFormat = P::PixelFormatDepth32Float;
            break;
        case FORMAT_X8_D24_UNORM_PACK32:
        case FORMAT_D24_UNORM_S8_UINT:
            // Apple GPUs have no 24-bit depth (Depth24Unorm_Stencil8 is Intel/AMD-Mac only).
            host.depthFormat = P::PixelFormatDepth32Float;
            host.widened = true;
            host.guestBiasUnit = std::ldexp(1.0, -24);
            break;
        case FORMAT_S8_UINT:
            host.stencilFormat = P::PixelFormatStencil8;
            return host;
        default:
            throw MetalBackendError("depth target format " + std::to_string(vk) + " has no host depth mapping");
    }
    if (!guestStencil) return host;
    if (separateStencil) {
        host.stencilFormat = P::PixelFormatStencil8;
        return host;
    }
    // Packed fallback: depth widened to 32-bit float for unorm guests.
    host.packed = true;
    host.widened = host.widened || host.depthFormat == P::PixelFormatDepth16Unorm;
    host.depthFormat = host.stencilFormat = P::PixelFormatDepth32Float_Stencil8;
    return host;
}

DepthBiasPlan PlanDepthBias(const HostDepthFormat& host, float constant, float slope, float clamp) {
    DepthBiasPlan plan;
    plan.slopeScale = slope;
    plan.clamp = clamp;
    if (!host.widened) {
        // Same representation on both sides: Metal applies the constant in the format's own unit.
        plan.encoderConstant = constant;
        return plan;
    }
    // Widened depth: a float32 attachment scales the constant by 2^(e-23) of the primitive, which no
    // single setDepthBias value reproduces for a unorm guest. The constant term moves into the last
    // pre-raster stage as an exact clip-space offset z_ndc += c * unit; slope and clamp stay on the
    // encoder. Needs recompiler support (item GX-DEPTHBIAS-WIDENED); the device refuses until then.
    if (constant != 0.0f) {
        plan.needsShaderOffset = true;
        plan.shaderOffset = static_cast<double>(constant) * host.guestBiasUnit;
    }
    return plan;
}

Mtl::TextureSwizzle MapSwizzle(std::uint32_t vk, Mtl::TextureSwizzle self) {
    switch (vk) {
        case COMPONENT_SWIZZLE_IDENTITY: return self;
        case COMPONENT_SWIZZLE_ZERO: return Mtl::TextureSwizzleZero;
        case COMPONENT_SWIZZLE_ONE: return Mtl::TextureSwizzleOne;
        case COMPONENT_SWIZZLE_R: return Mtl::TextureSwizzleRed;
        case COMPONENT_SWIZZLE_G: return Mtl::TextureSwizzleGreen;
        case COMPONENT_SWIZZLE_B: return Mtl::TextureSwizzleBlue;
        case COMPONENT_SWIZZLE_A: return Mtl::TextureSwizzleAlpha;
        default: throw MetalBackendError("invalid VkComponentSwizzle " + std::to_string(vk));
    }
}

std::array<Mtl::TextureSwizzle, 4> ComposeSwizzle(const std::array<Mtl::TextureSwizzle, 4>& format, const std::array<Mtl::TextureSwizzle, 4>& view) {
    std::array<Mtl::TextureSwizzle, 4> out{};
    for (std::size_t i = 0; i < 4; ++i) {
        const auto v = view[i];
        if (v == Mtl::TextureSwizzleZero || v == Mtl::TextureSwizzleOne) out[i] = v;
        else out[i] = format[static_cast<std::size_t>(v - Mtl::TextureSwizzleRed)];
    }
    return out;
}

Mtl::PixelFormat DetileElementFormat(std::uint32_t elementBytes) {
    switch (elementBytes) {
        case 1: return P::PixelFormatR8Uint;
        case 2: return P::PixelFormatR16Uint;
        case 4: return P::PixelFormatR32Uint;
        case 8: return P::PixelFormatRG32Uint;
        case 16: return P::PixelFormatRGBA32Uint;
        default: throw MetalBackendError("no detile element format for " + std::to_string(elementBytes) + " bytes");
    }
}

}
