// Presentation entry points of the AGC driver — from AnyPS5 core/libs/prx/libSceAgcDriver/Execution/include/
// Presentation.hpp (GPL-2.0, commit 5507642), made Vulkan-free for the native Mac build (item P-27, contract in
// item GX-VIDEOOUT-FLIP).
//
// Port changes:
//  * No <vulkan/vulkan.h>. `createSurface` was `VkSurfaceKHR (*)(void* context, VkInstance instance)`; it is now
//    `void* (*)(void* context, void* instance)`, the same size, and is always nullptr on this build: the context
//    is a CAMetalLayer* and the Metal backend presents to it directly.
//  * The struct layout is AnyPS5's on LP64 and is pinned below, because libSceVideoOut (runtime) and the Metal
//    driver (gfx) are compiled separately and meet only through these extern "C" entry points.
//  * `timing` stays for the layout; VideoOut always passes nullptr (performance timers are not built).
#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_PRESENTATION_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_PRESENTATION_HPP

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <span>
#include "prx/libSceAgcDriver/Execution/include/DisplayBuffer.hpp"

namespace AgcDriver {

class FrameTiming;

struct PresentationWindow {
    void* context;                                            // CAMetalLayer* (rt::display::Host::Context())
    std::span<const char* const> extensions;                  // always empty (no Vulkan instance)
    void* (*createSurface)(void* context, void* instance);    // always nullptr
    void (*getDrawableSize)(void* context, std::uint32_t* width, std::uint32_t* height);
    std::uint32_t width;                                      // scanout extent of the flip
    std::uint32_t height;
    std::shared_ptr<FrameTiming> timing;                      // always nullptr
};

static_assert(sizeof(void*) == 8, "PresentationWindow layout is defined for LP64");
static_assert(offsetof(PresentationWindow, context) == 0);
static_assert(offsetof(PresentationWindow, extensions) == 8 && sizeof(std::span<const char* const>) == 16);
static_assert(offsetof(PresentationWindow, createSurface) == 24);
static_assert(offsetof(PresentationWindow, getDrawableSize) == 32);
static_assert(offsetof(PresentationWindow, width) == 40);
static_assert(offsetof(PresentationWindow, height) == 44);
static_assert(offsetof(PresentationWindow, timing) == 48);
static_assert(sizeof(PresentationWindow) == 64);

}

extern "C" void AgcDriverAttachWindow_nid_postfix(const AgcDriver::PresentationWindow& window);
extern "C" void AgcDriverPresentClear_nid_postfix(const AgcDriver::PresentationWindow& window, bool opaque, void (*gpuReady)(void*), void* context);
extern "C" void AgcDriverPresentBuffer_nid_postfix(const AgcDriver::PresentationWindow& window, const AgcDriver::DisplayBuffer& buffer, void (*gpuReady)(void*), void* context);
extern "C" void AgcDriverReleaseWindow_nid_postfix(void* window);
extern "C" void AgcDriverReportFailure_nid_postfix(std::exception_ptr error);

#endif
