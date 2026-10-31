// macOS display host for libSceVideoOut (item P-27): NSWindow + layer-backed NSView whose layer is a CAMetalLayer.
// Implemented in src/mac/CocoaDisplayHost.mm (Objective-C++, ARC), macOS builds only.
//
// Launcher contract: the process's main thread runs the AppKit event loop ([NSApplication run]) and the title runs
// on other threads. The host marshals every AppKit call to the main thread (dispatch to the main queue) and never
// blocks the main thread on guest work. CreateCocoaHost() may be called from any thread after NSApplication
// exists; register the result with rt::display::SetHost before the title starts.
//
// Layer contract (GX-VIDEOOUT-FLIP): the host creates the CAMetalLayer, keeps its frame and contentsScale in step
// with the view and the screen, and reports the drawable size (view bounds in pixels; 0 x 0 while miniaturised).
// The AGC driver sets the layer's device, pixelFormat and drawableSize (MetalPresenter) and presents to it.
#pragma once

#include <memory>

#include "prx/libSceVideoOut/include/DisplayHost.hpp"

namespace rt::display {

std::shared_ptr<Host> CreateCocoaHost();

}  // namespace rt::display
