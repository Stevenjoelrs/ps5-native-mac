// VideoOut flip presentation through CAMetalLayer (METAL_DESIGN §6.9).
// SPDX-License-Identifier: GPL-2.0-only
//
// Window contract (item GX-VIDEOOUT-FLIP / GX-PRESENT-WINDOW, checked by core/PresentWindow): libSceVideoOut
// fills the runtime's Vulkan-free AgcDriver::PresentationWindow with `context` = the view's CAMetalLayer*,
// `createSurface` = nullptr, no extensions, `getDrawableSize` = HostDrawableSize, width/height = the scanout
// extent and timing = nullptr. Every presenter call runs on VideoOut's presenter thread (never AppKit's main
// thread). Layer ownership: the host creates the layer and keeps frame/contentsScale; this class sets
// device, pixelFormat and drawableSize (Resize, only when getDrawableSize changes), and the presentation-only
// properties the host never touches (framebufferOnly, maximumDrawableCount, displaySyncEnabled).
#ifndef ANYPS5_GFX_METAL_DEVICE_METALPRESENTER_HPP
#define ANYPS5_GFX_METAL_DEVICE_METALPRESENTER_HPP

#include "MetalRuntime.hpp"
#include "PresentPacing.hpp"
#include "ScanoutMath.h"
#include <array>
#include <QuartzCore/QuartzCore.hpp>
#include <cstdint>
#include <mutex>
#include <span>

namespace AgcDriver::Metal {

class MetalPresenter {
public:
    MetalPresenter(MetalRuntime& runtime, CA::MetalLayer* layer, std::size_t inFlight);
    void Resize(std::uint32_t width, std::uint32_t height);
    bool Presentable() const { return layer != nullptr; }
    // Clear the drawable (opaque: alpha 1) and present it at the end of the open batch.
    bool Clear(bool opaque);
    // Upload CPU pixels (B8G8R8A8, width x height, tightly packed: AnyPS5 PresentPixels) and present
    // them scaled to the drawable with the SDR present pass (kernels/Present.metal).
    bool Pixels(std::uint32_t width, std::uint32_t height, std::span<const std::byte> pixels);
    // GPU-side scanout (item GX-PRESENT-GPU): the display buffer is decoded in place by
    // anyps5_present_decode (window + byte offset of its first texel) into a private texture and scaled
    // into the drawable, all in the open batch, ordered behind the frame's writers by the fence chain:
    // no CPU decode, no upload, no wait. `guestUse` is the scanout's guest range (read).
    bool Scanout(const ScanoutMath::ScanoutParams& params, MTL::Buffer* window, std::uint64_t offset, const ResourceUse& guestUse);
    // A uniformly fast-cleared scanout (DCC clear keys): `bgra` is the decoded pixel (B, G, R, A bytes),
    // presented letterboxed like a decoded frame of width x height.
    bool SolidColor(std::uint32_t width, std::uint32_t height, std::array<std::uint8_t, 4> bgra);
    // RetirePresents(keep): wait until at most `keep` presentations are in flight; returns ms waited.
    double Retire(std::size_t keep);
    std::size_t InFlight() const { return slots.InFlight(); }
    std::uint64_t Presents() const;

private:
    CA::MetalDrawable* acquire();
    bool presentTexture(MTL::Texture* source, std::uint32_t width, std::uint32_t height);
    void drawInto(CA::MetalDrawable* drawable, MTL::Texture* source, std::uint64_t sourceHandle, std::uint32_t width, std::uint32_t height);
    MTL::Texture* privateTexture(Ref<MTL::Texture>& slot, std::uint32_t width, std::uint32_t height, MTL::TextureUsage usage);
    void submitPresent(CA::MetalDrawable* drawable);

    MetalRuntime& runtime;
    CA::MetalLayer* layer;
    // RetirePresents runs without the GPU mutex while presents are submitted under it.
    mutable std::mutex slotsMutex;
    PresentSlots slots;
    std::uint64_t presents = 0;
    Ref<MTL::RenderPipelineState> pipeline;
    Ref<MTL::SamplerState> linearClamp;
    Ref<MTL::Texture> upload;
    Ref<MTL::Texture> decoded;   // GPU scanout decode target (private BGRA8Unorm)
    Ref<MTL::Texture> solid;     // 1x1 private BGRA8Unorm for fast-cleared scanouts
    Ref<MTL::Buffer> lut;        // scanout lookup tables (SM_LUT_*), built once
    // EncoderPolicy texture handles of the presenter's own textures (disjoint from the texture cache's).
    static constexpr std::uint64_t DecodedHandle = 0xfffe000000000001ull;
    static constexpr std::uint64_t SolidHandle = 0xfffe000000000002ull;
    static constexpr std::uint64_t UploadHandle = 0xfffe000000000003ull;
    std::uint64_t drawableHandle = 0xffff000000000000ull;  // EncoderPolicy handles for drawables
};

}

#endif
