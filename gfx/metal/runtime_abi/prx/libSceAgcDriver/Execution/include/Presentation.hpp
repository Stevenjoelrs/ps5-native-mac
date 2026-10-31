// Metal build: AnyPS5's "prx/libSceAgcDriver/Execution/include/Presentation.hpp" resolves here (this
// runtime_abi/ root is ahead of AnyPS5's core/libs on every include path of the gfx build: core, tests,
// the Mac driver build and the aarch64-macos syntax check).
// SPDX-License-Identifier: GPL-2.0-only
//
// item GX-VIDEOOUT-FLIP (1): gfx compiles against the runtime's Vulkan-free Presentation.hpp
// (runtime/prx/libSceAgcDriver/Execution/include/Presentation.hpp, prx-port P-27), the header libSceVideoOut is
// built with, so both sides of the extern "C" presentation entry points see one PresentationWindow. The build
// passes its absolute path as ANYPS5_RUNTIME_PRESENTATION_HPP (CMake ANYPS5_RUNTIME_ROOT). The runtime header
// uses AnyPS5's include guard, so AnyPS5's Vulkan Presentation.hpp can never join it in a translation unit:
// had it been included first, the runtime header would be skipped and the createSurface check below fails.
// The layout asserts are repeated here (the contract's "or carry the same static_asserts"), so a change on
// either side breaks the gfx build instead of the ABI.
#ifndef ANYPS5_GFX_METAL_RUNTIME_ABI_PRESENTATION_HPP
#define ANYPS5_GFX_METAL_RUNTIME_ABI_PRESENTATION_HPP

#ifndef ANYPS5_RUNTIME_PRESENTATION_HPP
#error "ANYPS5_RUNTIME_PRESENTATION_HPP must name runtime/prx/libSceAgcDriver/Execution/include/Presentation.hpp (item GX-VIDEOOUT-FLIP)"
#endif
#include ANYPS5_RUNTIME_PRESENTATION_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>

namespace AgcDriver::RuntimeAbi {
using CreateSurface = void* (*)(void* context, void* instance);
using GetDrawableSize = void (*)(void* context, std::uint32_t* width, std::uint32_t* height);
static_assert(std::is_same_v<decltype(PresentationWindow::context), void*>);
static_assert(std::is_same_v<decltype(PresentationWindow::extensions), std::span<const char* const>>);
static_assert(std::is_same_v<decltype(PresentationWindow::createSurface), CreateSurface>,
              "PresentationWindow is AnyPS5's Vulkan one: the runtime's Vulkan-free Presentation.hpp must be included (item GX-VIDEOOUT-FLIP)");
static_assert(std::is_same_v<decltype(PresentationWindow::getDrawableSize), GetDrawableSize>);
static_assert(std::is_same_v<decltype(PresentationWindow::width), std::uint32_t>);
static_assert(std::is_same_v<decltype(PresentationWindow::height), std::uint32_t>);
static_assert(std::is_same_v<decltype(PresentationWindow::timing), std::shared_ptr<FrameTiming>>);
static_assert(sizeof(void*) == 8);
static_assert(offsetof(PresentationWindow, context) == 0);
static_assert(offsetof(PresentationWindow, extensions) == 8 && sizeof(std::span<const char* const>) == 16);
static_assert(offsetof(PresentationWindow, createSurface) == 24);
static_assert(offsetof(PresentationWindow, getDrawableSize) == 32);
static_assert(offsetof(PresentationWindow, width) == 40);
static_assert(offsetof(PresentationWindow, height) == 44);
static_assert(offsetof(PresentationWindow, timing) == 48);
static_assert(sizeof(PresentationWindow) == 64);
// The entry points keep AnyPS5's extern "C" signatures (contract (1)).
static_assert(std::is_same_v<decltype(&AgcDriverAttachWindow_nid_postfix), void (*)(const PresentationWindow&)>);
static_assert(std::is_same_v<decltype(&AgcDriverPresentClear_nid_postfix), void (*)(const PresentationWindow&, bool, void (*)(void*), void*)>);
static_assert(std::is_same_v<decltype(&AgcDriverPresentBuffer_nid_postfix), void (*)(const PresentationWindow&, const DisplayBuffer&, void (*)(void*), void*)>);
static_assert(std::is_same_v<decltype(&AgcDriverReleaseWindow_nid_postfix), void (*)(void*)>);
}

#endif
