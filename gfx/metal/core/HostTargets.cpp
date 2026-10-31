// SPDX-License-Identifier: GPL-2.0-only
#include "HostTargets.hpp"
#include "Common.hpp"
#include "Formats.hpp"
#include <string>

namespace AgcDriver::Metal {

using Graphics::TextureDimension;
using Shape = ShaderRecompiler::DescriptorImageShape;

std::uint64_t DepthPlaneBytes(std::uint32_t width, std::uint32_t height, std::uint32_t bytesPerTexel) {
    Require(bytesPerTexel == 1 || bytesPerTexel == 2 || bytesPerTexel == 4, "depth/stencil plane texel must be 1, 2 or 4 bytes");
    const std::uint64_t blockWidth = bytesPerTexel == 4 ? 128u : 256u;
    const std::uint64_t blockHeight = bytesPerTexel == 1 ? 256u : 128u;
    const auto w = (width + blockWidth - 1) / blockWidth * blockWidth;
    const auto h = (height + blockHeight - 1) / blockHeight * blockHeight;
    return w * h * bytesPerTexel;
}

HostTargetSurface PlanColorTargetSurface(const AttachmentPlan& a, const Graphics::GuestTextureResource& surface, std::uint32_t surfaceVkFormat) {
    const auto& t = a.target;
    Require(t.samples == 1, "multisampled host targets are GX-MSAA");
    Require(surface.baseAddress == t.guestAddress, "colour target surface base differs from the attachment's guest surface");
    GuestImageRequest q;
    q.resource = surface;
    // Host textures are never DCC compressed (PlanRenderTargets refused compressed keys and expands clears).
    q.resource.dccAddress = 0;
    q.resource.baseLevel = 0;
    q.resource.lastLevel = surface.mipCount - 1u;
    q.resource.baseArray = 0;
    // The CB may write the surface's 8-bit RGBA texels in BGRA order (CB_COLOR_INFO COMP_SWAP; the image
    // descriptor over the same bytes says RGBA and swizzles). Same 4-byte layout: the host target takes the
    // attachment's channel order, so its texels and their write-back are exactly the bytes the CB writes.
    switch (t.format) {
        case Mtl::PixelFormatBGRA8Unorm: if (surfaceVkFormat == 37u /*R8G8B8A8_UNORM*/) surfaceVkFormat = 44u /*B8G8R8A8_UNORM*/; break;
        case Mtl::PixelFormatBGRA8Unorm_sRGB: if (surfaceVkFormat == 43u /*R8G8B8A8_SRGB*/) surfaceVkFormat = 50u /*B8G8R8A8_SRGB*/; break;
        case Mtl::PixelFormatRGBA8Unorm: if (surfaceVkFormat == 44u) surfaceVkFormat = 37u; break;
        case Mtl::PixelFormatRGBA8Unorm_sRGB: if (surfaceVkFormat == 50u) surfaceVkFormat = 43u; break;
        default: break;
    }
    q.vkFormat = surfaceVkFormat;
    q.components = ViewComponents(q.resource, false);
    q.tileMode = surface.tileMode;
    switch (surface.dimension) {
        case TextureDimension::k3D: q.shape = Shape::Image3D; q.shaderClass = {TextureShape::Tex3D, TextureComponent::Float, false}; break;
        case TextureDimension::k2DArray: q.shape = Shape::Image2DArray; q.shaderClass = {TextureShape::Tex2DArray, TextureComponent::Float, false}; break;
        case TextureDimension::k2D: q.shape = Shape::Image2D; q.shaderClass = {TextureShape::Tex2D, TextureComponent::Float, false}; break;
        default: throw MetalBackendError("a colour target surface must be 2D, 2D array or 3D (dimension " + std::to_string(static_cast<int>(surface.dimension)) + ")");
    }
    q.renderTarget = true;

    HostTargetSurface s;
    s.kind = HostTargetKind::Color;
    s.image = PlanGuestImage(q);
    s.key = s.image.key;
    s.texture = s.image.texture;
    s.guestBase = s.image.guestBase;
    s.guestBytes = s.image.guestBytes;
    const auto& h = s.texture;
    Require(h.format == t.format, "colour target surface resolves to another MTLPixelFormat than its attachment (GuestFormatFor/ResolveTextureFormat disagree with the CB format): surface " + std::to_string(h.format) + ", attachment " + std::to_string(t.format) + ", surface vkFormat " + std::to_string(surfaceVkFormat));
    Require(h.width == t.width && h.height == t.height && h.mipCount == t.mipCount, "colour target surface extent or mip count differs from its attachment");
    switch (t.type) {
        case Mtl::TextureType2D: Require(h.type == Mtl::TextureType2DArray && h.arrayLength == 1, "a single-layer colour target surface must be one 2D layer"); break;
        case Mtl::TextureType2DArray: Require(h.type == Mtl::TextureType2DArray && h.arrayLength == t.arrayLength, "2D-array colour target surface layers differ from its attachment"); break;
        case Mtl::TextureType3D: Require(h.type == Mtl::TextureType3D && h.depth == t.depth, "3D colour target surface depth differs from its attachment"); break;
        default: throw MetalBackendError("unexpected colour attachment texture type");
    }
    Require(a.level < h.mipCount && a.slice < h.arrayLength, "colour attachment subresource outside its surface");
    Require(!s.image.surfaceRetiles.empty() && s.image.surfaceRetiles.size() == s.image.uploadDetiles.size() && s.image.uploadCopies.size() == s.image.uploadDetiles.size(), "colour target surface has no complete write-back plan");
    return s;
}

HostTargetSurface PlanDepthTargetSurface(const AttachmentPlan& a) {
    const auto& t = a.target;
    Require(t.samples == 1, "multisampled host targets are GX-MSAA");
    Require(t.guestAddress != 0 && t.width != 0 && t.height != 0, "depth/stencil attachment without a guest plane");
    std::uint32_t planeBytes = 0, hostBytes = 0;
    switch (t.format) {
        case Mtl::PixelFormatDepth32Float: planeBytes = 4; hostBytes = 4; break;
        case Mtl::PixelFormatDepth16Unorm: planeBytes = 2; hostBytes = 2; break;
        case Mtl::PixelFormatStencil8: planeBytes = 1; hostBytes = 1; break;
        // Packed fallback over the guest Z plane (the stencil plane's bytes are not part of this texture's range).
        case Mtl::PixelFormatDepth32Float_Stencil8: planeBytes = 4; hostBytes = 8; break;
        default: throw MetalBackendError("depth/stencil attachment format " + std::to_string(t.format) + " is not a planned depth/stencil format");
    }
    HostTargetSurface s;
    s.kind = HostTargetKind::Depth;
    s.key.address = t.guestAddress;
    s.key.vkFormat = static_cast<std::uint32_t>(t.format);
    s.key.width = t.width;
    s.key.height = t.height;
    s.key.dimension = DepthPlaneKeyDimension;
    s.key.samples = t.samples;
    s.texture.type = Mtl::TextureType2D;
    s.texture.format = t.format;
    s.texture.width = t.width;
    s.texture.height = t.height;
    s.texture.renderTarget = true;
    s.texture.bytes = static_cast<std::uint64_t>(t.width) * t.height * hostBytes;
    s.guestBase = t.guestAddress;
    s.guestBytes = DepthPlaneBytes(t.width, t.height, planeBytes);
    Require(a.level == 0 && a.slice == 0 && a.depthPlane == 0, "a depth/stencil attachment renders level 0 of one plane");
    return s;
}

std::array<bool, 10> WholeSurfaceClears(const RenderTargetPlan& plan) {
    std::array<bool, 10> out{};
    const auto whole = [&](const AttachmentPlan& a) {
        const auto& t = a.target;
        return a.clear.has_value() && t.mipCount == 1 && t.arrayLength == 1 && t.depth == 1 && t.width == plan.width && t.height == plan.height;
    };
    for (std::size_t slot = 0; slot < MaxColorAttachments; ++slot)
        if (plan.colors[slot]) out[slot] = whole(*plan.colors[slot]);
    if (plan.packedDepthStencil) {
        // One texture, two aspects: both must be cleared.
        const bool both = plan.depth && plan.stencil && whole(*plan.depth) && whole(*plan.stencil);
        out[8] = out[9] = both;
    } else {
        if (plan.depth) out[8] = whole(*plan.depth);
        if (plan.stencil) out[9] = whole(*plan.stencil);
    }
    return out;
}

std::vector<std::uint64_t> PlanAliasWriteBacks(const TextureCache& cache, std::uint64_t begin, std::uint64_t end, const TextureKey& key) {
    auto handles = cache.AuthoritativeOverlapping(begin, end, &key);
    return handles;
}

TargetBindPlan PlanTargetBind(TextureCache& cache, const HostTargetSurface& s, bool clearsWholeSurface, std::uint64_t collected, const TextureCache::UnchangedSince& unchangedSince, const std::function<bool(std::uint64_t)>& hasRenderUsage) {
    Require(s.guestBytes != 0 && s.texture.renderTarget, "host target surface is not planned (PlanColorTargetSurface / PlanDepthTargetSurface)");
    TargetBindPlan plan;
    plan.writeBackFirst = PlanAliasWriteBacks(cache, s.guestBase, s.guestBase + s.guestBytes, s.key);
    const auto lookup = cache.Find(s.key, collected, unchangedSince);
    if (lookup.entry == nullptr) {
        plan.upload = !clearsWholeSurface;
    } else {
        plan.handle = lookup.entry->handle;
        plan.upload = lookup.needsUpload && !clearsWholeSurface;
        if (!hasRenderUsage(plan.handle)) {
            // Created by the sampled path (never authoritative: storage results are written back eagerly).
            Require(!lookup.entry->authoritative, "an authoritative host texture without render-target usage");
            plan.recreate = true;
            plan.upload = !clearsWholeSurface;
        }
    }
    if (!plan.writeBackFirst.empty() && lookup.entry != nullptr) {
        // Two textures over the same bytes are never both authoritative: each bind writes the other back first.
        Require(!lookup.entry->authoritative, "two authoritative host textures over the same guest bytes");
        // The other texture's write-back changes the bytes after this copy's upload (its store stamp is newer
        // than anything Find saw).
        plan.upload = !clearsWholeSurface;
    }
    // Depth and stencil planes use the MetalTextures Z64KBX detile path when `upload` is
    // true.  The planner only decides whether the copy is needed; execution happens after
    // the cache entry has been created in bindTarget().
    return plan;
}

void CommitTargetBind(TextureCache& cache, const HostTargetSurface& s, std::uint64_t handle, bool uploaded, std::uint64_t generation, std::uint64_t serial, bool modifies) {
    const auto* e = cache.Entry(handle);
    Require(e != nullptr && e->key == s.key, "committed host target is not the surface's cache entry");
    if (uploaded) cache.MarkUploaded(handle, generation);
    if (s.kind == HostTargetKind::Depth) cache.MarkHostOnly(handle);
    // A pass that cannot store to the surface leaves guest memory as current as it was (and an entry that already
    // holds GPU results stays authoritative): nothing new to write back or to alias-flush.
    if (modifies) cache.MarkAuthoritative(handle);
    cache.Touch(handle, serial, serial);
}

}
