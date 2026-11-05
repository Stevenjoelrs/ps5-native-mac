// The AOT shader manifest shipped next to game.metallib (METAL_DESIGN §7.1): variant key -> MSL
// function + reflection. A variant missing at run time is a hard error carrying the serialized request, or
// skipped in best-effort mode; with APS5_LIVE_SHADERS=1 it is also compiled once in the background and added
// through AddLive (GX-LIVE-SHADERS, MetalRuntime::RequestLiveVariant).
// SPDX-License-Identifier: GPL-2.0-only
//
// File format (variants.json, written by the offline build; SH-CACHE):
// {
//   "abi_version": <MslAbi::AbiVersion>,
//   "libraries": ["game.metallib", ...],            // relative to the manifest
//   "variants": [
//     {"key": "<16 hex digits>",                     // 64-bit variant key (< 2^63)
//      "library": <index into libraries>,
//      "reflection": { ...gfx/shaderc reflection object... }}
//   ]
// }
#ifndef ANYPS5_GFX_METAL_CORE_VARIANTMANIFEST_HPP
#define ANYPS5_GFX_METAL_CORE_VARIANTMANIFEST_HPP

#include "ArgumentBuffers.hpp"
#include "Common.hpp"
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Metal {

struct ShaderVariant {
    std::uint64_t key = 0;
    std::uint32_t library = 0;
    ShaderReflection reflection;
};

class VariantMissing : public MetalBackendError {
public:
    VariantMissing(std::uint64_t key, std::string requestHex);
    std::uint64_t key;
    std::string requestHex;  // the serialized RecompileRequest, to be added to the manifest's harvest list
};

// Variant key of a recompile request: FNV-1a 64 over AnyPS5's RequestSerializer bytes (minus run-time
// read state, which the registration-form request already excludes), top bit cleared.
std::uint64_t VariantKeyOf(std::span<const std::byte> serializedRequest);

// Variant key of a compiled SPIR-V module: FNV-1a 64 over its words (little-endian bytes), top bit
// cleared. This is the key MetalDevice looks up at run time: a dispatch or draw receives only the
// RecompileResult (whose variantId is a process-local counter), and the module words are exactly what
// gfx/shaderc compiled to MSL, so the harvester writes this key for every module it compiles.
// Specialization constants are not part of the key: they become MTLFunctionConstantValues when the
// pipeline is created (reflection "function_constants").
std::uint64_t SpirvVariantKey(std::span<const std::uint32_t> words);

class VariantManifest {
public:
    // GX-LIVE-SHADERS: library indices from here on name a variant compiled at run time (one library each).
    static constexpr std::uint32_t kLiveLibraryBase = 0x10000;

    static VariantManifest Parse(std::string_view json);
    // Thread-safe against AddLive: the AOT map is immutable after Parse; live variants are looked up under a
    // mutex only when the AOT map misses and at least one live variant exists.
    const ShaderVariant* Find(std::uint64_t key) const;
    // Find or throw VariantMissing with the request bytes in hex.
    const ShaderVariant& Require(std::uint64_t key, std::span<const std::byte> serializedRequest) const;
    const std::vector<std::string>& Libraries() const { return libraries; }
    std::size_t Size() const { return variants.size(); }
    // GX-LIVE-SHADERS: registers a variant compiled at run time from shaderc's reflection JSON (the object the
    // offline manifest stores under "reflection"). `library` is kLiveLibraryBase + the runtime's live-library slot.
    // The returned pointer stays valid for the manifest's lifetime. Throws on a reflection that does not parse.
    const ShaderVariant* AddLive(std::uint64_t key, std::uint32_t library, std::string_view reflectionJson);

private:
    struct Live;
    std::vector<std::string> libraries;
    std::unordered_map<std::uint64_t, ShaderVariant> variants;
    std::shared_ptr<Live> live;
};

}

#endif
