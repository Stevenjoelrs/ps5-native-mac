// VideoOut -> Metal presentation window contract (item GX-VIDEOOUT-FLIP, GX-PRESENT-WINDOW): the
// API-neutral checks the Metal device makes on the PresentationWindow libSceVideoOut hands the driver.
// SPDX-License-Identifier: GPL-2.0-only
//
// The struct is the runtime's Vulkan-free one (runtime_abi/.../Presentation.hpp). Contract points honoured here:
//  (2) context = the CAMetalLayer* (non-null), no extensions, createSurface nullptr, getDrawableSize set,
//      width/height = the scanout extent (non-zero); timing is always nullptr and is never read (AnyPS5's
//      Driver::Present builds PerformanceContext(nullptr), a no-op).
//  (3) AttachWindow passes a temporary: the device keeps its own copy (AdoptPresentationWindow), never the
//      caller's pointer. Every driver call comes from VideoOut's presenter thread, never the AppKit main
//      thread (RequirePresenterThread). After creation the driver owns layer.drawableSize, set from
//      getDrawableSize (pixels; 0x0 while minimised) only when it changes (LayerDrawableSize).
//  (8) Layer ownership: the host creates the layer and keeps frame/contentsScale; the driver sets device,
//      pixelFormat and drawableSize (MetalPresenter), plus the presentation-only properties the host never
//      touches (framebufferOnly, maximumDrawableCount, displaySyncEnabled).
// gpuReady (4) and the flip packet (5) are AnyPS5's Driver::Present / Submit code, unchanged on this build.
#ifndef ANYPS5_GFX_METAL_CORE_PRESENTWINDOW_HPP
#define ANYPS5_GFX_METAL_CORE_PRESENTWINDOW_HPP

#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include <cstdint>
#include <optional>
#include <utility>

namespace AgcDriver::Metal {

// Validates VideoOut's window (contract (2)) and returns the device's own copy. Throws MetalBackendError
// tagged [GX-VIDEOOUT-FLIP] naming the violated field; `onMainThread`: the caller runs on the AppKit main
// thread (pthread_main_np), which the contract forbids.
PresentationWindow AdoptPresentationWindow(const PresentationWindow& window, bool onMainThread);

// Contract (3): AttachWindow / Present* / Resize run on VideoOut's presenter thread, never the main thread.
void RequirePresenterThread(bool onMainThread, const char* entry);

// The layer's drawable size, owned by the driver after creation (contract (3)/(8)).
class LayerDrawableSize {
public:
    // The size to set on the layer for a getDrawableSize reading, or nullopt when nothing changes: the
    // window is minimised (either side 0: the layer keeps its last size) or the size is the one applied last.
    std::optional<std::pair<std::uint32_t, std::uint32_t>> Update(std::uint32_t width, std::uint32_t height);
    std::uint32_t Width() const { return width; }
    std::uint32_t Height() const { return height; }

private:
    std::uint32_t width = 0, height = 0;
};

}

#endif
