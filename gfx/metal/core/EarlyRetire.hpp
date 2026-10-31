// GX-EARLY-RETIRE (perf): the API-neutral half of the early no-effect draw retirement.
// SPDX-License-Identifier: GPL-2.0-only
//
// GX-NOEFFECT-DRAW (device/MetalDevice.cpp, VulkanDevice::Draw) retires a draw that can store no attachment and whose
// stages store no memory, but only after the driver translated it (Driver::draw -> materializeDrawStage) and the
// device planned it. The early retirement takes the same decision before Driver::draw, from what is known without
// translating (driver/src/Driver/Draw/EarlyRetire.cpp):
//   1. the draw's registers (ClassifyRegisters below: a cheap superset filter),
//   2. AnyPS5's register decode Graphics::DecodeState and the device's depth fast-clear records
//      (Metal::EarlyRetire::TargetsQuiet: no colour target, no depth write, no stencil store, no pending HTILE clear),
//   3. a per-program "may store to memory" property learned from the late rule (ProgramStoreCache below): the first
//      time a draw with these programs reaches GX-NOEFFECT-DRAW, the device reports whether the SPIR-V of its vertex
//      side and of its pixel stage can store (SpirvWritesMemory). Unknown means "do not retire".
// Everything here is conservative: an absent register, an unknown program or any doubt keeps the full path.
#ifndef ANYPS5_GFX_METAL_CORE_EARLYRETIRE_HPP
#define ANYPS5_GFX_METAL_CORE_EARLYRETIRE_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>

namespace AgcDriver::Metal::EarlyRetire {

// The registers ClassifyRegisters reads; nullopt = not set in the queue's register state.
struct DrawRegisters {
    std::optional<std::uint32_t> renderControl;          // context 0x000 DB_RENDER_CONTROL
    std::optional<std::uint32_t> depthView;              // context 0x002 DB_DEPTH_VIEW
    std::optional<std::uint32_t> zInfo;                  // context 0x010 DB_Z_INFO
    std::optional<std::uint32_t> stencilInfo;            // context 0x011 DB_STENCIL_INFO
    std::optional<std::uint32_t> targetMask;             // context 0x08e CB_TARGET_MASK
    std::optional<std::uint32_t> shaderMask;             // context 0x08f CB_SHADER_MASK
    std::optional<std::uint32_t> stencilRefMask;         // context 0x10c DB_STENCILREFMASK
    std::optional<std::uint32_t> stencilRefMaskBack;     // context 0x10d DB_STENCILREFMASK_BF
    std::optional<std::uint32_t> depthControl;           // context 0x200 DB_DEPTH_CONTROL
    std::optional<std::uint32_t> colorControl;           // context 0x202 CB_COLOR_CONTROL
    std::optional<std::uint32_t> shaderStages;           // context 0x2d5 VGT_SHADER_STAGES_EN
    std::optional<std::uint32_t> streamoutConfig;        // context 0x2e5 VGT_STRMOUT_CONFIG
    std::optional<std::uint32_t> streamoutBufferConfig;  // context 0x2e6 VGT_STRMOUT_BUFFER_CONFIG
    std::optional<std::uint32_t> primitiveType;          // user config 0x242 VGT_PRIMITIVE_TYPE
    std::array<std::optional<std::uint32_t>, 8> colorInfo;  // context 0x31c + 0xf * slot CB_COLOR<slot>_INFO
};

enum class RegisterVerdict : std::uint8_t {
    Candidate,          // nothing in the registers writes: the decode and the target check decide
    Unknown,            // a register the rule needs is not set
    ColorWrites,        // CB_COLOR_CONTROL normal mode and a non-zero CB_TARGET_MASK & CB_SHADER_MASK on a valid format
    ColorMetadataPass,  // CB_COLOR_CONTROL mode other than disable / normal (fast-clear eliminate, decompress, resolve)
    DepthMaintenance,   // DB_RENDER_CONTROL clear, copy, resummarize or decompress
    DepthWrites,        // depth test and write enabled on a writable depth plane
    StencilWrites,      // stencil test with a non-zero write mask on a writable stencil plane
    Streamout,          // VGT_STRMOUT_CONFIG / VGT_STRMOUT_BUFFER_CONFIG non-zero
    StagePath,          // geometry or tessellation stages, rect list or patch primitives (not the vertex path)
    Count
};
const char* Name(RegisterVerdict verdict);

// A cheap superset of the draws the full rule may retire (see the header comment). Mirrors the AnyPS5 decode
// (Graphics/src/State.cpp DecodeState / decodeDepth / ColorWriteMask) where a draw writes; anything else is decided
// by the decode the caller runs next.
RegisterVerdict ClassifyRegisters(const DrawRegisters& r);

// The identity of a guest program as the full path compiles it: its entry address and a hash of its code (length,
// first 64 and last 64 dwords from the entry), so a different program loaded at the same address is a new key.
struct ProgramKey {
    std::uint64_t address = 0;
    std::uint64_t codeHash = 0;
    bool operator==(const ProgramKey&) const = default;
};
std::uint64_t CodeHash(std::span<const std::uint32_t> code);

enum class StoreKnowledge : std::uint8_t { Unknown, NoStores, MayStore };

// What the full path learned about each program. Sticky towards MayStore: one observation of a store marks the
// program MayStore for good (until the cache is cleared at its capacity, which forgets everything: Unknown).
class ProgramStoreCache {
public:
    explicit ProgramStoreCache(std::size_t capacity = 16384) : capacity(capacity) {}
    StoreKnowledge Lookup(const ProgramKey& key) const;
    void Learn(const ProgramKey& key, bool writes);
    std::size_t Size() const;
    void Clear();

private:
    struct KeyHash {
        std::size_t operator()(const ProgramKey& k) const { return static_cast<std::size_t>(k.address * 0x9e3779b97f4a7c15ull ^ k.codeHash); }
    };
    std::size_t capacity;
    mutable std::mutex mutex;
    std::unordered_map<ProgramKey, StoreKnowledge, KeyHash> known;
};

// What the late rule (GX-NOEFFECT-DRAW in VulkanDevice::Draw) saw for one draw packet while an observation was armed.
struct LateObservation {
    std::uint32_t evaluations = 0;  // times the late rule ran (0: the draw left the full path before it)
    bool vertexWrites = false;      // some non-pixel stage's SPIR-V can store to memory
    bool fragmentWrites = false;    // the pixel stage's SPIR-V can store to memory
    bool retired = false;           // the late rule retired the draw (no attachment store, no stage store)
};

// May the store knowledge of this draw's programs be learned from `observation`? Only from exactly one evaluation.
inline bool Learnable(const LateObservation& observation) { return observation.evaluations == 1; }

// APS5_VERIFY_EARLY_RETIRE: what the full path says about a draw the early rule would have retired.
enum class VerifyOutcome : std::uint8_t {
    Agree,      // the late rule ran once and retired it
    Disagree,   // the late rule ran and did NOT retire it: the early rule is wrong for this draw
    Unreached,  // the full path never reached the late rule (dropped, refused or nothing to draw: also no effect)
    Ambiguous,  // the late rule ran more than once (not expected for a direct draw)
};
VerifyOutcome Verify(const LateObservation& observation);

}

#endif
