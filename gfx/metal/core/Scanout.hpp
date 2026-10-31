// GPU scanout decode support (item GX-PRESENT-GPU): the lookup tables the present kernel reads, built
// once from AnyPS5's own tables (HalfFloatScanoutCode, PqEotfNits, SrgbEncode8), and the kernel
// parameters for a VideoOut display buffer.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_SCANOUT_HPP
#define ANYPS5_GFX_METAL_CORE_SCANOUT_HPP

#include "ScanoutMath.h"
#include <cstddef>
#include <cstdint>
#include <span>

namespace AgcDriver::Metal {

// Fills SM_LUT_BYTES bytes in the SM_LUT_* layout.
void BuildScanoutLut(std::span<std::byte> destination);

struct ScanoutFormat {
    bool halfFloat = false;  // DisplayHalfFloat
    bool pq = false;         // DisplayPq
    bool tenBit = false;     // DisplayTenBit (pixel format bit 56)
    bool redLow = false;     // DisplayRedLow
};
// tilingMode/pitchInPixel as in AnyPS5 DisplayBuffer (0: 64 KiB tiled, 1: linear). The caller has
// validated the buffer with DisplayBufferSize.
ScanoutMath::ScanoutParams MakeScanoutParams(std::uint32_t width, std::uint32_t height, std::uint32_t tilingMode, std::uint32_t pitchInPixel, const ScanoutFormat& format);

}

#endif
