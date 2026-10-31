// AnyPS5 Graphics/include/DepthSurface.hpp HTILE entry points on the Metal build (GX-DRAW-HTILE-CLEAR).
// SPDX-License-Identifier: GPL-2.0-only
//
// The definitions keep AnyPS5's signatures (rev 7181fe9) so its Driver (Dispatch.cpp, BufferFill.cpp,
// PacketMemory.cpp) links unchanged; the bookkeeping is core/DepthFastClear's. The rest of DepthSurface.hpp
// (depth surface images, sampling, storage) belongs to GX-RT-DEPTH-UPLOAD / GX-RT-DEPTH-SAMPLE.
#include "MetalDepthSurface.hpp"
#include "MetalDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include <algorithm>
#include <span>

namespace AgcDriver::Metal {

std::mutex& DepthClearsMutex() {
    static std::mutex mutex;
    return mutex;
}

DepthClearTracker& DepthClears() {
    static auto* tracker = new DepthClearTracker();  // never destroyed: Driver threads may outlive statics
    return *tracker;
}

}

namespace AgcDriver::Graphics {

static_assert(Metal::HtileAspectDepth == VK_IMAGE_ASPECT_DEPTH_BIT && Metal::HtileAspectStencil == VK_IMAGE_ASPECT_STENCIL_BIT, "HTILE aspect bits are Vulkan's");

std::uint64_t HtileDepthClearAddress(std::span<const std::uint32_t> code, std::span<const std::uint32_t> userData, const std::array<std::uint32_t, 3>& numThreads) {
    return Metal::HtileDepthClearAddress(code, userData, numThreads);
}

void NoteHtileDepthClear(std::uint64_t htileAddress) {
    std::lock_guard lock(Metal::DepthClearsMutex());
    Metal::DepthClears().NoteMaskClear(htileAddress);
}

std::optional<MemoryValueFill> MatchMemoryValueFill(std::span<const std::uint32_t> code, std::span<const std::uint32_t> userData, const std::array<std::uint32_t, 3>& numThreads, const std::array<std::uint32_t, 3>& groups) {
    const auto fill = Metal::MatchMemoryValueFill(code, userData, numThreads, groups);
    if (!fill) return std::nullopt;
    return MemoryValueFill{fill->address, static_cast<std::size_t>(fill->bytes), fill->valueAddress};
}

void NoteMemoryValueFill(const MemoryValueFill& fill) {
    // AnyPS5: the value is read when the dispatch is noted.
    std::uint32_t value = 0;
    GuestMemory::Read(fill.valueAddress, std::as_writable_bytes(std::span(&value, 1)), 4);
    NoteDepthMetadataFill(fill.address, fill.bytes, value);
}

void NoteDepthMetadataFill(std::uint64_t address, std::size_t bytes, std::uint32_t pattern) {
    std::lock_guard lock(Metal::DepthClearsMutex());
    Metal::DepthClears().NoteFill(address, bytes, pattern);
}

VkImageAspectFlags HtileFillClears(std::uint32_t pattern, bool stencilInHtile) {
    return Metal::HtileFillClears(pattern, stencilInHtile);
}

std::uint64_t HtileMetadataBytes(VkExtent2D extent) {
    return Metal::HtileMetadataBytes(extent.width, extent.height);
}

bool HtileFillCovers(std::uint64_t htile, VkExtent2D extent, std::uint64_t address, std::size_t bytes) {
    return Metal::HtileFillCovers(htile, extent.width, extent.height, address, bytes);
}

// The API-neutral AnyPS5 graphics sources still reference the Vulkan depth-surface
// entry points.  MetalDevice owns the real attachment path, so these functions must
// be defined here rather than pulling Vulkan's DepthSurface.cpp into the Metal link.
// The pure address/format helpers retain the guest layout contract; operations that
// need a Vulkan image fail loudly until their Metal equivalent is wired.
std::uint64_t DepthSliceBytes(VkExtent2D extent, std::uint32_t bytesPerTexel) {
    const std::uint32_t blockWidth = bytesPerTexel == 4 ? 128u : 256u;
    const std::uint32_t blockHeight = bytesPerTexel == 1 ? 256u : 128u;
    const auto width = (static_cast<std::uint64_t>(extent.width) + blockWidth - 1u) / blockWidth * blockWidth;
    const auto height = (static_cast<std::uint64_t>(extent.height) + blockHeight - 1u) / blockHeight * blockHeight;
    return width * height * bytesPerTexel;
}

bool SampleLocationsCompatibleDepth(const Context&, VkFormat, std::uint32_t) {
    // Metal's render-pass path has no Vulkan sample-location extension contract.
    return false;
}

VkFormat HostDepthFormat(const Context&, VkFormat format) {
    // Keep the generic Graphics state internally consistent with the Metal format
    // map.  Apple has no 24-bit depth attachment, and the Metal plan widens it to
    // D32F (with a separate S8 plane when present).
    switch (format) {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
            return VK_FORMAT_D32_SFLOAT_S8_UINT;
        default:
            return format;
    }
}

float HostDepthBiasConstant(const Context& context, VkFormat format, float constant) {
    const auto host = HostDepthFormat(context, format);
    if (constant == 0.0f || host == format) return constant;
    // A widened unorm depth target cannot represent the guest's constant bias in
    // the host encoder's units.  Metal's DrawPlan carries the exact shader-offset
    // contract; this legacy Vulkan helper is only used by API-neutral callers.
    return constant;
}

bool DepthSurfaceAt(std::uint64_t) {
    // Metal render targets are tracked by the device's HostTarget surfaces, not by
    // the Vulkan surface registry.  Returning false keeps generic resource decode
    // from claiming a Vulkan depth image it cannot own.
    return false;
}

VkImageView DepthSurfaceView(const Context&, const DepthTarget&) {
    MetalUnported("DepthSurfaceView", "GX-RT-DEPTH-VIEW");
}

bool DepthSurfaceAt(const Context&, std::span<const std::uint32_t>, const GuestTextureResource&) {
    return false;
}

bool DepthSurfaceHolds(const Context&, const GuestTextureResource&, const Texture*) {
    MetalUnported("DepthSurfaceHolds", "GX-RT-DEPTH-SAMPLE");
}

std::shared_ptr<Texture> DepthSurfaceTexture(const Context&, std::span<const std::uint32_t>, const GuestTextureResource&, VkComponentMapping) {
    MetalUnported("DepthSurfaceTexture", "GX-RT-DEPTH-SAMPLE");
}

std::shared_ptr<StorageTexture> DepthSurfaceStorage(const Context&, std::span<const std::uint32_t>, const GuestTextureResource&, std::uint32_t) {
    MetalUnported("DepthSurfaceStorage", "GX-RT-DEPTH-STORAGE");
}

bool DepthSurfaceStoreBack(const Context&, const StorageTexture&) {
    MetalUnported("DepthSurfaceStoreBack", "GX-RT-DEPTH-STORAGE");
}

}
