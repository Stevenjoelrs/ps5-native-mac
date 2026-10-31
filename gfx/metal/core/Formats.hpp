// VkFormat (as AnyPS5 resolves guest formats, Graphics/src/TextureFormat.cpp) -> MTLPixelFormat.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_FORMATS_HPP
#define ANYPS5_GFX_METAL_CORE_FORMATS_HPP

#include "ApiValues.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace AgcDriver::Metal {

struct PixelFormatInfo {
    Mtl::PixelFormat format = Mtl::PixelFormatInvalid;
    // Bytes of one element: a texel, or a 4x4 block for block-compressed formats.
    std::uint32_t bytesPerElement = 0;
    std::uint32_t blockWidth = 1;
    std::uint32_t blockHeight = 1;
    bool compressed = false;
    bool depth = false;
    bool stencil = false;
    bool srgb = false;
    bool integer = false;
    // Usable as a colour attachment on Apple GPUs (Metal feature set tables, Apple7+).
    bool colorRenderable = false;
    // Usable with shader write/atomic access (access::write / read_write) on Apple7+.
    bool shaderWritable = false;
    // Extra channel swizzle that makes the Metal format read like the Vulkan one (identity for all
    // but B4G4R4A4, which Metal only has as ABGR4 with red and blue swapped).
    std::array<Mtl::TextureSwizzle, 4> swizzle{Mtl::TextureSwizzleRed, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleAlpha};
};

// The Metal format holding the same bits as `vkFormat`; nullopt when Metal has no format with that
// memory layout (12-byte RGB32, RGB10A2 SNORM/SINT, X8_D24): the caller must refuse loudly
// (FormatGapReason says why); there is never a silent substitute for a sampled or rendered surface.
std::optional<PixelFormatInfo> MapFormat(std::uint32_t vkFormat);
std::string FormatGapReason(std::uint32_t vkFormat);

// Host depth/stencil attachments for a guest depth target (METAL_DESIGN §6.3, corrected by review G-0).
// AnyPS5's guest depth targets have separate Z and stencil planes. Apple GPUs support separate depth and
// stencil attachments (Metal feature set tables: Apple2+), so the default plan mirrors the guest
// exactly: Z16 -> Depth16Unorm, Z32F -> Depth32Float, stencil -> its own Stencil8 attachment. Only a
// guest 24-bit depth (not produced by AnyPS5's PS5 decode, kept for completeness) is widened, since
// Apple GPUs have no 24-bit depth. `separateStencil = false` selects the packed fallback
// (Depth32Float_Stencil8) that applies only if the Mac synthetic test GX-VERIFY-SEPARATE-STENCIL fails.
struct HostDepthFormat {
    Mtl::PixelFormat depthFormat = Mtl::PixelFormatInvalid;    // depth attachment
    Mtl::PixelFormat stencilFormat = Mtl::PixelFormatInvalid;  // stencil attachment (Invalid: none)
    bool packed = false;    // one texture is both attachments (fallback only)
    // True when the host stores depth at higher precision than the guest: the constant depth-bias term
    // cannot be expressed through setDepthBias exactly.
    bool widened = false;
    // One guest depth unit of the constant bias term (2^-16 unorm16, 2^-24 unorm24; 0 for float depth,
    // whose unit is exponent dependent and identical on both sides).
    double guestBiasUnit = 0.0;
};
HostDepthFormat MapDepthFormat(std::uint32_t vkDepthFormat, bool stencilPresent, bool separateStencil = true);

// Depth bias as it reaches the encoder: setDepthBias(constant, slope, clamp), plus a clip-space
// constant `shaderOffset` (depth units) the last pre-raster stage must add when `needsShaderOffset`
// (only for a widened host format; never on the default M5 plan).
struct DepthBiasPlan {
    float encoderConstant = 0.0f;
    float slopeScale = 0.0f;
    float clamp = 0.0f;
    bool needsShaderOffset = false;
    double shaderOffset = 0.0;
};
DepthBiasPlan PlanDepthBias(const HostDepthFormat& host, float constant, float slope, float clamp);

// VkComponentSwizzle (IDENTITY resolves to `self`, the component's own channel) -> MTLTextureSwizzle.
Mtl::TextureSwizzle MapSwizzle(std::uint32_t vkSwizzle, Mtl::TextureSwizzle self);
// Composition: first `format` (a format's own fix-up), then the view's swizzle on top.
std::array<Mtl::TextureSwizzle, 4> ComposeSwizzle(const std::array<Mtl::TextureSwizzle, 4>& format, const std::array<Mtl::TextureSwizzle, 4>& view);

// The 1/2/4/8/16-byte unsigned integer format the detile kernels write through (TextureDetiler
// ImageElementFormat): R8Uint, R16Uint, R32Uint, RG32Uint, RGBA32Uint.
Mtl::PixelFormat DetileElementFormat(std::uint32_t elementBytes);

}

#endif
