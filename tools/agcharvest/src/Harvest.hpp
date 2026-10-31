// Harvest: one AGC shader -> AnyPS5 RecompileRequest for the Metal SpirvTarget -> SPIR-V, offline.
// The request is built the way AnyPS5's Driver::RegisterShader + PlanRegistered build it from the header alone
// (ShaderRegistry.cpp rev 7181fe9), with the Metal target (gfx/metal/core/MetalSpirvTarget) in place of
// VulkanDevice::Target, so the SPIR-V (and its GM-VARIANT-KEY) match what the Metal driver compiles at run time.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_AGCHARVEST_HARVEST_HPP
#define ANYPS5_GFX_AGCHARVEST_HARVEST_HPP

#include "AgcPayload.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace agcharvest {

struct HarvestResult {
    bool ok = false;
    std::string stage;              // cs / ps / vs / mesh / tcs / ...
    std::string phase;              // payload, plan, decode, recompile
    std::string code;               // bucket: e.g. unsupported-opcode, needs-draw-state, ...
    std::string message;
    std::vector<std::uint32_t> spirv;
    std::uint64_t variantKey = 0;   // FNV-1a 64 over the SPIR-V words (GM-VARIANT-KEY)
};

// Classifies an exception message of the recompiler into a stable bucket name.
std::string ClassifyRecompileError(const std::string& message);

// Must stay byte-for-byte compatible with Metal::SpirvVariantKey: SPIR-V words are
// hashed little-endian and the top bit is reserved for internal kernels.
std::uint64_t SpirvVariantKey(std::span<const std::uint32_t> words);

HarvestResult Harvest(const AgcShader& shader);

}

#endif
