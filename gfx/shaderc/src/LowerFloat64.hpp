// SPDX-License-Identifier: GPL-2.0-only
//
// Float64 lowering for Metal (Apple GPUs have no double).
//
// SPIR-V side (LowerFloat64): every 64-bit float type becomes a 64-bit unsigned integer holding the
// binary64 bit pattern, and every instruction that computes on a 64-bit float becomes a call to a
// named stub function ("anyps5_sf64_add", ...). Type-agnostic instructions (load, store, select,
// phi, composites, bitcast) are kept. An instruction the lowering does not know is refused with a
// diagnostic (the no-run-time-translation rule: fail loudly at build time, never approximate).
//
// Before that, FastInterpolate() replaces the recompiler's binary64 emulation of v_fma_mix_f16 / v_interp_p2_f16
// (a ~230-instruction subgraph per instruction, hundreds of soft-f64 calls) by one call of the f32 library function
// anyps5_sf64_interp_f16, after checking the subgraph numerically against that function. Kill switch:
// ANYPS5_NO_F64_FAST=1.
//
// MSL side (SpliceSoftF64): after SPIRV-Cross, the stub bodies are removed and the soft-float
// library src/softf64/anyps5_softf64.h is inserted, so each call reaches the correctly rounded
// integer implementation. The library is the same text the host unit tests check against IEEE
// double (tests/softf64_tests.cpp).
#ifndef ANYPS5_GFX_SHADERC_LOWERFLOAT64_HPP
#define ANYPS5_GFX_SHADERC_LOWERFLOAT64_HPP

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace shaderc {

struct Float64Lowering {
    bool lowered = false;                // the module used 64-bit floats and was rewritten
    std::vector<std::uint32_t> words;    // the rewritten module (empty when !lowered)
    std::vector<std::string> functions;  // stub (= library) functions the module now calls
    std::string error;                   // non-empty: the module cannot be lowered (why)
    std::uint32_t fastInterpolateSites = 0;  // FPInterpolateF16 emulations replaced by the f32 stub (see FastInterpolate)
};

// True when the module declares the Float64 capability or a 64-bit OpTypeFloat.
bool UsesFloat64(std::span<const std::uint32_t> words);

// Rewrites the module (see above). Never throws.
Float64Lowering LowerFloat64(std::span<const std::uint32_t> words);

// Replaces the stub definitions SPIRV-Cross emitted for `functions` with the soft-float library.
// Returns false (with `error`) when a stub cannot be found or removed.
bool SpliceSoftF64(std::string& msl, const std::vector<std::string>& functions, std::string& error);

// The library text (src/softf64/anyps5_softf64.h), embedded at build time.
std::string_view SoftF64Library();

// Prefix of every stub / library entry point.
inline constexpr std::string_view SoftF64Prefix = "anyps5_sf64_";

}

#endif
