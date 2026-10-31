// Guest image (T#) -> host Metal texture plan: the API-neutral half of AnyPS5's Texture / StorageTexture
// construction and ShaderResources image resolution (Graphics/src/Texture.cpp, ShaderResources.cpp
// resolveImageBinding, rev 7181fe9), producing what the Metal layer executes.
// SPDX-License-Identifier: GPL-2.0-only
//
// Upload path (same shape as AnyPS5's Texture constructor, minus the staging copy, since guest memory is
// GPU visible in place): detile the guest surface (tiled bytes read straight from the wrapped guest
// window) into a transient linear buffer with the buffer kernel, then blit buffer -> texture per
// (layer, level). This single path serves every format, including block-compressed ones (Metal cannot
// view a BC texture as an integer texture) and depth textures for comparison sampling (Metal cannot
// view a colour format as a depth format), exactly as AnyPS5 detiles to a buffer and copies to the
// VkImage.
// Write-back of a storage image the shader wrote (StorageTexture's role): blit texture -> transient
// linear buffer for the written level, then retile linear -> guest window with the same kernel. It is
// recorded right after the dispatch, so guest memory is authoritative again when the batch completes
// and the cache entry never holds the only copy (nothing to write back at eviction).
#ifndef ANYPS5_GFX_METAL_CORE_GUESTIMAGE_HPP
#define ANYPS5_GFX_METAL_CORE_GUESTIMAGE_HPP

#include "ApiValues.hpp"
#include "ArgumentBuffers.hpp"
#include "ColorMetadata.hpp"
#include "Detile.hpp"
#include "Formats.hpp"
#include "TextureCache.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Metal {

// T# destination selector (0 zero, 1 one, 4..7 R..A) -> VkComponentSwizzle (AnyPS5 ComponentSwizzleFor).
std::uint32_t ComponentSwizzleForDstSel(std::uint8_t dstSel);
// AnyPS5 TextureComponentChannel (TextureFormat.cpp): the three guest formats whose Vulkan format stores
// channels in another order (133 R5G6B5 -> BGRB, 134 A1R5G5B5 -> BGRA, 136 B4G4R4A4 -> ARGB).
std::uint32_t GuestComponentChannel(std::uint32_t guestFormat, std::uint32_t vkSwizzle);
// AnyPS5 ViewComponents: identity for converted formats (remapped guest formats), else dstSel through
// GuestComponentChannel.
std::array<std::uint32_t, 4> ViewComponents(const Graphics::GuestTextureResource& resource, bool convertedFormat);

// sRGB <-> UNORM twins of the 8-bit formats (storage images write the UNORM form, a sampler with
// force-degamma reads the sRGB form). nullopt: no twin.
std::optional<std::uint32_t> LinearTwin(std::uint32_t vkFormat);
std::optional<std::uint32_t> SrgbTwin(std::uint32_t vkFormat);

struct GuestImageRequest {
    Graphics::GuestTextureResource resource;  // DecodeTextureResource(words)
    std::uint32_t vkFormat = 0;               // AnyPS5 ResolveTextureFormat(resource.format)
    std::array<std::uint32_t, 4> components{};  // ViewComponents(resource, IsConvertedTextureFormat(format))
    Graphics::TextureTileMode tileMode{};     // == resource.tileMode (kept for clarity in tests)
    ShaderRecompiler::DescriptorImageShape shape = ShaderRecompiler::DescriptorImageShape::Image2D;
    TextureClass shaderClass{};               // the MSL type of the argument-buffer element
    bool storage = false;                     // DescriptorKind::StorageImage
    bool written = false;                     // storage: the shader stores to it (imageWritten)
    bool atomic = false;                      // storage: imageAtomic (32-bit texture atomics)
    bool atomic64 = false;                    // storage: imageAtomic64
    bool depthCompare = false;                // sampled: imageDepthCompare
    bool forcedSrgb = false;                  // sampled: a paired sampler forces degamma (ForcesDegammaOn)
    std::uint32_t storageMipOffset = 0;       // storage: consecutive identical descriptors address successive mips
    bool unnormalized = false;                // sampled: imageUnnormalized
    bool unnormalizedBaseLevel = false;       // sampled: imageUnnormalizedBaseLevel
    // GX-RT-HOST: the surface is also a render target (core/HostTargets). The key is unchanged (a target and a
    // T# over the same surface share one host texture); the texture gains MTLTextureUsageRenderTarget and
    // the plan carries surfaceRetiles, the write-back of the whole surface.
    bool renderTarget = false;
    // GX-TEX-DCC: AnyPS5 IsConvertedTextureFormat(resource.format) (DCC 0001/1110 clears of those throw there).
    bool convertedFormat = false;
    // GX-TEX-DCC: the keys over the surface's DCC metadata (resource.dccAddress, GuestImageDccKeyBytes key bytes),
    // read by the caller after the GPU work writing them (ClassifyDccKeys); required when dccAddress != 0, and
    // must be empty when it is 0. nullopt with a DCC surface = unreadable keys (refused).
    std::optional<DccKeyState> dccKeys;
};

// The DCC key bytes covering a guest image (AnyPS5 TextureClearKeys: one key per 256 bytes of the surface the
// T# describes, DccKeyBytes(guestBytes)).
std::size_t GuestImageDccKeyBytes(const Graphics::GuestTextureResource& resource);

// GX-TEX-MINLOD: the T#'s minimum-LOD clamp relative to its view's base level (AnyPS5 EffectiveMinLod - baseLevel),
// 0 without one. Folded into the samplers paired with the image (ClampToViewMinLod).
float ViewMinLod(const Graphics::GuestTextureResource& resource);

struct HostTextureDesc {
    Mtl::TextureType type = Mtl::TextureType2DArray;
    Mtl::PixelFormat format = Mtl::PixelFormatInvalid;
    std::uint32_t width = 1, height = 1, depth = 1, mipCount = 1, arrayLength = 1;
    // MTLTextureUsage bits the request needs (ShaderRead always): a cached texture lacking one of them
    // is recreated with the union.
    bool shaderWrite = false;
    bool shaderAtomic = false;
    bool pixelFormatView = false;
    bool renderTarget = false;  // MTLTextureUsageRenderTarget (GX-RT-HOST: colour/depth attachments)
    std::uint64_t bytes = 0;  // allocation estimate (linear bytes of every level and layer)
    bool operator==(const HostTextureDesc&) const = default;
};

struct HostViewDesc {
    Mtl::TextureType type = Mtl::TextureType2D;
    Mtl::PixelFormat format = Mtl::PixelFormatInvalid;
    std::uint32_t baseLevel = 0, levelCount = 1, baseSlice = 0, sliceCount = 1;
    std::array<Mtl::TextureSwizzle, 4> swizzle{Mtl::TextureSwizzleRed, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleAlpha};
    bool operator==(const HostViewDesc&) const = default;
    std::uint64_t Hash() const;
};

// One blit between the transient linear buffer and a texture subresource (both directions use it).
struct BufferTextureCopy {
    std::uint64_t linearOffset = 0;
    std::uint32_t bytesPerRow = 0;
    std::uint32_t bytesPerImage = 0;  // 0 except for 2D-array and 3D textures (Metal rule)
    std::uint32_t level = 0;
    std::uint32_t slice = 0;          // array slice (0 for 3D)
    std::uint32_t originZ = 0;        // depth slice (3D)
    std::uint32_t width = 0, height = 0;  // texels of the level
};

struct GuestImagePlan {
    TextureKey key;
    HostTextureDesc texture;
    HostViewDesc view;
    std::uint64_t guestBase = 0;
    std::uint64_t guestBytes = 0;
    std::uint32_t elementBytes = 0;
    // Upload: detiles read the guest window at (window offset of guestBase) + sourceBindOffset and write
    // the transient linear buffer of uploadLinearBytes; then `uploadCopies` blit it into the texture.
    std::uint64_t uploadLinearBytes = 0;
    std::vector<DetileDispatch> uploadDetiles;
    std::vector<BufferTextureCopy> uploadCopies;
    // Write-back (storage && written): `writeBackCopies` blit the level into a transient linear buffer
    // of writeBackLinearBytes, then `writeBackRetiles` store it into the guest window.
    std::uint64_t writeBackLinearBytes = 0;
    std::vector<BufferTextureCopy> writeBackCopies;
    std::vector<DetileDispatch> writeBackRetiles;
    std::uint32_t storageLevel = 0;
    // A storage write over a fast-cleared DCC image must publish uncompressed keys
    // after the texel write-back (AnyPS5 MarkDccUncompressed).
    std::uint64_t dccKeyAddress = 0;
    std::uint64_t dccKeyBytes = 0;
    bool dccKeysNeedUncompress = false;
    // Render target (request.renderTarget): write-back of every (layer, level) the surface holds, the inverse
    // of the upload: `uploadCopies` blit the texture into a transient linear buffer of uploadLinearBytes (same
    // layout), then these retile it into the guest window (one per upload detile, same order).
    std::vector<DetileDispatch> surfaceRetiles;
    // GX-TEX-DCC (AnyPS5 TextureClearKeys / ReadTextureSurface): uniform fast-clear keys make the surface read
    // as one texel whatever its bytes hold. Then the upload reads no guest bytes: `uploadDetiles` is empty and
    // the transient linear buffer (uploadLinearBytes) is filled with this 16-byte pattern (the texel repeated,
    // anyps5_fill_pattern16 from byte 0) before `uploadCopies`. key.contents names the clear.
    std::optional<std::array<std::uint32_t, 4>> uploadFill;
    DccKeyState dccKeys = DccKeyState::Uncompressed;  // the keys the plan honoured (Uncompressed without DCC)
    // GX-TEX-MINLOD (sampled images): ViewMinLod(resource); every sampler paired with the image must carry it.
    float viewMinLod = 0.0f;
};

// Throws MetalBackendError for a request AnyPS5 also refuses (shape/dimension disagreement, invalid
// view), NotImplemented naming its tracker item for a path not written on Metal yet (DCC keys other than
// uncompressed or a uniform 0000/0001/1110/1111 clear of an encodable format, stores to a fast-cleared image,
// 64-bit image atomics, cube/MSAA/buffer MSL types), MetalBackendError for an MSL texture1d binding (shaderc lowers
// 1D images to texture2d, GX-TEX-1DMIP), and
// MetalBackendError naming the format for formats Metal cannot hold.
GuestImagePlan PlanGuestImage(const GuestImageRequest& request);

}

#endif
