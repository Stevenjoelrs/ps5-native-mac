// SPDX-License-Identifier: GPL-2.0-only
#include "Scanout.hpp"
#include "Common.hpp"
#include "prx/libSceAgcDriver/Execution/include/PqToSdr.hpp"
#include "prx/libSceAgcDriver/Execution/include/ToneMapLuminance.hpp"
#include "prx/libSceAgcDriver/Graphics/include/HalfFloatScanout.hpp"
#include <bit>
#include <cstring>

namespace AgcDriver::Metal {

namespace {

// The smallest float in [0, 1] whose SrgbEncode8 is >= code (AnyPS5's encoder is monotone in v).
float SrgbThreshold(std::uint32_t code) {
    std::uint32_t low = 0, high = std::bit_cast<std::uint32_t>(1.0f);
    while (low < high) {
        const auto middle = low + (high - low) / 2;
        if (SrgbEncode8(std::bit_cast<float>(middle)) >= code) high = middle;
        else low = middle + 1;
    }
    return std::bit_cast<float>(low);
}

}

void BuildScanoutLut(std::span<std::byte> destination) {
    Require(destination.size() >= SM_LUT_BYTES, "scanout lookup buffer too small");
    auto* codes = reinterpret_cast<std::uint8_t*>(destination.data() + SM_LUT_HALF_CODES);
    for (std::uint32_t kind = 0; kind < 2; ++kind)
        for (std::uint32_t half = 0; half < 65536; ++half) codes[kind * 65536 + half] = Graphics::HalfFloatScanoutCode(static_cast<std::uint16_t>(half), kind == 1);
    const auto& nits = PqEotfNits();
    std::memcpy(destination.data() + SM_LUT_PQ_NITS, nits.data(), nits.size() * sizeof(float));
    for (std::uint32_t code = 1; code <= 255; ++code) {
        const float t = SrgbThreshold(code);
        std::memcpy(destination.data() + SM_LUT_SRGB_THRESHOLDS + (code - 1) * sizeof(float), &t, sizeof(float));
    }
}

ScanoutMath::ScanoutParams MakeScanoutParams(std::uint32_t width, std::uint32_t height, std::uint32_t tilingMode, std::uint32_t pitchInPixel, const ScanoutFormat& format) {
    Require(tilingMode <= 1, "VideoOut: unsupported display tiling mode");
    ScanoutMath::ScanoutParams p{};
    p.width = width;
    p.height = height;
    p.pitch = pitchInPixel == 0 ? width : pitchInPixel;
    p.tiled = tilingMode == 0 ? 1u : 0u;
    p.texelBytes = format.halfFloat ? 8u : 4u;
    p.blocksPerRow = (width + 127u) / 128u;
    p.mode = format.halfFloat ? SM_MODE_HALF : format.pq ? SM_MODE_PQ : format.tenBit ? SM_MODE_TENBIT : SM_MODE_8888;
    p.redLow = format.redLow ? 1u : 0u;
    p.whiteNits = SdrToneMapLuminanceNits;
    return p;
}

}
