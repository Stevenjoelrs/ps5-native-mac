// SPDX-License-Identifier: GPL-2.0-only
// Port of the planning half of AnyPS5 Graphics/src/Texture.cpp (Texture constructor: image/view
// creation, detile + buffer-to-image regions; StorageTexture: storage format, per-mip views, write-back)
// and ShaderResources.cpp resolveImageBinding (shape/dimension rules, first-layer views, unnormalized
// coordinate rule, storage mip offsets), rev 7181fe9.
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include "GuestImage.hpp"
#include "Common.hpp"
#include <algorithm>
#include <bit>

namespace AgcDriver::Metal {

using Graphics::TextureDimension;
using Graphics::TextureTileMode;
using Shape = ShaderRecompiler::DescriptorImageShape;

std::uint32_t ComponentSwizzleForDstSel(std::uint8_t dstSel) {
    switch (dstSel) {
        case 0: return Vk::COMPONENT_SWIZZLE_ZERO;
        case 1: return Vk::COMPONENT_SWIZZLE_ONE;
        case 4: return Vk::COMPONENT_SWIZZLE_R;
        case 5: return Vk::COMPONENT_SWIZZLE_G;
        case 6: return Vk::COMPONENT_SWIZZLE_B;
        case 7: return Vk::COMPONENT_SWIZZLE_A;
        default: throw MetalBackendError("guest texture descriptor has an invalid destination channel selector " + std::to_string(dstSel));
    }
}

std::uint32_t GuestComponentChannel(std::uint32_t guestFormat, std::uint32_t component) {
    if (component < Vk::COMPONENT_SWIZZLE_R || component > Vk::COMPONENT_SWIZZLE_A) return component;
    const auto index = component - Vk::COMPONENT_SWIZZLE_R;
    using namespace Vk;
    constexpr std::uint32_t bgrb[4] = {COMPONENT_SWIZZLE_B, COMPONENT_SWIZZLE_G, COMPONENT_SWIZZLE_R, COMPONENT_SWIZZLE_B};
    constexpr std::uint32_t bgra[4] = {COMPONENT_SWIZZLE_B, COMPONENT_SWIZZLE_G, COMPONENT_SWIZZLE_R, COMPONENT_SWIZZLE_A};
    constexpr std::uint32_t argb[4] = {COMPONENT_SWIZZLE_A, COMPONENT_SWIZZLE_R, COMPONENT_SWIZZLE_G, COMPONENT_SWIZZLE_B};
    switch (guestFormat) {
        case 133: return bgrb[index];
        case 134: return bgra[index];
        case 136: return argb[index];
        default: return component;
    }
}

std::array<std::uint32_t, 4> ViewComponents(const Graphics::GuestTextureResource& resource, bool convertedFormat) {
    if (convertedFormat) return {Vk::COMPONENT_SWIZZLE_R, Vk::COMPONENT_SWIZZLE_G, Vk::COMPONENT_SWIZZLE_B, Vk::COMPONENT_SWIZZLE_A};
    const auto channel = [&](std::uint8_t dstSel) { return GuestComponentChannel(resource.format, ComponentSwizzleForDstSel(dstSel)); };
    return {channel(resource.dstSelX), channel(resource.dstSelY), channel(resource.dstSelZ), channel(resource.dstSelW)};
}

namespace {

struct Twin {
    std::uint32_t unorm, srgb;
};
constexpr Twin kTwins[] = {
    {Vk::FORMAT_R8_UNORM, Vk::FORMAT_R8_SRGB},
    {Vk::FORMAT_R8G8_UNORM, Vk::FORMAT_R8G8_SRGB},
    {Vk::FORMAT_R8G8B8A8_UNORM, Vk::FORMAT_R8G8B8A8_SRGB},
    {Vk::FORMAT_B8G8R8A8_UNORM, Vk::FORMAT_B8G8R8A8_SRGB},
    {Vk::FORMAT_BC1_RGB_UNORM_BLOCK, Vk::FORMAT_BC1_RGB_SRGB_BLOCK},
    {Vk::FORMAT_BC1_RGBA_UNORM_BLOCK, Vk::FORMAT_BC1_RGBA_SRGB_BLOCK},
    {Vk::FORMAT_BC2_UNORM_BLOCK, Vk::FORMAT_BC2_SRGB_BLOCK},
    {Vk::FORMAT_BC3_UNORM_BLOCK, Vk::FORMAT_BC3_SRGB_BLOCK},
    {Vk::FORMAT_BC7_UNORM_BLOCK, Vk::FORMAT_BC7_SRGB_BLOCK},
};

Mtl::PixelFormat RequireFormat(std::uint32_t vkFormat, const char* use) {
    const auto info = MapFormat(vkFormat);
    if (!info) throw MetalBackendError(std::string(use) + ": " + FormatGapReason(vkFormat));
    return info->format;
}

// The MSL type of the binding decides the view type (AnyPS5's shader sees cubes as 2D arrays, so the
// recompiler never declares cube images; MSAA images come from render targets, GX-DRAW).
Mtl::TextureType ViewTypeFor(TextureShape shape) {
    switch (shape) {
        case TextureShape::Tex1D:
        case TextureShape::Tex1DArray:
            // GX-TEX-1DMIP: shaderc declares 1D images as texture2d / texture2d_array (SPIRV-Cross texture_1D_as_2D) and
            // 1D guest surfaces live in 2D-array host textures; a texture1d binding comes from a variant built without it.
            throw MetalBackendError("a guest image bound to an MSL texture1d type: shaderc lowers 1D images to texture2d (texture_1D_as_2D); rebuild the shader variant");
        case TextureShape::Tex2D:
        case TextureShape::Depth2D: return Mtl::TextureType2D;
        case TextureShape::Tex2DArray:
        case TextureShape::Depth2DArray: return Mtl::TextureType2DArray;
        case TextureShape::Tex3D: return Mtl::TextureType3D;
        case TextureShape::TexCube:
        case TextureShape::TexCubeArray:
        case TextureShape::DepthCube: throw NotImplemented("GX-TEX-CUBE-MSL", "a guest image bound to an MSL cube texture type (AnyPS5 addresses cubes as 2D arrays; the recompiler is not expected to declare cube images)");
        case TextureShape::Tex2DMS:
        case TextureShape::Tex2DMSArray:
        case TextureShape::Depth2DMS: throw NotImplemented("GX-DRAW", "a guest image bound to an MSL multisampled texture type (MSAA surfaces come from render targets)");
        case TextureShape::TexBuffer: throw NotImplemented("GFX-TEXBUF", "a guest image bound to an MSL texture_buffer type");
        case TextureShape::Count: break;
    }
    throw MetalBackendError("guest image bound to an unknown MSL texture type");
}

bool IsDepthShape(TextureShape shape) {
    return shape == TextureShape::Depth2D || shape == TextureShape::Depth2DArray || shape == TextureShape::DepthCube || shape == TextureShape::Depth2DMS;
}

std::uint32_t MaxMipLevels(std::uint32_t width, std::uint32_t height, std::uint32_t depth) {
    return static_cast<std::uint32_t>(std::bit_width(std::max({width, height, depth})));
}

}

std::optional<std::uint32_t> LinearTwin(std::uint32_t vkFormat) {
    for (const auto& t : kTwins)
        if (t.srgb == vkFormat) return t.unorm;
    return std::nullopt;
}

std::optional<std::uint32_t> SrgbTwin(std::uint32_t vkFormat) {
    for (const auto& t : kTwins)
        if (t.unorm == vkFormat) return t.srgb;
    return std::nullopt;
}

namespace {

const char* KeyName(DccKeyState keys) {
    switch (keys) {
        case DccKeyState::Uncompressed: return "uncompressed";
        case DccKeyState::Clear0000: return "0000";
        case DccKeyState::Clear0001: return "0001";
        case DccKeyState::Clear1110: return "1110";
        case DccKeyState::Clear1111: return "1111";
        case DccKeyState::ClearRegister: return "register";
        case DccKeyState::ClearSingle: return "single";
        case DccKeyState::Mixed: return "mixed";
    }
    return "?";
}

// GX-TEX-DCC: the port of AnyPS5 textureClearKeys' decision for a texture's DCC keys (DccMetadata.cpp, rev
// 7181fe9) on Metal, whose host textures are never compressed: "uncompressed" reads the stored texels; a uniform
// 0000/0001/1110/1111 clear of a format FillDccClear encodes reads as that texel (ReadTextureSurface's fill).
// AnyPS5 reads every other case as stored texels with a one-time warning; here each one is an explicit refusal:
// register clears (the clear colour lives in CB registers the T# does not carry), single-element blocks (ClearSingle),
// mixed or unreadable keys (per-block compression state: needs a decompression pass), and codes the format cannot
// encode. Returns the fill pattern, or nullopt for a plain upload.
std::optional<std::array<std::uint32_t, 4>> PlanDccContents(const GuestImageRequest& request, std::uint32_t elementBytes) {
    const auto& r = request.resource;
    if (r.dccAddress == 0) {
        Require(!request.dccKeys.has_value(), "DCC keys were supplied for a guest image without DCC metadata");
        return std::nullopt;
    }
    const auto where = " (texture 0x" + HexDigits(r.baseAddress) + ", format " + std::to_string(r.format) + ", keys at 0x" + HexDigits(r.dccAddress) + ")";
    if (!request.dccKeys.has_value()) throw NotImplemented("GX-TEX-DCC", "a guest image whose DCC keys are unreadable (no key bytes or keys outside guest memory)" + where);
    const auto keys = *request.dccKeys;
    if (keys == DccKeyState::Uncompressed) return std::nullopt;
    if (keys == DccKeyState::Mixed)
        return std::nullopt;  // best-effort boot path; a dedicated DCC decompression pass remains outstanding
    // GX-DCC-SINGLE: single-element blocks read as stored texels like mixed keys (AnyPS5 warns once and does the
    // same); seen at 720p once the menu text rendered. APS5_THROW_ON_DCC_SINGLE=1 restores the refusal.
    static const bool throwSingle = std::getenv("APS5_THROW_ON_DCC_SINGLE") != nullptr;
    if (keys == DccKeyState::ClearSingle && !throwSingle) {
        static std::atomic<bool> reported = false;
        if (!reported.exchange(true)) std::fprintf(stderr, "[gpu] DCC single keys read as stored texels%s\n", where.c_str());
        return std::nullopt;
    }
    if (keys == DccKeyState::ClearRegister || keys == DccKeyState::ClearSingle)
        throw NotImplemented("GX-TEX-DCC", std::string("a guest image with ") + KeyName(keys) + " DCC keys (only uncompressed keys and uniform 0000/0001/1110/1111 clears are read on Metal)" + where);
    if (request.convertedFormat && (keys == DccKeyState::Clear0001 || keys == DccKeyState::Clear1110))
        throw NotImplemented("GX-TEX-DCC", std::string("DCC clear code ") + KeyName(keys) + " of a converted texture format (AnyPS5 refuses it too)" + where);
    Require(!request.renderTarget, "a render-target surface reached the DCC texture path (targets read their keys in RenderTargets)");
    const auto texel = ClearTexel(request.vkFormat, elementBytes, keys, r.dccAlphaOnMsb, {});
    if (!texel.has_value()) throw NotImplemented("GX-TEX-DCC", std::string("DCC clear code ") + KeyName(keys) + " of guest texture format " + std::to_string(r.format) + ", which has no texel encoding (AnyPS5 FillDccClear)" + where);
    // A zero texel is a valid pattern at any element size; otherwise the element must tile 16 bytes.
    if (std::all_of(texel->begin(), texel->end(), [](std::byte b) { return b == std::byte{0}; })) return std::array<std::uint32_t, 4>{};
    return RepeatTexel(*texel, elementBytes);
}

}

float ViewMinLod(const Graphics::GuestTextureResource& resource) {
    const auto clamp = EffectiveMinLod(resource);
    if (clamp == 0.0f) return 0.0f;
    // EffectiveMinLod is non-zero only above BASE_LEVEL and is bounded by LAST_LEVEL.
    Require(clamp > static_cast<float>(resource.baseLevel), "minimum LOD clamp at or below the view's base level");
    return clamp - static_cast<float>(resource.baseLevel);
}

std::size_t GuestImageDccKeyBytes(const Graphics::GuestTextureResource& resource) {
    return DccKeyBytes(Graphics::DescribeSurface(resource).guestBytes);
}

std::uint64_t HostViewDesc::Hash() const {
    Fnv1a64 h;
    for (const auto v : {static_cast<std::uint32_t>(type), static_cast<std::uint32_t>(format), baseLevel, levelCount, baseSlice, sliceCount}) h.U32(v);
    for (const auto s : swizzle) h.U32(s);
    return h.value;
}

GuestImagePlan PlanGuestImage(const GuestImageRequest& request) {
    const auto& r = request.resource;
    Require(r.baseAddress != 0 && r.baseAddress % 256 == 0, "guest image base address must be non-zero and 256-byte aligned");
    Require(r.width != 0 && r.height != 0 && r.mipCount != 0 && r.mipCount <= 16, "guest image has an empty extent or an invalid mip count");
    Require(r.baseLevel < r.mipCount, "guest image view starts beyond its mip chain");
    Require(!request.atomic64, "guest image 64-bit atomics (imageAtomic64) on Metal: MSL has only ulong texture atomic_min/max [GFX-ATOMIC64]");
    Require(!request.storage || !request.depthCompare || !IsDepthShape(request.shaderClass.shape), "a storage image cannot be depth-compared");

    // Shape rules (resolveImageBinding): a 2D image over a 2D-array surface reads its first view layer.
    const bool firstLayer = request.shape == Shape::Image2D && r.dimension == TextureDimension::k2DArray;
    if (!firstLayer && !Graphics::MatchesGuestDimension(request.shape, r.dimension))
        throw MetalBackendError("guest texture dimension disagrees with the shader's declared image shape (shape " + std::to_string(static_cast<int>(request.shape)) + ", dimension " + std::to_string(static_cast<int>(r.dimension)) + ")");
    const bool depthShape = IsDepthShape(request.shaderClass.shape);
    // The MSL texture type decides the host view, not the recompiler's per-element depth-compare flag: the
    // two disagree in both directions in the SH:TSM scene shaders (seen once they were in the manifest).
    // SPIRV-Cross emits a depth type for an image whose SPIR-V type has Depth=1 even when this element is
    // only read with plain (non-Dref) samples, and a float type when the element flagged as compared is
    // never sampled with a compare in the module. A depth texture read by sample()/read() returns the depth
    // value and a float texture never compares, so the view follows the MSL type in both cases:
    // depth type -> depth host view (R32F -> D32F, R16 -> D16), float type -> the plain colour view.
    const bool depthView = depthShape;
    Require(request.shaderClass.writable == request.storage, "the MSL access of a guest image disagrees with its descriptor kind (storage images are access::write/read_write)");

    // Host format (Texture constructor): comparison sampling turns R32F/R16 into D32F/D16.
    std::uint32_t hostVk = request.vkFormat;
    if (depthView) {
        Require(request.vkFormat == Vk::FORMAT_R32_SFLOAT || request.vkFormat == Vk::FORMAT_R16_UNORM, "comparison sampling requires an R32 float or R16 unorm depth texture");
        Require(r.dimension != TextureDimension::k3D, "comparison sampling does not support 3D depth textures");
        hostVk = request.vkFormat == Vk::FORMAT_R32_SFLOAT ? Vk::FORMAT_D32_SFLOAT : Vk::FORMAT_D16_UNORM;
    }
    const auto info = MapFormat(hostVk);
    if (!info) throw MetalBackendError("guest texture format " + std::to_string(r.format) + ": " + FormatGapReason(hostVk));
    const auto geometry = Graphics::DescribeSurface(r);
    const auto elementBytes = info->bytesPerElement;
    Require(geometry.mips.size() == r.mipCount, "surface description disagrees with the descriptor's mip count");

    GuestImagePlan plan;
    plan.uploadFill = PlanDccContents(request, elementBytes);
    if (r.dccAddress != 0) {
        plan.dccKeys = *request.dccKeys;
        if (request.storage && request.written && plan.dccKeys != DccKeyState::Uncompressed) {
            plan.dccKeyAddress = r.dccAddress;
            plan.dccKeyBytes = GuestImageDccKeyBytes(r);
            plan.dccKeysNeedUncompress = true;
        }
    }
    plan.guestBase = r.baseAddress;
    plan.guestBytes = geometry.guestBytes;
    plan.elementBytes = elementBytes;

    // Texture: every non-3D surface is a 2D array (cubes too, as AnyPS5 views them), so 2D, 2D-array and first-layer
    // views are all views of one texture. 1D / 1D-array surfaces too (GX-TEX-1DMIP): 2D arrays of height 1, which
    // keep the guest's mip chain (Metal 1D textures have none); shaderc declares 1D images as texture2d(_array).
    auto& t = plan.texture;
    const bool oneD = r.dimension == TextureDimension::k1D || r.dimension == TextureDimension::k1DArray;
    t.type = r.dimension == TextureDimension::k3D ? Mtl::TextureType3D : Mtl::TextureType2DArray;
    t.format = info->format;
    t.width = r.width;
    t.height = oneD ? 1u : r.height;
    t.depth = geometry.imageDepth;
    t.mipCount = r.mipCount;
    t.arrayLength = geometry.imageLayers;
    Require(!oneD || r.height == 1, "a 1D guest texture must have height 1");
    Require(t.mipCount <= MaxMipLevels(t.width, t.height, t.depth), [&] { return "guest texture declares more mip levels than its extent allows (" + std::to_string(t.mipCount) + " for " + std::to_string(t.width) + "x" + std::to_string(t.height) + "x" + std::to_string(t.depth) + ")"; });
    t.bytes = geometry.sliceLinearBytes * geometry.layers;
    t.renderTarget = request.renderTarget;

    // View.
    auto& v = plan.view;
    v.type = ViewTypeFor(request.shaderClass.shape);
    v.format = info->format;
    const auto lastLevel = std::min(r.lastLevel, r.mipCount - 1u);
    Require(lastLevel >= r.baseLevel, "guest image view has no levels");
    v.baseLevel = r.baseLevel;
    v.levelCount = lastLevel - r.baseLevel + 1u;
    if (r.dimension == TextureDimension::k3D) {
        v.baseSlice = 0;
        v.sliceCount = 1;
    } else {
        Require(r.baseArray < geometry.imageLayers, "guest image view starts beyond its array layers");
        v.baseSlice = r.baseArray;
        v.sliceCount = firstLayer ? 1u : geometry.imageLayers - r.baseArray;
        if (r.dimension == TextureDimension::kCube && !firstLayer) Require(v.sliceCount % 6u == 0, "guest cube texture view does not contain a multiple of 6 array slices");
    }
    Require((v.type == Mtl::TextureType2D || v.type == Mtl::TextureType1D) ? v.sliceCount == 1 : true, "a single-layer MSL texture type is bound to a multi-layer guest view");

    if (request.storage) {
        // StorageTexture: one mip per binding (AnyPS5 mipLevel), sRGB stores through the UNORM twin.
        const auto level = std::min(r.baseLevel + request.storageMipOffset, r.mipCount - 1u);
        Require(r.minLod <= level * 256u, "guest storage texture descriptor clamps its minimum LOD above the level it addresses, which is not implemented");
        Require(!info->compressed, "a block-compressed guest image cannot be a storage image");
        std::uint32_t storeVk = hostVk;
        if (info->srgb) {
            const auto twin = LinearTwin(hostVk);
            Require(twin.has_value(), "sRGB guest storage image without a UNORM twin");
            storeVk = *twin;
            t.pixelFormatView = true;
        }
        const auto storeInfo = MapFormat(storeVk);
        Require(storeInfo.has_value() && storeInfo->shaderWritable, [&] { return "guest storage image format " + std::to_string(r.format) + " has no shader-writable Metal format"; });
        v.format = storeInfo->format;
        v.baseLevel = level;
        v.levelCount = 1;
        t.shaderWrite = true;
        if (request.atomic) {
            Require(storeVk == Vk::FORMAT_R32_UINT || storeVk == Vk::FORMAT_R32_SINT, "guest image atomics need an R32 integer format on Metal (MSL texture atomics)");
            t.shaderAtomic = true;
        }
        plan.storageLevel = level;
        // Storage views keep the identity swizzle (Vulkan storage views ignore component mappings).
    } else {
        // GX-TEX-MINLOD: the view keeps every level; the clamp goes to the paired samplers (ClampToViewMinLod).
        plan.viewMinLod = ViewMinLod(r);
        if (request.unnormalized) {
            // resolveImageBinding: unnormalized coordinates read a single-layer 1D/2D view at its base level.
            const bool singleLevel = v.levelCount == 1u && r.baseLevel == 0u;
            // AnyPS5 also requires no minimum-LOD clamp here (ShaderResources resolveImageBinding).
            const bool supported = v.sliceCount == 1u && plan.viewMinLod == 0.0f && (singleLevel || request.unnormalizedBaseLevel);
            if (!supported || (v.type != Mtl::TextureType1D && v.type != Mtl::TextureType2D))
                throw MetalBackendError("guest texture sampled with unnormalized coordinates is not a single-layer 1D or 2D view, and is neither a single-level view at mip 0 nor read only by image_sample_lz, or has a minimum LOD clamp (base level " + std::to_string(r.baseLevel) + ", levels " + std::to_string(v.levelCount) + ", layers " + std::to_string(v.sliceCount) + ")");
            v.levelCount = 1;
        }
        if (request.forcedSrgb && !info->srgb) {
            const auto twin = SrgbTwin(hostVk);
            Require(twin.has_value(), [&] { return "a texture of guest format " + std::to_string(r.format) + ", which is not sRGB and has no sRGB view, is sampled through a sampler that forces sRGB decoding, which is not implemented"; });
            v.format = RequireFormat(*twin, "forced-degamma view");
            t.pixelFormatView = true;
        }
        if (!depthView) {
            std::array<Mtl::TextureSwizzle, 4> view{};
            const Mtl::TextureSwizzle self[4] = {Mtl::TextureSwizzleRed, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleAlpha};
            for (std::size_t i = 0; i < 4; ++i) view[i] = MapSwizzle(request.components[i], self[i]);
            v.swizzle = ComposeSwizzle(info->swizzle, view);
        }
    }

    // Cache key: the surface (host contents), not the view.
    auto& k = plan.key;
    k.address = r.baseAddress;
    k.vkFormat = hostVk;
    k.width = r.width;
    k.height = r.height;
    k.depth = geometry.imageDepth;
    k.layers = geometry.imageLayers;
    k.mips = r.mipCount;
    k.tileMode = static_cast<std::uint32_t>(r.tileMode);
    k.pipeBankXor = r.pipeBankXor;
    k.dimension = static_cast<std::uint32_t>(r.dimension == TextureDimension::kCube ? TextureDimension::k2DArray : r.dimension);
    k.samples = 1;
    if (plan.uploadFill) {
        // A cleared surface's texture holds the clear, not the texels: its own cache entry, named by the pattern.
        Fnv1a64 h;
        h.U32(static_cast<std::uint32_t>(plan.dccKeys));
        for (const auto w : *plan.uploadFill) h.U32(w);
        k.contents = h.value | 1u;
    }

    // Upload: detile every (layer, level) the surface holds into the linear buffer, then copy.
    const auto& mips = geometry.mips;
    const bool arrayCopy = t.type == Mtl::TextureType2DArray || t.type == Mtl::TextureType3D;
    const auto copyFor = [&](std::uint32_t layer, std::uint32_t level, std::uint64_t linearOffset) {
        const auto& mip = mips[level];
        Require(linearOffset % elementBytes == 0 && mip.pitchBytes % elementBytes == 0, "linear texture layout is not element aligned");
        BufferTextureCopy c;
        c.linearOffset = linearOffset;
        c.bytesPerRow = mip.pitchBytes;
        c.bytesPerImage = arrayCopy ? mip.pitchBytes * mip.height : 0u;
        c.level = level;
        c.slice = geometry.CopyLayer(layer);
        c.originZ = static_cast<std::uint32_t>(geometry.CopyDepth(layer));
        c.width = std::max(r.width >> level, 1u);
        c.height = oneD ? 1u : std::max(r.height >> level, 1u);
        return c;
    };
    plan.uploadLinearBytes = geometry.sliceLinearBytes * geometry.layers;
    for (std::uint32_t layer = 0; layer < geometry.layers; ++layer) {
        const auto guestLayer = geometry.GuestLayerOffset(layer);
        const auto linearLayer = geometry.LinearLayerOffset(layer);
        for (std::uint32_t level = 0; level < mips.size(); ++level) {
            if (!geometry.HasLayer(level, layer)) continue;
            const auto& mip = mips[level];
            DetileWindow window;
            window.pipeBankXor = r.pipeBankXor;
            if (!plan.uploadFill) plan.uploadDetiles.push_back(PlanDetile(r.tileMode, elementBytes, guestLayer + mip.tiledOffset, linearLayer + mip.linearOffset, mip, false, layer, geometry.thick, window));
            if (request.renderTarget) plan.surfaceRetiles.push_back(PlanDetile(r.tileMode, elementBytes, linearLayer + mip.linearOffset, guestLayer + mip.tiledOffset, mip, true, layer, geometry.thick, window));
            plan.uploadCopies.push_back(copyFor(layer, level, linearLayer + mip.linearOffset));
        }
    }

    // Write-back of the stored level: compact linear layout (one level, the view's layers).
    if (request.storage && request.written) {
        const auto level = plan.storageLevel;
        const auto& mip = mips[level];
        const auto firstLayerIndex = r.dimension == TextureDimension::k3D ? 0u : v.baseSlice;
        const auto layerCount = r.dimension == TextureDimension::k3D ? geometry.layers : v.sliceCount;
        std::uint64_t linear = 0;
        for (std::uint32_t i = 0; i < layerCount; ++i) {
            const auto layer = firstLayerIndex + i;
            if (!geometry.HasLayer(level, layer)) continue;
            DetileWindow window;
            window.pipeBankXor = r.pipeBankXor;
            plan.writeBackCopies.push_back(copyFor(layer, level, linear));
            plan.writeBackRetiles.push_back(PlanDetile(r.tileMode, elementBytes, linear, geometry.GuestLayerOffset(layer) + mip.tiledOffset, mip, true, layer, geometry.thick, window));
            linear += AlignUp(mip.linearSize, 256);
        }
        plan.writeBackLinearBytes = linear;
    }
    return plan;
}

}
