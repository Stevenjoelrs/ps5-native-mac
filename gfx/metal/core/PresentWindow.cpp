// SPDX-License-Identifier: GPL-2.0-only
#include "PresentWindow.hpp"
#include "Common.hpp"
#include <string>

namespace AgcDriver::Metal {

namespace {
void Contract(bool condition, const char* what) {
    if (!condition) throw MetalBackendError(std::string("[GX-VIDEOOUT-FLIP] ") + what);
}
}

void RequirePresenterThread(bool onMainThread, const char* entry) {
    if (onMainThread) throw MetalBackendError(std::string("[GX-VIDEOOUT-FLIP] ") + entry + " called on the AppKit main thread; VideoOut drives the driver from its presenter thread only");
}

PresentationWindow AdoptPresentationWindow(const PresentationWindow& window, bool onMainThread) {
    RequirePresenterThread(onMainThread, "AttachWindow");
    Contract(window.context != nullptr, "PresentationWindow.context must be the view's CAMetalLayer (null)");
    Contract(window.createSurface == nullptr, "PresentationWindow.createSurface must be null on the Metal build (context is a CAMetalLayer)");
    Contract(window.extensions.empty(), "PresentationWindow.extensions must be empty on the Metal build (no Vulkan instance)");
    Contract(window.getDrawableSize != nullptr, "PresentationWindow.getDrawableSize is missing (the driver sizes the layer's drawables from it)");
    Contract(window.width != 0 && window.height != 0, "PresentationWindow width/height (the scanout extent) must be non-zero");
    // A copy: VideoOut passes a temporary. `timing` is copied as given (always nullptr) and never read.
    return window;
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> LayerDrawableSize::Update(std::uint32_t w, std::uint32_t h) {
    if (w == 0 || h == 0) return std::nullopt;
    if (w == width && h == height) return std::nullopt;
    width = w;
    height = h;
    return std::pair{w, h};
}

}
