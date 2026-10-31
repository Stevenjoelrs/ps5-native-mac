// SPDX-License-Identifier: GPL-2.0-only
#include "MetalPresenter.hpp"
#include "Common.hpp"
#include "Scanout.hpp"
#include "MetalWorkCounter.hpp"
#include "prx/libSceAgcDriver/Execution/include/AspectFit.hpp"
#include <Foundation/Foundation.hpp>
#include <chrono>
#include <cstring>

namespace AgcDriver::Metal {

MetalPresenter::MetalPresenter(MetalRuntime& r, CA::MetalLayer* l, std::size_t inFlight) : runtime(r), layer(l), slots(inFlight) {
    Require(layer != nullptr, "presentation needs a CAMetalLayer (PresentationWindow.context on the Metal build)");
    layer->setDevice(runtime.Device());
    layer->setPixelFormat(MTL::PixelFormatBGRA8Unorm);
    layer->setFramebufferOnly(true);
    layer->setMaximumDrawableCount(DrawableCountFor(inFlight));
    layer->setDisplaySyncEnabled(true);

    auto* vertex = runtime.InternalLibrary()->newFunction(NS::String::string("anyps5_present_vertex", NS::UTF8StringEncoding));
    auto* fragment = runtime.InternalLibrary()->newFunction(NS::String::string("anyps5_present_fragment", NS::UTF8StringEncoding));
    Require(vertex != nullptr && fragment != nullptr, "present functions missing from the backend metallib");
    auto* d = MTL::RenderPipelineDescriptor::alloc()->init();
    d->setVertexFunction(vertex);
    d->setFragmentFunction(fragment);
    d->colorAttachments()->object(0)->setPixelFormat(MTL::PixelFormatBGRA8Unorm);
    NS::Error* error = nullptr;
    pipeline = Ref<MTL::RenderPipelineState>(runtime.Device()->newRenderPipelineState(d, &error));
    d->release();
    vertex->release();
    fragment->release();
    Require(static_cast<bool>(pipeline), "present pipeline creation failed");
    auto* s = MTL::SamplerDescriptor::alloc()->init();
    s->setMinFilter(MTL::SamplerMinMagFilterLinear);
    s->setMagFilter(MTL::SamplerMinMagFilterLinear);
    s->setSAddressMode(MTL::SamplerAddressModeClampToEdge);
    s->setTAddressMode(MTL::SamplerAddressModeClampToEdge);
    linearClamp = Ref<MTL::SamplerState>(runtime.Device()->newSamplerState(s));
    s->release();
}

void MetalPresenter::Resize(std::uint32_t width, std::uint32_t height) {
    layer->setDrawableSize(CGSize{static_cast<CGFloat>(width), static_cast<CGFloat>(height)});
}

CA::MetalDrawable* MetalPresenter::acquire() {
    bool full;
    {
        std::lock_guard lock(slotsMutex);
        full = !slots.CanRecord();
    }
    if (full) Retire(slots.InFlight());
    return layer->nextDrawable();
}

void MetalPresenter::submitPresent(CA::MetalDrawable* drawable) {
    runtime.PresentDrawable(drawable);
    const BatchEndScope why(BatchEnd::Present);  // GX-BATCH-WHY
    const auto submitted = runtime.Submit();
    std::lock_guard lock(slotsMutex);
    slots.Submitted(submitted);
    ++presents;
}

// nextDrawable returns an autoreleased drawable and the presenter runs on the VideoOut/driver thread,
// which has no run-loop pool: each presentation drains its own pool once the command buffer retained
// the drawable (presentDrawable), or the drawables (and their IOSurfaces) would leak every frame.
struct PresentPool {
    NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
    ~PresentPool() { pool->release(); }
};

bool MetalPresenter::Clear(bool opaque) {
    PresentPool pool;
    auto* drawable = acquire();
    if (drawable == nullptr) return false;
    RenderPassKey key;
    key.colors[0].texture = ++drawableHandle;
    key.width = static_cast<std::uint32_t>(drawable->texture()->width());
    key.height = static_cast<std::uint32_t>(drawable->texture()->height());
    ClearValue clear;
    clear.color = {0.0, 0.0, 0.0, opaque ? 1.0 : 0.0};
    std::array<MTL::Texture*, 18> textures{};
    textures[0] = drawable->texture();
    // The policy's clear note turns the pass's load action into Clear.
    runtime.NoteClear(key.colors[0].texture, clear);
    if (runtime.PassProfiling()) runtime.PassTag("present-clear");
    runtime.RenderEncoder(key, {}, textures);
    submitPresent(drawable);
    return true;
}

void MetalPresenter::drawInto(CA::MetalDrawable* drawable, MTL::Texture* source, std::uint64_t sourceHandle, std::uint32_t width, std::uint32_t height) {
    RenderPassKey key;
    key.colors[0].texture = ++drawableHandle;
    key.width = static_cast<std::uint32_t>(drawable->texture()->width());
    key.height = static_cast<std::uint32_t>(drawable->texture()->height());
    // Letterbox like AnyPS5's presentation pass: the source keeps its aspect ratio inside the drawable
    // (AspectFit ComputeContainRect), the bars are cleared to opaque black by the pass's load action.
    ClearValue black;
    black.color = {0.0, 0.0, 0.0, 1.0};
    runtime.NoteClear(key.colors[0].texture, black);
    std::array<MTL::Texture*, 18> textures{};
    textures[0] = drawable->texture();
    if (runtime.PassProfiling()) runtime.PassTag("present");
    auto* encoder = runtime.RenderEncoder(key, {ResourceUse{sourceHandle, true, 0, UINT64_MAX, false}}, textures);
    runtime.NoteRenderState();  // (rhix3 GX-RHI-STATE-SKIP)
    const auto fit = ComputeContainRect_nid_postfix(width, height, key.width, key.height);
    encoder->setViewport(MTL::Viewport{static_cast<double>(fit.x), static_cast<double>(fit.y), static_cast<double>(fit.width), static_cast<double>(fit.height), 0.0, 1.0});
    struct {
        float scale[2];
        float offset[2];
    } params{{1.0f, 1.0f}, {0.0f, 0.0f}};
    encoder->setRenderPipelineState(pipeline.get());
    encoder->setVertexBytes(&params, sizeof(params), 0);
    encoder->setFragmentTexture(source, 0);
    encoder->setFragmentSamplerState(linearClamp.get(), 0);
    encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(3));
    submitPresent(drawable);
}

bool MetalPresenter::presentTexture(MTL::Texture* source, std::uint32_t width, std::uint32_t height) {
    PresentPool pool;
    auto* drawable = acquire();
    if (drawable == nullptr) return false;
    drawInto(drawable, source, UploadHandle, width, height);
    return true;
}

MTL::Texture* MetalPresenter::privateTexture(Ref<MTL::Texture>& slot, std::uint32_t width, std::uint32_t height, MTL::TextureUsage usage) {
    if (slot && slot->width() == width && slot->height() == height) return slot.get();
    // The previous texture may still be read by an in-flight present: parked until the open batch completed.
    if (slot) {
        auto parked = std::make_shared<Ref<MTL::Texture>>(std::move(slot));
        runtime.AfterBatch([parked] {});
    }
    auto* d = MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormatBGRA8Unorm, width, height, false);
    d->setStorageMode(MTL::StorageModePrivate);
    d->setUsage(usage);
    d->setHazardTrackingMode(MTL::HazardTrackingModeUntracked);
    slot = Ref<MTL::Texture>(runtime.Device()->newTexture(d));
    Require(static_cast<bool>(slot), "present texture allocation failed");
    return slot.get();
}

bool MetalPresenter::Scanout(const ScanoutMath::ScanoutParams& params, MTL::Buffer* window, std::uint64_t offset, const ResourceUse& guestUse) {
    Require(window != nullptr && offset % 4 == 0, "scanout window binding must be a word-aligned buffer offset");
    PresentPool pool;
    auto* drawable = acquire();
    if (drawable == nullptr) return false;
    if (!lut) {
        lut = Ref<MTL::Buffer>(runtime.Device()->newBuffer(SM_LUT_BYTES, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked));
        Require(static_cast<bool>(lut), "scanout lookup buffer allocation failed");
        BuildScanoutLut({static_cast<std::byte*>(lut->contents()), SM_LUT_BYTES});
    }
    auto* target = privateTexture(decoded, params.width, params.height, MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite);
    if (runtime.PassProfiling()) runtime.PassTag("present-decode");
    auto* encoder = runtime.ComputeEncoder({guestUse, ResourceUse{DecodedHandle, true, 0, UINT64_MAX, true}});
    encoder->setComputePipelineState(runtime.InternalPipeline("anyps5_present_decode", {}));
    encoder->setBuffer(window, offset, 0);
    encoder->setBuffer(lut.get(), 0, 1);
    encoder->setBytes(&params, sizeof(params), 2);
    encoder->setTexture(target, 0);
    encoder->dispatchThreadgroups(MTL::Size((params.width + 7) / 8, (params.height + 7) / 8, 1), MTL::Size(8, 8, 1));
    drawInto(drawable, target, DecodedHandle, params.width, params.height);
    return true;
}

bool MetalPresenter::SolidColor(std::uint32_t width, std::uint32_t height, std::array<std::uint8_t, 4> bgra) {
    PresentPool pool;
    auto* drawable = acquire();
    if (drawable == nullptr) return false;
    auto* target = privateTexture(solid, 1, 1, MTL::TextureUsageShaderRead);
    // The texel goes through the per-batch staging ring and a blit: ordered in the batch, no CPU wait.
    const auto slice = runtime.Stage(4);
    std::memcpy(slice.cpu, bgra.data(), 4);
    if (runtime.PassProfiling()) runtime.PassTag("present-solid");
    auto* blit = runtime.BlitEncoder({ResourceUse{SolidHandle, true, 0, UINT64_MAX, true}});
    blit->copyFromBuffer(slice.buffer, slice.offset, 4, 0, MTL::Size(1, 1, 1), target, 0, 0, MTL::Origin(0, 0, 0));
    drawInto(drawable, target, SolidHandle, width, height);
    return true;
}

bool MetalPresenter::Pixels(std::uint32_t width, std::uint32_t height, std::span<const std::byte> pixels) {
    Require(pixels.size() >= static_cast<std::size_t>(width) * height * 4, "PresentPixels: buffer smaller than width x height x 4");
    if (!upload || upload->width() != width || upload->height() != height) {
        auto* d = MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormatBGRA8Unorm, width, height, false);
        d->setStorageMode(MTL::StorageModeShared);
        d->setUsage(MTL::TextureUsageShaderRead);
        d->setHazardTrackingMode(MTL::HazardTrackingModeUntracked);
        // The previous upload texture may still be read by an in-flight present: park it.
        if (upload) {
            auto parked = std::make_shared<Ref<MTL::Texture>>(std::move(upload));
            runtime.AfterBatch([parked] {});
        }
        upload = Ref<MTL::Texture>(runtime.Device()->newTexture(d));
        Require(static_cast<bool>(upload), "present upload texture allocation failed");
    }
    // A shared texture written by the CPU while a previous present may sample it: wait for the slot.
    Retire(0);
    upload->replaceRegion(MTL::Region(0, 0, width, height), 0, pixels.data(), static_cast<NS::UInteger>(width) * 4);
    return presentTexture(upload.get(), width, height);
}

double MetalPresenter::Retire(std::size_t keep) {
    std::optional<std::uint64_t> target;
    {
        std::lock_guard lock(slotsMutex);
        slots.Retire(runtime.CompletedSerial());
        target = slots.WaitTarget(keep);
    }
    if (!target) return 0.0;
    const auto start = std::chrono::steady_clock::now();
    // No completions here: RetirePresents runs without the GPU mutex (VulkanDevice contract).
    runtime.WaitSignaled(*target);
    {
        std::lock_guard lock(slotsMutex);
        slots.Retire(runtime.CompletedSerial());
    }
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

std::uint64_t MetalPresenter::Presents() const {
    std::lock_guard lock(slotsMutex);
    return presents;
}

}
