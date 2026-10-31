// The Metal build's HTILE / depth fast-clear bookkeeping (item GX-DRAW-HTILE-CLEAR).
// SPDX-License-Identifier: GPL-2.0-only
//
// AnyPS5's Driver reports HTILE clears through free functions of its Graphics layer (DepthSurface.hpp:
// NoteDepthMetadataFill from CP DMA_DATA fills and buffer fills, NoteHtileDepthClear from the HTILE mask
// kernel, NoteMemoryValueFill from the memory-value fill kernel). Their Vulkan definitions live in
// Graphics/src/DepthSurface.cpp, which the Metal build does not compile; MetalDepthSurface.cpp defines them
// over one process-wide core/DepthFastClear tracker, which MetalDevice::Draw consults for the depth
// target's load actions (the free functions carry no device, as in AnyPS5's process-wide surface list).
#ifndef ANYPS5_GFX_METAL_DEVICE_METALDEPTHSURFACE_HPP
#define ANYPS5_GFX_METAL_DEVICE_METALDEPTHSURFACE_HPP

#include "DepthFastClear.hpp"
#include <mutex>

namespace AgcDriver::Metal {

// Hold DepthClearsMutex() for every access (Driver threads note fills while a draw plans its pass).
std::mutex& DepthClearsMutex();
DepthClearTracker& DepthClears();

}

#endif
