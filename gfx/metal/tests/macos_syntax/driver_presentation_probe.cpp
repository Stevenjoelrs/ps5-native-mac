// SPDX-License-Identifier: GPL-2.0-only
// Probe (item GX-VIDEOOUT-FLIP): on aarch64-macos, AnyPS5's "Presentation.hpp" resolves to the runtime's
// Vulkan-free header (runtime_abi/), and what AnyPS5's unchanged Driver::Present does with the window compiles
// against it: PerformanceContext(window.timing.get()) with timing == nullptr, getDrawableSize(context, ...),
// and the extern "C" entry point signatures. (The whole Driver/Presentation.cpp needs AnyPS5's build defines
// and std::atomic<std::shared_ptr>, which zig's libc++ lacks; it is compiled on the Mac.)
#define APS5_ENABLE_TIMING_LOG 0
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include <type_traits>
static_assert(std::is_same_v<decltype(AgcDriver::PresentationWindow::createSurface), AgcDriver::RuntimeAbi::CreateSurface>);
#ifdef VK_NO_PROTOTYPES
#error "AnyPS5's Vulkan Presentation.hpp (vulkan.h) was included instead of the runtime's"
#endif
std::uint32_t ProbePresent(const AgcDriver::PresentationWindow& window) {
    AgcDriver::PerformanceContext timingContext(window.timing.get());  // nullptr: no frame timing
    std::uint32_t width = 0, height = 0;
    window.getDrawableSize(window.context, &width, &height);
    return AgcDriver::PerformanceContext::Current() == nullptr ? width * height : 0u;
}
