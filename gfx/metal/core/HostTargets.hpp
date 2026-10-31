// Host render-target textures (GX-RT-HOST): the API-neutral identity and lifetime rules of the host textures
// behind the attachments PlanRenderTargets planned (METAL_DESIGN §3.3, §3.4, §5.2, §5.5). The device
// (MetalTextures::ProvisionTargets / FlushTargets) executes these decisions; it never chooses itself.
// SPDX-License-Identifier: GPL-2.0-only
//
// Identity. A colour target's surface is AnyPS5's SurfaceForTarget(color) (ArraySurfaceForTarget for a slice
// of a 2D array), a GuestTextureResource, planned through PlanGuestImage exactly as a T# over that surface:
// both get the same TextureKey, so a render target and a later sampled (or storage) texture of the same guest
// surface resolve to ONE host texture in the TextureCache. Textures of other keys over the same bytes (another
// format, extent, tiling) are separate entries kept coherent through guest memory: write-back first, then the
// other entry is stale (store stamp / InvalidateRange) and re-detiles.
//
// Lifetime and validity (consistent with the UnchangedSince protocol, review G-2):
//  - bind: CollectWrites over the surface, then TextureCache::Find; a clean copy is current while
//    UnchangedSince(its upload generation) holds, otherwise it re-detiles before the pass (skipped only when
//    the pass clears the whole surface). Authoritative textures of OTHER keys over the bytes are written back
//    first, so the upload reads their results. The bound entry is then authoritative (the pass renders it);
//  - batch end: every authoritative colour texture is written back (retile into the guest window) and its range
//    stamped (MarkWritten); NoteWriteBack makes it current at that stamp and every other copy stale, so guest
//    memory is authoritative whenever a batch has completed (AnyPS5's CPU visibility through SyncThrough);
//  - depth/stencil planes: keyed in a space disjoint from guest images (DepthPlaneKeyDimension) and hostOnly:
//    AnyPS5 keeps depth surfaces host-resident; the depth upload/write-back/sampling paths are tracker
//    GX-RT-DEPTH-UPLOAD / GX-RT-DEPTH-SAMPLE, refused loudly here when a case needs them.
#ifndef ANYPS5_GFX_METAL_CORE_HOSTTARGETS_HPP
#define ANYPS5_GFX_METAL_CORE_HOSTTARGETS_HPP

#include "GuestImage.hpp"
#include "RenderTargets.hpp"
#include "TextureCache.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace AgcDriver::Metal {

// TextureKey::dimension of a depth/stencil plane: outside AnyPS5's TextureDimension values, so no guest image
// key equals it. Such a key's vkFormat holds the plane's MTLPixelFormat.
inline constexpr std::uint32_t DepthPlaneKeyDimension = 0xD0;

// AnyPS5 DepthSliceBytes (DepthSurface.cpp): guest bytes of one depth/stencil plane slice (64 KiB Z blocks:
// 128x128 at 4 bytes, 256x128 at 2, 256x256 at 1).
std::uint64_t DepthPlaneBytes(std::uint32_t width, std::uint32_t height, std::uint32_t bytesPerTexel);

enum class HostTargetKind : std::uint8_t { Color, Depth };

struct HostTargetSurface {
    HostTargetKind kind = HostTargetKind::Color;
    TextureKey key;
    HostTextureDesc texture;            // renderTarget usage set
    std::uint64_t guestBase = 0;
    std::uint64_t guestBytes = 0;
    // Colour: PlanGuestImage of the surface with renderTarget set (upload: uploadDetiles + uploadCopies;
    // write-back: uploadCopies texture -> linear, then surfaceRetiles linear -> guest).
    GuestImagePlan image;
};

// `surface`: AnyPS5 SurfaceForTarget(color) (ArraySurfaceForTarget for a 2D-array slice); `surfaceVkFormat`:
// ResolveTextureFormat(surface.format), the value the sampled path gives PlanGuestImage. The surface must be
// the attachment's (base address, extent, mips, layers/depth) and resolve to the attachment's MTLPixelFormat;
// a disagreement is a MetalBackendError, never a second texture. DCC: the host texture is never compressed;
// PlanRenderTargets already refused compressed keys (GX-DCC-PASS) and expands fast clears, so the surface is
// planned without its DCC address.
HostTargetSurface PlanColorTargetSurface(const AttachmentPlan& attachment, const Graphics::GuestTextureResource& surface, std::uint32_t surfaceVkFormat);
// A depth, stencil or packed depth/stencil attachment of PlanRenderTargets.
HostTargetSurface PlanDepthTargetSurface(const AttachmentPlan& attachment);

// Per handle slot ([0..7] colour by export slot, [8] depth, [9] stencil): the pass begins with a Clear that
// overwrites the whole host surface (one level, one slice, render area = surface extent; both aspects of a
// packed depth/stencil texture), so the guest bytes need no upload.
std::array<bool, 10> WholeSurfaceClears(const RenderTargetPlan& plan);

// Authoritative textures other than `key`'s over [begin, end): written back, in this order, before a texture of
// `key` uploads or renders there (the sampled path, MetalTextures::Prepare, applies it too). Throws
// NotImplemented GX-RT-DEPTH-SAMPLE when one is a rendered depth/stencil plane (hostOnly: no write-back path).
std::vector<std::uint64_t> PlanAliasWriteBacks(const TextureCache& cache, std::uint64_t begin, std::uint64_t end, const TextureKey& key);

struct TargetBindPlan {
    std::uint64_t handle = 0;                   // cached texture to bind (0: create one for the surface)
    bool recreate = false;                      // the cached copy lacks MTLTextureUsageRenderTarget: release it (clean) and create one with the union of usages
    bool upload = false;                        // detile the guest surface into the texture before the pass
    std::vector<std::uint64_t> writeBackFirst;  // authoritative textures of other keys over the bytes, in this order
};
// `collected`: CollectWrites over the surface just before (0: not write-watched); `unchangedSince`:
// UnchangedSince over the same range; `hasRenderUsage(handle)`: whether the cached texture was created with
// MTLTextureUsageRenderTarget. Throws NotImplemented GX-RT-DEPTH-UPLOAD for a depth/stencil plane whose guest
// bytes would have to be uploaded (a new plane not cleared by its first pass, or an aliasing colour write-back),
// and GX-RT-DEPTH-SAMPLE when a colour surface overlaps a rendered depth plane (no depth write-back path).
// The caller executes the plan, then calls CommitTargetBind.
TargetBindPlan PlanTargetBind(TextureCache& cache, const HostTargetSurface& surface, bool clearsWholeSurface, std::uint64_t collected, const TextureCache::UnchangedSince& unchangedSince, const std::function<bool(std::uint64_t)>& hasRenderUsage);
// After the bind's texture exists (`handle`) and its upload, if any, is recorded: `generation` is CollectWrites
// over the surface taken after the writeBackFirst stores were stamped (the upload generation). The entry is then
// authoritative (the pass renders it), hostOnly for a depth plane, and referenced by the open batch `serial`.
// perf (GX-TARGET-DIRTY): `modifies` = the pass can store to the surface (clear, colour write mask, depth/stencil
// write). A bind that cannot leaves the entry's dirty state alone (an already authoritative entry stays so), so a
// read-only depth bind no longer makes the plane re-write back (and its R32F sampled alias re-detile) at every
// sample and at every batch flush. APS5_TARGET_ALWAYS_DIRTY=1 (MetalDevice) passes true always (old behaviour).
void CommitTargetBind(TextureCache& cache, const HostTargetSurface& surface, std::uint64_t handle, bool uploaded, std::uint64_t generation, std::uint64_t serial, bool modifies = true);

}

#endif
