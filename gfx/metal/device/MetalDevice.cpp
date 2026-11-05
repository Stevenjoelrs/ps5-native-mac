// MetalDevice: AnyPS5's VulkanDevice contract on native Metal (METAL_DESIGN §1.1). Every member keeps the
// Vulkan implementation's names, return codes and threading rules (GuestMemory::GpuMutex held unless the
// contract says otherwise). Decisions come from the tested core (gfx/metal/core); this file executes them
// through MetalRuntime.
//
// What is real here: device lifetime, the Metal SpirvTarget, batches/serials/unlocked waits, guest-memory
// import (zero copy), labels (WriteLabelOnGpu codes 0-5), fills, copies (the CPU rule, GPU blits), memory
// visibility, compute dispatch (AOT variant -> pipeline -> tier-2 argument buffers -> encoder; direct and
// indirect; buffers, samplers, guest images through the texture cache (MetalTextures: GPU detile upload,
// views, eager storage write-back), GDS, BDA table, fault buffer, shader data, flattened SRT, LDS
// overflow, buffer-size table), and VideoOut presentation (clear, CPU pixels, display buffers decoded
// from guest memory), and direct draws on the classic vertex + fragment path (GX-DRAW-DISPATCH: DrawState
// plan, AOT pipeline, both stages through the argument-buffer path, zero-copy or staged vertex/index
// buffers, render targets via HostTargets + BindRenderTargets, drawPrimitives/drawIndexedPrimitives). What
// is not: tessellation, geometry and rect-list draws with output (NotImplemented with their tracker
// items), colour-metadata passes, occlusion dumps and DCC scanouts abort through MetalUnported naming their
// tracker item; image cases the texture port refuses throw naming theirs.
// SPDX-License-Identifier: GPL-2.0-only
#include "MetalDevice.hpp"
#include "MipStats.hpp"
#include "OcclusionQueries.hpp"
#include "AccessTracker.hpp"
#include "BindCache.hpp"
#include "Common.hpp"
#include "DrawDispatch.hpp"
#include "DrawState.hpp"
#include "MetalWorkCounter.hpp"
#include "FixedFunction.hpp"
#include "GuestImage.hpp"
#include "GuestWriteTrace.hpp"
#include "MemoryBudget.hpp"
#include "MetalDepthSurface.hpp"
#include "MetalEarlyRetire.hpp"
#include "MetalDrawPrep.hpp"
#include "MetalPresenter.hpp"
#include "MetalRuntime.hpp"
#include "MetalSpirvTarget.hpp"
#include "MetalTextures.hpp"
#include "MetalReadGuard.hpp"
#include "GuestGuardHooks.hpp"
#include "PassDump.hpp"
#include "RhiShadow.hpp"
#include "Scanout.hpp"
#include "MslAbi.hpp"
#include "PresentPacing.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <mutex>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include "PresentWindow.hpp"
#include "Telemetry.hpp"
#include "VariantManifest.hpp"
#include "BdaAbi.hpp"
#include "RuntimeAbi.hpp"
#include "Optimization/include/Optimization/ShaderStageInputInfo.hpp"
#include "prx/libSceAgcDriver/Execution/include/DisplayFormat.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DccMetadata.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestSamplerResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include "ColorMetadata.hpp"
#include "Formats.hpp"
#include "HostTargets.hpp"
#include "RenderTargets.hpp"
#include <Foundation/Foundation.hpp>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>
#include <type_traits>

namespace AgcDriver {

// Opaque to callers (VulkanDevice.hpp forward declarations). The Metal device never creates them:
// PrepareDispatch answers null (the whole build runs under the mutex) and recipes are off.
struct PreparedDispatch {};
struct RecipeHit {};
struct RecordedDispatch {};

[[noreturn]] void MetalUnported(const char* member, const char* boardItem) {
    std::fprintf(stderr, "[metal] %s: not implemented on the Metal backend (tracker %s); aborting instead of rendering wrong\n", member, boardItem);
    std::fflush(stderr);
    std::abort();
}

namespace {

using Metal::Require;

std::atomic<std::uint64_t> nextSerial{1};

// APS5_GPU_PASS_TIMING tags: an MSL entry without the backend's "anyps5_" prefix.
const char* PassEntry(const std::string& entry) { return entry.rfind("anyps5_", 0) == 0 ? entry.c_str() + 7 : entry.c_str(); }

struct Counters {
    std::atomic<std::uint64_t> presents{0}, acquireDrops{0};
    std::atomic<std::uint64_t> recipeRestart{0}, recipeAttach{0}, drawRecipeMiss{0};
};
Counters& counters() {
    static Counters c;
    return c;
}

std::string ExecutableDirectory() {
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    Require(_NSGetExecutablePath(path.data(), &size) == 0, "cannot read the executable path");
    path.resize(std::strlen(path.c_str()));
    const auto slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

// The backend kernel library and the AOT shader manifest: APS5_METAL_KERNELS / APS5_METAL_SHADERS, else
// beside the executable (the app bundle layout of the Mac build). A missing file is a hard error in
// MetalRuntime; nothing is compiled at run time.
std::string KernelLibraryPath() {
    if (const char* p = std::getenv("APS5_METAL_KERNELS"); p != nullptr && *p != '\0') return p;
    return ExecutableDirectory() + "/anyps5_metal_kernels.metallib";
}
std::string ShaderManifestPath() {
    if (const char* p = std::getenv("APS5_METAL_SHADERS"); p != nullptr && *p != '\0') return p;
    return ExecutableDirectory() + "/shaders/variants.json";
}

bool Overlap(std::uint64_t a, std::uint64_t aBytes, std::uint64_t b, std::uint64_t bBytes) {
    return a < b + bBytes && b < a + aBytes;
}

// Dumps the SPIR-V of a variant missing from the manifest so it can be added to the harvest.
std::string DumpMissingModule(std::uint64_t key, std::span<const std::uint32_t> words) {
    const char* dir = std::getenv("TMPDIR");
    char name[64];
    std::snprintf(name, sizeof(name), "/anyps5-missing-%016llx.spv", static_cast<unsigned long long>(key));
    const auto path = std::string(dir != nullptr ? dir : "/tmp") + name;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size_bytes()));
    return out ? "SPIR-V module (" + std::to_string(words.size()) + " words) written to " + path : "SPIR-V module of " + std::to_string(words.size()) + " words (could not write " + path + ")";
}

// GX-OCCLUSION-REAL: occlusion sample counts (ZPASS_DONE dumps) are measured with Metal visibility results
// (core/OcclusionQueries.hpp; VulkanDevice::DumpSamplesOnGpu, MetalRuntime::CountVisibility). APS5_OCCLUSION_SYNTH=1
// restores the synthesized "visible" counter (GX-OCCLUSION-VISIBLE / -ORDER), APS5_OCCLUSION_ZERO=1 the old zero write;
// both mean no render pass counts anything.
bool OcclusionCountsSynthesized() {
    static const bool synthesized = std::getenv("APS5_OCCLUSION_SYNTH") != nullptr || std::getenv("APS5_OCCLUSION_ZERO") != nullptr;
    return synthesized;
}

// A query bracket is open and counting (set by DumpSamplesOnGpu on the CP thread, read by both no-effect rules). The
// draws inside it are what the query measures: neither GX-NOEFFECT-DRAW nor GX-EARLY-RETIRE may retire them. Outside a
// bracket a draw without stores still has no observable effect, so the retirement stays on there.
std::atomic<bool> occlusionCounting{false};

// GX-OCCLUSION-REAL diagnostics, read once. APS5_OCCLUSION_TRACE=1: one [occlusion-trace] line per traced bracket (the
// first 256, then 16 per 10 s window) with its result and the state of its first counted draw. APS5_OCCLUSION_ALWAYS_PASS=1:
// counted draws that write no depth run with the depth test off and no stencil test (a box then counts its covered
// samples: nonzero results mean the boxes rasterise and the depth contents or compare zero them). APS5_OCCLUSION_ZERO_AS_VISIBLE=1:
// a measured 0 is rewritten on the GPU to OcclusionZeroAsVisibleSamples before the copy (safety net: nothing is culled).
bool OcclusionTraceOn() {
    static const bool on = std::getenv("APS5_OCCLUSION_TRACE") != nullptr;
    return on;
}
bool OcclusionAlwaysPass() {
    static const bool on = std::getenv("APS5_OCCLUSION_ALWAYS_PASS") != nullptr;
    return on;
}
bool OcclusionCullNone() {
    // APS5_OCCLUSION_CULL_NONE=1 (diagnostic): counted draws rasterise both faces. Zeros that vanish with it (and not with
    // ALWAYS_PASS alone) mean the boxes' front faces were culled (winding / cull mapping of these draws).
    static const bool on = std::getenv("APS5_OCCLUSION_CULL_NONE") != nullptr;
    return on;
}
bool OcclusionDepthClamp() {
    // APS5_OCCLUSION_DEPTH_CLAMP=1 (diagnostic): counted draws clamp depth instead of clipping at the near/far planes. Zeros
    // that vanish with it mean the boxes were clipped in z (a z-clip disable of the guest not carried over).
    static const bool on = std::getenv("APS5_OCCLUSION_DEPTH_CLAMP") != nullptr;
    return on;
}
bool OcclusionZeroAsVisible() {
    static const bool on = std::getenv("APS5_OCCLUSION_ZERO_AS_VISIBLE") != nullptr;
    return on;
}

// GX-NOEFFECT-DRAW is on (the late rule in VulkanDevice::Draw): the switches it reads, read once.
bool NoEffectRuleOn() {
    static const bool on = std::getenv("APS5_NO_NOEFFECT_DRAW") == nullptr && std::getenv("APS5_TARGET_ALWAYS_DIRTY") == nullptr;
    return on;
}

// GX-EARLY-RETIRE: what the late rule saw for the current draw packet of this thread, while the driver armed it
// (Metal::EarlyRetire::Arm / Disarm; driver/src/Driver/Draw/EarlyRetire.cpp learns the programs' store property).
thread_local bool lateObservationArmed = false;
thread_local Metal::EarlyRetire::LateObservation lateObservation;

// GX-DROP-TOTALS: draws / dispatches dropped by the driver's best-effort catches (PacketExecution.cpp GX-DRAW-BEST-EFFORT,
// GX-CS-BEST-EFFORT), per kind and reason; printed as a '[gpu] best-effort drops' line with the 10 s skip counts.
struct BestEffortDrops {
    std::mutex mutex;
    std::map<std::string, std::uint64_t> counts;  // "<kind>: <reason, first 120 chars>"; at most 64 keys, then "<kind>: (other)"
    std::atomic<std::uint64_t> total{0};
};
BestEffortDrops& BestEffortDropTotals() {
    static BestEffortDrops d;
    return d;
}
void ReportBestEffortDrops() {
    auto& d = BestEffortDropTotals();
    if (d.total.load(std::memory_order_relaxed) == 0) return;
    std::string line;
    {
        const std::lock_guard lock(d.mutex);
        std::vector<std::pair<std::uint64_t, std::string>> sorted;
        for (const auto& [k, n] : d.counts) sorted.emplace_back(n, k);
        std::sort(sorted.begin(), sorted.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        for (std::size_t i = 0; i < sorted.size() && i < 12; ++i) line += " | " + std::to_string(sorted[i].first) + "x " + sorted[i].second;
    }
    std::fprintf(stderr, "[gpu] best-effort drops (GX-DROP-TOTALS): total %llu%s\n", static_cast<unsigned long long>(d.total.load(std::memory_order_relaxed)), line.c_str());
}

// Boot diagnostics: how often each best-effort skip fires against all draws, printed at most every 10 s.
enum class Skip : std::size_t { Draw, RectOrTessellation, Mesh, Variant, ColorMismatch, ColorMetadata, FeedbackCopy, RectNoOp, MeshDrawn, MipTail, LayerMismatch, NoEffect, Count };
void CountSkip(Skip what) {
    static std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Skip::Count)> counts{};
    static std::atomic<std::int64_t> lastReport{0};
    const auto counted = counts[static_cast<std::size_t>(what)].fetch_add(1, std::memory_order_relaxed) + 1;
    // GX-TELEMETRY-FREE: the 10 s report check reads the clock; every draw called it. Draws check every 64th call.
    if ((what == Skip::Draw || what == Skip::MeshDrawn) && (counted & 63u) != 0) return;
    if (what != Skip::Draw && what != Skip::MeshDrawn) {
        static constexpr const char* names[] = {"draw", "rect_or_tessellation", "mesh", "missing_variant", "colour_mismatch", "colour_metadata", "feedback_copy", "rect_noop", "mesh_drawn", "mip_tail", "layer_mismatch", "no_effect"};
        static_assert(sizeof(names) / sizeof(names[0]) == static_cast<std::size_t>(Skip::Count));
        Metal::Telemetry::NoteDrop(names[static_cast<std::size_t>(what)]);
    }
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto previous = lastReport.load(std::memory_order_relaxed);
    if (now - previous < 10 || !lastReport.compare_exchange_strong(previous, now)) return;
    const auto n = [&](Skip k) { return static_cast<unsigned long long>(counts[static_cast<std::size_t>(k)].load(std::memory_order_relaxed)); };
    std::fprintf(stderr, "[gpu] skip counts: draws %llu, rect/tessellation %llu, mesh %llu, missing variant %llu, colour mismatch %llu, colour metadata passes %llu, feedback copies %llu, rect no-op (retired) %llu, mesh drawn %llu, mip tail %llu, layer mismatch %llu\n",
                 n(Skip::Draw), n(Skip::RectOrTessellation), n(Skip::Mesh), n(Skip::Variant), n(Skip::ColorMismatch), n(Skip::ColorMetadata), n(Skip::FeedbackCopy), n(Skip::RectNoOp), n(Skip::MeshDrawn), n(Skip::MipTail), n(Skip::LayerMismatch));
    ReportBestEffortDrops();
}

// APS5_PROFILE_DRAW: where MetalDevice::Draw spends its time, per part, printed every 10 s as one
// [draw-parts] line (cumulative ms; 'waits' parts are the waitForAccess calls inside that part).
enum class DrawPart : std::size_t { Reap, VariantCheck, Validate, Plan, IndexWait, IndexScan, VertexLayout, Pipelines, TargetWait, TargetMeta, Provision, BindVs, BindFs, BindWait, TexPrepare, Feedback, BufferWait, Buffers, BindTargets, Encode, Notes, Count };
constexpr const char* DrawPartNames[] = {"reap", "variant-check", "validate", "plan", "index-wait", "index-scan", "vertex-layout", "pipelines", "target-wait", "target-meta", "provision", "bind-vs", "bind-fs", "bind-wait", "tex-prepare", "feedback", "buffer-wait", "buffers", "bind-rt", "encode", "notes"};
static_assert(sizeof(DrawPartNames) / sizeof(DrawPartNames[0]) == static_cast<std::size_t>(DrawPart::Count));
bool DrawPartsOn() {
    static const bool on = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    return on;
}
struct DrawPartTotals {
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(DrawPart::Count)> ns{};
    std::atomic<std::uint64_t> draws{0}, indexedScans{0}, indexBytes{0}, textures{0};
    std::atomic<std::uint64_t> metaKnown{0}, metaWaitOpen{0}, metaWaitSubmitted{0}, metaNoWait{0}, metaFillsNoted{0}, variantKeyHits{0}, variantKeyMisses{0};
    std::atomic<std::int64_t> lastReport{0};
};
DrawPartTotals& DrawParts() {
    static DrawPartTotals t;
    return t;
}
void AddDrawPart(DrawPart part, std::uint64_t ns) {
    DrawParts().ns[static_cast<std::size_t>(part)].fetch_add(ns, std::memory_order_relaxed);
}
// Charges the time since the previous Mark to `part` (no-op when both the profile and telemetry are off).
// Each part also feeds Telemetry's draw_phase_us / draw_phase_n (PhaseId has the same order as DrawPart).
static_assert(static_cast<std::size_t>(Metal::Telemetry::PhaseId::Count) == static_cast<std::size_t>(DrawPart::Count));
// GX-TELEMETRY-FREE: off (no APS5_PROFILE_DRAW, telemetry off) it reads no clock; on, Telemetry::NowNs (no syscall).
struct DrawLap {
    bool profile = DrawPartsOn();
    bool tel = Metal::Telemetry::Enabled();
    bool on = profile || tel;
    std::uint64_t last = on ? Metal::Telemetry::NowNs() : 0;
    void Charge(DrawPart part, std::uint64_t ns) {
        if (profile) AddDrawPart(part, ns);
        if (tel) Metal::Telemetry::AddPhase(static_cast<Metal::Telemetry::PhaseId>(part), ns);
    }
    void Mark(DrawPart part) {
        if (!on) return;
        const auto now = Metal::Telemetry::NowNs();
        Charge(part, now - last);
        last = now;
    }
    // Time spent in `f` goes to `part` and is excluded from the running lap.
    template <class F> void Sub(DrawPart part, F&& f) {
        if (!on) {
            f();
            return;
        }
        const auto start = Metal::Telemetry::NowNs();
        f();
        const auto d = Metal::Telemetry::NowNs() - start;
        Charge(part, d);
        last += d;
    }
};
// GX-BIND-LAP (rhix): a bind's TexPrepare sub-lap with two clock reads. DrawLap{}.Sub read three per prepared image (the
// temporary's own lap start, never used, and the sub-lap): prof30 had mach_absolute_time at 3.8 % of the CP thread, 50
// samples of it in BindShaderResources. (Not sampled: telemetry phases count spans, a scaled sample would skew them.)
template <class F> void TexPrepareLap(F&& f) {
    static const bool profile = DrawPartsOn(), tel = Metal::Telemetry::Enabled();
    if (!profile && !tel) {
        f();
        return;
    }
    const auto start = Metal::Telemetry::NowNs();
    f();
    const auto ns = Metal::Telemetry::NowNs() - start;
    if (profile) AddDrawPart(DrawPart::TexPrepare, ns);
    if (tel) Metal::Telemetry::AddPhase(static_cast<Metal::Telemetry::PhaseId>(DrawPart::TexPrepare), ns);
}
void ReportDrawParts() {
    if (!DrawPartsOn()) return;
    auto& t = DrawParts();
    t.draws.fetch_add(1, std::memory_order_relaxed);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto previous = t.lastReport.load(std::memory_order_relaxed);
    if (previous == 0) {
        t.lastReport.compare_exchange_strong(previous, now);
        return;
    }
    if (now - previous < 10 || !t.lastReport.compare_exchange_strong(previous, now)) return;
    std::string line = "[draw-parts] draws " + std::to_string(t.draws.load()) + " scans " + std::to_string(t.indexedScans.load()) + " index_kb " + std::to_string(t.indexBytes.load() / 1024) + " textures " + std::to_string(t.textures.load()) +
                       " meta known/wait-open/wait-submitted/no-wait " + std::to_string(t.metaKnown.load()) + "/" + std::to_string(t.metaWaitOpen.load()) + "/" + std::to_string(t.metaWaitSubmitted.load()) + "/" + std::to_string(t.metaNoWait.load()) +
                       " fills " + std::to_string(t.metaFillsNoted.load()) + " vkey hit/miss " + std::to_string(t.variantKeyHits.load()) + "/" + std::to_string(t.variantKeyMisses.load()) + " ms:";
    double total = 0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(DrawPart::Count); ++i) {
        const double ms = static_cast<double>(t.ns[i].load(std::memory_order_relaxed)) / 1e6;
        if (i != static_cast<std::size_t>(DrawPart::BindWait) && i != static_cast<std::size_t>(DrawPart::TexPrepare)) total += ms;
        char buf[64];
        std::snprintf(buf, sizeof(buf), " %s %.1f", DrawPartNames[i], ms);
        line += buf;
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), " | total %.1f", total);
    line += buf;
    std::fprintf(stderr, "%s\n", line.c_str());
}

// perf-draw: SpirvVariantKey (a byte-wise FNV-1a over the whole module) memoized per word buffer; it ran
// twice per stage per draw (variant check + pipeline lookup). Shared SPIR-V words (SharedSpirv) are
// reference counted and cloned before any write, so a live buffer's key never changes; the stored copy
// guards against a freed buffer reused at the same address (memcmp is ~10x cheaper than the hash).
// APS5_NO_VARIANT_KEY_MEMO=1 disables it.
// perf: one draw / dispatch asks for the same stages' keys up to 4 times; nothing frees SPIR-V words in between, so
// within one command (VariantKeyEpoch, bumped at Draw / Dispatch entry) a pointer + size hit skips the memcmp.
thread_local std::uint64_t VariantKeyEpoch = 0;
thread_local int VariantKeyDepth = 0;  // > 0 only inside Draw / Dispatch: outside them nothing is cached
struct VariantKeyScope {
    VariantKeyScope() { ++VariantKeyEpoch; ++VariantKeyDepth; }
    ~VariantKeyScope() { --VariantKeyDepth; ++VariantKeyEpoch; }
};
// perf (GX-VARIANT-KEY-CONTENT): the pointer-keyed memos below miss for every freshly materialized program (a per-draw
// patched clone has new words at a new address): each miss ran the byte-wise FNV-1a SpirvVariantKey over the whole module
// (8.6% of the SoS command processor in gameplay). A miss now first looks up a 128-bit content fingerprint (an
// xxh64-style 4-lane pass, ~10x faster than FNV) mapped to the FNV key computed once per distinct module. Two 64-bit digests
// from 256 bits of lane state plus the size make an accidental match negligible. APS5_NO_VARIANT_KEY_CONTENT=1 disables it.
std::uint64_t ContentVariantKey(std::span<const std::uint32_t> words) {
    static const bool off = std::getenv("APS5_NO_VARIANT_KEY_CONTENT") != nullptr;
    if (off || words.size() < 64) return Metal::SpirvVariantKey(words);
    constexpr std::uint64_t P1 = 11400714785074694791ull, P2 = 14029467366897019727ull, P3 = 1609587929392839161ull, P4 = 9650029242287828579ull;
    const auto rotl = [](std::uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    const auto round = [&](std::uint64_t acc, std::uint64_t in) { return rotl(acc + in * P2, 31) * P1; };
    const auto* p = reinterpret_cast<const unsigned char*>(words.data());
    const std::size_t n = words.size_bytes();
    std::uint64_t v1 = P1 + P2, v2 = P2, v3 = 0, v4 = 0 - P1;
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        std::uint64_t x[4];
        std::memcpy(x, p + i, 32);
        v1 = round(v1, x[0]); v2 = round(v2, x[1]); v3 = round(v3, x[2]); v4 = round(v4, x[3]);
    }
    std::uint64_t tail = 0;
    for (std::size_t k = 0; i + k < n; ++k) tail = tail * 131 + p[i + k];
    const auto mix = [](std::uint64_t h) { h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ull; h ^= h >> 33; return h; };
    const std::uint64_t a = mix(rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18) + n * P3 + tail);
    const std::uint64_t b = mix((v1 ^ rotl(v3, 29)) * P4 + (v2 ^ rotl(v4, 41)) * P3 + (tail ^ n) * P1);
    struct K { std::uint64_t a, b, n; bool operator==(const K&) const = default; };
    struct H { std::size_t operator()(const K& k) const { return k.a ^ (k.b * 31) ^ k.n; } };
    static std::mutex mutex;
    static std::unordered_map<K, std::uint64_t, H> keys;
    const K k{a, b, static_cast<std::uint64_t>(n)};
    {
        std::lock_guard lock(mutex);
        if (const auto f = keys.find(k); f != keys.end()) return f->second;
    }
    const auto key = Metal::SpirvVariantKey(words);
    std::lock_guard lock(mutex);
    if (keys.size() >= (1u << 16)) keys.clear();
    keys.emplace(k, key);
    return key;
}

std::uint64_t CachedVariantKey(std::span<const std::uint32_t> words) {
    static const bool off = std::getenv("APS5_NO_VARIANT_KEY_MEMO") != nullptr;
    if (off || words.empty()) return ContentVariantKey(words);
    struct Recent {
        const std::uint32_t* data = nullptr;
        std::size_t size = 0;
        std::uint64_t key = 0, epoch = ~0ull;
    };
    thread_local std::array<Recent, 4> recent{};
    thread_local std::size_t recentNext = 0;
    for (const auto& e : recent)
        if (VariantKeyDepth > 0 && e.epoch == VariantKeyEpoch && e.data == words.data() && e.size == words.size()) return e.key;
    const auto remember = [&](std::uint64_t key) {
        recent[recentNext++ % recent.size()] = Recent{words.data(), words.size(), key, VariantKeyEpoch};
        return key;
    };
    struct Entry {
        std::vector<std::uint32_t> copy;
        std::uint64_t key = 0;
    };
    static std::mutex mutex;
    static std::unordered_map<const std::uint32_t*, Entry> memo;
    static std::size_t storedWords = 0;
    std::lock_guard lock(mutex);
    const auto found = memo.find(words.data());
    if (found != memo.end() && found->second.copy.size() == words.size() && std::memcmp(found->second.copy.data(), words.data(), words.size_bytes()) == 0) {
        if (DrawPartsOn()) DrawParts().variantKeyHits.fetch_add(1, std::memory_order_relaxed);
        return remember(found->second.key);
    }
    if (DrawPartsOn()) DrawParts().variantKeyMisses.fetch_add(1, std::memory_order_relaxed);
    const auto key = ContentVariantKey(words);
    if (found != memo.end()) {
        storedWords -= found->second.copy.size();
        memo.erase(found);
    }
    constexpr std::size_t MaxStoredWords = (std::size_t{96} << 20) / sizeof(std::uint32_t);  // 96 MiB of copies
    if (storedWords + words.size() > MaxStoredWords) {
        memo.clear();
        storedWords = 0;
    }
    memo.emplace(words.data(), Entry{std::vector<std::uint32_t>(words.begin(), words.end()), key});
    storedWords += words.size();
    return remember(key);
}

// perf (GX-VARIANT-KEY-PIN): CachedVariantKey(span) still memcmp'd the whole stored copy of the module (64k-150k words, 0.25-0.6 MB per
// stage) on the first lookup of every draw: 296 of 7633 command-processor samples (3.9%) in the q3-data gameplay sample, all in
// _platform_memcmp. The memcmp only guards against a freed buffer reused at the same address. Holding a copy of the SharedSpirv
// (a reference count, not the words) removes that case: while the memo entry pins the buffer nobody else can allocate at its
// address, and SharedSpirv clones before any write when it is shared, so the pinned words never change. A hit is then a hash
// lookup. The pins are bounded like the old copies (96 MiB of module words, cleared when exceeded).
// APS5_NO_VARIANT_KEY_PIN=1 restores the memcmp-guarded memo.
std::uint64_t CachedVariantKey(const ShaderRecompiler::SharedSpirv& spirv) {
    static const bool off = std::getenv("APS5_NO_VARIANT_KEY_PIN") != nullptr;
    const auto words = spirv.Words();
    if (off || words.empty()) return CachedVariantKey(words);
    struct Pinned {
        ShaderRecompiler::SharedSpirv pin;
        std::uint64_t key = 0;
    };
    static std::mutex mutex;
    static std::unordered_map<const std::uint32_t*, Pinned> pinned;
    static std::size_t pinnedWords = 0;
    {
        std::lock_guard lock(mutex);
        const auto found = pinned.find(words.data());
        if (found != pinned.end() && found->second.pin.size() == words.size()) {
            if (DrawPartsOn()) DrawParts().variantKeyHits.fetch_add(1, std::memory_order_relaxed);
            return found->second.key;
        }
    }
    if (DrawPartsOn()) DrawParts().variantKeyMisses.fetch_add(1, std::memory_order_relaxed);
    const auto key = ContentVariantKey(words);
    std::lock_guard lock(mutex);
    constexpr std::size_t MaxPinnedWords = (std::size_t{96} << 20) / sizeof(std::uint32_t);
    if (pinnedWords + words.size() > MaxPinnedWords) {
        pinned.clear();
        pinnedWords = 0;
    }
    if (const auto old = pinned.find(words.data()); old != pinned.end()) {
        pinnedWords -= old->second.pin.size();
        pinned.erase(old);
    }
    pinned.emplace(words.data(), Pinned{spirv, key});
    pinnedWords += words.size();
    return key;
}

// GX-DRAW-META-CACHE (perf-draw): the access tracker, plus the byte-uniform fills this device recorded
// that are still pending on the GPU (fast-clear expands in BindRenderTargets: CMASK / DCC keys 0xff;
// FillBuffer with a byte-uniform pattern). A draw reading a target's DCC keys or CMASK used to wait for
// the GPU when the newest writer was such a fill in the open batch (submit + wait for the whole batch,
// ~70 ms each); the bytes are known, so it takes them from here instead. A record is dropped by any
// later recorded write overlapping it (every recorded GPU store notes a write here) and is used only
// while its batch is unfinished: afterwards the bytes are read from guest memory without a wait.
// APS5_NO_META_CACHE=1 disables it.
class MetaAccessTracker : public Metal::AccessTracker {
public:
    static bool On() {
        static const bool on = std::getenv("APS5_NO_META_CACHE") == nullptr;
        return on;
    }
    void Note(std::uint64_t serial, std::uint64_t begin, std::uint64_t end, bool write) {
        if (write && !fills.empty()) forget(begin, end);
        Metal::AccessTracker::Note(serial, begin, end, write);
    }
    // Call after the fill's write was noted (Note above drops overlapping records first).
    void NoteFill(std::uint64_t serial, std::uint64_t begin, std::uint64_t end, std::span<const std::uint32_t, 4> pattern) {
        if (!On() || begin >= end) return;
        std::array<std::uint8_t, 16> bytes{};
        std::memcpy(bytes.data(), pattern.data(), bytes.size());
        forget(begin, end);
        if (!std::all_of(bytes.begin(), bytes.end(), [&](std::uint8_t b) { return b == bytes[0]; })) return;
        if (fills.size() >= 4096) fills.clear();
        fills[begin] = Fill{end, serial, bytes[0]};
        if (DrawPartsOn()) DrawParts().metaFillsNoted.fetch_add(1, std::memory_order_relaxed);
    }
    // The byte a pending recorded fill leaves over all of [address, address + bytes).
    std::optional<std::uint8_t> KnownUniform(std::uint64_t address, std::uint64_t bytes, std::uint64_t completed) {
        if (fills.empty()) return std::nullopt;
        auto it = fills.upper_bound(address);
        if (it == fills.begin()) return std::nullopt;
        --it;
        if (it->second.serial <= completed) {
            fills.erase(it);  // finished: guest memory holds the bytes, read without a wait
            return std::nullopt;
        }
        if (it->second.end < address + bytes) return std::nullopt;
        return it->second.byte;
    }

private:
    struct Fill {
        std::uint64_t end = 0, serial = 0;
        std::uint8_t byte = 0;
    };
    void forget(std::uint64_t begin, std::uint64_t end) {
        auto it = fills.lower_bound(begin);
        if (it != fills.begin()) {
            const auto previous = std::prev(it);
            if (previous->second.end > begin) it = previous;
        }
        while (it != fills.end() && it->first < end) it = fills.erase(it);
    }
    std::map<std::uint64_t, Fill> fills;  // by begin, non-overlapping
};

// Best-effort boot (APS5_SKIP_MISSING_VARIANTS set): a variant missing from the manifest is dumped once and
// its draw or dispatch skipped instead of throwing, so one boot collects every miss it reaches.
// GX-LIVE-SHADERS: the first sight of a key also queues it for the runtime's background compile; once that lands,
// Manifest().Find(key) succeeds and the draw/dispatch is no longer skipped.
bool SkipMissingVariant(Metal::MetalRuntime& r, std::uint64_t key, std::span<const std::uint32_t> words) {
    static const bool skip = std::getenv("APS5_SKIP_MISSING_VARIANTS") != nullptr;
    if (!skip) return false;
    CountSkip(Skip::Variant);
    static std::mutex mutex;
    static std::unordered_set<std::uint64_t> seen;
    const std::lock_guard lock(mutex);
    if (seen.insert(key).second) {
        std::fprintf(stderr, "[gpu] skipping: shader variant %016llx is not in the AOT manifest; %s\n", static_cast<unsigned long long>(key), DumpMissingModule(key, words).c_str());
        r.RequestLiveVariant(key, words);
    }
    return true;
}

// GX-DRAW-DROPLOG: which passes and render targets the best-effort draw skips drop. One line per new
// signature (kind, stage modules, first colour target, depth, extent), the stage SPIR-V of a new signature
// dumped to $TMPDIR/anyps5-dropped-<key>.spv, and every 20 s a summary of the most frequent signatures.
// Off with APS5_DROPLOG=0.
const char* StageName(ShaderRecompiler::ShaderStage s) {
    switch (s) {
        case ShaderRecompiler::ShaderStage::Compute: return "cs";
        case ShaderRecompiler::ShaderStage::Vertex: return "vs";
        case ShaderRecompiler::ShaderStage::TessellationControl: return "tcs";
        case ShaderRecompiler::ShaderStage::TessellationEvaluation: return "tes";
        case ShaderRecompiler::ShaderStage::Geometry: return "gs";
        case ShaderRecompiler::ShaderStage::Fragment: return "ps";
        case ShaderRecompiler::ShaderStage::Local: return "ls";
        case ShaderRecompiler::ShaderStage::Mesh: return "ms";
    }
    return "?";
}

void DumpDroppedModule(std::uint64_t key, std::span<const std::uint32_t> words) {
    const char* dir = std::getenv("TMPDIR");
    char name[64];
    std::snprintf(name, sizeof(name), "/anyps5-dropped-%016llx.spv", static_cast<unsigned long long>(key));
    std::ofstream out(std::string(dir != nullptr ? dir : "/tmp") + name, std::ios::binary);
    out.write(reinterpret_cast<const char*>(words.data()), static_cast<std::streamsize>(words.size_bytes()));
}

// Dropped-draw signatures shared by LogDroppedDraw and the decode-time drops (NoteLayerMismatchDraw).
struct DropLedgerState {
    std::mutex mutex;
    std::unordered_map<std::string, std::uint64_t> counts;
    std::int64_t lastSummary = 0;
    // Caller holds `mutex`. At most every 20 s prints the most frequent signatures.
    void MaybeSummary() {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - lastSummary < 20) return;
        lastSummary = now;
        std::vector<std::pair<std::uint64_t, const std::string*>> top;
        for (const auto& [k, v] : counts) top.push_back({v, &k});
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::fprintf(stderr, "[gpu] dropped summary: %zu signatures\n", counts.size());
        for (std::size_t i = 0; i < top.size() && i < 12; ++i) std::fprintf(stderr, "[gpu]   %6llu x %s\n", static_cast<unsigned long long>(top[i].first), top[i].second->c_str());
    }
};
DropLedgerState& DropLedger() {
    static DropLedgerState ledger;
    return ledger;
}

template <typename InManifest>
void LogDroppedDraw(const char* kind, const Graphics::State& g, const Pm4::DrawParameters& draw, std::span<const Graphics::CompiledShader> shaders, InManifest&& inManifest) {
    static const bool enabled = [] {
        const char* v = std::getenv("APS5_DROPLOG");
        return v == nullptr || std::strcmp(v, "0") != 0;
    }();
    if (!enabled) return;
    auto& ledger = DropLedger();
    char buf[512];
    std::string sig = kind;
    std::string stages;
    for (const auto& s : shaders) {
        if (s.program == nullptr) continue;
        const auto words = s.program->spirv.Words();
        // perf: the memoized key, not a full FNV pass -- the SoS bloom-bypass drops log 12 draws every frame and the
        // uncached hash over their stages was 10% of the command-processor thread (prof-walk-20261105 sample).
        const auto key = words.empty() ? 0ull : static_cast<unsigned long long>(CachedVariantKey(s.program->spirv));
        std::snprintf(buf, sizeof(buf), " %s:%016llx%s", StageName(s.stage), key, words.empty() ? "(nospv)" : inManifest(key) ? "" : "(not-in-manifest)");
        stages += buf;
        if (s.stage == ShaderRecompiler::ShaderStage::Vertex || s.stage == ShaderRecompiler::ShaderStage::Mesh) {
            std::snprintf(buf, sizeof(buf), "[attrs %zu]", s.program->vertexAttributes.size());
            stages += buf;
        }
    }
    sig += stages;
    std::string targets;
    for (const auto& c : g.colors) {
        std::snprintf(buf, sizeof(buf), " rt%u=%llx fmt%u %ux%u d%u L%u%s", c.exportIndex, static_cast<unsigned long long>(c.address), static_cast<unsigned>(c.format), c.extent.width, c.extent.height, c.depth, c.layers, c.dccAddress != 0 ? " dcc" : "");
        targets += buf;
    }
    if (g.depth) {
        std::snprintf(buf, sizeof(buf), " depth=%llx fmt%u %ux%u", static_cast<unsigned long long>(g.depth->address), static_cast<unsigned>(g.depth->format), g.depth->extent.width, g.depth->extent.height);
        targets += buf;
    }
    std::snprintf(buf, sizeof(buf), " extent %ux%u layers %u", g.renderExtent.width, g.renderExtent.height, g.renderLayers);
    targets += buf;
    sig += targets;
    const std::lock_guard lock(ledger.mutex);
    auto& n = ledger.counts[sig];
    if (n++ == 0 && ledger.counts.size() <= 256) {
        std::string mesh;
        if (g.stages.mesh) {
            const auto& m = *g.stages.mesh;
            std::snprintf(buf, sizeof(buf), " mesh{in %u prims/grp %u verts/grp %u maxv %u maxp %u threads %u lds %u}", m.inputPrimitive, m.primitivesPerGroup, m.verticesPerGroup, m.maxVertices, m.maxPrimitives, m.threadsPerGroup, m.ldsSizeDwords);
            mesh = buf;
        }
        std::fprintf(stderr, "[gpu] dropped %s: path %d topo %u indexed %d count %u inst %u firstVertex %u blend0 %d vp %.0fx%.0f%s |%s |%s\n", kind, static_cast<int>(g.stages.path), static_cast<unsigned>(g.topology), draw.indexed ? 1 : 0, draw.indexCount,
                     draw.instanceCount, draw.firstVertex, !g.blends.empty() && g.blends[0].blendEnable ? 1 : 0, g.viewport.width, g.viewport.height, mesh.c_str(), stages.c_str(), targets.c_str());
        for (const auto& s : shaders)
            if (s.program != nullptr && !s.program->spirv.Words().empty()) DumpDroppedModule(Metal::SpirvVariantKey(s.program->spirv.Words()), s.program->spirv.Words());
    }
    ledger.MaybeSummary();
}

// GX-RECTLIST no-op rule: true when a SPIR-V module can write memory outside its own stage outputs and
// function/private variables (stores through storage-buffer, physical-storage-buffer, uniform, image,
// cross-workgroup or generic pointers, image writes, atomics, memory copies). Unknown pointer types count
// as writes, so the answer errs towards "has side effects".
bool SpirvWritesMemory(std::span<const std::uint32_t> words) {
    if (words.size() < 5) return true;
    std::unordered_map<std::uint32_t, std::uint32_t> pointerStorage;  // OpTypePointer id -> storage class
    std::unordered_map<std::uint32_t, std::uint32_t> typeOf;          // pointer-valued result id -> its type
    const auto external = [](std::uint32_t storage) {
        switch (storage) {
            case 0: case 1: case 3: case 4: case 6: case 7: case 9: return false;  // UniformConstant Input Output Workgroup Private Function PushConstant
            default: return true;                                                   // Uniform(2), CrossWorkgroup(5), Generic(8), AtomicCounter, Image(11), StorageBuffer(12), PhysicalStorageBuffer...
        }
    };
    struct Store { std::uint32_t pointer; };
    std::vector<std::uint32_t> stores;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16u;
        const auto op = words[i] & 0xffffu;
        if (count == 0 || i + count > words.size()) return true;
        const auto* w = &words[i];
        switch (op) {
            case 32: if (count >= 4) pointerStorage[w[1]] = w[2]; break;                 // OpTypePointer
            case 59: case 65: case 66: case 67: case 70: case 120: case 124: case 83: case 245: case 169: case 55: case 57: case 61: case 1:
                if (count >= 3) typeOf[w[2]] = w[1]; break;
            case 62: if (count >= 3) stores.push_back(w[1]); break;                          // OpStore
            case 63: case 64: return true;                                                  // OpCopyMemory(Sized)
            case 99: return true;                                                           // OpImageWrite
            default:
                if ((op >= 227 && op <= 242) || op == 5614 || op == 5615 || op == 6035) return true;  // atomics (incl. EXT float add/min/max)
                break;
        }
        i += count;
    }
    for (const auto pointer : stores) {
        const auto type = typeOf.find(pointer);
        if (type == typeOf.end()) return true;
        const auto storage = pointerStorage.find(type->second);
        if (storage == pointerStorage.end() || external(storage->second)) return true;
    }
    return false;
}

// GX-NOEFFECT-DRAW: SpirvWritesMemory of a stage, memoized by its variant key (game modules are 64k-150k words and
// the scan builds two hash maps, so an unmemoized scan per draw would cost more than the draw it retires).
bool StageWritesMemory(const Graphics::CompiledShader& s) {
    if (s.program == nullptr) return true;
    const auto words = s.program->spirv.Words();
    if (words.size() < 5) return true;
    const auto key = CachedVariantKey(s.program->spirv);
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, bool> memo;
    {
        const std::lock_guard lock(mutex);
        if (const auto found = memo.find(key); found != memo.end()) return found->second;
    }
    const bool writes = SpirvWritesMemory(words);
    const std::lock_guard lock(mutex);
    if (memo.size() >= 65536) memo.clear();
    memo.emplace(key, writes);
    return writes;
}

// A rect-list draw with no colour, depth or stencil attachment whose stages write no memory has no
// observable result (AnyPS5 would rasterise two triangles into nothing). It is retired as drawn.
bool RectListIsNoOp(const Graphics::State& g, std::span<const Graphics::CompiledShader> shaders) {
    if (!g.rectList || !g.colors.empty() || g.depth.has_value()) return false;
    for (const auto& s : shaders) {
        if (s.program == nullptr) return false;
        // The TCS/TES pair is AnyPS5's generated expansion (BuildRectListShaders), not guest code: its only
        // buffer write is the invalid-rectangle report into the driver's fault buffer, and it is not run here.
        if (s.stage == ShaderRecompiler::ShaderStage::TessellationControl || s.stage == ShaderRecompiler::ShaderStage::TessellationEvaluation) continue;
        const auto words = s.program->spirv.Words();
        if (words.empty() || SpirvWritesMemory(words)) return false;
    }
    return true;
}

// A/B switch for the rect-list path. This is intentionally checked at draw time so a
// title can still boot far enough to compare the first frame with and without the
// generated tessellation implementation.
bool RectListDisabled() {
    static const bool disabled = std::getenv("APS5_NO_RECT_LIST") != nullptr;
    return disabled;
}

bool RectListNoOpDisabled() {
    static const bool disabled = std::getenv("APS5_NO_RECT_NOOP") != nullptr;
    return disabled;
}

bool EnvShaderKeySelected(const char* name, std::uint64_t key);

// SoS's title-screen bloom chain currently feeds the HDR composite with unstable
// values on the native path. Keep the expensive multi-resolution Gaussian passes
// behind an explicit title workaround so the scene remains visible and the CPU/GPU
// workload drops substantially. Set APS5_SOS_BLOOM_BYPASS=0 to restore the passes;
// APS5_SOS_BLOOM_SHADERS can override the three harvested fragment keys.
bool SosBloomBypassOn() {
    static const bool on = [] {
        const char* value = std::getenv("APS5_SOS_BLOOM_BYPASS");
        return value != nullptr && std::strcmp(value, "0") != 0;
    }();
    return on;
}

bool IsSosBloomFragment(std::uint64_t key) {
    if (!SosBloomBypassOn()) return false;
    if (const char* value = std::getenv("APS5_SOS_BLOOM_SHADERS"); value != nullptr && *value != '\0') return EnvShaderKeySelected("APS5_SOS_BLOOM_SHADERS", key);
    static constexpr std::array<std::uint64_t, 3> defaults{0x0170b8ce81859041ull, 0x331fabed7e3e868full, 0x192efe6857c6a5f0ull};
    for (const auto candidate : defaults)
        if (candidate == key) return true;
    return false;
}

bool EnvShaderKeySelected(const char* name, std::uint64_t key) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return false;
    while (*value != '\0') {
        while (*value != '\0' && (*value == ',' || *value == ';' || *value == ' ' || *value == '\t')) ++value;
        if (*value == '\0') break;
        char* end = nullptr;
        const auto selected = std::strtoull(value, &end, 16);
        if (end != value && selected == key) return true;
        if (end == value) {
            while (*value != '\0' && *value != ',' && *value != ';' && *value != ' ' && *value != '\t') ++value;
        } else {
            value = end;
        }
    }
    return false;
}

void TraceFragmentDraw(const Graphics::State& g, const Pm4::DrawParameters& draw, const Graphics::CompiledShader* fragment, Metal::DrawPath path) {
    if (std::getenv("APS5_TRACE_FRAGMENT_DRAWS") == nullptr || fragment == nullptr || fragment->program == nullptr) return;
    const auto key = CachedVariantKey(fragment->program->spirv);
    std::string signature = std::to_string(static_cast<unsigned>(path)) + ":" + Metal::HexDigits(key);
    char detail[512];
    std::snprintf(detail, sizeof(detail), " targets=%zu first=%llx vp=%.0fx%.0f count=%u", g.colors.size(),
                  static_cast<unsigned long long>(g.colors.empty() ? 0 : g.colors[0].address), g.viewport.width, g.viewport.height, draw.indexCount);
    signature += detail;
    static std::mutex mutex;
    static std::unordered_set<std::string> seen;
    const std::lock_guard lock(mutex);
    if (seen.insert(signature).second) std::fprintf(stderr, "[gpu] fragment draw %s\n", signature.c_str());
}

// Colour outputs (Location of each Output variable) of a fragment module. The mesh path uses this instead
// of Graphics::ValidateShaders, whose Vulkan capability rules refuse the Geometry capability a pixel
// shader declares for gl_Layer (Metal has [[render_target_array_index]] in fragment functions).
std::uint32_t FragmentOutputLocations(std::span<const std::uint32_t> words) {
    std::unordered_map<std::uint32_t, std::uint32_t> location;
    std::vector<std::uint32_t> outputs;
    for (std::size_t i = 5; i < words.size();) {
        const auto count = words[i] >> 16u;
        const auto op = words[i] & 0xffffu;
        if (count == 0 || i + count > words.size()) break;
        if (op == 71 && count >= 4 && words[i + 2] == 30) location[words[i + 1]] = words[i + 3];  // OpDecorate Location
        if (op == 59 && count >= 4 && words[i + 3] == 3) outputs.push_back(words[i + 2]);          // OpVariable Output
        i += count;
    }
    std::uint32_t mask = 0;
    for (const auto id : outputs)
        if (const auto found = location.find(id); found != location.end() && found->second < 32) mask |= 1u << found->second;
    return mask;
}

// GX-VALIDATE-MEMO: Graphics::ValidateShaders decodes every SPIR-V instruction of both stages on every draw. Its
// result (the set of fragment output locations, or a throw) is a pure function of: the stages (stage kind,
// variant identity - AnyPS5 nextVariantId() counters, one per artifact / specialisation, so equal id = identical
// SPIR-V and binding layout -, push-constant placement, vertex attribute shapes, descriptor bindings, SPIR-V
// size), the Graphics::State fields ShaderValidation.cpp reads (grep of 'state.' in that file: stages.path /
// mesh / tessellation configs, rectList, topology, cullMode, blends.size(), paClVsOutCntl, dualSourceBlend,
// colors[].exportIndex/uintExport/packing, stages.vertexWaveSize) and the capability arguments (the subgroup
// properties and flags MetalDevice::Draw passes, constant except SubgroupStages()). All of them are in the key.
// Only successful validations are remembered (a throw is re-run every time). A stage without a variant id (other
// than the generated rect-list/geometry stages) makes the draw unkeyable: it validates as before.
// Locking: `ValidateMemo().mutex` is a leaf lock (held only around the map, never while validating or calling
// out), so it cannot take part in a lock cycle with the GPU mutex or anything else.
// Kill switch: APS5_NO_VALIDATE_MEMO=1.
constexpr std::size_t ValidateMemoCapacity = 4096;
constexpr std::uint64_t ValidateMemoKeyVersion = 1;  // bump with the constant ValidateShaders arguments in Draw
struct ValidateMemoState {
    std::mutex mutex;
    std::map<std::vector<std::uint64_t>, std::uint32_t> entries;
};
ValidateMemoState& ValidateMemo() {
    static ValidateMemoState m;
    return m;
}
bool ValidateMemoKey(std::span<const Graphics::CompiledShader> shaders, const Graphics::State& g, std::uint32_t subgroupStages, std::vector<std::uint64_t>& key) {
    using Stage = ShaderRecompiler::ShaderStage;
    const auto add = [&](auto value) { key.push_back(static_cast<std::uint64_t>(value)); };
    key.reserve(48 + shaders.size() * 24);
    add(ValidateMemoKeyVersion);
    add(subgroupStages);
    add(shaders.size());
    for (const auto& shader : shaders) {
        if (shader.program == nullptr) return false;
        const auto& program = *shader.program;
        const bool generated = (g.rectList && (shader.stage == Stage::TessellationControl || shader.stage == Stage::TessellationEvaluation)) || shader.stage == Stage::Geometry;
        if (!generated && program.PipelineVariantId() == 0) return false;
        add(shader.stage);
        add(generated ? std::uint64_t{0} : program.PipelineVariantId());
        add(shader.pushConstantOffset);
        add(program.pushConstants.size());
        add(program.bdaAbiVersion);
        add(program.spirv.Words().size());
        add(program.barycentricEmulation.active);
        add(program.bindings.size());
        for (const auto& b : program.bindings) {
            add(b.kind);
            add(b.role);
            add(b.descriptorSet);
            add(b.binding);
            add(b.count);
            add(b.readOnly);
            add(b.guestDescriptor.size());
        }
        add(program.vertexAttributes.size());
        for (const auto& attribute : program.vertexAttributes) {
            add(attribute.location);
            add(attribute.components);
            add(attribute.fetchIndex);
            add(attribute.formatComponents);
            add((attribute.resource.fields[3] >> 12u) & 0x7fu);  // the V# data format decides the attribute's signature
        }
    }
    add(g.stages.path);
    add(g.stages.vertexWaveSize);
    add(g.rectList);
    add(g.topology);
    add(g.cullMode);
    add(g.blends.size());
    add(g.dualSourceBlend);
    add(g.paClVsOutCntl);
    add(g.colors.size());
    for (const auto& c : g.colors) {
        add(c.exportIndex);
        add(c.uintExport);
        add(c.packing);
    }
    add(g.stages.mesh.has_value());
    if (g.stages.mesh) {
        const auto& mesh = *g.stages.mesh;
        add(mesh.inputPrimitive);
        add(mesh.primitivesPerGroup);
        add(mesh.verticesPerGroup);
        add(mesh.maxVertices);
        add(mesh.maxPrimitives);
        add(mesh.threadsPerGroup);
        add(mesh.ldsSizeDwords);
        add(mesh.provokingVertex);
    }
    add(g.stages.tessellation.has_value());
    if (g.stages.tessellation) {
        const auto& t = *g.stages.tessellation;
        add(t.inputControlPoints);
        add(t.outputControlPoints);
        add(t.domain);
        add(t.partitioning);
        add(t.outputTopology);
        add(t.patchesPerGroup);
        add(t.primitiveGroupSize);
        add(t.breakAtInstance ? 1u : 0u);
    }
    return true;
}

Metal::SamplerDescription SamplerFromWords(std::span<const std::uint32_t> words, bool compare, bool unnormalized, bool integerBorder) {
    auto resource = Graphics::DecodeSamplerResource(words, unnormalized, true, integerBorder);
    resource.compareEnable = compare;
    Metal::SamplerInput in;
    in.magFilter = static_cast<std::uint32_t>(resource.magFilter);
    in.minFilter = static_cast<std::uint32_t>(resource.minFilter);
    in.mipmapMode = static_cast<std::uint32_t>(resource.mipmapMode);
    in.addressU = static_cast<std::uint32_t>(resource.addressModeU);
    in.addressV = static_cast<std::uint32_t>(resource.addressModeV);
    in.addressW = static_cast<std::uint32_t>(resource.addressModeW);
    in.maxAnisotropy = resource.anisotropyEnable ? resource.maxAnisotropy : 1.0f;
    in.compareEnable = resource.compareEnable;
    in.compareOp = static_cast<std::uint32_t>(resource.compareOp);
    in.minLod = resource.minLod;
    in.maxLod = resource.maxLod;
    in.mipLodBias = resource.lodBias;
    in.borderColor = static_cast<std::uint32_t>(resource.borderColor);
    in.unnormalizedCoordinates = resource.unnormalizedCoordinates;
    in.reductionMode = static_cast<std::uint32_t>(resource.reductionMode);
    return Metal::DescribeSampler(in);
}

}

// Decode-time drop (GX-RT-LAYERED): AnyPS5's DecodeState throws for a draw whose colour targets have different layer
// counts, before the device sees the draw. The driver's draw catch (driver/src/Driver/Packets/PacketExecution.cpp)
// calls this instead of failing the process: count it, log once per distinct layer-count tuple, keep it in the
// '[gpu] dropped summary'.
namespace Metal {
void NoteLayerMismatchDraw(const LayerMismatchTarget* targets, std::size_t count) {
    CountSkip(Skip::LayerMismatch);
    char buf[160];
    std::string layers, detail;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& t = targets[i];
        std::snprintf(buf, sizeof(buf), " rt%u=%u", t.slot, t.layers);
        layers += buf;
        std::snprintf(buf, sizeof(buf), " rt%u=fmt%u %ux%u d%u L%u%s", t.slot, t.format, t.width, t.height, t.depth, t.layers, t.dcc ? " dcc" : "");
        detail += buf;
    }
    Metal::Telemetry::NoteLayerMismatchTuple(detail.empty() ? std::string("(no targets decoded)") : detail.substr(1));
    auto& ledger = DropLedger();
    const std::lock_guard lock(ledger.mutex);
    const auto sig = std::string("color targets with different layer counts |") + detail;
    if (ledger.counts[sig]++ == 0 && ledger.counts.size() <= 256) {
        std::fprintf(stderr, "[gpu] skipping draw: colour targets with different layer counts%s (GX-RT-LAYERED) |%s\n", layers.c_str(), detail.c_str());
    }
    ledger.MaybeSummary();
}

// GX-DROP-TOTALS: a draw ("draw") or dispatch ("dispatch") dropped by a best-effort catch (PacketExecution.cpp).
void NoteBestEffortDrop(const char* kind, const char* reason) {
    const bool draw = std::strcmp(kind, "draw") == 0;
    Telemetry::NoteDrop(draw ? "best_effort_draw" : "best_effort_cs");
    if (!draw) Telemetry::Add(Telemetry::Counter::ComputeFatalDrops);
    auto& d = BestEffortDropTotals();
    d.total.fetch_add(1, std::memory_order_relaxed);
    std::string key = std::string(kind) + ": " + reason;
    if (key.size() > 128) key.resize(128);
    const std::lock_guard lock(d.mutex);
    if (d.counts.size() >= 64 && d.counts.count(key) == 0) key = std::string(kind) + ": (other)";
    ++d.counts[key];
}

// Dispatch-time drop (GX-CS-MIPTAIL, see PacketExecution.cpp): count it, log once per distinct guest shader address.
void NoteComputeFatalDrop(const char* message) {
    Telemetry::Add(Telemetry::Counter::ComputeFatalDrops);
    Telemetry::NoteDrop("compute_miptail_fatal");
    std::uint64_t address = 0;
    if (const char* at = std::strstr(message, "compute shader 0x"); at != nullptr) address = std::strtoull(at + 17, nullptr, 16);
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, std::uint64_t> seen;
    const std::lock_guard lock(mutex);
    if (seen[address]++ != 0 || seen.size() > 256) return;
    std::fprintf(stderr, "[gpu] dropped compute dispatch: shader 0x%llx: %s (GX-CS-MIPTAIL; once per shader, APS5_THROW_ON_COMPUTE_MIPTAIL=1 restores the throw)\n", static_cast<unsigned long long>(address), message);
}

// GX-EARLY-RETIRE: the device half (MetalEarlyRetire.hpp). The rule is GX-NOEFFECT-DRAW's (VulkanDevice::Draw, the
// storesTo / targetPlan block), restated on Graphics::State: the target plan only binds what the state lists
// (PlanRenderTargets: colour attachments from graphics.colors, depth / stencil from graphics.depth), a colour target
// is stored when bound with a write mask or a pending clear, depth with a depth write or a pending HTILE clear,
// stencil with a writing stencil test or a pending HTILE clear, and metadata expansions only come from colour targets.
namespace EarlyRetire {

bool LateRuleEnabled() { return NoEffectRuleOn(); }

const char* TargetsQuiet(const Graphics::State& g) {
    if (!NoEffectRuleOn()) return "GX-NOEFFECT-DRAW is off";
    if (occlusionCounting.load(std::memory_order_relaxed)) return "an occlusion query is counting (GX-OCCLUSION-REAL)";
    // The late rule never retires mesh draws; rect lists and tessellation leave Draw before it.
    if (g.stages.path != Graphics::ShaderPath::Vertex || g.stages.mesh.has_value() || g.stages.tessellation.has_value() || g.rectList) return "not the classic vertex path";
    if (!g.colors.empty()) return "colour target bound";
    if (!g.depth) return nullptr;
    const auto& d = *g.depth;
    if (g.depthWrite) return "depth write";
    // PlanDraw: stencilTest = graphics.stencilTest && a stencil format; the faces' write masks are the state's.
    if (g.stencilTest && ((g.stencilFront.writeMask | g.stencilBack.writeMask) & 0xffu) != 0) return "stencil write";
    if (d.htileAddress == 0) return nullptr;  // no HTILE: nothing is fast cleared (DepthClearTracker::Plan)
    // DepthClearTracker::Plan of this target: a pending clear is a Clear load action, which the late rule counts as a
    // store. Only a surface the tracker knows (same geometry; a first sight would classify the guest HTILE words)
    // whose planes hold data is quiet; Cleared, Partial and Unknown keep the full path.
    const std::lock_guard lock(DepthClearsMutex());
    const auto* record = DepthClears().Find(d.htileAddress);
    if (record == nullptr || record->width != d.extent.width || record->height != d.extent.height || record->htileStencil != d.htileStencil) return "depth surface not yet known to the HTILE tracker";
    if (record->planes.depth != PlaneClear::Data) return "depth plane may hold a pending fast clear";
    if (d.htileStencil && record->planes.stencil != PlaneClear::Data) return "stencil plane may hold a pending fast clear";
    return nullptr;
}

void Arm() {
    lateObservation = {};
    lateObservationArmed = true;
}

LateObservation Disarm() {
    lateObservationArmed = false;
    const auto seen = lateObservation;
    lateObservation = {};
    return seen;
}

void NoteRetired(bool indexed) {
    // What VulkanDevice::Draw counts for a draw the late rule retires (it leaves before the encoder).
    CountSkip(Skip::Draw);
    Telemetry::Tick();
    Telemetry::Add(Telemetry::Counter::Draws);
    Telemetry::Add(Telemetry::Counter::DrawsDirect);
    if (indexed) Telemetry::Add(Telemetry::Counter::DrawsIndexed);
    Telemetry::Add(Telemetry::Counter::DrawsSkippedBeforeEncode);
    CountSkip(Skip::NoEffect);
    static std::atomic<bool> reported = false;
    if (!reported.exchange(true)) std::fprintf(stderr, "[gpu] draw without attachment stores and without memory writes retired before its translation (GX-EARLY-RETIRE; APS5_NO_EARLY_RETIRE=1 keeps the full path)\n");
}

}  // namespace EarlyRetire
}  // namespace Metal


namespace {

struct Written {
    std::uint64_t begin, end;
    bool write;
};
struct StoredImage {
    Metal::GuestImagePlan plan;
    std::uint64_t handle;
};
struct SetImage {
    const Metal::ArgumentBufferLayout* layout;
    Metal::MetalRuntime::Staging slice;
    Metal::ArgumentBufferWriter writer;

    SetImage(const Metal::ArgumentBufferLayout& l, Metal::MetalRuntime::Staging s)
        : layout(&l), slice(s), writer(l, std::span<std::byte>(s.cpu, l.bytes)) {}
};
// A sampled texture's argument-buffer element (GX-FEEDBACK rebinds it to a copy).
struct BoundTexture {
    Metal::ArgumentBufferWriter* writer;
    std::uint32_t binding, element;
    std::uint64_t handle;
    MTL::Texture* view;
    std::size_t use;  // index of its ResourceUse in BoundResources::uses
};
struct BoundResources {
    std::vector<SetImage> sets;
    std::vector<BoundTexture> textures;
    std::optional<Metal::MetalRuntime::Staging> sizeTable;
    std::uint64_t sizeTableBytes = 0;
    std::optional<Metal::MetalRuntime::Staging> fault;
    std::vector<Metal::ResourceUse> uses;
    std::vector<Written> accesses;
    std::vector<StoredImage> storedImages;
    // RHI-P3h GX-FS-BIND-MEMO (BindReplay::captureMemo): whether a later bind of the very same descriptor words in this
    // batch may reuse this result whole (every image a quiet Prepare or a memo reuse, sampled, without DCC keys; no
    // BDA, GDS, fault buffer or device LDS), and what such a reuse re-checks and repeats: the guest range and collected
    // generation of each image, the windows of the guest buffers, and the bytes this bind wrote into the push block.
    bool memoable = false;
    // rhix: why a captured bind is not memoable (bits: 1 an image Prepare was not quiet, 2 a DCC image, 4 a storage image,
    // 8 GDS / BDA / fault buffer, 16 device LDS, 32 the forced-exposure draw); the [fs-bind-memo] line counts them
    std::uint32_t notMemoable = 0;
    struct MemoImage {
        std::uint64_t base, bytes, generation;
    };
    std::vector<MemoImage> memoImages;
    std::vector<std::uint64_t> memoWindows;
    std::vector<std::pair<std::uint32_t, std::uint8_t>> pushWrites;
    // rhix GX-FS-BIND-PATCH: each guest-buffer element the bind wrote, in bind order: where its V# went (set, slot byte,
    // size-table slot) and where its use / access / window entry is (-1: a null buffer, none), with its words
    struct MemoBuffer {
        std::uint32_t bindingIndex = 0, element = 0, set = 0, slotByte = 0, sizeSlot = 0;
        std::int32_t use = -1, access = -1, window = -1;
        bool written = false;
        std::array<std::uint32_t, 4> words{};
        std::uint8_t adjustment = 0;  // the bind's adjustment byte (push block or shader data)
        std::uint32_t view = 0;       // the size-table value it wrote (a later binding of another set may share the slot)
        std::int32_t sizeIndex = -1;  // rhix3: its entry in memoSizes (the bind's size writes in order)
    };
    std::vector<std::pair<std::uint32_t, std::uint32_t>> memoSizes;  // rhix3: every (slot, bytes) the bind wrote, in order
    std::vector<MemoBuffer> memoBuffers;
    // ... and each shader data / flattened SRT element: where its staged copy is bound, and its words (an SRT holds per-draw
    // values: the uniform-buffer V#s again, so the patch re-stages it rather than keying on it)
    struct MemoData {
        std::uint32_t bindingIndex = 0, set = 0, slotByte = 0;
        bool shaderData = false;
        std::vector<std::uint32_t> words;
    };
    std::vector<MemoData> memoData;
    bool memoPushAdjust = false;  // the stage has push constants: buffer adjustments went to the push block (else shader data)
};

// item GX-BDA-RESIDENCY. Guest shaders dereference 64-bit guest pointers kept in their constant data (SRT /
// V# / push dwords) through BDA, and the BDA table lists only windows that are resident or referenced by
// the open batch. So before the table is built, BindShaderResources scans the bound constant data for
// values inside a GPU mapping and references those windows; and the windows a variant's BDA faults hit
// are remembered per shader key and referenced up-front by later draws of the same key.
// Kill switches: APS5_NO_BDA_SCAN=1, APS5_NO_BDA_LEARN=1; APS5_BDA_FAULT_ABORT=1 keeps the abort on a
// first-seen learnable fault (default: learn it, log, continue).
bool EnvFlag(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}
constexpr std::uint64_t BdaScanCap = 64ull << 20;       // reach requested past a candidate pointer (= window stride)
constexpr std::size_t BdaScanMaxDwords = 16384;         // 64 KiB of constant data scanned per stage bind, at most
struct BdaLearned {
    std::mutex lock;
    std::unordered_map<std::string, std::vector<std::uint64_t>> byShader;  // shader key -> faulting addresses (one per 64 MiB block)
    std::atomic<std::size_t> keys{0};
};
BdaLearned& Learned() {
    static BdaLearned l;
    return l;
}
struct BdaScanStats {
    std::atomic<std::uint64_t> binds{0}, dwords{0}, references{0}, learnedReplays{0};
};
BdaScanStats& ScanStats() {
    static BdaScanStats s;
    return s;
}

// References the windows the BDA pointers in this stage's constant data point into. Returns nothing; a
// candidate that cannot be referenced is ignored (the shader then faults exactly as before).
void ReferenceBdaPointers(Metal::MetalRuntime& r, const ShaderRecompiler::RecompileResult& shader, const std::string& key) {
    static const bool noScan = EnvFlag("APS5_NO_BDA_SCAN");
    static const bool noLearn = EnvFlag("APS5_NO_BDA_LEARN");
    Metal::Telemetry::Scope bdaTimer(Metal::Telemetry::Counter::BdaScanUsSum);
    Metal::Telemetry::Add(Metal::Telemetry::Counter::BdaScanCalls);
    auto& guest = r.Guest();
    if (!noLearn) {
        auto& l = Learned();
        if (l.keys.load(std::memory_order_relaxed) != 0) {
            std::lock_guard g(l.lock);
            if (const auto found = l.byShader.find(key); found != l.byShader.end()) {
                for (const auto address : found->second) r.ReferenceGuest(address, 1);
                ScanStats().learnedReplays.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (noScan) return;
    const auto [low, high] = guest.GpuBounds();
    Metal::BdaPointerCollector collector(low, high, BdaScanCap, BdaScanMaxDwords);
    const auto endOf = [&](std::uint64_t v) { return guest.MappingEnd(v); };
    const auto emit = [&](std::uint64_t pointer, std::uint64_t length) {
        // A 1-byte reference lists the canonical window around the pointer (never a duplicate window); the
        // last byte of the reach lists the window ahead when the reach crosses it.
        r.ReferenceGuest(pointer, 1);
        if (length > 1) r.ReferenceGuest(pointer + length - 1, 1);
        ScanStats().references.fetch_add(1, std::memory_order_relaxed);
    };
    for (const auto& binding : shader.bindings) {
        if (binding.role != ShaderRecompiler::DescriptorRole::ShaderData && binding.role != ShaderRecompiler::DescriptorRole::FlattenedSrt) continue;
        Metal::Telemetry::Add(Metal::Telemetry::Counter::BdaScanDwords, std::min<std::size_t>(binding.guestDescriptor.size(), BdaScanMaxDwords));
        collector.Scan(binding.guestDescriptor, endOf, emit);
    }
    if (!shader.pushConstants.empty()) {
        // The constants as bytes: unaligned bytes copy into a small stack buffer, scanned in chunks.
        std::array<std::uint32_t, 64> chunk;
        const auto* bytes = reinterpret_cast<const std::byte*>(shader.pushConstants.data());
        const std::size_t total = shader.pushConstants.size() / 4;
        Metal::Telemetry::Add(Metal::Telemetry::Counter::BdaScanDwords, std::min<std::size_t>(total, BdaScanMaxDwords));
        for (std::size_t at = 0; at < total; at += chunk.size() - 1) {
            const std::size_t n = std::min<std::size_t>(chunk.size(), total - at);
            std::memcpy(chunk.data(), bytes + at * 4, n * 4);
            collector.Scan(std::span<const std::uint32_t>(chunk.data(), n), endOf, emit);
            if (at + n >= total) break;
        }
    }
    ScanStats().binds.fetch_add(1, std::memory_order_relaxed);
    if (collector.Truncated()) {
        static std::atomic<bool> reported = false;
        if (!reported.exchange(true)) std::fprintf(stderr, "[metal] BDA pointer scan truncated at %zu dwords for %s (GX-BDA-RESIDENCY)\n", BdaScanMaxDwords, key.c_str());
    }
    static std::atomic<bool> first = false;
    if (collector.Emitted() != 0 && !first.exchange(true)) std::fprintf(stderr, "[metal] BDA pointer scan referenced %zu window(s) for %s (GX-BDA-RESIDENCY; further draws silent)\n", collector.Emitted(), key.c_str());
}

// A BDA fault, reported after the batch completed (Reap, GPU mutex held). Logs the diagnosis; if the
// address lies in a GPU mapping and this shader key has not learned it, records it (later draws of the
// key reference it up-front) and returns; otherwise aborts.
void HandleBdaFault(Metal::MetalRuntime& r, const std::string& key, const ShaderRecompiler::BdaAbi::Fault& f) {
    static const bool noLearn = EnvFlag("APS5_NO_BDA_LEARN");
    static const bool keepAbort = EnvFlag("APS5_BDA_FAULT_ABORT");
    Metal::Telemetry::Add(Metal::Telemetry::Counter::BdaFaults);
    std::fprintf(stderr, "[metal] guest shader %s faulted: reason %u address 0x%llx bytes %u stage %u instruction %u\n", key.c_str(), static_cast<unsigned>(f.reason),
                 static_cast<unsigned long long>(f.address), f.bytes, f.stage, f.instruction);
    const auto run = r.Guest().MappingRun(f.address);
    if (run) std::fprintf(stderr, "[metal]   fault address is in GPU mapping run [0x%llx, 0x%llx) size 0x%llx permissions 0x%x\n", static_cast<unsigned long long>(run->begin), static_cast<unsigned long long>(run->end), static_cast<unsigned long long>(run->end - run->begin), run->permissions);
    else std::fprintf(stderr, "[metal]   fault address is in NO GPU mapping\n");
    const auto windows = r.Guest().Windows();
    std::size_t resident = 0;
    for (const auto& w : windows) resident += w.resident ? 1 : 0;
    std::fprintf(stderr, "[metal]   live BDA windows: %zu (resident %zu); first 8:", windows.size(), resident);
    for (std::size_t i = 0; i < windows.size() && i < 8; ++i) std::fprintf(stderr, " [0x%llx +0x%llx%s]", static_cast<unsigned long long>(windows[i].guestBase), static_cast<unsigned long long>(windows[i].bytes), windows[i].resident ? "" : " nonresident");
    std::fprintf(stderr, "\n");
    bool learned = false;
    if (run && !noLearn) {
        auto& l = Learned();
        std::lock_guard g(l.lock);
        auto& list = l.byShader[key];
        const auto block = f.address >> 26;
        const bool known = std::any_of(list.begin(), list.end(), [&](std::uint64_t a) { return (a >> 26) == block; });
        if (!known && list.size() < 64) {
            list.push_back(f.address);
            l.keys.store(l.byShader.size(), std::memory_order_relaxed);
            learned = true;
            Metal::Telemetry::Add(Metal::Telemetry::Counter::BdaLearnedAdds);
        }
    }
    if (learned && !keepAbort) {
        std::fprintf(stderr, "[metal]   learned: draws of %s now reference the window around 0x%llx up-front; continuing (this draw's loads returned zero; APS5_BDA_FAULT_ABORT=1 aborts)\n", key.c_str(), static_cast<unsigned long long>(f.address));
        std::fflush(stderr);
        return;
    }
    std::fflush(stderr);
    std::abort();
}

// The resources of one shader stage through its argument buffers (tier 2, METAL_DESIGN §4): guest images
// via the texture cache, samplers, guest buffers (16-byte bind alignment + AnyPS5's adjustment byte), GDS,
// BDA table, fault buffer, shader data / flattened SRT, LDS overflow (compute), buffer-size table; every
// unset element gets its placeholder. Everything is staged before an encoder opens. `push` is the block
// the stage reads (a compute dispatch: its own push constants; a draw: AnyPS5's assembled 256-byte
// graphics block shared by its stages) and `pushBase` where the stage's own constants start in it
// (CompiledShader::pushConstantOffset; AnyPS5 ShaderResources pushByte). `ldsGroups`: workgroups of a
// dispatch whose LDS overflows into device memory (0 for graphics stages, which never do).
// The caller runs MetalTextures::BeginCommand once per command first.
// `waitForReads(address, bytes)`: VulkanDevice::waitForAccess(address, bytes, false) - retires the recorded GPU work
// writing guest bytes the CPU reads at record time (DCC keys of guest images).
// perf2: whether a BDA shader can store through a BDA pointer. The recompiler defines the write lookups
// (get_bda_write_pointer, probe_bda_write_pointer, get_bda_atomic_pointer, note_bda_write) only when the
// program's bdaWrites is set, and names them (OpName). A module that names its BDA read lookup but none
// of the write ones never writes guest memory through BDA. Unknown (no BDA names): treated as writing.
// APS5_BDA_WRITES_ALWAYS=1 restores the old rule (every BDA shader writes every writable window).
bool BdaShaderMayWrite(std::span<const std::uint32_t> words) {
    static const bool always = std::getenv("APS5_BDA_WRITES_ALWAYS") != nullptr;
    if (always || words.size() < 5) return true;
    struct Key {
        const std::uint32_t* data;
        std::size_t size;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const { return std::hash<const void*>{}(k.data) ^ (k.size * 0x9e3779b97f4a7c15ull); }
    };
    static std::mutex m;
    static std::unordered_map<Key, std::pair<std::uint64_t, bool>, KeyHash> memo;
    std::uint64_t check = 0;
    for (std::size_t i = 0; i < words.size(); i += std::max<std::size_t>(1, words.size() / 16)) check = check * 31 + words[i];
    const Key key{words.data(), words.size()};
    {
        const std::lock_guard lock(m);
        if (const auto found = memo.find(key); found != memo.end() && found->second.first == check) return found->second.second;
    }
    bool sawBdaName = false, sawWriteName = false;
    for (std::size_t i = 5; i < words.size();) {
        const auto op = words[i] & 0xffffu;
        const auto len = words[i] >> 16u;
        if (len == 0 || i + len > words.size()) { sawBdaName = false; break; }
        if (op == 5u && len > 2) {  // OpName target "literal"
            const auto* chars = reinterpret_cast<const char*>(words.data() + i + 2);
            const std::string_view name(chars, strnlen(chars, (len - 2) * 4));
            if (name.find("bda") != std::string_view::npos) sawBdaName = true;
            if (name.find("bda_write") != std::string_view::npos || name.find("bda_atomic") != std::string_view::npos) sawWriteName = true;
        }
        i += len;
    }
    const bool mayWrite = !sawBdaName || sawWriteName;
    const std::lock_guard lock(m);
    memo[key] = {check, mayWrite};
    return mayWrite;
}
// MENU-SCENE proof switch APS5_FORCE_EXPOSURE=<E> (off unless set): the draw whose fragment entry ends with
// APS5_FORCE_EXPOSURE_FS (default 27244532a9643b41, UE's eye-adaptation pass at the menu) gets its constant
// buffer b63 floats [2],[3] (Min/MaxAverageLuminance) set to 0.18/E, pinning the exposure to E.
namespace {
thread_local bool forceExposureDraw = false;
float ForcedExposure() {
    static const float value = [] { const char* v = std::getenv("APS5_FORCE_EXPOSURE"); return v != nullptr ? std::strtof(v, nullptr) : 0.0f; }();
    return value;
}
bool IsForcedExposureShader(const std::string& entry) {
    static const std::string hash = [] { const char* v = std::getenv("APS5_FORCE_EXPOSURE_FS"); return std::string(v != nullptr ? v : "27244532a9643b41"); }();
    return entry.size() >= hash.size() && entry.compare(entry.size() - hash.size(), hash.size(), hash) == 0;
}
}  // namespace

using KnownKeys = std::function<std::optional<std::uint8_t>(std::uint64_t, std::uint64_t)>;

// GX-BIND-CACHE (perf prototype; core/BindCache.hpp, internal design notes (not included)). One cached stage
// bind: the argument-buffer images after FillUnset (samplers, placeholders and the null elements are final; every
// other element is rewritten on a hit), the image plans in bind order with the DCC key state each honoured, and a
// same-batch memo of the V# translations. Never holds a Metal object: handles and views are compared only.
struct CachedImage {
    std::uint32_t binding = 0, element = 0;
    Metal::GuestImagePlan plan;
    std::uint64_t dccAddress = 0, dccKeyBytes = 0;
    std::optional<Metal::DccKeyState> dccKeys;  // what PlanGuestImage was given (DCC surfaces only)
    bool storage = false, written = false;
    std::uint64_t handle = 0;   // the last Prepare's outcome (stats: an epoch-validated cache could skip Prepare)
    const void* view = nullptr;
    // GX-PREPARE-MEMO: the last Prepare was quiet (MetalTextures::Prepared::quiet) in batch `memoSerial`; its outcome
    // (handle, memoView) is reused while the texture cache epoch, the flip epoch, the GPU mapping set, this worker's
    // collect epoch and the guest range (UnchangedSince the collected generation, or still untracked) are those of then.
    std::uint64_t memoEpoch = 0, memoSerial = 0, memoFlip = 0, memoCollect = 0, memoGeneration = 0, memoMappings = 0;
    MTL::Texture* memoView = nullptr;
};
// APS5_NO_PREPARE_MEMO=1: every bind replay calls MetalTextures::Prepare for each image (as before P3g).
bool PrepareMemoOn() {
    static const bool on = std::getenv("APS5_NO_PREPARE_MEMO") == nullptr;
    return on;
}
// V# element `k` of the stage in bind order: valid while the batch serial and the mapping generation are those of
// its translation and the window still exists (GuestMemoryMap::Reference then returns the same window, offset and
// gpuAddress, and TrimStructuredOverhang the same size).
struct CachedBuffer {
    std::array<std::uint32_t, 4> words{};
    std::uint64_t serial = 0, mapGeneration = 0;
    Metal::GuestReference ref{};
    std::uint64_t size = 0;
    bool valid = false;
};
struct StageBindEntry {
    std::vector<std::vector<std::byte>> setBytes;  // per reflection.argumentBuffers
    std::vector<CachedImage> images;
    std::vector<CachedBuffer> buffers;
};
// How one BindShaderResources call uses the cache: `hit` replays an entry (and refreshes its memo), `record` fills a
// new one. `dccChanged` (out): a replay found an image whose DCC key state moved; the result is incomplete and the
// caller re-binds with the full path.
struct BindReplay {
    StageBindEntry* hit = nullptr;
    StageBindEntry* record = nullptr;
    Metal::BindCache::Stats* stats = nullptr;
    bool dccChanged = false;
    // P-AGC-LODSTATS counters are guest-visible: a replay notes its sampled images only once it completed, and the
    // verify-mode replay (followed by the full bind, which notes them) not at all.
    bool noteMipStats = true;
    // RHI-P3h GX-FS-BIND-MEMO: fill BoundResources::memoable / memoImages / memoWindows / pushWrites
    bool captureMemo = false;
};

BoundResources BindShaderResources(Metal::MetalRuntime& r, Metal::MetalTextures& textures, const ShaderRecompiler::RecompileResult& shader, const Metal::ShaderReflection& reflection, std::vector<std::byte>& push, std::uint32_t pushBase, std::uint64_t ldsGroups, const std::function<void(std::uint64_t, std::uint64_t)>& waitForReads, const KnownKeys& knownKeys, BindReplay* replay = nullptr) {
    StageBindEntry* const hit = replay != nullptr ? replay->hit : nullptr;
    StageBindEntry* const record = replay != nullptr ? replay->record : nullptr;
    StageBindEntry* const memoEntry = hit != nullptr ? hit : record;  // whose V# memo this bind reads and refreshes
    // The shader's samplers in plan order (AnyPS5 ShaderResources `samplers`): an image's imageSamplers
    // mask indexes them (force-degamma views, opaque-black-border rule).
    std::vector<Graphics::GuestSamplerResource> shaderSamplers;
    for (const auto& binding : shader.bindings) {
        if (hit != nullptr) break;  // GX-BIND-CACHE: the image plans and sampler elements are cached
        if (binding.role != ShaderRecompiler::DescriptorRole::GuestSamplers) continue;
        for (std::uint32_t e = 0; e < binding.count && (e + 1) * 4 <= binding.guestDescriptor.size(); ++e) {
            const bool unnormalized = e < binding.samplerUnnormalized.size() && binding.samplerUnnormalized[e];
            const bool integerBorder = e < binding.samplerIntegerBorder.size() && binding.samplerIntegerBorder[e];
            shaderSamplers.push_back(Graphics::DecodeSamplerResource(std::span<const std::uint32_t>(binding.guestDescriptor).subspan(static_cast<std::size_t>(e) * 4, 4), unnormalized, true, integerBorder));
        }
    }
    // GX-BDA-RESIDENCY: reference the windows BDA pointers in the constant data point into, before the BDA table
    // (built in the BdaPagetable case below) is read.
    for (const auto& binding : shader.bindings) {
        if (binding.role != ShaderRecompiler::DescriptorRole::BdaPagetable) continue;
        ReferenceBdaPointers(r, shader, reflection.mslEntry);
        break;
    }
    BoundResources out;
    out.memoable = replay != nullptr && replay->captureMemo && !forceExposureDraw;
    out.memoPushAdjust = !shader.pushConstants.empty();
    if (replay != nullptr && replay->captureMemo && forceExposureDraw) out.notMemoable |= 32u;
    const bool captureMemo = out.memoable;
    out.sets.reserve(reflection.argumentBuffers.size());
    out.textures.reserve(shader.bindings.size());
    out.uses.reserve(shader.bindings.size() * 2);
    out.accesses.reserve(shader.bindings.size() * 2);
    out.storedImages.reserve(shader.bindings.size());
    auto& storedImages = out.storedImages;
    auto& uses = out.uses;
    auto& accesses = out.accesses;
    auto& sets = out.sets;
    for (const auto& layout : reflection.argumentBuffers) {
        auto slice = r.Stage(std::max<std::uint64_t>(layout.bytes, 8));
        if (hit != nullptr) {
            const auto& bytes = hit->setBytes[sets.size()];
            Require(bytes.size() == layout.bytes, "bind cache: cached argument buffer size differs from the layout");
            std::memcpy(slice.cpu, bytes.data(), bytes.size());
        }
        sets.emplace_back(layout, slice);
    }
    std::array<SetImage*, 64> setLookup{};
    for (auto& set : sets)
        if (set.layout->set < setLookup.size()) setLookup[set.layout->set] = &set;
    const auto setFor = [&](std::uint32_t set) -> SetImage* {
        if (set < setLookup.size() && setLookup[set] != nullptr) return setLookup[set];
        for (auto& s : sets)
            if (s.layout->set == set) return &s;
        return nullptr;
    };
    // Buffer sizes (spvBufferSizeConstants[id + element], uint32 bytes) for OpArrayLength.
    // (rhix GX-BIND-SCRATCH: this and the other per-call scratch vectors below are thread-local, cleared per call: four
    // heap allocations less per stage bind; BindShaderResources never nests)
    thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes;  // (element index, bytes)
    sizes.clear();
    // A guest range bound as a buffer: aligned down to 16 so typed views stay aligned; the shader adds the
    // byte adjustment AnyPS5 writes into the push block or shader data (VulkanDevice "adjustment").
    constexpr std::uint64_t BindAlignment = 16;
    std::optional<std::size_t> shaderDataSet;
    Metal::MetalRuntime::Staging shaderData{};
    std::uint64_t shaderDataBytes = 0;
    thread_local std::vector<std::pair<std::uint32_t, std::uint8_t>> dataPatches;
    dataPatches.clear();
    bool usesBda = false;
    auto& fault = out.fault;

    // GX-TEX-MINLOD: the minimum-LOD clamp each sampler element carries (Metal views have none), from the sampled
    // images the MSL function binds and the samplers each is paired with; and the plan-order index of each
    // sampler binding's first element (the imageSamplers masks index the shader's samplers in that order).
    Metal::SamplerViewMinLods samplerMinLods;
    thread_local std::vector<std::uint32_t> samplerBase;
    samplerBase.assign(shader.bindings.size(), 0);
    if (hit == nullptr) {
        std::uint32_t flat = 0;
        for (std::size_t i = 0; i < shader.bindings.size(); ++i) {
            const auto& binding = shader.bindings[i];
            if (binding.role == ShaderRecompiler::DescriptorRole::GuestSamplers) {
                samplerBase[i] = flat;
                flat += binding.count;
                continue;
            }
            if (binding.role != ShaderRecompiler::DescriptorRole::GuestImages || binding.kind != ShaderRecompiler::DescriptorKind::SampledImage) continue;
            auto* set = setFor(binding.descriptorSet);
            const Metal::ArgumentEntry* entry = set != nullptr ? set->layout->Find(binding.binding) : nullptr;
            if (entry == nullptr) continue;
            Require(binding.guestDescriptor.size() == static_cast<std::size_t>(binding.count) * 8u && binding.imageSamplers.size() == binding.count, "guest sampled image binding is missing its descriptors or image-sampler pairs");
            for (std::uint32_t e = 0; e < binding.count && e < entry->count; ++e) {
                const auto words8 = std::span<const std::uint32_t>(binding.guestDescriptor).subspan(static_cast<std::size_t>(e) * 8, 8);
                if (words8[0] == 0u && (words8[1] & 0xffu) == 0u) continue;  // null T#
                const auto lod = Metal::ViewMinLod(Graphics::DecodeTextureResource(words8));
                for (std::uint32_t sampler = 0; sampler < 32u; ++sampler)
                    if (((binding.imageSamplers[e] >> sampler) & 1u) != 0u) samplerMinLods.Note(sampler, lod);
            }
        }
    }

    // GX-TEX-DCC (AnyPS5 TextureClearKeys): the keys over a surface, read after the recorded work writing them
    // (waitForAccess); keys outside guest memory stay unread (nullopt: refused by the plan).
    const auto dccKeyState = [&](std::uint64_t dccAddress, std::size_t keyBytes) -> std::optional<Metal::DccKeyState> {
        const auto* keys = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(dccAddress));
        if (keyBytes == 0 || !GuestMemory::Accessible(keys, keyBytes)) return std::nullopt;
        const auto generation = GuestMemory::CollectWrites(dccAddress, keyBytes);
        auto state = textures.CachedDccKeys(dccAddress, keyBytes, generation);
        // perf (GX-DCC-KNOWN): keys this device filled itself in a batch still on the GPU (fast-clear
        // expands, uniform fills) are known without waiting for that batch to finish.
        if (!state.has_value() && knownKeys) {
            if (const auto known = knownKeys(dccAddress, keyBytes)) state = Metal::ClassifyDccKeys(std::span<const std::uint8_t>(&*known, 1));
        }
        if (!state.has_value()) {
            DrawLap{}.Sub(DrawPart::BindWait, [&] { waitForReads(dccAddress, keyBytes); });
            const auto currentGeneration = GuestMemory::CollectWrites(dccAddress, keyBytes);
            state = Metal::ClassifyDccKeys(std::span(static_cast<const std::uint8_t*>(keys), keyBytes));
            textures.NoteDccKeys(dccAddress, keyBytes, currentGeneration, *state);
        }
        return state;
    };
    std::size_t imageCursor = 0, bufferCursor = 0;
    bool allStable = true;
    thread_local std::vector<std::span<const std::uint32_t>> replayMipNotes;  // GX-BIND-CACHE: noted when the replay completes
    replayMipNotes.clear();
    for (std::size_t bindingIndex = 0; bindingIndex < shader.bindings.size(); ++bindingIndex) {
        const auto& binding = shader.bindings[bindingIndex];
        auto* set = setFor(binding.descriptorSet);
        const Metal::ArgumentEntry* entry = set != nullptr ? set->layout->Find(binding.binding) : nullptr;
        if (entry == nullptr) continue;  // not referenced by the MSL function (eliminated by SPIRV-Cross)
        auto& writer = set->writer;
        switch (binding.role) {
            case ShaderRecompiler::DescriptorRole::GuestImages: {
                const bool storage = binding.kind == ShaderRecompiler::DescriptorKind::StorageImage;
                Require(storage || binding.kind == ShaderRecompiler::DescriptorKind::SampledImage, "guest image binding is neither a sampled nor a storage image");
                Require(binding.count != 0 && binding.guestDescriptor.size() == static_cast<std::size_t>(binding.count) * 8u, "guest image descriptors must contain 8 dwords each");
                Require(binding.imageShape.has_value(), "guest image binding is missing an image shape");
                Require(storage || binding.imageSamplers.size() == binding.count, "guest sampled image binding is missing its image-sampler pairs");
                if (hit != nullptr) {
                    // GX-BIND-CACHE replay: the signature holds every word and flag the plans read, so each non-null
                    // element has its cached plan; the DCC key state is re-read (fast clears move it) and must match.
                    for (std::uint32_t e = 0; e < binding.count && e < entry->count; ++e) {
                        const auto words8 = std::span<const std::uint32_t>(binding.guestDescriptor).subspan(static_cast<std::size_t>(e) * 8, 8);
                        if (words8[0] == 0u && (words8[1] & 0xffu) == 0u) continue;  // null T#: the cached placeholder
                        if (!storage) replayMipNotes.push_back(words8);
                        Require(imageCursor < hit->images.size() && hit->images[imageCursor].binding == binding.binding && hit->images[imageCursor].element == e, "bind cache: cached image order differs from the bindings");
                        auto& cached = hit->images[imageCursor++];
                        if (cached.dccAddress != 0 && dccKeyState(cached.dccAddress, static_cast<std::size_t>(cached.dccKeyBytes)) != cached.dccKeys) {
                            replay->dccChanged = true;
                            return out;
                        }
                        const auto& plan = cached.plan;
                        const auto generation = GuestMemory::CollectWrites(plan.guestBase, static_cast<std::size_t>(plan.guestBytes));
                        Metal::MetalTextures::Prepared prepared;
                        // GX-PREPARE-MEMO: nothing a Prepare of this plan reads has changed since its last, quiet,
                        // outcome in this batch: reuse it (no alias query, cache lookup, mapping identity, view lookup)
                        const std::uint64_t collectEpoch = GuestMemory::CollectEpoch();
                        const bool memoHit = PrepareMemoOn() && !storage && cached.memoEpoch != 0 && cached.memoEpoch == textures.Epoch() && r.BatchOpen() &&
                                             cached.memoSerial == r.OpenSerial() && cached.memoFlip == Metal::MetalTextures::flipEpoch.load(std::memory_order_relaxed) &&
                                             collectEpoch != 0 && cached.memoCollect == collectEpoch && cached.memoMappings == r.Guest().MappingsVersion() &&
                                             cached.memoView != nullptr &&
                                             (generation == 0 ? cached.memoGeneration == 0
                                                              : cached.memoGeneration != 0 && GuestMemory::UnchangedSince(plan.guestBase, static_cast<std::size_t>(plan.guestBytes), cached.memoGeneration));
                        if (memoHit) {
                            prepared = Metal::MetalTextures::Prepared{cached.memoView, cached.handle, false, false, true};
                            textures.NoteReused(cached.handle);
                            if (replay->stats != nullptr) ++replay->stats->prepareMemoHits;
                        } else {
                            TexPrepareLap([&] { prepared = textures.Prepare(plan, generation, [&plan](std::uint64_t since) { return GuestMemory::UnchangedSince(plan.guestBase, static_cast<std::size_t>(plan.guestBytes), since); }); });
                            cached.memoEpoch = 0;
                            if (prepared.quiet && !storage) {
                                cached.memoEpoch = textures.Epoch();
                                cached.memoSerial = r.OpenSerial();
                                cached.memoFlip = Metal::MetalTextures::flipEpoch.load(std::memory_order_relaxed);
                                cached.memoCollect = collectEpoch;
                                cached.memoGeneration = generation;
                                cached.memoMappings = r.Guest().MappingsVersion();
                                cached.memoView = prepared.view;
                            }
                        }
                        if (captureMemo) {
                            if (storage || cached.dccAddress != 0 || !(memoHit || prepared.quiet)) out.memoable = false;
                            out.notMemoable |= (storage ? 4u : 0u) | (cached.dccAddress != 0 ? 2u : 0u) | (!(memoHit || prepared.quiet) ? 1u : 0u);
                            out.memoImages.push_back({plan.guestBase, plan.guestBytes, generation});
                        }
                        if (DrawPartsOn()) DrawParts().textures.fetch_add(1, std::memory_order_relaxed);
                        const bool stable = prepared.handle == cached.handle && static_cast<const void*>(prepared.view) == cached.view && !prepared.uploaded;
                        allStable = allStable && stable;
                        if (replay->stats != nullptr) {
                            ++replay->stats->hitImages;
                            if (stable) ++replay->stats->hitImagesStable;
                        }
                        cached.handle = prepared.handle;
                        cached.view = prepared.view;
                        writer.SetTexture(binding.binding, e, prepared.view->gpuResourceID()._impl);
                        out.textures.push_back({&writer, binding.binding, e, prepared.handle, prepared.view, uses.size()});
                        uses.push_back(Metal::ResourceUse{prepared.handle, true, 0, UINT64_MAX, cached.written});
                        accesses.push_back({plan.guestBase, plan.guestBase + plan.guestBytes, false});
                        if (cached.written) storedImages.push_back({plan, prepared.handle});
                    }
                    break;
                }
                const auto shaderClass = Metal::ClassifyTextureType(entry->mslType);
                const auto flag = [](const std::vector<bool>& v, std::uint32_t e, bool missing) { return e < v.size() ? static_cast<bool>(v[e]) : missing; };
                std::uint32_t mipOffset = 0;
                for (std::uint32_t e = 0; e < binding.count && e < entry->count; ++e) {
                    const auto words8 = std::span<const std::uint32_t>(binding.guestDescriptor).subspan(static_cast<std::size_t>(e) * 8, 8);
                    // Consecutive identical storage descriptors address successive mips (AnyPS5 SameAsPreviousStorageElement).
                    const bool sameAsPrevious = storage && e > 0 && std::equal(words8.begin(), words8.end(), words8.begin() - 8);
                    mipOffset = sameAsPrevious ? mipOffset + 1 : 0;
                    if (words8[0] == 0u && (words8[1] & 0xffu) == 0u) {  // null T#: FillUnset binds the placeholder
                        if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active())
                            dump->Note(std::string(storage ? "img" : "tex") + " b" + std::to_string(binding.binding) + " e" + std::to_string(e) + " null");
                        continue;
                    }
                    // P-AGC-LODSTATS: a sampled image the MSL function really references counts into its mip statistics
                    // counter when the T# enables one (GET_LOD_STATS reports it, cp/src/Pm4.cpp).
                    if (!storage) Metal::MipStats().NoteSampled(words8);
                    Metal::GuestImageRequest request;
                    request.resource = Graphics::DecodeTextureResource(words8);
                    request.vkFormat = static_cast<std::uint32_t>(Graphics::ResolveTextureFormat(request.resource.format));
                    request.convertedFormat = Graphics::IsConvertedTextureFormat(request.resource.format);
                    request.components = Metal::ViewComponents(request.resource, request.convertedFormat);
                    request.tileMode = request.resource.tileMode;
                    request.shape = *binding.imageShape;
                    request.shaderClass = shaderClass;
                    request.storage = storage;
                    request.written = storage && flag(binding.imageWritten, e, true);
                    request.atomic = flag(binding.imageAtomic, e, false);
                    request.atomic64 = flag(binding.imageAtomic64, e, false);
                    request.depthCompare = flag(binding.imageDepthCompare, e, false);
                    request.storageMipOffset = mipOffset;
                    request.unnormalized = flag(binding.imageUnnormalized, e, false);
                    request.unnormalizedBaseLevel = flag(binding.imageUnnormalizedBaseLevel, e, false);
                    if (!storage) {
                        const auto mask = binding.imageSamplers[e];
                        for (std::uint32_t s = 0; s < 32u; ++s) {
                            if (((mask >> s) & 1u) == 0u) continue;
                            Require(s < shaderSamplers.size(), "a sampled texture is paired with sampler element " + std::to_string(s) + ", which its shader does not bind");
                            const auto& sampler = shaderSamplers[s];
                            // ForcesDegammaOn (sRGB formats never force).
                            if (sampler.forceDegamma && !Graphics::IsSrgbTextureFormat(request.resource.format)) request.forcedSrgb = true;
                            // RequireBorderSwizzle: an alpha-moving BC swizzle through an opaque black border.
                            const bool border = sampler.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || sampler.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || sampler.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                            const bool opaqueBlack = sampler.borderColor == VK_BORDER_COLOR_INT_OPAQUE_BLACK || sampler.borderColor == VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
                            Require(request.resource.bcSwizzle == 0u || request.resource.bcSwizzle == 4u || !(border && opaqueBlack), "a sampled texture whose BC swizzle " + std::to_string(request.resource.bcSwizzle) + " moves the alpha channel is sampled through an opaque black border, which is not implemented");
                            // Non-seamless cube samplers need nothing: cubes are 2D-array views here, which never filter across faces.
                        }
                    }
                    std::size_t dccKeyBytes = 0;
                    if (request.resource.dccAddress != 0) {
                        dccKeyBytes = Metal::GuestImageDccKeyBytes(request.resource);
                        request.dccKeys = dccKeyState(request.resource.dccAddress, dccKeyBytes);
                    }
                    auto plan = Metal::PlanGuestImage(request);
                    static const bool traceDccTex = std::getenv("APS5_TRACE_DCC_TEX") != nullptr;
                    // AnyPS5's validation protocol: collect the range, then UnchangedSince(range, upload generation).
                    const auto generation = GuestMemory::CollectWrites(plan.guestBase, static_cast<std::size_t>(plan.guestBytes));
                    Metal::MetalTextures::Prepared prepared;
                    TexPrepareLap([&] { prepared = textures.Prepare(plan, generation, [&plan](std::uint64_t since) { return GuestMemory::UnchangedSince(plan.guestBase, static_cast<std::size_t>(plan.guestBytes), since); }); });
                    if (captureMemo) {
                        if (storage || request.resource.dccAddress != 0 || !prepared.quiet) out.memoable = false;
                        out.notMemoable |= (storage ? 4u : 0u) | (request.resource.dccAddress != 0 ? 2u : 0u) | (!prepared.quiet ? 1u : 0u);
                        out.memoImages.push_back({plan.guestBase, plan.guestBytes, generation});
                    }
                    if (DrawPartsOn()) DrawParts().textures.fetch_add(1, std::memory_order_relaxed);
                    if (traceDccTex && storage && request.written && plan.guestBytes <= 256 && request.vkFormat == 109u) {
                        // menu2: a 1x1 RGBA32F storage write (the eye-adaptation readback): its bytes before this dispatch = the previous frame's value.
                        const auto* f = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(plan.guestBase));
                        if (GuestMemory::Accessible(f, 16)) {
                            static std::atomic<std::uint64_t> n{0};
                            std::fprintf(stderr, "[eye] #%llu 0x%llx prev %g %g %g %g\n", static_cast<unsigned long long>(n.fetch_add(1)), static_cast<unsigned long long>(plan.guestBase), f[0], f[1], f[2], f[3]);
                        }
                    }
                    if (([] { static const bool set = std::getenv("APS5_TRACE_TEX_ALL") != nullptr; return set; }()) && plan.guestBytes >= (4u << 20)) {
                        // menu2 diagnostics: every texture of >= 4 MiB prepared by a draw/dispatch, with whether it was uploaded
                        // from guest memory (up=1) or reused (up=0, a texture-cache hit). Compare the hit sets of lit and black flips.
                        static std::atomic<std::uint64_t> lines{0};
                        if (lines.fetch_add(1, std::memory_order_relaxed) < 400000)
                            std::fprintf(stderr, "[tex-all] base 0x%llx bytes %llu vk%u %ux%u h%llu up=%d auth=%d st=%d dcc=%u\n", static_cast<unsigned long long>(plan.guestBase),
                                         static_cast<unsigned long long>(plan.guestBytes), static_cast<unsigned>(request.vkFormat), static_cast<unsigned>(prepared.view->width()),
                                         static_cast<unsigned>(prepared.view->height()), static_cast<unsigned long long>(prepared.handle), prepared.uploaded ? 1 : 0,
                                         prepared.authoritative ? 1 : 0, storage ? 1 : 0, static_cast<unsigned>(plan.dccKeys));
                    }
                    if (traceDccTex && request.resource.dccAddress != 0 && !storage) {
                        // menu2: trace sampled DCC images whose keys are not uncompressed (or read 0x40 clear codes).
                        const auto* k = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(request.resource.dccAddress));
                        const bool acc = GuestMemory::Accessible(k, 4);
                        const bool big97 = request.vkFormat == 97u && prepared.view->width() == 3840u;  // 4K RGBA16F (scene / translucency)
                        if (big97 || static_cast<unsigned>(plan.dccKeys) != 0u || (acc && k[0] == 0x40)) {
                            static std::atomic<std::uint64_t> n{0};
                            const auto i = n.fetch_add(1, std::memory_order_relaxed);
                            if (big97 || i < 400 || i % 200 == 0)
                                std::fprintf(stderr, "[dcc-tex] #%llu base 0x%llx dcc 0x%llx vk%u %ux%u keys %u key0 %02x h%llu up=%d auth=%d\n", static_cast<unsigned long long>(i),
                                             static_cast<unsigned long long>(plan.guestBase), static_cast<unsigned long long>(request.resource.dccAddress), static_cast<unsigned>(request.vkFormat),
                                             static_cast<unsigned>(prepared.view->width()), static_cast<unsigned>(prepared.view->height()), static_cast<unsigned>(plan.dccKeys), acc ? k[0] : 0u,
                                             static_cast<unsigned long long>(prepared.handle), prepared.uploaded ? 1 : 0, prepared.authoritative ? 1 : 0);
                        }
                    }
                    if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active()) {
                        auto* v = prepared.view;
                        char text[512];
                        std::snprintf(text, sizeof text, "%s b%u e%u 0x%llx bytes %llu vk%u tile%u mtl%lu type%lu %lux%lux%lu mips%lu arr%lu h%llu auth=%d up=%d gen=%llu",
                                      storage ? (request.written ? "img-w" : "img-r") : "tex", static_cast<unsigned>(binding.binding), static_cast<unsigned>(e),
                                      static_cast<unsigned long long>(plan.guestBase), static_cast<unsigned long long>(plan.guestBytes), static_cast<unsigned>(request.vkFormat), static_cast<unsigned>(request.tileMode),
                                      static_cast<unsigned long>(v->pixelFormat()), static_cast<unsigned long>(v->textureType()), static_cast<unsigned long>(v->width()), static_cast<unsigned long>(v->height()), static_cast<unsigned long>(v->depth()),
                                      static_cast<unsigned long>(v->mipmapLevelCount()), static_cast<unsigned long>(v->arrayLength()), static_cast<unsigned long long>(prepared.handle), prepared.authoritative ? 1 : 0, prepared.uploaded ? 1 : 0,
                                      static_cast<unsigned long long>(generation));
                        std::string note = text;
                        if (request.resource.dccAddress != 0) {
                            char dcc[96];
                            std::snprintf(dcc, sizeof dcc, " dcc 0x%llx keys %u", static_cast<unsigned long long>(request.resource.dccAddress), static_cast<unsigned>(plan.dccKeys));
                            note += dcc;
                            const auto* k = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(request.resource.dccAddress));
                            if (GuestMemory::Accessible(k, 4)) { std::snprintf(dcc, sizeof dcc, " key0 %02x%02x%02x%02x", k[0], k[1], k[2], k[3]); note += dcc; }
                        }
                        const auto* bytes = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(plan.guestBase));
                        if ((plan.guestBytes <= 256 || prepared.uploaded) && GuestMemory::Accessible(bytes, 16)) {
                            float f[4];
                            std::memcpy(f, bytes, sizeof f);
                            char g[160];
                            std::snprintf(g, sizeof g, " guest-f32[%g %g %g %g]", f[0], f[1], f[2], f[3]);
                            note += g;
                            // Uploaded copy: share of non-zero dwords in guest memory (every 16th dword) and the
                            // f16x4 at a dword sample in the middle, so a never-written (zero) source is visible.
                            if (plan.guestBytes > 256 && GuestMemory::Accessible(bytes, static_cast<std::size_t>(plan.guestBytes))) {
                                const auto* d = static_cast<const std::uint32_t*>(bytes);
                                const std::size_t words = static_cast<std::size_t>(plan.guestBytes / 4);
                                std::size_t nz = 0, seen = 0;
                                for (std::size_t i = 0; i < words; i += 16, ++seen) nz += d[i] != 0u;
                                std::uint32_t uniform = d[0];
                                bool same = true;
                                for (std::size_t i = 0; i < words && same; i += 64) same = d[i] == uniform;
                                std::snprintf(g, sizeof g, " guest-nz %.1f%%%s mid-u32 0x%08x 0x%08x", 100.0 * nz / std::max<std::size_t>(seen, 1), same ? " uniform" : "", d[words / 2 & ~std::size_t{1}], d[(words / 2 & ~std::size_t{1}) + 1]);
                                note += g;
                            }
                        }
                        dump->Note(std::move(note));
                    }
                    writer.SetTexture(binding.binding, e, prepared.view->gpuResourceID()._impl);
                    out.textures.push_back({&writer, binding.binding, e, prepared.handle, prepared.view, uses.size()});
                    uses.push_back(Metal::ResourceUse{prepared.handle, true, 0, UINT64_MAX, request.written});
                    // The upload read the guest bytes in this batch (CPU writers must wait for it).
                    accesses.push_back({plan.guestBase, plan.guestBase + plan.guestBytes, false});
                    if (record != nullptr)
                        record->images.push_back({binding.binding, e, plan, request.resource.dccAddress, dccKeyBytes, request.dccKeys, storage, request.written, prepared.handle, prepared.view});
                    if (request.written) storedImages.push_back({std::move(plan), prepared.handle});
                }
                break;
            }
            case ShaderRecompiler::DescriptorRole::GuestSamplers: {
                if (hit != nullptr) break;  // GX-BIND-CACHE: the sampler elements are in the cached image
                Require(binding.guestDescriptor.size() == static_cast<std::size_t>(binding.count) * 4, "guest sampler descriptor must contain 4 dwords per element");
                for (std::uint32_t e = 0; e < binding.count && e < entry->count; ++e) {
                    const auto words4 = std::span<const std::uint32_t>(binding.guestDescriptor).subspan(static_cast<std::size_t>(e) * 4, 4);
                    const bool compare = e < binding.samplerDepthCompare.size() && binding.samplerDepthCompare[e];
                    const bool unnormalized = e < binding.samplerUnnormalized.size() && binding.samplerUnnormalized[e];
                    const bool integerBorder = e < binding.samplerIntegerBorder.size() && binding.samplerIntegerBorder[e];
                    // GX-TEX-MINLOD: the sampler variant carrying its images' view minimum LOD (lodMinClamp).
                    const auto description = Metal::ClampToViewMinLod(SamplerFromWords(words4, compare, unnormalized, integerBorder), samplerMinLods.For(samplerBase[bindingIndex] + e));
                    writer.SetSampler(binding.binding, e, r.Sampler(description)->gpuResourceID()._impl);
                }
                break;
            }
            case ShaderRecompiler::DescriptorRole::GuestBuffers: {
                Require(binding.kind == ShaderRecompiler::DescriptorKind::StorageBuffer, "guest buffers must be storage buffers");
                Require(binding.guestDescriptor.size() == static_cast<std::size_t>(binding.count) * 4, "guest buffer descriptor must contain four DWORDs per array element");
                for (std::uint32_t e = 0; e < binding.count && e < entry->count; ++e) {
                    const auto w = std::span<const std::uint32_t>(binding.guestDescriptor).subspan(static_cast<std::size_t>(e) * 4, 4);
                    Require((w[1] & 0x40000000u) == 0, "buffer descriptor has reserved bits set");
                    const ShaderRecompiler::ShaderBufferResource descriptor{{w[0], w[1], w[2], w[3]}};
                    // GX-VSHARP-NONBUFFER: a V# slot whose TYPE bits (word 3 [31:30]) are not 0 (a T# or a stale SRT slot;
                    // shaders 0x80079e0000 / 0x8007aa0000, once per run) dropped the whole dispatch, leaving all of its outputs
                    // stale. It is now bound as a null buffer (reads 0, writes discarded, as the zero-sized placeholder below) and
                    // the words are logged (first 8). APS5_VSHARP_NONBUFFER_DROP=1 restores the drop.
                    static const bool dropNonBuffer = std::getenv("APS5_VSHARP_NONBUFFER_DROP") != nullptr;
                    const bool nonBuffer = descriptor.Type() != 0u;
                    if (nonBuffer) {
                        Require(!dropNonBuffer, "buffer descriptor uses an unsupported type");
                        static std::atomic<unsigned> logged{0};
                        if (logged.fetch_add(1) < 8)
                            std::fprintf(stderr, "[gpu] GX-VSHARP-NONBUFFER: binding %u element %u holds a non-buffer descriptor %08x %08x %08x %08x (type %u): bound as a null buffer\n",
                                         static_cast<unsigned>(binding.binding), static_cast<unsigned>(e), w[0], w[1], w[2], w[3], static_cast<unsigned>(descriptor.Type()));
                    }
                    const auto address = nonBuffer ? 0 : descriptor.Base48();
                    // GX-BIND-CACHE: the same V# words again in the same batch and mapping generation translate to
                    // the same window, offset, gpuAddress and trimmed size (no MappingEnd / Reference walk).
                    CachedBuffer* memo = nullptr;
                    if (memoEntry != nullptr) {
                        if (memoEntry->buffers.size() <= bufferCursor) memoEntry->buffers.resize(bufferCursor + 1);
                        memo = &memoEntry->buffers[bufferCursor];
                    }
                    ++bufferCursor;
                    const std::array<std::uint32_t, 4> vWords{w[0], w[1], w[2], w[3]};
                    const bool memoHit = memo != nullptr && memo->valid && memo->words == vWords && r.BatchOpen() && memo->serial == r.OpenSerial() && memo->mapGeneration == r.Guest().Generation() &&
                                         r.Guest().Window(memo->ref.window) != nullptr;
                    if (hit != nullptr && replay->stats != nullptr) {
                        ++replay->stats->hitBuffers;
                        if (memoHit) ++replay->stats->hitBuffersMemo;
                    }
                    // AnyPS5 addGuestBuffer: a last record overhanging its allocation by < stride is clipped.
                    const auto size = nonBuffer ? 0 : memoHit ? memo->size : Metal::TrimStructuredOverhang(address, descriptor.GetSize(), descriptor.Stride(), r.Guest().MappingEnd(address));
                    if (captureMemo)
                        out.memoBuffers.push_back({static_cast<std::uint32_t>(bindingIndex), e, static_cast<std::uint32_t>(set - sets.data()), (entry->id + e) * 8u, entry->id + e, -1, -1, -1,
                                                   e >= binding.bufferWritten.size() || binding.bufferWritten[e], vWords});
                    if (address == 0 || size == 0) {
                        if (hit != nullptr) writer.SetBuffer(binding.binding, e, r.ArgumentPlaceholders().buffer);  // the cached image may hold a V#
                        sizes.emplace_back(entry->id + e, 0u);
                        if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active())
                            dump->Note("buf b" + std::to_string(binding.binding) + " e" + std::to_string(e) + " null");
                        continue;  // FillUnset binds the zeroed placeholder buffer
                    }
                    const bool written = e >= binding.bufferWritten.size() || binding.bufferWritten[e];  // unclassified = written
                    {
                        // menu2 diagnostics (APS5_TRACE_VIEW_UB=1): the 5776-byte view uniform buffer carries PreExposure /
                        // OneOverPreExposure (dwords 538..546; cs 6d677dd histogram reads dword 542). Printed when a ring
                        // slot is first seen or its words change, with the shader that bound it, so the scene passes' value
                        // can be compared with the post-process one and with the [eye] ring (x = exposure).
                        static const bool traceViewUb = std::getenv("APS5_TRACE_VIEW_UB") != nullptr;
                        if (traceViewUb && size == 5776u) {
                            const auto* f = reinterpret_cast<const float*>(static_cast<std::uintptr_t>(address));
                            if (GuestMemory::Accessible(f, 5776)) {
                                static std::mutex viewUbMutex;
                                static std::unordered_map<std::uint64_t, std::array<std::uint32_t, 9>> lastWords;
                                static std::atomic<std::uint64_t> lines{0};
                                std::array<std::uint32_t, 9> words{};
                                std::memcpy(words.data(), f + 538, sizeof words);
                                const std::lock_guard lock(viewUbMutex);
                                auto& last = lastWords[address];
                                if (last != words && lines.fetch_add(1) < 20000) {
                                    last = words;
                                    float v[9];
                                    std::memcpy(v, words.data(), sizeof v);
                                    std::fprintf(stderr, "[view-ub] 0x%llx %s dw538..546 %g %g %g %g %g %g %g %g %g\n", static_cast<unsigned long long>(address), reflection.mslEntry.c_str(), v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]);
                                }
                            }
                        }
                    }
                    const auto base = Metal::AlignDown(address, BindAlignment);
                    const auto adjustment = static_cast<std::uint8_t>(address - base);
                    // OpArrayLength sees AnyPS5's view length (GuestBufferMemory::ViewBytes), review G-1.
                    const auto view = Metal::GuestBufferViewBytes(size, adjustment);
                    const auto ref = memoHit ? std::optional<Metal::GuestReference>(memo->ref) : r.ReferenceGuest(base, std::max<std::uint64_t>(view, address + size - base));
                    Require(ref.has_value(), [&] { return "guest buffer at 0x" + Metal::HexDigits(address) + " is not GPU mapped (every guest buffer a shader reads must be in a GPU mapping on the zero-copy backend)"; });
                    if (memo != nullptr && !memoHit) *memo = CachedBuffer{vWords, r.OpenSerial(), r.Guest().Generation(), *ref, size, ref->gpuAddress != 0};
                    writer.SetBuffer(binding.binding, e, ref->gpuAddress);
                    if (forceExposureDraw && binding.binding == 63 && e == 0 && size >= 16) {
                        const auto* src = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(base));
                        const auto span = address + size - base;
                        if (span <= 65536 && GuestMemory::Accessible(src, span)) {
                            auto slice = r.Stage(span);
                            std::memcpy(slice.cpu, src, span);
                            auto* f = reinterpret_cast<float*>(slice.cpu + (address - base));
                            static std::atomic<unsigned> logged{0};
                            const float lum = 0.18f / ForcedExposure();
                            if (logged.fetch_add(1) % 600 == 0) std::fprintf(stderr, "[menu2] APS5_FORCE_EXPOSURE=%g: eye-adaptation cb 0x%llx [%g %g %g %g] -> min/max lum %g (staged copy)\n", ForcedExposure(), static_cast<unsigned long long>(address), f[0], f[1], f[2], f[3], lum);
                            f[2] = lum;
                            f[3] = lum;
                            writer.SetBuffer(binding.binding, e, slice.gpuAddress);
                        }
                    }
                    if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active()) {
                        char text[384];
                        int at = std::snprintf(text, sizeof text, "buf b%u e%u 0x%llx size %llu w=%d", static_cast<unsigned>(binding.binding), static_cast<unsigned>(e), static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), written ? 1 : 0);
                        const auto* bytes = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address));
                        const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(size / 4, 8));
                        if (count != 0 && GuestMemory::Accessible(bytes, count * 4)) {
                            float f[8];
                            std::memcpy(f, bytes, count * 4);
                            at += std::snprintf(text + at, sizeof text - at, " f32[");
                            for (std::size_t i = 0; i < count && at < static_cast<int>(sizeof text) - 24; ++i) at += std::snprintf(text + at, sizeof text - at, i ? " %g" : "%g", f[i]);
                            if (at < static_cast<int>(sizeof text) - 2) { text[at++] = ']'; text[at] = 0; }
                        }
                        dump->Note(text);
                    }
                    sizes.emplace_back(entry->id + e, static_cast<std::uint32_t>(std::min<std::uint64_t>(view, std::numeric_limits<std::uint32_t>::max())));
                    if (captureMemo) {
                        auto& mb = out.memoBuffers.back();
                        mb.use = static_cast<std::int32_t>(uses.size());
                        mb.access = static_cast<std::int32_t>(accesses.size());
                        mb.window = static_cast<std::int32_t>(out.memoWindows.size());
                        mb.adjustment = adjustment;
                        mb.sizeIndex = static_cast<std::int32_t>(sizes.size()) - 1;
                        mb.view = static_cast<std::uint32_t>(std::min<std::uint64_t>(view, std::numeric_limits<std::uint32_t>::max()));
                        out.memoWindows.push_back(ref->window);
                    }
                    uses.push_back(Metal::ResourceUse{ref->window, false, base, address + size, written});
                    accesses.push_back({base, address + size, written});
                    if (adjustment != 0) {
                        const auto position = pushBase + shader.memoryOffsetDword * 4u + e;
                        if (!shader.pushConstants.empty()) {
                            Require(position < push.size(), "guest buffer offset lies outside the shader's push constants");
                            push[position] = static_cast<std::byte>(adjustment);
                            if (captureMemo) out.pushWrites.emplace_back(position, adjustment);
                        } else {
                            dataPatches.emplace_back(position, adjustment);
                        }
                    }
                }
                break;
            }
            case ShaderRecompiler::DescriptorRole::Gds: {
                out.memoable = false;
                out.notMemoable |= 8u;
                Require(binding.count == 1 && binding.guestDescriptor.empty(), "invalid GDS descriptor contract");
                const auto gds = Pm4::GdsAddress();
                const auto ref = r.ReferenceGuest(gds, Pm4::GdsBytes);
                Require(ref.has_value(), "GDS is not GPU mapped");
                writer.SetBuffer(binding.binding, 0, ref->gpuAddress);
                sizes.emplace_back(entry->id, static_cast<std::uint32_t>(Pm4::GdsBytes));
                uses.push_back(Metal::ResourceUse{ref->window, false, gds, gds + Pm4::GdsBytes, true});
                accesses.push_back({gds, gds + Pm4::GdsBytes, true});
                break;
            }
            case ShaderRecompiler::DescriptorRole::BdaPagetable: {
                usesBda = true;
                out.memoable = false;
                out.notMemoable |= 8u;
                const auto table = r.Guest().BdaTable(r.OpenSerial());  // pins every listed window for this batch
                const auto bytes = sizeof(ShaderRecompiler::BdaAbi::Header) + table.size() * sizeof(ShaderRecompiler::BdaAbi::Range);
                auto slice = r.Stage(bytes);
                const ShaderRecompiler::BdaAbi::Header header{ShaderRecompiler::BdaAbi::Version, static_cast<std::uint32_t>(table.size()), static_cast<std::uint32_t>(sizeof(ShaderRecompiler::BdaAbi::Range)), 0};
                std::memcpy(slice.cpu, &header, sizeof(header));
                if (!table.empty()) std::memcpy(slice.cpu + sizeof(header), table.data(), table.size() * sizeof(ShaderRecompiler::BdaAbi::Range));
                writer.SetBuffer(binding.binding, 0, slice.gpuAddress);
                sizes.emplace_back(entry->id, static_cast<std::uint32_t>(bytes));
                break;
            }
            case ShaderRecompiler::DescriptorRole::FaultBuffer: {
                out.memoable = false;
                out.notMemoable |= 8u;
                if (!fault) {
                    fault = r.Stage(ShaderRecompiler::BdaAbi::FaultBufferBytes);
                    std::memset(fault->cpu, 0, ShaderRecompiler::BdaAbi::FaultBufferBytes);
                }
                writer.SetBuffer(binding.binding, 0, fault->gpuAddress);
                sizes.emplace_back(entry->id, static_cast<std::uint32_t>(ShaderRecompiler::BdaAbi::FaultBufferBytes));
                break;
            }
            case ShaderRecompiler::DescriptorRole::ShaderData:
            case ShaderRecompiler::DescriptorRole::FlattenedSrt: {
                Require(binding.count == 1 && !binding.guestDescriptor.empty(), "shader data and flattened SRT descriptors must be one non-empty element");
                const auto bytes = binding.guestDescriptor.size() * sizeof(std::uint32_t);
                auto slice = r.Stage(bytes);
                std::memcpy(slice.cpu, binding.guestDescriptor.data(), bytes);
                writer.SetBuffer(binding.binding, 0, slice.gpuAddress);
                sizes.emplace_back(entry->id, static_cast<std::uint32_t>(bytes));
                if (captureMemo)
                    out.memoData.push_back({static_cast<std::uint32_t>(bindingIndex), static_cast<std::uint32_t>(set - sets.data()), entry->id * 8u,
                                            binding.role == ShaderRecompiler::DescriptorRole::ShaderData, binding.guestDescriptor});
                if (binding.role == ShaderRecompiler::DescriptorRole::ShaderData) {
                    shaderData = slice;
                    shaderDataBytes = bytes;
                    shaderDataSet = 0;
                }
                break;
            }
        }
    }
    for (const auto& [position, adjustment] : dataPatches) {
        Require(shaderDataSet.has_value() && position < shaderDataBytes, "a guest buffer off the 16-byte bind alignment in a shader without shader data");
        shaderData.cpu[position] = static_cast<std::byte>(adjustment);
    }
    // LDS above 32 KiB per workgroup lives in a device buffer at set 1, binding 0 (WorkgroupMemoryDescriptorSet).
    if (shader.workgroupMemoryDwords != 0) {
        out.memoable = false;
        out.notMemoable |= 16u;
        auto* set = setFor(ShaderRecompiler::WorkgroupMemoryDescriptorSet);
        Require(set != nullptr && set->layout->Find(0) != nullptr, "variant uses device-memory LDS but its reflection has no set 1 binding 0");
        const auto groups = ldsGroups;
        auto* scratch = r.Scratch(std::max<std::uint64_t>(groups, 1) * shader.workgroupMemoryDwords * 4ull);
        set->writer.SetBuffer(0, 0, scratch->gpuAddress());
        // One scratch buffer serves every LDS-overflow dispatch of the batch: consecutive dispatches in
        // the concurrent compute encoder would overwrite each other's workgroup memory without a
        // barrier (review G-1). A host (non-guest) buffer use orders them.
        uses.push_back(Metal::ResourceUse{reinterpret_cast<std::uintptr_t>(scratch), false, 0, UINT64_MAX, true, true});
    }
    // A BDA dispatch may load from / store to any window its table lists: it is ordered behind, and noted
    // as writing, every writable resident window until the fault buffer's written-page list is consumed
    // per batch (item GX-BDA-WRITES).
    if (usesBda) {
        const bool bdaMayWrite = BdaShaderMayWrite(shader.spirv.Words());
        const auto open = r.OpenSerial();
        r.Guest().ForEachWindow([&](const Metal::GuestWindow& w) {
            if (!w.resident && w.lastUse != open) return;
            const bool writable = bdaMayWrite && (w.permissions & ShaderRecompiler::BdaAbi::Write) != 0;
            uses.push_back(Metal::ResourceUse{w.id, false, w.guestBase, w.guestBase + w.bytes, writable});
            if (writable) accesses.push_back({w.guestBase, w.guestBase + w.bytes, true});
        });
    }
    auto& sizeTable = out.sizeTable;
    if (reflection.needsBufferSizeBuffer) {
        std::uint32_t count = 1;
        for (const auto& [index, bytes] : sizes) count = std::max(count, index + 1);
        sizeTable = r.Stage(count * 4ull);
        out.sizeTableBytes = count * 4ull;
        std::memset(sizeTable->cpu, 0, count * 4ull);
        for (const auto& [index, bytes] : sizes) std::memcpy(sizeTable->cpu + index * 4ull, &bytes, 4);
        // SPIRV-Cross adds the buffer-size member only to the argument buffers whose bindings need it
        // (runtime-sized arrays); a variant with several sets has it in some of them (SH:TSM menu compute
        // shader 0x80097d0000, fz-ftz8). Fill it where the layout declares it; at least one set must.
        bool sizeTableBound = false;
        for (auto& s : sets) {
            bool has = false;
            for (const auto& e : s.layout->entries) has = has || e.kind == Metal::ArgumentKind::BufferSizes;
            if (!has) continue;
            s.writer.SetBufferSizeTable(sizeTable->gpuAddress);
            sizeTableBound = true;
        }
        Require(sizeTableBound, "argument buffer: the reflection needs a buffer-size table but no argument-buffer set declares its member");
    }
    if (hit == nullptr) {
        for (auto& s : sets) {
            s.writer.FillUnset(r.ArgumentPlaceholders());
            s.writer.RequireComplete();
        }
    } else {
        if (replay->stats != nullptr && allStable) ++replay->stats->hitsAllStable;
        if (replay->noteMipStats)
            for (const auto words8 : replayMipNotes) Metal::MipStats().NoteSampled(words8);
    }
    if (captureMemo) out.memoSizes = sizes;
    if (record != nullptr) {
        record->setBytes.reserve(sets.size());
        for (const auto& s : sets) record->setBytes.emplace_back(s.slice.cpu, s.slice.cpu + s.layout->bytes);
    }
    return out;
}

// RHI-P3h GX-FS-BIND-MEMO: the pixel-stage binds of native RHI draws (RhiShadow NativeDraw -> hooks.bindFragment), by
// their complete descriptor words. A bind whose result was memoable (BoundResources::memoable) is kept for the open
// batch; a later native bind of the same program template, reflection, push offset and words in the same batch reuses
// it whole: the same staged argument buffers, size table and shader data (read-only GPU data of this batch), the same
// texture handles, uses and accesses, and the same push-block writes. Valid only while nothing a fresh bind reads has
// moved: the batch serial, TextureCache::Mutations, the flip epoch (untracked-image hash), the GPU mapping set and its
// generation (buffer windows), this worker's collect epoch, every buffer window, and every image's guest range
// (collected generation 0 as recorded, or UnchangedSince it) - the GX-PREPARE-MEMO conditions for all images at once.
// A reuse notes each texture as bound by this command and touches it (MetalTextures::NoteReused) and notes the
// P-AGC-LODSTATS sampled T#s, as a bind does. APS5_NO_FS_BIND_MEMO=1: off. APS5_VERIFY_FS_MEMO=1: every reuse is also
// bound fresh and compared (VerifyBind: argument bytes outside per-bind staging, handles, views, uses, accesses, size
// table, push block); the fresh bind is used.
struct FsBindMemoEntry {
    const void* program = nullptr;
    const void* reflection = nullptr;
    std::uint32_t pushOffset = 0;
    std::vector<std::uint32_t> words;
    std::vector<std::uint32_t> partial;  // GX-FS-BIND-PATCH: `words` without the guest-buffer V# words (the map key then)
    std::uint64_t serial = 0, texEpoch = 0, flip = 0, mappings = 0, mapGeneration = 0, collect = 0;
    BoundResources bound;
    std::vector<std::array<std::uint32_t, 8>> sampled;  // P-AGC-LODSTATS: the sampled T#s a bind notes
};
struct FsBindMemoStats {
    std::uint64_t binds = 0, hits = 0, missNew = 0, notMemoable = 0, verifyOk = 0, verifyBad = 0;
    std::array<std::uint64_t, 6> notMemoableWhy{};  // rhix: BoundResources::notMemoable bits (a bind can have several)
    std::array<std::uint64_t, 8> stale{};  // batch, textures, flip, mappings, collect, windows, images, push
    std::uint64_t hitNs = 0, missNs = 0, misses = 0, missBindCacheMisses = 0, missBindCacheMissNs = 0;
    std::uint64_t patched = 0, patchedBuffers = 0, patchNs = 0, patchRefused = 0;  // rhix GX-FS-BIND-PATCH
    std::array<std::uint64_t, 7> patchWhy{};  // rhix3: refusals by cause (layout, V# kind, null change, adjustment, size, reference, data)
};
struct FsBindMemo {
    std::unordered_map<std::uint64_t, FsBindMemoEntry> entries;
    std::uint64_t serial = 0;
    FsBindMemoStats window;
    std::uint64_t mismatchesLogged = 0;
};

// GX-BIND-CACHE (perf prototype). Per device: the stage-bind signature cache and its counters.
struct StageBindCache {
    Metal::BindCache::SignatureCache<StageBindEntry> entries{Metal::BindCache::ParseMaxEntries(std::getenv("APS5_BIND_CACHE_MAX"))};
    Metal::BindCache::KeyBuilder key;
    Metal::BindCache::Stats window, total;
    Metal::BindCache::Reporter reporter;
    std::uint64_t calls = 0, mismatchesLogged = 0;
    FsBindMemo fsMemo;  // RHI-P3h (native pixel-stage binds)
};

// Binds the cache does not serve: the diagnostics that print or patch per bind (pass dump, texture/DCC/view-UB
// traces, the forced-exposure proof switch) and device-memory LDS (a per-dispatch scratch buffer).
bool BindCacheBypass(const ShaderRecompiler::RecompileResult& shader) {
    static const bool diagnostics = std::getenv("APS5_TRACE_DCC_TEX") != nullptr || std::getenv("APS5_TRACE_TEX_ALL") != nullptr || std::getenv("APS5_TRACE_VIEW_UB") != nullptr || ForcedExposure() > 0.0f;
    if (diagnostics || shader.workgroupMemoryDwords != 0) return true;
    auto* dump = Metal::PassDump::Get();
    return dump != nullptr && dump->Active();
}

// APS5_VERIFY_BIND_CACHE=1: the replayed bind `h` against the full bind `f` of the same stage, back to back. Equal
// except the elements and size-table slots of per-bind staging (constant data, BDA table, fault buffer, size-table
// member), which are fresh slices each time. Returns what differs, empty when equal.
std::string VerifyBind(const BoundResources& h, const BoundResources& f, const std::vector<std::byte>& pushH, const std::vector<std::byte>& pushF, const ShaderRecompiler::RecompileResult& shader) {
    using Role = ShaderRecompiler::DescriptorRole;
    const auto staged = [](Role role) { return role == Role::ShaderData || role == Role::FlattenedSrt || role == Role::BdaPagetable || role == Role::FaultBuffer; };
    if (h.sets.size() != f.sets.size()) return "argument-buffer set count " + std::to_string(h.sets.size()) + " vs " + std::to_string(f.sets.size());
    std::vector<std::uint32_t> stagedSizeSlots;
    for (std::size_t i = 0; i < f.sets.size(); ++i) {
        const auto& layout = *f.sets[i].layout;
        std::vector<std::uint32_t> masked;
        for (const auto& e : layout.entries)
            if (e.kind == Metal::ArgumentKind::BufferSizes) masked.push_back(e.id);
        for (const auto& b : shader.bindings) {
            if (b.descriptorSet != layout.set || !staged(b.role)) continue;
            if (const auto* e = layout.Find(b.binding)) {
                for (std::uint32_t k = 0; k < e->count; ++k) masked.push_back(e->id + k);
                stagedSizeSlots.push_back(e->id);
            }
        }
        const auto difference = Metal::BindCache::FirstArgumentDifference(std::span<const std::byte>(h.sets[i].slice.cpu, layout.bytes), std::span<const std::byte>(f.sets[i].slice.cpu, layout.bytes), masked);
        if (difference) {
            std::string name = "?";
            for (const auto& e : layout.entries)
                if (*difference >= e.id && *difference < e.id + e.count) name = e.name + "[" + std::to_string(*difference - e.id) + "]";
            std::uint64_t a = 0, b = 0;
            if (*difference * 8 + 8 <= layout.bytes) {
                std::memcpy(&a, h.sets[i].slice.cpu + *difference * 8, 8);
                std::memcpy(&b, f.sets[i].slice.cpu + *difference * 8, 8);
            }
            return "set " + std::to_string(layout.set) + " element " + std::to_string(*difference) + " (" + name + ") 0x" + Metal::HexDigits(a) + " vs 0x" + Metal::HexDigits(b);
        }
    }
    if (h.textures.size() != f.textures.size()) return "texture count " + std::to_string(h.textures.size()) + " vs " + std::to_string(f.textures.size());
    for (std::size_t i = 0; i < f.textures.size(); ++i) {
        const auto& a = h.textures[i];
        const auto& b = f.textures[i];
        if (a.binding != b.binding || a.element != b.element || a.handle != b.handle || a.view != b.view || a.use != b.use)
            return "texture " + std::to_string(i) + " b" + std::to_string(b.binding) + " e" + std::to_string(b.element) + " handle " + std::to_string(a.handle) + " vs " + std::to_string(b.handle);
    }
    if (h.uses.size() != f.uses.size()) return "resource use count " + std::to_string(h.uses.size()) + " vs " + std::to_string(f.uses.size());
    for (std::size_t i = 0; i < f.uses.size(); ++i) {
        const auto& a = h.uses[i];
        const auto& b = f.uses[i];
        if (a.resource != b.resource || a.texture != b.texture || a.begin != b.begin || a.end != b.end || a.write != b.write || a.host != b.host) return "resource use " + std::to_string(i) + " differs";
    }
    if (h.accesses.size() != f.accesses.size()) return "access count " + std::to_string(h.accesses.size()) + " vs " + std::to_string(f.accesses.size());
    for (std::size_t i = 0; i < f.accesses.size(); ++i) {
        const auto& a = h.accesses[i];
        const auto& b = f.accesses[i];
        if (a.begin != b.begin || a.end != b.end || a.write != b.write) return "access " + std::to_string(i) + " differs";
    }
    if (h.storedImages.size() != f.storedImages.size()) return "stored image count differs";
    for (std::size_t i = 0; i < f.storedImages.size(); ++i) {
        const auto& a = h.storedImages[i];
        const auto& b = f.storedImages[i];
        if (a.handle != b.handle || a.plan.guestBase != b.plan.guestBase || a.plan.guestBytes != b.plan.guestBytes || a.plan.storageLevel != b.plan.storageLevel) return "stored image " + std::to_string(i) + " differs";
    }
    if (pushH != pushF) return "push constants differ";
    if (h.sizeTable.has_value() != f.sizeTable.has_value() || h.sizeTableBytes != f.sizeTableBytes) return "buffer-size table presence or length differs";
    if (f.sizeTable) {
        for (std::uint64_t slot = 0; slot * 4 < f.sizeTableBytes; ++slot) {
            if (std::find(stagedSizeSlots.begin(), stagedSizeSlots.end(), static_cast<std::uint32_t>(slot)) != stagedSizeSlots.end()) continue;
            if (std::memcmp(h.sizeTable->cpu + slot * 4, f.sizeTable->cpu + slot * 4, 4) != 0) return "buffer-size slot " + std::to_string(slot) + " differs";
        }
    }
    if (h.fault.has_value() != f.fault.has_value()) return "fault buffer presence differs";
    return {};
}

void ReportBindCache(StageBindCache& cache, Metal::MetalTextures& textures) {
    const auto nowMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (!cache.reporter.Due(nowMs)) return;
    cache.total.Add(cache.window);
    const auto line = Metal::BindCache::FormatStats(cache.window, cache.total, cache.entries.Size(), cache.entries.Clears(), cache.entries.Collisions(), static_cast<double>(cache.reporter.LastWindowMs()) / 1000.0);
    std::fprintf(stderr, "%s\n", line.c_str());
    // GX-PREPARE-MEMO / the untracked-image hash (P3g): what MetalTextures::Prepare costs, and how much of it is the
    // once-per-flip hash of untracked images (bytes actually read: images above 1 MiB are sampled, 1/64)
    const auto p = textures.TakePrepareStats();
    std::fprintf(stderr, "[tex-prepare] %.1fs: Prepare calls %llu (quiet %llu) %.2f us/call incl. hash, %.2f us/call without; memo-reused images %llu (%.1f%% of hit images); "
                 "untracked hash %llu images %.1f MiB read %.1f ms (%.1f us/image)%s; GX-HASH-BACKOFF: not due %llu, changed %llu, of dynamic images %llu (max interval %u flips); "
                 "GX-HASH-FULL4M: full >1MiB %llu images %.1f MiB, idle rechecks %llu, failed %llu\n",
                 static_cast<double>(cache.reporter.LastWindowMs()) / 1000.0, static_cast<unsigned long long>(p.calls), static_cast<unsigned long long>(p.quiet),
                 p.calls ? static_cast<double>(p.ns) / 1e3 / static_cast<double>(p.calls) : 0.0, p.calls ? static_cast<double>(p.ns - std::min(p.ns, p.hashNsSampled)) / 1e3 / static_cast<double>(p.calls) : 0.0,
                 static_cast<unsigned long long>(cache.window.prepareMemoHits), cache.window.hitImages ? 100.0 * static_cast<double>(cache.window.prepareMemoHits) / static_cast<double>(cache.window.hitImages) : 0.0,
                 static_cast<unsigned long long>(p.hashes), static_cast<double>(p.hashBytes) / 1048576.0, static_cast<double>(p.hashNs) / 1e6,
                 p.hashes ? static_cast<double>(p.hashNs) / 1e3 / static_cast<double>(p.hashes) : 0.0, PrepareMemoOn() ? "" : " (APS5_NO_PREPARE_MEMO)",
                 static_cast<unsigned long long>(p.hashSkipped), static_cast<unsigned long long>(p.hashChanges), static_cast<unsigned long long>(p.hashDynamic),
                 Metal::MetalTextures::HashMaxInterval(), static_cast<unsigned long long>(p.hashFullLarge), static_cast<double>(p.hashFullLargeBytes) / 1048576.0,
                 static_cast<unsigned long long>(p.hashIdle), static_cast<unsigned long long>(p.hashFailures));
    cache.window = {};
    // RHI-P3h GX-FS-BIND-MEMO
    auto& m = cache.fsMemo.window;
    if (m.binds != 0) {
        const auto avg = [](std::uint64_t ns, std::uint64_t n) { return n ? static_cast<double>(ns) / 1e3 / static_cast<double>(n) : 0.0; };
        std::fprintf(stderr, "[fs-bind-memo] %.1fs: native PS binds %llu: memo hits %llu (%.1f%%, %.2f us), patched %llu (%.2f us, buffers re-translated %llu, refused %llu: layout %llu V# %llu null %llu adjust %llu size %llu ref %llu data %llu), misses %llu (%.2f us; bind-cache misses %llu at %.1f us) of which new %llu, not memoable %llu (image not quiet %llu, DCC image %llu, storage %llu, GDS/BDA/fault %llu, LDS %llu, exposure %llu), stale: batch %llu textures %llu flip %llu mappings %llu collect %llu windows %llu images %llu; verify ok %llu bad %llu%s\n",
                     static_cast<double>(cache.reporter.LastWindowMs()) / 1000.0, static_cast<unsigned long long>(m.binds), static_cast<unsigned long long>(m.hits),
                     100.0 * static_cast<double>(m.hits) / static_cast<double>(m.binds), avg(m.hitNs, m.hits), static_cast<unsigned long long>(m.patched), avg(m.patchNs, m.patched),
                     static_cast<unsigned long long>(m.patchedBuffers), static_cast<unsigned long long>(m.patchRefused), static_cast<unsigned long long>(m.patchWhy[0]),
                     static_cast<unsigned long long>(m.patchWhy[1]), static_cast<unsigned long long>(m.patchWhy[2]), static_cast<unsigned long long>(m.patchWhy[3]),
                     static_cast<unsigned long long>(m.patchWhy[4]), static_cast<unsigned long long>(m.patchWhy[5]), static_cast<unsigned long long>(m.patchWhy[6]),
                     static_cast<unsigned long long>(m.misses), avg(m.missNs, m.misses),
                     static_cast<unsigned long long>(m.missBindCacheMisses), avg(m.missBindCacheMissNs, m.missBindCacheMisses), static_cast<unsigned long long>(m.missNew),
                     static_cast<unsigned long long>(m.notMemoable), static_cast<unsigned long long>(m.notMemoableWhy[0]), static_cast<unsigned long long>(m.notMemoableWhy[1]),
                     static_cast<unsigned long long>(m.notMemoableWhy[2]), static_cast<unsigned long long>(m.notMemoableWhy[3]), static_cast<unsigned long long>(m.notMemoableWhy[4]),
                     static_cast<unsigned long long>(m.notMemoableWhy[5]), static_cast<unsigned long long>(m.stale[0]), static_cast<unsigned long long>(m.stale[1]),
                     static_cast<unsigned long long>(m.stale[2]), static_cast<unsigned long long>(m.stale[3]), static_cast<unsigned long long>(m.stale[4]),
                     static_cast<unsigned long long>(m.stale[5]), static_cast<unsigned long long>(m.stale[6]), static_cast<unsigned long long>(m.verifyOk),
                     static_cast<unsigned long long>(m.verifyBad), std::getenv("APS5_NO_FS_BIND_MEMO") != nullptr ? " (APS5_NO_FS_BIND_MEMO)" : "");
    }
    m = {};
}

// BindShaderResources through the signature cache (APS5_NO_BIND_CACHE=1: never; APS5_VERIFY_BIND_CACHE=1: every
// hit is checked against the full path, whose result is used). A hit replays the cached entry; a miss (new
// signature, or a hit whose image DCC keys moved) binds in full and records the entry.
BoundResources BindStage(StageBindCache* cache, Metal::MetalRuntime& r, Metal::MetalTextures& textures, const ShaderRecompiler::RecompileResult& shader, const Metal::ShaderReflection& reflection, std::vector<std::byte>& push, std::uint32_t pushBase, std::uint64_t ldsGroups, const std::function<void(std::uint64_t, std::uint64_t)>& waitForReads, const KnownKeys& knownKeys, bool captureMemo = false) {
    using namespace Metal::BindCache;
    using Clock = std::chrono::steady_clock;
    const auto mode = ModeFromEnvironment();
    if (cache == nullptr || mode == Mode::Off) return BindShaderResources(r, textures, shader, reflection, push, pushBase, ldsGroups, waitForReads, knownKeys);
    static std::atomic<bool> announced = false;
    if (!announced.exchange(true))
        std::fprintf(stderr, "[bind-cache] GX-BIND-CACHE on%s: stage binds replay cached argument buffers and image plans by descriptor signature (APS5_NO_BIND_CACHE=1 disables; stats every 10 s)\n", mode == Mode::Verify ? " in verify mode (APS5_VERIFY_BIND_CACHE=1: every hit is compared with the full bind, which is used)" : "");
    auto& stats = cache->window;
    const auto call = ++cache->calls;
    if ((call & 255u) == 0) ReportBindCache(*cache, textures);
    if (BindCacheBypass(shader)) {
        ++stats.bypass;
        return BindShaderResources(r, textures, shader, reflection, push, pushBase, ldsGroups, waitForReads, knownKeys);
    }
    const bool timed = call % TimingSample == 0;
    const auto t0 = timed ? Clock::now() : Clock::time_point{};
    const auto elapsedNs = [](Clock::time_point from, Clock::time_point to) { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count()); };
    // The variant identity: its reflection object, stable for the manifest's lifetime (the runtime never reloads it).
    Metal::BindCache::BuildSignature(cache->key, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&reflection)), shader.bindings);
    const auto hash = cache->key.Hash();
    ++stats.lookups;
    if (auto* entry = cache->entries.Find(hash, cache->key.Words())) {
        const auto pushBefore = mode == Mode::Verify ? push : std::vector<std::byte>{};
        BindReplay replayHit{entry, nullptr, &stats, false, mode != Mode::Verify, captureMemo && mode != Mode::Verify};
        auto replayed = BindShaderResources(r, textures, shader, reflection, push, pushBase, ldsGroups, waitForReads, knownKeys, &replayHit);
        const auto t1 = timed ? Clock::now() : Clock::time_point{};
        if (!replayHit.dccChanged) {
            ++stats.hits;
            if (timed) {
                stats.hitNs += elapsedNs(t0, t1);
                ++stats.hitTimed;
            }
            if (mode != Mode::Verify) return replayed;
        } else {
            ++stats.missDcc;
        }
        if (mode == Mode::Verify) {
            auto pushReplayed = push;
            push = pushBefore;
            StageBindEntry fresh;
            BindReplay recording{nullptr, &fresh, nullptr, false, true, captureMemo};
            auto full = BindShaderResources(r, textures, shader, reflection, push, pushBase, ldsGroups, waitForReads, knownKeys, &recording);
            if (timed) {
                stats.missNs += elapsedNs(t1, Clock::now());
                ++stats.missTimed;
            }
            if (!replayHit.dccChanged) {
                const auto why = VerifyBind(replayed, full, pushReplayed, push, shader);
                if (why.empty()) {
                    ++stats.verifyOk;
                } else {
                    ++stats.verifyBad;
                    if (cache->mismatchesLogged++ < 50) std::fprintf(stderr, "[bind-cache] VERIFY MISMATCH %s: %s (the full bind is used)\n", reflection.mslEntry.c_str(), why.c_str());
                }
            }
            cache->entries.Insert(hash, cache->key.Words(), std::move(fresh));
            ++stats.inserts;
            return full;
        }
        // The replay stopped at an image whose DCC keys moved: its staging is abandoned and the stage binds in full
        // (the adjustment bytes it wrote into `push` are rewritten with the same values).
    } else {
        ++stats.missNew;
    }
    StageBindEntry fresh;
    BindReplay recording{nullptr, &fresh, nullptr, false, true, captureMemo};
    auto out = BindShaderResources(r, textures, shader, reflection, push, pushBase, ldsGroups, waitForReads, knownKeys, &recording);
    if (timed) {
        stats.missNs += elapsedNs(t0, Clock::now());
        ++stats.missTimed;
    }
    cache->entries.Insert(hash, cache->key.Words(), std::move(fresh));
    ++stats.inserts;
    return out;
}


// RHI-P3h: the native pixel-stage bind (RhiShadow NativeDraw, GPU mutex held) through GX-FS-BIND-MEMO (FsBindMemo).
void ToStageBinding(const BoundResources& bound, Metal::RhiShadow::NativeHooks::StageBinding& out) {
    for (const auto& set : bound.sets) out.sets.push_back({set.slice.buffer, set.slice.offset, shaderc::MslAbi::ArgumentBufferIndex(set.layout->set)});
    if (bound.sizeTable) out.sizeTable = Metal::RhiShadow::NativeHooks::StageBinding::Set{bound.sizeTable->buffer, bound.sizeTable->offset, 0};
    out.uses.assign(bound.uses.begin(), bound.uses.end());
    for (const auto& a : bound.accesses) out.accesses.push_back({a.begin, a.end, a.write});
    for (const auto& t : bound.textures) out.textureHandles.push_back(t.handle);
    out.stores = !bound.storedImages.empty() || bound.fault.has_value();
}
bool FsMemoOn() {
    static const bool on = std::getenv("APS5_NO_FS_BIND_MEMO") == nullptr;
    return on;
}
bool FsMemoVerify() {  // (APS5_VERIFY_BIND_CACHE=1 verifies the memo too)
    static const bool on = EnvFlag("APS5_VERIFY_FS_MEMO") || Metal::BindCache::ModeFromEnvironment() == Metal::BindCache::Mode::Verify;
    return on;
}
// The sampled, non-null T#s of the stage that the MSL function references (what BindShaderResources notes in MipStats).
void SampledTsharps(const ShaderRecompiler::RecompileResult& shader, const Metal::ShaderReflection& reflection, std::vector<std::array<std::uint32_t, 8>>& out) {
    for (const auto& binding : shader.bindings) {
        if (binding.role != ShaderRecompiler::DescriptorRole::GuestImages || binding.kind != ShaderRecompiler::DescriptorKind::SampledImage) continue;
        const Metal::ArgumentEntry* entry = nullptr;
        for (const auto& layout : reflection.argumentBuffers)
            if (layout.set == binding.descriptorSet) { entry = layout.Find(binding.binding); break; }
        if (entry == nullptr) continue;
        for (std::uint32_t e = 0; e < binding.count && e < entry->count && (e + 1) * 8 <= binding.guestDescriptor.size(); ++e) {
            std::array<std::uint32_t, 8> w;
            std::copy_n(binding.guestDescriptor.begin() + e * 8, 8, w.begin());
            if (w[0] == 0u && (w[1] & 0xffu) == 0u) continue;
            out.push_back(w);
        }
    }
}
// rhix GX-FS-BIND-PATCH (APS5_NO_FS_BIND_PATCH=1: off): the memo keyed without the guest-buffer V# words. The native
// PS binds of one material in a batch differed only in those (the per-draw uniform buffers of the UB ring), so the
// whole-binding memo keyed by every word never hit (prof30: 0 hits in 49805 binds). A memo entry whose other words are
// this bind's serves it with its buffers re-translated exactly as the bind does (BindShaderResources GuestBuffers:
// TrimStructuredOverhang, 16-byte alignment, the adjustment byte into the push block, GuestBufferViewBytes for the size
// table, ReferenceGuest), written into fresh copies of the argument buffers that hold them and of the size table; the
// textures, samplers and staged shader data are the entry's (the same words, the same validity checks as a whole
// reuse). A buffer that turns null or non-null, or a V# the bind would refuse, is left to a fresh bind.
thread_local int t_fsPatchWhy = 0;  // rhix3: why the last PatchFsMemo refused (FsBindMemoStats::patchWhy)
bool FsPatchOn() {
    static const bool on = std::getenv("APS5_NO_FS_BIND_PATCH") == nullptr;
    return on;
}
// The entry `e` for this bind with its changed buffers re-translated, into `out` (and `push`). False: a fresh bind is
// needed. `asBound` (verify): the same result as a BoundResources, for VerifyBind.
bool PatchFsMemo(const FsBindMemoEntry& e, const ShaderRecompiler::RecompileResult& program, Metal::MetalRuntime& r, std::vector<std::byte>& push, std::uint32_t pushOffset,
                 Metal::RhiShadow::NativeHooks::StageBinding& out, std::uint64_t& rebound, std::optional<BoundResources>* asBound) {
    const auto& b = e.bound;
    // (the cause of a refusal: t_fsPatchWhy, the [fs-bind-memo] counters)
    const auto refuse = [](int why) {
        t_fsPatchWhy = why;
        return false;
    };
    struct New {
        bool changed = false, null = false;
        Metal::GuestReference ref{};
        std::uint64_t base = 0, end = 0;
        std::uint32_t view = 0;
        std::uint8_t adjustment = 0;
    };
    thread_local std::vector<New> nb;
    nb.assign(b.memoBuffers.size(), New{});
    constexpr std::uint64_t BindAlignment = 16;
    bool anyRef = false;
    for (std::size_t i = 0; i < b.memoBuffers.size(); ++i) {
        const auto& mb = b.memoBuffers[i];
        if (mb.bindingIndex >= program.bindings.size()) return refuse(0);
        const auto& g = program.bindings[mb.bindingIndex].guestDescriptor;
        if ((static_cast<std::size_t>(mb.element) + 1) * 4 > g.size()) return refuse(0);
        const std::array<std::uint32_t, 4> w{g[mb.element * 4], g[mb.element * 4 + 1], g[mb.element * 4 + 2], g[mb.element * 4 + 3]};
        if (w == mb.words) continue;
        if ((w[1] & 0x40000000u) != 0) return refuse(1);  // (the bind throws on it)
        const ShaderRecompiler::ShaderBufferResource descriptor{{w[0], w[1], w[2], w[3]}};
        if (descriptor.Type() != 0u) return refuse(1);  // GX-VSHARP-NONBUFFER: the bind logs it
        const auto address = descriptor.Base48();
        const auto size = Metal::TrimStructuredOverhang(address, descriptor.GetSize(), descriptor.Stride(), r.Guest().MappingEnd(address));
        auto& n = nb[i];
        n.changed = true;
        n.null = address == 0 || size == 0;
        if (n.null != (mb.use < 0)) return refuse(2);  // a buffer turned null or non-null: other uses / accesses
        if (n.null) continue;                      // null again: the placeholder and size 0 are the entry's
        n.base = Metal::AlignDown(address, BindAlignment);
        n.adjustment = static_cast<std::uint8_t>(address - n.base);
        const auto view = Metal::GuestBufferViewBytes(size, n.adjustment);
        n.view = static_cast<std::uint32_t>(std::min<std::uint64_t>(view, std::numeric_limits<std::uint32_t>::max()));
        n.end = address + size;
        // without push constants the adjustment bytes are in the entry's staged shader data: only the same ones fit
        if (!b.memoPushAdjust && n.adjustment != mb.adjustment) return refuse(3);
        if (b.memoPushAdjust && n.adjustment != 0 && pushOffset + program.memoryOffsetDword * 4u + mb.element >= push.size()) return refuse(3);
        const auto ref = r.ReferenceGuest(n.base, std::max<std::uint64_t>(view, address + size - n.base));
        if (!ref || ref->gpuAddress == 0) return refuse(5);
        n.ref = *ref;
        anyRef = true;
        ++rebound;
    }
    // shader data / flattened SRT elements whose words differ: re-staged with this bind's words, and (no push constants)
    // shader data with the buffers' adjustment bytes, as dataPatches writes them
    struct NewData {
        bool changed = false;
        Metal::MetalRuntime::Staging slice{};
    };
    thread_local std::vector<NewData> nd;
    nd.assign(b.memoData.size(), NewData{});
    bool anyAdjustChanged = false;
    for (std::size_t i = 0; i < b.memoBuffers.size(); ++i) anyAdjustChanged = anyAdjustChanged || (nb[i].changed && !nb[i].null && nb[i].adjustment != b.memoBuffers[i].adjustment);
    for (std::size_t i = 0; i < b.memoData.size(); ++i) {
        const auto& md = b.memoData[i];
        if (md.bindingIndex >= program.bindings.size()) return refuse(0);
        const auto& g = program.bindings[md.bindingIndex].guestDescriptor;
        if (g.size() != md.words.size()) return refuse(6);
        const bool wordsChanged = !std::equal(g.begin(), g.end(), md.words.begin());
        if (!wordsChanged && !(md.shaderData && !b.memoPushAdjust && anyAdjustChanged)) continue;
        if (md.shaderData && !b.memoPushAdjust && anyAdjustChanged) return refuse(3);  // (refused above already; kept explicit)
        auto& n = nd[i];
        n.changed = true;
        const auto bytes = g.size() * sizeof(std::uint32_t);
        n.slice = r.Stage(bytes);
        std::memcpy(n.slice.cpu, g.data(), bytes);
        if (md.shaderData && !b.memoPushAdjust) {
            for (std::size_t k = 0; k < b.memoBuffers.size(); ++k) {
                const auto& mb = b.memoBuffers[k];
                if (mb.use < 0 || mb.adjustment == 0) continue;
                const auto position = pushOffset + program.memoryOffsetDword * 4u + mb.element;
                if (position >= bytes) return refuse(6);
                n.slice.cpu[position] = static_cast<std::byte>(mb.adjustment);
            }
        }
        ++rebound;
    }
    // fresh copies of the size table and of the sets that hold a changed buffer or the size-table pointer
    std::optional<Metal::MetalRuntime::Staging> sizeTable = b.sizeTable;
    if (anyRef && b.sizeTable) {
        // the bind's size writes replayed in order with the changed buffers' new sizes: a slot two sets share keeps its last
        // writer, as in a fresh bind (rhix3: the round-2 patch refused such slots, 16760 refusals per 10 s)
        thread_local std::vector<std::uint32_t> values;
        values.resize(b.memoSizes.size());
        for (std::size_t i = 0; i < b.memoSizes.size(); ++i) values[i] = b.memoSizes[i].second;
        for (std::size_t i = 0; i < b.memoBuffers.size(); ++i)
            if (nb[i].changed && !nb[i].null) {
                const auto at = b.memoBuffers[i].sizeIndex;
                if (at < 0 || static_cast<std::size_t>(at) >= values.size()) return refuse(4);
                values[static_cast<std::size_t>(at)] = nb[i].view;
            }
        sizeTable = r.Stage(b.sizeTableBytes);
        std::memset(sizeTable->cpu, 0, b.sizeTableBytes);
        for (std::size_t i = 0; i < b.memoSizes.size(); ++i)
            if ((b.memoSizes[i].first + 1ull) * 4 <= b.sizeTableBytes) std::memcpy(sizeTable->cpu + b.memoSizes[i].first * 4ull, &values[i], 4);
    }
    out.sets.clear();
    if (asBound != nullptr) asBound->emplace(b);
    for (std::size_t si = 0; si < b.sets.size(); ++si) {
        const auto& set = b.sets[si];
        std::uint32_t sizeSlot = UINT32_MAX;
        for (const auto& entry : set.layout->entries)
            if (entry.kind == Metal::ArgumentKind::BufferSizes) { sizeSlot = entry.id * 8u; break; }
        bool restage = anyRef && sizeSlot != UINT32_MAX && sizeTable.has_value();
        for (std::size_t i = 0; i < b.memoBuffers.size() && !restage; ++i) restage = nb[i].changed && !nb[i].null && b.memoBuffers[i].set == si;
        for (std::size_t i = 0; i < b.memoData.size() && !restage; ++i) restage = nd[i].changed && b.memoData[i].set == si;
        Metal::MetalRuntime::Staging slice = set.slice;
        if (restage) {
            slice = r.Stage(std::max<std::uint64_t>(set.layout->bytes, 8));
            std::memcpy(slice.cpu, set.slice.cpu, set.layout->bytes);
            for (std::size_t i = 0; i < b.memoBuffers.size(); ++i)
                if (nb[i].changed && !nb[i].null && b.memoBuffers[i].set == si) std::memcpy(slice.cpu + b.memoBuffers[i].slotByte, &nb[i].ref.gpuAddress, 8);
            for (std::size_t i = 0; i < b.memoData.size(); ++i)
                if (nd[i].changed && b.memoData[i].set == si) std::memcpy(slice.cpu + b.memoData[i].slotByte, &nd[i].slice.gpuAddress, 8);
            if (sizeSlot != UINT32_MAX && sizeTable) std::memcpy(slice.cpu + sizeSlot, &sizeTable->gpuAddress, 8);
        }
        out.sets.push_back({slice.buffer, slice.offset, shaderc::MslAbi::ArgumentBufferIndex(set.layout->set)});
        if (asBound != nullptr) (*asBound)->sets[si].slice = slice;
    }
    if (sizeTable) out.sizeTable = Metal::RhiShadow::NativeHooks::StageBinding::Set{sizeTable->buffer, sizeTable->offset, 0};
    out.uses.assign(b.uses.begin(), b.uses.end());
    out.accesses.clear();
    for (const auto& a : b.accesses) out.accesses.push_back({a.begin, a.end, a.write});
    for (std::size_t i = 0; i < b.memoBuffers.size(); ++i) {
        const auto& mb = b.memoBuffers[i];
        const auto& n = nb[i];
        if (!n.changed || n.null) continue;
        if (mb.use >= 0 && static_cast<std::size_t>(mb.use) < out.uses.size()) out.uses[mb.use] = Metal::ResourceUse{n.ref.window, false, n.base, n.end, mb.written};
        if (mb.access >= 0 && static_cast<std::size_t>(mb.access) < out.accesses.size()) out.accesses[mb.access] = {n.base, n.end, mb.written};
        if (asBound != nullptr) {
            if (mb.use >= 0) (*asBound)->uses[mb.use] = Metal::ResourceUse{n.ref.window, false, n.base, n.end, mb.written};
            if (mb.access >= 0) (*asBound)->accesses[mb.access] = Written{n.base, n.end, mb.written};
        }
    }
    out.textureHandles.clear();
    for (const auto& t : b.textures) out.textureHandles.push_back(t.handle);
    out.stores = !b.storedImages.empty() || b.fault.has_value();
    // the adjustment bytes, as the bind writes them: every non-null buffer's that is not zero
    if (asBound != nullptr) {
        (*asBound)->sizeTable = sizeTable;
        if (b.memoPushAdjust) (*asBound)->pushWrites.clear();
    }
    for (std::size_t i = 0; i < b.memoBuffers.size() && b.memoPushAdjust; ++i) {
        const auto& mb = b.memoBuffers[i];
        if (mb.use < 0) continue;
        const std::uint8_t adjustment = nb[i].changed ? nb[i].adjustment : mb.adjustment;
        if (adjustment == 0) continue;
        const auto position = pushOffset + program.memoryOffsetDword * 4u + mb.element;
        if (position < push.size()) push[position] = static_cast<std::byte>(adjustment);
        if (asBound != nullptr) (*asBound)->pushWrites.emplace_back(position, adjustment);
    }
    return true;
}
bool BindNativeFragment(StageBindCache& cache, Metal::MetalRuntime& r, Metal::MetalTextures& textures, const ShaderRecompiler::RecompileResult& program, const Metal::ShaderReflection& reflection,
                        std::vector<std::byte>& push, std::uint32_t pushOffset, Metal::RhiShadow::NativeHooks::StageBinding& out, const std::function<void(std::uint64_t, std::uint64_t)>& waitForReads,
                        const KnownKeys& knownKeys) {
    auto& memo = cache.fsMemo;
    auto& st = memo.window;
    ++st.binds;
    const auto t0 = Metal::Telemetry::NowNs();
    const bool usable = FsMemoOn() && Metal::BindCache::ModeFromEnvironment() != Metal::BindCache::Mode::Off && !BindCacheBypass(program) && r.BatchOpen() &&
                        !(ForcedExposure() > 0.0f && IsForcedExposureShader(reflection.mslEntry));
    // the key: every descriptor word of the stage (images, samplers, buffers, shader data, flattened SRT)
    // (GX-FS-BIND-PATCH: `partial` leaves out the guest-buffer V# words and keys the map; `words` decides a whole reuse)
    thread_local std::vector<std::uint32_t> words, partial;
    words.clear();
    partial.clear();
    std::uint64_t key = 0;
    if (usable) {
        if (memo.serial != r.OpenSerial()) {  // entries hold staging of their batch only
            memo.entries.clear();
            memo.serial = r.OpenSerial();
        }
        const bool patching = FsPatchOn();
        for (const auto& b : program.bindings) {
            const std::uint32_t header[4] = {static_cast<std::uint32_t>(b.role) | static_cast<std::uint32_t>(b.kind) << 8u, b.binding, b.count, static_cast<std::uint32_t>(b.guestDescriptor.size())};
            words.insert(words.end(), header, header + 4);
            words.insert(words.end(), b.guestDescriptor.begin(), b.guestDescriptor.end());
            if (patching) {
                partial.insert(partial.end(), header, header + 4);
                if (b.role != ShaderRecompiler::DescriptorRole::GuestBuffers && b.role != ShaderRecompiler::DescriptorRole::ShaderData && b.role != ShaderRecompiler::DescriptorRole::FlattenedSrt)
                    partial.insert(partial.end(), b.guestDescriptor.begin(), b.guestDescriptor.end());
            }
        }
        key = Metal::BindCache::HashWords(patching ? partial : words) ^ (reinterpret_cast<std::uintptr_t>(&program) * 0x9e3779b97f4a7c15ull) ^ (reinterpret_cast<std::uintptr_t>(&reflection) * 0xbf58476d1ce4e5b9ull) ^ pushOffset;
        const auto found = memo.entries.find(key);
        if (found != memo.entries.end() && found->second.program == &program && found->second.reflection == &reflection && found->second.pushOffset == pushOffset &&
            (patching ? found->second.partial == partial : found->second.words == words)) {
            auto& e = found->second;
            const bool whole = found->second.words == words;
            // what a fresh bind reads, unchanged since the memoized one (else the entry is dropped and the stage binds)
            int stale = -1;
            const auto collect = GuestMemory::CollectEpoch();
            if (e.serial != r.OpenSerial()) stale = 0;
            else if (e.texEpoch != textures.Epoch()) stale = 1;
            else if (e.flip != Metal::MetalTextures::flipEpoch.load(std::memory_order_relaxed)) stale = 2;
            else if (e.mappings != r.Guest().MappingsVersion() || e.mapGeneration != r.Guest().Generation()) stale = 3;
            else if (collect == 0 || e.collect != collect) stale = 4;
            if (stale < 0)
                for (const auto w : e.bound.memoWindows)
                    if (r.Guest().Window(w) == nullptr) { stale = 5; break; }
            if (stale < 0) {
                for (const auto& img : e.bound.memoImages) {
                    const auto generation = GuestMemory::CollectWrites(img.base, static_cast<std::size_t>(img.bytes));
                    const bool same = generation == 0 ? img.generation == 0 : img.generation != 0 && GuestMemory::UnchangedSince(img.base, static_cast<std::size_t>(img.bytes), img.generation);
                    if (!same) { stale = 6; break; }
                }
            }
            if (stale < 0 && !whole) {
                // GX-FS-BIND-PATCH: the entry with this bind's buffers
                std::uint64_t rebound = 0;
                std::optional<BoundResources> asBound;
                auto pushPatched = push;
                if (PatchFsMemo(e, program, r, pushPatched, pushOffset, out, rebound, FsMemoVerify() ? &asBound : nullptr)) {
                    if (FsMemoVerify()) {
                        auto fresh = BindStage(&cache, r, textures, program, reflection, push, pushOffset, 0, waitForReads, knownKeys);
                        const auto why = VerifyBind(*asBound, fresh, pushPatched, push, program);
                        ++(why.empty() ? st.verifyOk : st.verifyBad);
                        if (!why.empty() && memo.mismatchesLogged++ < 40) std::fprintf(stderr, "[fs-bind-memo] VERIFY MISMATCH (patched) %s: %s (the fresh bind is used)\n", reflection.mslEntry.c_str(), why.c_str());
                        out = {};
                        ToStageBinding(fresh, out);
                    } else {
                        push = std::move(pushPatched);
                        for (const auto& t : e.bound.textures)
                            if (t.handle != 0) textures.NoteReused(t.handle);
                        for (const auto& w : e.sampled) Metal::MipStats().NoteSampled(w);
                    }
                    const auto ns = Metal::Telemetry::NowNs() - t0;
                    st.hitNs += ns;
                    st.patchNs += ns;
                    ++st.hits;
                    ++st.patched;
                    st.patchedBuffers += rebound;
                    return true;
                }
                ++st.patchRefused;
                ++st.patchWhy[static_cast<std::size_t>(std::clamp(t_fsPatchWhy, 0, 6))];
                out = {};
                stale = 7;  // (not stale: this bind cannot reuse it; a fresh bind replaces the entry)
            }
            if (stale < 0) {
                if (FsMemoVerify()) {
                    // the same stage bound fresh (memo bypassed) from the same push block, compared with the reuse applied
                    // to a copy of it; the fresh bind is used (it notes its textures and sampled T#s itself)
                    auto pushMemo = push;
                    for (const auto& [position, value] : e.bound.pushWrites)
                        if (position < pushMemo.size()) pushMemo[position] = static_cast<std::byte>(value);
                    auto fresh = BindStage(&cache, r, textures, program, reflection, push, pushOffset, 0, waitForReads, knownKeys);
                    const auto why = VerifyBind(e.bound, fresh, pushMemo, push, program);
                    if (why.empty()) {
                        ++st.verifyOk;
                    } else {
                        ++st.verifyBad;
                        if (memo.mismatchesLogged++ < 40) std::fprintf(stderr, "[fs-bind-memo] VERIFY MISMATCH %s: %s (the fresh bind is used)\n", reflection.mslEntry.c_str(), why.c_str());
                    }
                    ToStageBinding(fresh, out);
                    memo.entries.erase(found);
                    st.hitNs += Metal::Telemetry::NowNs() - t0;
                    ++st.hits;
                    return true;
                }
                for (const auto& [position, value] : e.bound.pushWrites)
                    if (position < push.size()) push[position] = static_cast<std::byte>(value);
                for (const auto& t : e.bound.textures)
                    if (t.handle != 0) textures.NoteReused(t.handle);
                for (const auto& w : e.sampled) Metal::MipStats().NoteSampled(w);
                ToStageBinding(e.bound, out);
                st.hitNs += Metal::Telemetry::NowNs() - t0;
                ++st.hits;
                return true;
            }
            if (stale < 7) ++st.stale[static_cast<std::size_t>(stale)];
            memo.entries.erase(found);
        } else {
            ++st.missNew;
        }
    }
    // (window + total: the 10 s report folds the window into the total while BindStage runs)
    const auto bindCacheMisses = [&cache] { return cache.window.missNew + cache.window.missDcc + cache.total.missNew + cache.total.missDcc; };
    const auto bindCacheMissesBefore = bindCacheMisses();
    forceExposureDraw = ForcedExposure() > 0.0f && IsForcedExposureShader(reflection.mslEntry);
    auto bound = BindStage(&cache, r, textures, program, reflection, push, pushOffset, 0, waitForReads, knownKeys, usable);
    forceExposureDraw = false;
    ToStageBinding(bound, out);
    if (usable) {
        if (bound.memoable && memo.entries.size() < 1024) {
            FsBindMemoEntry e;
            e.program = &program;
            e.reflection = &reflection;
            e.pushOffset = pushOffset;
            e.words = words;
            e.partial = partial;
            e.serial = r.OpenSerial();
            e.texEpoch = textures.Epoch();
            e.flip = Metal::MetalTextures::flipEpoch.load(std::memory_order_relaxed);
            e.mappings = r.Guest().MappingsVersion();
            e.mapGeneration = r.Guest().Generation();
            e.collect = GuestMemory::CollectEpoch();
            SampledTsharps(program, reflection, e.sampled);
            e.bound = std::move(bound);
            if (e.collect != 0 && r.BatchOpen() && e.serial == memo.serial) memo.entries[key] = std::move(e);
        } else if (!bound.memoable) {
            ++st.notMemoable;
            for (std::size_t b = 0; b < st.notMemoableWhy.size(); ++b)
                if ((bound.notMemoable >> b) & 1u) ++st.notMemoableWhy[b];
        }
    }
    const auto ns = Metal::Telemetry::NowNs() - t0;
    st.missNs += ns;
    ++st.misses;
    if (bindCacheMisses() != bindCacheMissesBefore) {
        ++st.missBindCacheMisses;
        st.missBindCacheMissNs += ns;
    }
    return true;
}
}

struct VulkanDevice::State {
    StageBindCache bindCache;  // GX-BIND-CACHE: draw and dispatch stage binds (under the GPU mutex, as every bind)
    MetaAccessTracker accesses;  // GX-DRAW-META-CACHE: an AccessTracker that also knows pending uniform fills
    // Guest images (GX-TEXTURES): host textures over guest surfaces; created with the runtime.
    std::unique_ptr<Metal::MetalTextures> textures;
    // A recorded GPU store over [begin, end): copies of those guest bytes re-detile at their next use.
    void noteGpuWrite(std::uint64_t begin, std::uint64_t end) {
        if (textures) textures->NoteGuestWrite(begin, end);
    }
    void prepareGpuWrite(std::uint64_t begin, std::uint64_t end) {
        if (textures) textures->PrepareGuestWrite(begin, end);
    }
    Metal::GuestRangeIdentities guestRanges;
    bool compileOnly = false;
    std::size_t flipInFlight = 1;
    // GX-VIDEOOUT-FLIP (3): the device's own copy of VideoOut's window (AttachWindow passes a temporary) and
    // the layer drawable size the driver owns.
    std::optional<PresentationWindow> window;
    Metal::LayerDrawableSize drawable;
    std::uint64_t lastTrimSerial = 0;
    // GX-OCCLUSION-REAL: query brackets and the image ring of the runtime's visibility buffer (null: synthesized counts).
    std::unique_ptr<Metal::OcclusionQueries> occlusion;
    std::chrono::steady_clock::time_point occlusionReport{};
    // APS5_OCCLUSION_TRACE: the first counted draw of each traced bracket, by image offset; traced budget of the window.
    std::unordered_map<std::uint64_t, std::string> occlusionTrace;
    std::uint64_t occlusionTraced = 0, occlusionTraceBudget = 256;
    // APS5_OCCLUSION_TRACE: depth guest address -> host handle of the last pass that could store depth there (the scene depth
    // a box should be tested against).
    std::unordered_map<std::uint64_t, std::uint64_t> depthWriter;
};

namespace {
// GX-VIDEOOUT-FLIP (3): VideoOut drives the driver from its presenter thread, never AppKit's main thread.
bool OnMainThread() { return pthread_main_np() != 0; }
}

// GX-RT-RESIDENT: the runtime's GuestArena host-write hook (runtime/prx/libc/src/GuestArena.cpp). A runtime archive
// built before it has no such symbol: this weak default answers "not installed", and resident render targets then
// stay eager (a syscall writing into a guarded page would fail with EFAULT instead of faulting).
// (Declared here: the device build sees AnyPS5's GuestArena.hpp, the runtime declares it in its own.)
namespace GuestArena {
extern "C" __attribute__((weak)) bool GuestArenaSetHostAccessHook_nid_postfix(void (*)(void* pointer, std::size_t bytes)) { return false; }
// GX-HOSTWRITE-PIN: the end of the host write (GuestArenaEndHostWrite). A runtime archive without it answers "not
// installed": the range is then not pinned for the copyout (the behaviour of 1127cd6).
extern "C" __attribute__((weak)) bool GuestArenaSetHostAccessEndHook_nid_postfix(void (*)(void* pointer, std::size_t bytes)) { return false; }
}

namespace {
// GX-HOSTWRITE-PIN (MetalReadGuard.hpp Pin). APS5_NO_HOSTWRITE_PIN=1: the host-write hook resolves without pinning.
bool HostWritePinOn() {
    static const bool on = [] { const char* v = std::getenv("APS5_NO_HOSTWRITE_PIN"); return v == nullptr || v[0] != '1'; }();
    return on;
}
// GX-HOOK-PAGES: a guard holds whole pages, so a CPU access to bytes of a page that only SHARES a page with a guarded
// target (not its bytes) faults (driver: under the device lock, falls back to peek/break) or fails (syscall copyout:
// EFAULT) all the same; the hooks resolve every target on the touched pages, not only those overlapping the bytes.
// APS5_RT_HOOK_EXACT_RANGE=1: byte ranges as before.
std::pair<std::uint64_t, std::uint64_t> HookRange(std::uint64_t begin, std::uint64_t end) {
    static const bool exact = [] { const char* v = std::getenv("APS5_RT_HOOK_EXACT_RANGE"); return v != nullptr && v[0] == '1'; }();
    if (exact) return {begin, end};
    const auto page = static_cast<std::uint64_t>(Metal::ReadGuard::Get().PageBytes());
    return {begin & ~(page - 1), (end + page - 1) & ~(page - 1)};
}
}

struct VulkanDeviceResidentHooks {
    static inline std::atomic<VulkanDevice*> active{nullptr};

    // Caller holds GpuMutex. Writes back (or discards) every guarded target over [begin, end), waits for that batch and
    // releases the guards, so the CPU access that follows sees the written-back bytes, or overwrites them.
    static void resolveLocked(VulkanDevice* d, std::uint64_t begin, std::uint64_t end, Metal::RtFlush cause) {
        auto& textures = *d->state->textures;
        const auto serial = textures.ResolveCpuAccess(begin, end, cause);
        if (serial == 0 || !textures.GuardsOn()) return;  // verify without guards: counted only
        auto& r = d->rt();
        Require(r.Wait(serial), "Metal device error while writing back a resident render target for a CPU access: " + r.DeviceError());
        d->state->accesses.Retire(r.CompletedSerial());
        textures.Completed(r.CompletedSerial());
    }
    static void resolve(VulkanDevice* d, std::uint64_t begin, std::uint64_t end, Metal::RtFlush cause) {
        NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
        try {
            d->reap();
            resolveLocked(d, begin, end, cause);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[rt-resident] resolving a CPU access to [0x%llx, 0x%llx) failed: %s\n", static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), e.what());
        }
        pool->release();
    }
    // Exception thread: a CPU access faulted on a guarded page.
    static void fault(void* context, const Metal::ReadGuard::Fault& f) {
        auto* d = static_cast<VulkanDevice*>(context);
        if (f.thread != 0 && GuestMemory::GpuMutexOwnerPort() == f.thread) {
            // The faulting thread holds the device lock: nothing can be recorded for it. It is suspended, so the device
            // state it owns is frozen: if the bytes only wait for a write-back already submitted, wait for that batch
            // (no lock needed) and lift those guards; anything else falls back in the guard (peek / break).
            if (active.load(std::memory_order_acquire) != d) return;
            const auto page = Metal::ReadGuard::Get().PageBytes();
            const auto at = static_cast<std::uint64_t>(f.address) & ~static_cast<std::uint64_t>(page - 1);
            if (const auto pending = d->state->textures->SubmittedRelease(at, at + page)) {
                if (d->runtime->WaitSignaled(pending->first))
                    for (const auto owner : pending->second) Metal::ReadGuard::Get().Lift(owner);
            }
            return;
        }
        auto& mutex = GuestMemory::GpuMutex();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(Metal::ReadGuard::LockTimeoutMs());
        while (!mutex.try_lock()) {
            if (std::chrono::steady_clock::now() > deadline) {
                static std::atomic<unsigned> logged{0};
                if (logged.fetch_add(1) < 16) std::fprintf(stderr, "[rt-resident] fault at 0x%llx (pc 0x%llx): device lock not free within %u ms, page falls back\n", static_cast<unsigned long long>(f.address), static_cast<unsigned long long>(f.pc), Metal::ReadGuard::LockTimeoutMs());
                return;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        std::unique_lock<GuestMemory::GpuMutexType> lock(mutex, std::adopt_lock);
        if (active.load(std::memory_order_acquire) != d) return;
        const auto page = Metal::ReadGuard::Get().PageBytes();
        const auto at = static_cast<std::uint64_t>(f.address) & ~static_cast<std::uint64_t>(page - 1);
        resolve(d, at, at + page, Metal::RtFlush::Fault);
    }
    // GuestMemory Read / Write / EqualsCommitted / WriteChanged (flush hook) and ReadCommittedUnsynced (read guard).
    static void guestMemory(std::uint64_t address, std::size_t bytes) {
        auto* d = active.load(std::memory_order_acquire);
        if (d == nullptr || bytes == 0 || !Metal::ReadGuard::Get().AnyGuarded(static_cast<std::uintptr_t>(address), static_cast<std::uintptr_t>(address + bytes))) return;
        std::lock_guard lock(GuestMemory::GpuMutex());
        if (active.load(std::memory_order_acquire) != d) return;
        const auto [begin, end] = HookRange(address, address + bytes);  // GX-HOOK-PAGES
        resolve(d, begin, end, Metal::RtFlush::CpuAccess);
    }
    // GuestArena::HostWrite: a syscall is about to write a guest buffer (a kernel copyout raises no fault).
    // GX-HOSTWRITE-PIN: the range is pinned FIRST (no guard can be armed over its pages from here until the end hook),
    // then every guard already over its pages is resolved: a guard the CP arms concurrently either precedes the pin (seen
    // by AnyGuarded below, both under the guard's lock) or is refused. Before, the device lock was dropped before the
    // copyout, and a Submit parking a target on a shared page re-armed a guard under it (EFAULT).
    // Deadlock review (Opus, 2026-10-24): the blocking GpuMutex is kept. The callers (File/Stdio/Aio/Apr/Socket/
    // DescriptorControl) hold no runtime lock at the HostWrite, the command processor takes no guest or runtime lock
    // those threads hold while it holds GpuMutex (its waits poll without it), and GpuMutex is recursive.
    static void hostWrite(void* pointer, std::size_t bytes) {
        const auto address = reinterpret_cast<std::uint64_t>(pointer);
        auto* d = active.load(std::memory_order_acquire);
        if (d == nullptr) return;
        if (pinning.load(std::memory_order_acquire)) Metal::ReadGuard::Get().Pin(static_cast<std::uintptr_t>(address), static_cast<std::uintptr_t>(address + bytes));
        if (!Metal::ReadGuard::Get().AnyGuarded(static_cast<std::uintptr_t>(address), static_cast<std::uintptr_t>(address + bytes))) return;
        std::lock_guard lock(GuestMemory::GpuMutex());
        if (active.load(std::memory_order_acquire) != d) return;
        const auto [begin, end] = HookRange(address, address + bytes);  // GX-HOOK-PAGES
        resolve(d, begin, end, Metal::RtFlush::HostWrite);
    }
    static void hostWriteEnd(void* pointer, std::size_t bytes) {
        const auto address = reinterpret_cast<std::uintptr_t>(pointer);
        Metal::ReadGuard::Get().Unpin(address, address + bytes);  // no-op when Begin did not pin it
    }
    static inline std::atomic<bool> pinning{false};  // the runtime calls hostWriteEnd (GX-HOSTWRITE-PIN)
    static bool query(std::uintptr_t address, std::uintptr_t limit, bool* readable, bool* writable, std::uintptr_t* runEnd) {
        return Metal::ReadGuard::Get().LogicalProtection(address, limit, readable, writable, runEnd);
    }
    static void forget(std::uintptr_t address, std::size_t bytes) { Metal::ReadGuard::Get().Invalidate(address, address + bytes); }

    static void install(VulkanDevice* d) {
        active.store(d, std::memory_order_release);
        Metal::ReadGuard::Get().SetResolver(&fault, d);
        GuestMemory::SetFlushHook(&guestMemory);
        GuestMemory::SetReadGuard(&guestMemory);
        GuestMemory::SetGuardQueryHook(&query);
        GuestMemory::SetForgetHook(&forget);
    }
    static void uninstall(VulkanDevice* d) {
        if (active.load(std::memory_order_acquire) != d) return;
        GuestArena::GuestArenaSetHostAccessHook_nid_postfix(nullptr);
        GuestArena::GuestArenaSetHostAccessEndHook_nid_postfix(nullptr);
        pinning.store(false, std::memory_order_release);
        Metal::ReadGuard::Get().ClearPins();
        GuestMemory::SetFlushHook(nullptr);
        GuestMemory::SetReadGuard(nullptr);
        GuestMemory::SetForgetHook(nullptr);
        Metal::ReadGuard::Get().SetResolver(nullptr, nullptr);
        active.store(nullptr, std::memory_order_release);
        // The guard query stays: pages still guarded until ReleaseAllGuards must keep reading as accessible.
    }
};

VulkanDevice::VulkanDevice(const PresentationWindow* w) : VulkanDevice(w, false) {}
VulkanDevice::VulkanDevice(CompileOnly) : VulkanDevice(nullptr, true) {}

VulkanDevice::VulkanDevice(const PresentationWindow* w, bool compileOnly) : state(std::make_unique<State>()), serial(nextSerial.fetch_add(1)) {
    state->compileOnly = compileOnly;
    if (!compileOnly) Metal::Telemetry::Init();
    if (w != nullptr) {
        // Window contract (item GX-VIDEOOUT-FLIP / GX-PRESENT-WINDOW): validated and copied before anything else.
        state->window = Metal::AdoptPresentationWindow(*w, OnMainThread());
        window = &*state->window;
    }
    state->flipInFlight = FlipInFlight();
    // A compile-only device answers Target()/limits for the shader tools without a GPU.
    if (compileOnly) return;
    runtime = std::make_unique<Metal::MetalRuntime>(KernelLibraryPath(), ShaderManifestPath());
    if (!OcclusionCountsSynthesized()) {
        // GX-OCCLUSION-REAL: 4096 query images (1 MiB); a frame of the menu / gameplay holds ~100-530 queries.
        state->occlusion = std::make_unique<Metal::OcclusionQueries>(Metal::OcclusionMaxCounters);
        runtime->EnableVisibilityResults(state->occlusion->BufferBytes());
    }
    // Texture-cache bucket of the 16 GB plan (METAL_DESIGN §3.4); render targets (GX-DRAW) shrink it.
    const auto& facts = runtime->Facts();
    // The cache validates by AnyPS5's write tracker; its own GPU stores (render-target write-backs, GX-RT-HOST)
    // are noted like every other recorded store: CPU visibility, labels, tracker stamp.
    Metal::MetalTextures::GuestTracker tracker;
    tracker.collect = [](std::uint64_t address, std::uint64_t bytes) { return GuestMemory::CollectWrites(address, static_cast<std::size_t>(bytes)); };
    tracker.unchangedSince = [](std::uint64_t address, std::uint64_t bytes, std::uint64_t generation) { return GuestMemory::UnchangedSince(address, static_cast<std::size_t>(bytes), generation); };
    tracker.noteWrite = [s = state.get(), r = runtime.get()](std::uint64_t begin, std::uint64_t end) {
        s->accesses.Note(r->OpenSerial(), begin, end, true);
        r->Labels().NoteWrite(begin, end - begin);
        return GuestMemory::MarkWritten(begin, static_cast<std::size_t>(end - begin));
    };
    state->textures = std::make_unique<Metal::MetalTextures>(*runtime, Metal::PlanBudget(facts.physicalMemory, facts.recommendedMaxWorkingSetSize, 0).textureCache, std::move(tracker));
    // GX-RT-RESIDENT: guards need the exception server and the runtime's host-write hook (else: eager write-backs).
    // APS5_RT_RESIDENT_NO_HOSTWRITE_HOOK=1 accepts a runtime without the hook (a syscall into a guarded page fails).
    if (state->textures->Mode() == Metal::RtMode::Verify) {
        state->textures->ConfigureGuards(false);  // shadow bookkeeping only: no exception server, no guard, no hook
    } else if (state->textures->Mode() == Metal::RtMode::Resident) {
        bool usable = Metal::ReadGuard::Get().Start();
        if (usable) usable = GuestArena::GuestArenaSetHostAccessHook_nid_postfix(&VulkanDeviceResidentHooks::hostWrite) || std::getenv("APS5_RT_RESIDENT_NO_HOSTWRITE_HOOK") != nullptr;
        state->textures->ConfigureGuards(usable);
        if (state->textures->GuardsOn()) {
            VulkanDeviceResidentHooks::install(this);
            // GX-HOSTWRITE-PIN: the end hook (a runtime archive older than it keeps the unpinned host write, logged).
            const bool pin = HostWritePinOn() && GuestArena::GuestArenaSetHostAccessEndHook_nid_postfix(&VulkanDeviceResidentHooks::hostWriteEnd);
            VulkanDeviceResidentHooks::pinning.store(pin, std::memory_order_release);
            std::fprintf(stderr, "[rt-resident] GX-HOSTWRITE-PIN %s, GX-HOOK-PAGES %s\n",
                         pin ? "on (host writes keep their pages unguarded until they end)" : HostWritePinOn() ? "OFF: the runtime archive has no GuestArenaSetHostAccessEndHook (rebuild GuestArena.o)" : "off (APS5_NO_HOSTWRITE_PIN=1)",
                         [] { const char* v = std::getenv("APS5_RT_HOOK_EXACT_RANGE"); return v != nullptr && v[0] == '1'; }() ? "off (APS5_RT_HOOK_EXACT_RANGE=1)" : "on");
        } else {
            GuestArena::GuestArenaSetHostAccessHook_nid_postfix(nullptr);
        }
    }
    if (window != nullptr) {
        // `context` is the view's CAMetalLayer (the host made it on the main thread and keeps frame and
        // contentsScale); the presenter sets its device, pixel format and, from here on, its drawable size,
        // read from getDrawableSize (pixels, any thread; 0x0 while minimised leaves the layer's own size).
        presenter = std::make_unique<Metal::MetalPresenter>(*runtime, static_cast<CA::MetalLayer*>(window->context), state->flipInFlight);
        std::uint32_t width = 0, height = 0;
        window->getDrawableSize(window->context, &width, &height);
        if (const auto size = state->drawable.Update(width, height)) presenter->Resize(size->first, size->second);
    }
}

VulkanDevice::~VulkanDevice() {
    if (runtime && state->textures && state->textures->Mode() != Metal::RtMode::Eager) {
        // GX-RT-RESIDENT: guest memory takes the resident results before the textures go; then every guard is lifted.
        std::lock_guard lock(GuestMemory::GpuMutex());
        VulkanDeviceResidentHooks::uninstall(this);
        if (state->textures->Mode() == Metal::RtMode::Resident) state->textures->FlushTargets();
    }
    if (runtime) {
        if (presenter) presenter->Retire(0);
        if (runtime->BatchOpen()) runtime->Submit();
        if (runtime->LastSubmittedSerial() != 0) runtime->Wait(runtime->LastSubmittedSerial());
        if (state->textures) state->textures->Completed(runtime->CompletedSerial());
    }
    if (runtime) {
        // The host depth attachments go with the device: HTILE records that relied on them become unknown.
        std::lock_guard lock(Metal::DepthClearsMutex());
        Metal::DepthClears().Invalidate();
    }
    state->textures.reset();  // releases host textures through the runtime: before it
    presenter.reset();
    runtime.reset();
}

Metal::MetalRuntime& VulkanDevice::rt() const {
    Require(runtime != nullptr, "this member needs a Metal device; the device was created CompileOnly");
    return *runtime;
}

ComputePipelineReplayResult VulkanDevice::ReplayComputePipeline(const ComputePipelineCapture&, std::span<const std::byte>) {
    // A Vulkan pipeline-cache benchmark tool; Metal pipelines come from the AOT metallib.
    MetalUnported("ReplayComputePipeline", "GX-REPLAY");
}

std::string VulkanDevice::DeviceName() const {
    return runtime ? runtime->Facts().name : std::string("Apple GPU (compile-only)");
}

std::string VulkanDevice::DriverInfo() const {
    auto* version = NS::ProcessInfo::processInfo()->operatingSystemVersionString();
    return std::string("Metal, ") + (version != nullptr ? version->utf8String() : "macOS");
}

bool VulkanDevice::CalibrateClock(double&, std::chrono::steady_clock::time_point&) const {
    // Only used by GPU-time profiling (APS5_PROFILE_DRAW); the MTLDevice sampleTimestamps CPU time base
    // is to be confirmed on the Mac (item GX-GPU-CLOCK). VulkanDevice answers false the same way when
    // calibrated timestamps are unavailable.
    return false;
}

ShaderRecompiler::SpirvTarget VulkanDevice::Target() const { return Metal::MetalSpirvTarget(); }
ShaderRecompiler::SpirvTarget VulkanDevice::ComputeTarget(std::uint32_t waveSize) const { return Metal::MetalComputeSpirvTarget(waveSize); }
std::optional<ShaderRecompiler::GeometryStageLimits> VulkanDevice::GeometryLimits() const { return std::nullopt; }  // no geometry stage

const std::uint32_t* VulkanDevice::WorkGroupCountLimit() const {
    static constexpr auto limits = Metal::MetalShaderLimits::MaxThreadgroupsPerGrid;
    return limits.data();
}

std::uint32_t VulkanDevice::VendorId() const { return 0x106bu; }  // Apple's PCI vendor id

VkDevice VulkanDevice::Device() const {
    // Identity only (a Recipe names the device it was built on): there is no Vulkan device on this
    // build and the handle is never passed to Vulkan.
    return reinterpret_cast<VkDevice>(const_cast<VulkanDevice*>(this));
}

namespace {
// The GPU mappings are read from the runtime's registry, under the GPU mutex, whenever its generation
// moved (review G-1; GuestRangeIdentities explains why ImportGuestMemory's argument cannot be used).
// Called from reap(), which every recording entry point runs first, and before label decisions.
void SyncGuestMappings(Metal::MetalRuntime& r, Metal::GuestRangeIdentities& identities) {
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    if (generation == r.Guest().Generation()) return;
    // Generation first, lease second: a mutation racing this read leaves the stored generation behind
    // the registry, so the next call reads again.
    const auto lease = GuestAllocations::GuestAllocationsAcquire_nid_postfix();
    const auto ranges = identities.Collect(lease);
    const auto diff = r.UpdateGuestMappings(ranges, generation);
    for (const auto& refused : diff.refused) std::fprintf(stderr, "[metal] guest range not GPU mappable: %s\n", refused.c_str());
}

void StopAutoCrossOnDisplay() {
    static std::atomic<bool> stopped{false};
    if (stopped.load(std::memory_order_acquire) || std::getenv("APS5_AUTO_CROSS_STOP_ON_DISPLAY") == nullptr) return;
    const char* path = std::getenv("APS5_AUTO_CROSS_STOP_FILE");
    if (path == nullptr || *path == '\0') return;
    if (std::FILE* file = std::fopen(path, "w")) {
        std::fclose(file);
        stopped.store(true, std::memory_order_release);
    }
}
}

void VulkanDevice::reap() {
    auto& r = rt();
    SyncGuestMappings(r, state->guestRanges);
    r.Reap();
    const auto completed = r.CompletedSerial();
    state->accesses.Retire(completed);
    if (state->textures && state->textures->Mode() != Metal::RtMode::Eager) {
        state->textures->Completed(completed);
        // One [rt-resident] counter line per 10 s.
        static std::atomic<std::int64_t> lastReport{0};
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        auto last = lastReport.load();
        if (last == 0) lastReport.compare_exchange_strong(last, now);
        else if (now - last >= 10000 && lastReport.compare_exchange_strong(last, now)) std::fprintf(stderr, "%s\n", state->textures->CounterLine().c_str());
    }
    if (state->textures && completed != state->lastTrimSerial) {
        state->textures->Trim();
        state->lastTrimSerial = completed;
    }
}

bool VulkanDevice::idle() const {
    auto& r = rt();
    return !r.BatchOpen() && r.CompletedSerial() >= r.LastSubmittedSerial();
}

void VulkanDevice::waitForAccess(std::uint64_t address, std::uint64_t bytes, bool reads) {
    auto& r = rt();
    if (!reads && state->textures != nullptr && ([] { static const bool set = std::getenv("APS5_DEFER_TARGET_WRITEBACKS") != nullptr; return set; }()) &&
        state->textures->PrepareGuestRead(address, bytes) && r.BatchOpen()) {
        const auto serial = r.Submit();
        Require(r.Wait(serial), "Metal device error while making a deferred target readable: " + r.DeviceError());
    }
    // GX-RT-RESIDENT: the CPU reads or stores these bytes next: guarded targets over them are written back (or
    // discarded) and waited for first, whichever direction (a store must land after the retile, never before).
    if (state->textures != nullptr && state->textures->Mode() != Metal::RtMode::Eager && state->textures->Guarded(address, address + bytes))
        VulkanDeviceResidentHooks::resolveLocked(this, address, address + bytes, Metal::RtFlush::CpuAccess);
    const auto newest = state->accesses.NewestAccess(address, address + bytes, reads);
    if (!newest || *newest <= r.CompletedSerial()) return;
    if (([] { static const bool set = std::getenv("APS5_TRACE_ACCESS_WAITS") != nullptr; return set; }())) {
        static std::atomic<std::uint64_t> traces{0};
        const auto n = traces.fetch_add(1, std::memory_order_relaxed);
        if (n < 100 || n % 1000 == 0) {
            const auto w = state->accesses.NewestWriteRange(address, address + bytes);
            std::fprintf(stderr, "[access-wait] #%llu addr=0x%llx bytes=%llu reads=%d serial=%llu completed=%llu open=%llu write=0x%llx+%llu\n",
                         static_cast<unsigned long long>(n), static_cast<unsigned long long>(address),
                         static_cast<unsigned long long>(bytes), reads ? 1 : 0,
                         static_cast<unsigned long long>(*newest), static_cast<unsigned long long>(r.CompletedSerial()),
                         static_cast<unsigned long long>(r.OpenSerial()), static_cast<unsigned long long>(w.first), static_cast<unsigned long long>(w.second - w.first));
        }
    }
    Require(r.Wait(*newest), "Metal device error while waiting for guest memory: " + r.DeviceError());
    state->accesses.Retire(r.CompletedSerial());
}

void VulkanDevice::WaitIdle() {
    if (!runtime) return;
    if (state->textures != nullptr && (([] { static const bool set = std::getenv("APS5_DEFER_TARGET_WRITEBACKS") != nullptr; return set; }()) || state->textures->Mode() == Metal::RtMode::Resident))
        state->textures->FlushTargets();  // GX-RT-RESIDENT: an idle device leaves guest memory current (as eager)
    RetirePresents(0);
    const Metal::BatchEndScope why(Metal::BatchEnd::Idle);  // GX-BATCH-WHY
    if (runtime->BatchOpen()) runtime->Submit();
    if (const auto last = runtime->LastSubmittedSerial(); last != 0) Require(runtime->Wait(last), "Metal device error: " + runtime->DeviceError());
    state->accesses.Retire(runtime->CompletedSerial());
    if (state->textures != nullptr) state->textures->Completed(runtime->CompletedSerial());
}

void VulkanDevice::PrepareForReplacement() { WaitIdle(); }

bool VulkanDevice::ImportGuestMemory(const GuestAllocations::Mapped&, std::uint64_t, bool) {
    // Review G-1: the observer passes only the ranges one mutation just GPU-mapped (never the whole set,
    // never an unmap) and may run on a helper thread without the GPU mutex (adoptDevice = false). Nothing
    // is touched here: the next recording entry point reads the whole registry under the mutex
    // (SyncGuestMappings in reap()). Zero copy needs no import work at map time, so this always succeeds.
    return true;
}

void VulkanDevice::SubmitRecorded(bool reapFirst) {
    if (!runtime) return;
    if (reapFirst) reap();
    const Metal::BatchEndScope why(Metal::BatchEnd::UntaggedSubmitRecorded);  // GX-BATCH-WHY: a tagged caller's reason wins
    if (runtime->BatchOpen()) runtime->Submit();
}

void VulkanDevice::StoreIdleResults(bool) {
    // Metal storage images write guest memory in place (zero copy): no results wait for an idle store.
}

bool VulkanDevice::CanWaitUnlocked() const { return runtime != nullptr; }  // MTLSharedEvent: always

std::uint64_t VulkanDevice::SubmitAndEpoch() {
    if (!runtime) return 0;
    reap();
    if (runtime->BatchOpen()) return runtime->Submit();
    const auto last = runtime->LastSubmittedSerial();
    return last > runtime->CompletedSerial() ? last : 0;
}

void VulkanDevice::WaitRecorded(std::uint64_t s) {
    if (!runtime || s == 0) return;
    Require(runtime->WaitSignaled(s), "Metal device error: " + runtime->DeviceError());
}

void VulkanDevice::ReapRecorded(std::uint64_t s) {
    if (!runtime) return;
    if (s != 0 && s > runtime->CompletedSerial()) Require(runtime->Wait(s), "Metal device error: " + runtime->DeviceError());
    reap();
}

void VulkanDevice::ReapRecorded() {
    if (runtime) reap();
}

int VulkanDevice::WriteLabelOnGpu(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, bool reapFirst) {
    if (!runtime || bytes.empty() || bytes.size() > 65536 || address % 4 != 0 || bytes.size() % 4 != 0) return 4;
    // Reap only on the graphics worker (VulkanDevice: a compute worker must never run completions).
    static const bool reapAllQueues = std::getenv("APS5_LABEL_REAP_ALL_QUEUES") != nullptr;
    if (reapFirst && (queue == 0 || reapAllQueues)) reap();
    else SyncGuestMappings(*runtime, state->guestRanges);  // IsGpuMapped below needs the current registry
    static const bool drain = std::getenv("APS5_DRAIN_COMPLETION_LABELS") != nullptr;
    Metal::LabelWriteFacts facts{true, bytes.size(), address, idle(), runtime->Guest().IsGpuMapped(address, bytes.size()),
                                 false /* zero copy: no copied write-backs */, drain};
    const int decision = Metal::DecideLabelWrite(facts);
    if (decision != 0) return decision;
    // GX-RT-RESIDENT: a parked target over the label's bytes is retiled before the label lands, never after it.
    if (state->textures) state->textures->PrepareGpuStore(address, address + bytes.size(), false);
    if (!runtime->StoreLabel(address, bytes)) return 3;
    runtime->Labels().NoteLabel(address, bytes, stamp, queue, runtime->OpenSerial());
    state->accesses.Note(runtime->OpenSerial(), address, address + bytes.size(), true);
    // GPU stores bypass the page write watch: stamp them at record time (VulkanDevice does the same), so
    // every generation-validated copy of these bytes (texture cache, driver caches) sees the store.
    GuestMemory::MarkWritten(address, bytes.size());
    state->noteGpuWrite(address, address + bytes.size());
    static const bool submitNow = std::getenv("APS5_LABEL_SUBMIT_NOW") != nullptr && std::strcmp(std::getenv("APS5_LABEL_SUBMIT_NOW"), "1") == 0;
    if (submitNow) runtime->Submit();
    return 0;
}

bool VulkanDevice::AfterRecordedWork(std::function<void()> action, bool reapFirst) {
    if (!runtime) return false;
    if (reapFirst) reap();
    if (idle()) return false;  // nothing recorded: the caller runs it now
    const bool open = runtime->BatchOpen();
    runtime->AfterBatch(std::move(action));
    // Behind work already in flight only: an empty batch carries the action; submit it so it completes.
    if (!open) {
        const Metal::BatchEndScope why(Metal::BatchEnd::Carrier);  // GX-BATCH-WHY
        runtime->Submit();
    }
    return true;
}

std::optional<Graphics::Recorder::LabelHit> VulkanDevice::PendingLabel(std::uint64_t address, std::size_t bytes, std::uint64_t afterStamp, Graphics::Recorder::LabelRefusal* refusal) const {
    if (!runtime) return std::nullopt;
    Metal::LabelRefusal why = Metal::LabelRefusal::None;
    const auto hit = runtime->Labels().Lookup(address, bytes, afterStamp, std::numeric_limits<std::uint32_t>::max(), &why);
    if (refusal != nullptr) *refusal = static_cast<Graphics::Recorder::LabelRefusal>(why);  // same enumerators (LabelTable.hpp)
    if (!hit) return std::nullopt;
    return Graphics::Recorder::LabelHit{hit->value, hit->queue, hit->stamp, hit->late, hit->generation};
}

bool VulkanDevice::OpenWriteOverlaps(std::uint64_t address, std::size_t bytes) const {
    return runtime && runtime->BatchOpen() && state->accesses.BatchWrites(runtime->OpenSerial(), address, address + bytes);
}

bool VulkanDevice::RecordedWritesSettled(std::uint64_t address, std::size_t bytes) const {
    if (!runtime) return true;
    const auto newest = state->accesses.NewestAccess(address, address + bytes, false);
    return !newest || *newest <= runtime->CompletedSerial();
}

bool VulkanDevice::StoresPendingOver(std::uint64_t address, std::size_t bytes) const {
    // Completion-time CPU stores are only deferred labels on this build; GPU-recorded labels count too
    // (conservative: a caller then waits instead of reading early).
    return runtime && runtime->Labels().PendingLabelIn(address, bytes);
}

bool VulkanDevice::FillBuffer(std::uint64_t address, std::size_t bytes, std::span<const std::uint32_t, 4> pattern) {
    if (!runtime || bytes == 0 || bytes % 16 != 0 || address % 16 != 0) return false;
    reap();
    if (!runtime->Guest().IsGpuMapped(address, bytes)) return false;
    // GX-RT-RESIDENT: parked targets the fill covers whole are discarded, partly covered ones retiled first.
    if (state->textures) state->textures->PrepareGpuStore(address, address + bytes, true);
    state->prepareGpuWrite(address, address + bytes);
    static const bool fillSync = std::getenv("APS5_FILL_SYNC") != nullptr && std::strcmp(std::getenv("APS5_FILL_SYNC"), "1") == 0;
    if (fillSync) waitForAccess(address, bytes, false);
    if (!runtime->Fill(address, bytes, pattern)) return false;
    if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active()) {
        char text[160];
        std::snprintf(text, sizeof text, "fill 0x%llx bytes %llu pattern %08x %08x %08x %08x", static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), pattern[0], pattern[1], pattern[2], pattern[3]);
        dump->Note(text);
    }
    state->accesses.Note(runtime->OpenSerial(), address, address + bytes, true);
    state->accesses.NoteFill(runtime->OpenSerial(), address, address + bytes, pattern);
    GuestMemory::MarkWritten(address, bytes);
    state->noteGpuWrite(address, address + bytes);
    return true;
}

namespace {
// GX-OCCLUSION-REAL: one [occlusion] line per 10 s.
bool ReportOcclusion(Metal::OcclusionQueries& q, std::chrono::steady_clock::time_point& last) {
    const auto now = std::chrono::steady_clock::now();
    if (last == std::chrono::steady_clock::time_point{}) last = now;
    if (now - last < std::chrono::seconds(10)) return false;
    last = now;
    const auto w = q.TakeWindow();
    const auto f = [&](Metal::OcclusionFallback r) { return static_cast<unsigned long long>(w.fallbacks[static_cast<std::size_t>(r)]); };
    std::fprintf(stderr, "[occlusion] GX-OCCLUSION-REAL 10 s: queries %llu (ended %llu, measured %llu), avg samples %.1f, zero %.1f%% (rewritten visible %llu), counted draws %llu (%.2f per query) | visible fallbacks: no-begin %llu, ring-full %llu, tainted %llu, empty %llu, unpublished %llu; superseded %llu (APS5_OCCLUSION_SYNTH=1 synthesizes)\n",
                 static_cast<unsigned long long>(w.begun), static_cast<unsigned long long>(w.ended), static_cast<unsigned long long>(w.measured), w.measured ? static_cast<double>(w.samples) / static_cast<double>(w.measured) : 0.0,
                 w.measured ? 100.0 * static_cast<double>(w.zero) / static_cast<double>(w.measured) : 0.0, static_cast<unsigned long long>(w.zeroAsVisible), static_cast<unsigned long long>(w.countedDraws),
                 w.ended ? static_cast<double>(w.countedDraws) / static_cast<double>(w.ended) : 0.0, f(Metal::OcclusionFallback::NoBegin), f(Metal::OcclusionFallback::RingFull), f(Metal::OcclusionFallback::Tainted),
                 f(Metal::OcclusionFallback::Empty), f(Metal::OcclusionFallback::Unpublished), static_cast<unsigned long long>(w.superseded));
    return true;
}
}  // namespace

namespace {
// GX-OCCLUSION-REAL diagnostic (APS5_OCCLUSION_TRACE): the inputs of one traced box draw and a CPU re-run of its vertex
// program's position math, once on the guest bytes at encode time and once on the bytes a blit read right behind the
// draw (what the GPU saw). Written for the box program (vs 70ede161...: pos = attr0.xyz * ub0[3] + ub0[0..2] with the
// attr0 components picked by push word 9, clip = pos * ub1[0..15] row-vector, ub0/ub1 the V#s in push words 0-3 / 4-7
// at byte offsets push[8] & 0xff / (push[8] >> 8) & 0xff, each read guarded by the V# and the buffer-size table, a zero
// position clipped away by the shader's clip distance); other programs are printed but not decoded.
struct BoxProbe {
    std::uint64_t image = 0, vertexKey = 0;
    std::array<std::uint32_t, 16> push{};
    std::array<std::uint32_t, 4> sizes{};
    std::uint64_t vb = 0, idx = 0;
    std::uint32_t stride = 0, attrOffset = 0, attrFormat = 0, idxSize = 0, idxCount = 0;
    std::int64_t baseVertex = 0;
    // Ranges read (both snapshots): index bytes, vertex bytes, ub0 16 bytes, ub1 64 bytes. 4-byte aligned.
    std::array<std::pair<std::uint64_t, std::uint64_t>, 4> ranges{};
};
std::uint64_t VsharpBase(const std::uint32_t* w) { return w[0] | (static_cast<std::uint64_t>(w[1] & 0xffffu) << 32u); }
// Where the shader reads a buffer: the device binds the V# base aligned down to BindAlignment and passes the remainder in a
// push byte (the byte offsets in push word 8), so dword k is at AlignDown(base) + (offset & ~3) + 4k.
std::uint64_t BoundBase(const std::uint32_t* w) { return Metal::AlignDown(VsharpBase(w), 16); }  // BindShaderResources BindAlignment
std::uint64_t VsharpBytes(const std::uint32_t* w) {
    const std::uint64_t stride = (w[1] >> 16u) & 0x3fffu;
    return stride == 0 ? w[2] : stride * w[2];
}
void PlanBoxProbe(BoxProbe& p) {
    const auto align = [](std::uint64_t address, std::uint64_t bytes) {
        const auto begin = address & ~3ull;
        return std::pair<std::uint64_t, std::uint64_t>{begin, ((address + bytes + 3) & ~3ull) - begin};
    };
    p.ranges[0] = p.idx != 0 && p.idxSize != 0 ? align(p.idx, std::min<std::uint64_t>(p.idxCount, 64) * p.idxSize) : std::pair<std::uint64_t, std::uint64_t>{0, 0};
    p.ranges[1] = p.vb != 0 ? align(p.vb, 64 * static_cast<std::uint64_t>(std::max<std::uint32_t>(p.stride, 12))) : std::pair<std::uint64_t, std::uint64_t>{0, 0};
    p.ranges[2] = align(BoundBase(&p.push[0]) + (p.push[8] & 0xfcu), 16);
    p.ranges[3] = align(BoundBase(&p.push[4]) + ((p.push[8] >> 8u) & 0xfcu), 64);
}
// `bytes[i]` holds range i (empty: unreadable).
std::string EmulateBox(const BoxProbe& p, const std::vector<std::vector<std::byte>>& bytes) {
    char text[1536];
    int n = 0;
    const auto add = [&](const char* format, auto... args) {
        if (n >= 0 && static_cast<std::size_t>(n) < sizeof text) n += std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), format, args...);
    };
    const auto read = [&](std::size_t range, std::uint64_t address, std::size_t size, void* out) {
        const auto& r = p.ranges[range];
        if (range >= bytes.size() || address < r.first || address + size > r.first + bytes[range].size()) return false;
        std::memcpy(out, bytes[range].data() + (address - r.first), size);
        return true;
    };
    const std::uint32_t* w = p.push.data();
    const std::uint32_t off0 = w[8] & 0xffu, off1 = (w[8] >> 8u) & 0xffu;
    // The shader's guard for dword k of buffer b: the V# is non-null, the byte reach fits its records, the size table holds it.
    const auto guarded = [&](int b, std::uint32_t k, std::uint32_t off) {
        const std::uint32_t* v = w + 4 * b;
        return v[2] != 0 && (v[0] != 0 || (v[1] & 0xffffu) != 0) && k * 4ull + 4 <= VsharpBytes(v) && (k + (off >> 2u)) < p.sizes[b] / 4;
    };
    float ub0[4]{}, ub1[16]{};
    int blocked0 = 0, blocked1 = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        if (!guarded(0, k, off0)) { ++blocked0; continue; }
        read(2, BoundBase(w) + (off0 & ~3u) + 4 * k, 4, &ub0[k]);
    }
    for (std::uint32_t k = 0; k < 16; ++k) {
        if (!guarded(1, k, off1)) { ++blocked1; continue; }
        read(3, BoundBase(w + 4) + (off1 & ~3u) + 4 * k, 4, &ub1[k]);
    }
    add("V#0 0x%llx recs %u stride %u off %u size %u blocked %d ub0 (%.3g %.3g %.3g %.3g) | V#1 0x%llx recs %u stride %u off %u size %u blocked %d m[%.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g] | sel %x",
        static_cast<unsigned long long>(VsharpBase(w)), w[2], (w[1] >> 16u) & 0x3fffu, off0, p.sizes[0], blocked0, static_cast<double>(ub0[0]), static_cast<double>(ub0[1]), static_cast<double>(ub0[2]), static_cast<double>(ub0[3]),
        static_cast<unsigned long long>(VsharpBase(w + 4)), w[6], (w[5] >> 16u) & 0x3fffu, off1, p.sizes[1], blocked1,
        static_cast<double>(ub1[0]), static_cast<double>(ub1[1]), static_cast<double>(ub1[2]), static_cast<double>(ub1[3]), static_cast<double>(ub1[4]), static_cast<double>(ub1[5]), static_cast<double>(ub1[6]), static_cast<double>(ub1[7]),
        static_cast<double>(ub1[8]), static_cast<double>(ub1[9]), static_cast<double>(ub1[10]), static_cast<double>(ub1[11]), static_cast<double>(ub1[12]), static_cast<double>(ub1[13]), static_cast<double>(ub1[14]), static_cast<double>(ub1[15]), w[9] & 0x1ffu);
    // Component pick (push word 9: 3 bits per output x, y, z): 0 -> 0, 1 -> 1.0, 4..7 -> attr x, y, z, w (w = 1 for float3).
    const auto pick = [&](std::uint32_t sel, const float a[4]) { return sel == 1 ? 1.0f : sel >= 4 && sel <= 7 ? a[sel - 4] : 0.0f; };
    int inside = 0, vertices = 0, zeroPos = 0, behind = 0, outX = 0, outY = 0, belowZ = 0, aboveZ = 0;
    double minX = 1e30, maxX = -1e30, minY = 1e30, maxY = -1e30;
    std::vector<std::uint32_t> seen;
    for (std::uint32_t i = 0; i < std::min<std::uint32_t>(p.idxCount, 36) && vertices < 8; ++i) {
        std::uint32_t index = i;
        if (p.idx != 0) {
            index = 0;
            if (!read(0, p.idx + static_cast<std::uint64_t>(i) * p.idxSize, p.idxSize == 2 ? 2 : 4, &index)) break;
        }
        if (std::find(seen.begin(), seen.end(), index) != seen.end()) continue;
        seen.push_back(index);
        float a[4]{0, 0, 0, 1};
        if (!read(1, p.vb + static_cast<std::uint64_t>(static_cast<std::int64_t>(index) + p.baseVertex) * p.stride + p.attrOffset, 12, a)) break;
        const float px = pick(w[9] & 7u, a) * ub0[3] + ub0[0], py = pick((w[9] >> 3u) & 7u, a) * ub0[3] + ub0[1], pz = pick((w[9] >> 6u) & 7u, a) * ub0[3] + ub0[2];
        const double cx = ub1[0] * px + ub1[4] * py + ub1[8] * pz + ub1[12], cy = ub1[1] * px + ub1[5] * py + ub1[9] * pz + ub1[13];
        const double cz = ub1[2] * px + ub1[6] * py + ub1[10] * pz + ub1[14], cw = ub1[3] * px + ub1[7] * py + ub1[11] * pz + ub1[15];
        ++vertices;
        if (cx == 0 && cy == 0 && cz == 0 && cw == 0) ++zeroPos;
        if (cw > 0 && std::abs(cx) <= cw && std::abs(cy) <= cw && cz >= 0 && cz <= cw) ++inside;
        behind += cw <= 0 ? 1 : 0;
        outX += std::abs(cx) > cw ? 1 : 0;
        outY += std::abs(cy) > cw ? 1 : 0;
        belowZ += cz < 0 ? 1 : 0;
        aboveZ += cz > cw ? 1 : 0;
        if (cw > 0) {
            minX = std::min(minX, cx / cw), maxX = std::max(maxX, cx / cw), minY = std::min(minY, cy / cw), maxY = std::max(maxY, cy / cw);
        }
        if (vertices <= 2) add(" | v%u a(%.1f %.1f %.1f) clip(%.3g %.3g %.3g %.3g)", index, static_cast<double>(a[0]), static_cast<double>(a[1]), static_cast<double>(a[2]), cx, cy, cz, cw);
    }
    add(" | %d vertices, %d inside the frustum (outside: w<=0 %d, |x|>w %d, |y|>w %d, z<0 %d, z>w %d), %d zero (clipped), ndc x[%.2f %.2f] y[%.2f %.2f]", vertices, inside, behind, outX, outY, belowZ, aboveZ, zeroPos, minX, maxX, minY, maxY);
    return std::string(text);
}
}  // namespace

// GX-OCCLUSION-REAL: a whole 256-byte query block known on the CPU (an image read after its batch completed, or the
// synthesized "visible" image), published like a label: GPU-ordered behind the title's zero-fill when anything is
// recorded, else written now.
void VulkanDevice::publishOcclusionBlock(std::uint64_t base, std::span<const std::byte> image) {
    if (WriteLabelOnGpu(base, image, 0, 0, false) == 0) return;
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(base)), image.size(), true)) return;
    GuestMemory::Write(base, image, 8);
    GuestMemory::MarkWritten(base, image.size());
}

bool VulkanDevice::dumpSamplesReal(std::uint64_t address) {
    // core/OcclusionQueries.hpp has the model. Begin dump (A): a preset counter becomes the counting query and every
    // guest draw until the end dump counts into it (VulkanDevice::Draw -> CountVisibility); nothing is stored in the
    // guest now (the end dump publishes begin AND end slots). End dump (A + 8): the block (`ready | 0` everywhere, the
    // counter copied by the GPU into A + 8) is one blit queued in the label stream: after the counted draws (fence chain
    // + the buffer's hazard tracking),
    // after the title's zero-fill of A (queued earlier) and before its end-of-pipe label at A + 0x100 (queued later),
    // which is what the title polls before it reads sum(end) - sum(begin).
    auto& q = *state->occlusion;
    auto& r = rt();
    const auto kind = Metal::ClassifyOcclusionDump(address);
    if (kind == Metal::OcclusionDump::Unaligned) return false;
    SyncGuestMappings(r, state->guestRanges);  // IsGpuMapped below needs the current registry (no reap: any queue may dump)
    auto* buffer = r.VisibilityBuffer();
    const std::span<std::byte> contents(static_cast<std::byte*>(buffer->contents()), static_cast<std::size_t>(q.BufferBytes()));
    if (kind == Metal::OcclusionDump::Begin) {
        if (address == 0 || !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), Metal::OcclusionImageBytes, true)) return false;
        if (OcclusionTraceOn() && !state->occlusionTrace.empty()) {
            // Results of traced brackets whose batch completed (Begin would harvest them without printing).
            std::vector<std::pair<std::uint64_t, std::uint64_t>> results;
            q.Harvest(r.CompletedSerial(), contents, &results);
            for (const auto& [offset, samples] : results) {
                const auto found = state->occlusionTrace.find(offset);
                if (found == state->occlusionTrace.end()) continue;
                std::fprintf(stderr, "[occlusion-trace] samples %llu | %s\n", static_cast<unsigned long long>(samples), found->second.c_str());
                state->occlusionTrace.erase(found);
            }
        }
        occlusionCounting.store(q.Begin(address, r.CompletedSerial(), r.OpenSerial(), contents), std::memory_order_relaxed);
        if (ReportOcclusion(q, state->occlusionReport)) state->occlusionTraceBudget = state->occlusionTraced + 16;
        return true;
    }
    const auto base = address - 8;
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(base)), Metal::OcclusionImageBytes, true)) {
        occlusionCounting.store(false, std::memory_order_relaxed);
        return false;
    }
    // Nothing recorded and nothing in flight: every counted draw completed, the image is final in shared memory.
    const bool settled = idle();
    auto ended = q.End(base, r.OpenSerial());
    occlusionCounting.store(q.Counting(), std::memory_order_relaxed);
    if (ended.fallback != Metal::OcclusionFallback::None && OcclusionTraceOn()) {
        if (const auto found = state->occlusionTrace.find(ended.counterOffset); found != state->occlusionTrace.end() && (ended.fallback == Metal::OcclusionFallback::Tainted || ended.fallback == Metal::OcclusionFallback::Empty)) {
            std::fprintf(stderr, "[occlusion-trace] fallback %s (draws %llu) | %s\n", ended.fallback == Metal::OcclusionFallback::Tainted ? "tainted" : "empty", static_cast<unsigned long long>(ended.draws), found->second.c_str());
            state->occlusionTrace.erase(found);
        }
    }
    if (ended.fallback == Metal::OcclusionFallback::None) {
        std::array<std::byte, Metal::OcclusionImageBytes> block{};
        Metal::WriteOcclusionImage(block, 0);  // every slot ready | 0; block 0's end slot is the counter
        if (settled) {
            std::uint64_t counter = 0;
            std::memcpy(&counter, contents.data() + ended.counterOffset, sizeof counter);
            if (OcclusionZeroAsVisible() && counter == Metal::OcclusionReady) counter = Metal::OcclusionReady | Metal::OcclusionZeroAsVisibleSamples;
            std::memcpy(block.data() + Metal::OcclusionCounterSlot, &counter, sizeof counter);
            publishOcclusionBlock(base, block);
            return true;
        }
        if (OcclusionZeroAsVisible()) r.RewriteVisibilityZero(ended.counterOffset, Metal::OcclusionReady, Metal::OcclusionReady | Metal::OcclusionZeroAsVisibleSamples);
        if (r.Guest().IsGpuMapped(base, Metal::OcclusionImageBytes)) {
            // GX-RT-RESIDENT: a parked target over the block is retiled before the copy lands, never after it.
            if (state->textures) state->textures->PrepareGpuStore(base, base + Metal::OcclusionImageBytes, false);
            if (r.StoreLabelPatched(base, block, Metal::OcclusionCounterSlot, buffer, ended.counterOffset)) {
                r.Labels().NoteWrite(base, Metal::OcclusionImageBytes);  // older tabled label values of these bytes are stale
                state->accesses.Note(r.OpenSerial(), base, base + Metal::OcclusionImageBytes, true);
                GuestMemory::MarkWritten(base, Metal::OcclusionImageBytes);
                state->noteGpuWrite(base, base + Metal::OcclusionImageBytes);
                return true;
            }
        }
        q.Unpublished(ended.counterOffset);
    }
    // Synthesized "visible" (2^20 samples), never 0: a query this path cannot measure must not cull.
    std::array<std::byte, Metal::OcclusionImageBytes> visible{};
    Metal::WriteOcclusionImage(visible, Metal::OcclusionVisibleSamples);
    publishOcclusionBlock(base, visible);
    return true;
}

bool VulkanDevice::DumpSamplesOnGpu(std::uint64_t address) {
    // The title uses this counter as a visibility hint. Metal visibility-result plumbing is not yet
    // connected to the render pass, so publish the conservative "no samples" result and keep the title
    // running. This avoids aborting the boot; the affected occlusion-tested effect may remain hidden.
    // GX-OCCLUSION-VISIBLE: the old stub wrote one zero dword without the ready bit, so the title read every
    // occlusion query as "0 samples" and culled whatever it tested (menu: the girl, props, particles). Until real
    // visibility results exist, report "visible" the way Driver::dumpSampleCounters lays the dump out: every
    // render-backend block carries the ready bit, and block 0 a counter that grows by 2^20 per dump, so any
    // end-minus-begin pair is positive. APS5_OCCLUSION_ZERO=1 restores the old zero write.
    // GX-NOEFFECT-DRAW / GX-EARLY-RETIRE retire the draws these counts would measure; the synthesized counts need none.
    // GX-OCCLUSION-REAL (default; dumpSamplesReal) measures them instead and keeps those draws inside query brackets.
    // APS5_OCCLUSION_SYNTH=1 restores the synthesized path below.
    if (state->occlusion && dumpSamplesReal(address)) return true;
    static const bool zeroDump = std::getenv("APS5_OCCLUSION_ZERO") != nullptr;
    if (zeroDump) {
        constexpr std::size_t bytes = sizeof(std::uint64_t);
        if (address == 0 || !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), bytes, true)) return false;
        const std::array<std::byte, bytes> zero{};
        GuestMemory::Write(address, zero, alignof(std::uint64_t));
        GuestMemory::MarkWritten(address, bytes);
        return true;
    }
    const std::size_t bytes = static_cast<std::size_t>(Pm4::SampleDumpBlocks - 1) * Pm4::SampleDumpStride + Pm4::SampleDumpBlockBytes;
    if (address == 0 || !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), bytes, true)) return false;
    Metal::ZeroPm4::Note("sample-dump", address, address + bytes);  // eight bytes at each 16 (ready bit set): never a zero dword pair
    static std::atomic<std::uint64_t> samples{0};
    const auto total = samples.fetch_add(1ull << 20, std::memory_order_relaxed) + (1ull << 20);
    constexpr std::uint64_t ready = 1ull << 63u;
    // GX-OCCLUSION-ORDER: the title zero-fills each query block (a 64-dword WRITE_DATA, f_48f0b50) before ZPASS_DONE. That
    // fill is a GPU-ordered label whenever the recorder is busy, so a CPU write here landed BEFORE it and was wiped: UE read
    // 0 samples and culled the girl / props after the first frames. The result now goes through the same GPU-ordered
    // store (WriteLabelOnGpu), behind the fill; the CPU write is the fallback when the store is declined (idle recorder,
    // unmapped range). APS5_OCCLUSION_CPU_WRITE=1 restores the CPU-only write.
    static const bool cpuOnly = std::getenv("APS5_OCCLUSION_CPU_WRITE") != nullptr;
    std::vector<std::byte> block(bytes, std::byte{0});
    for (std::uint64_t db = 0; db < Pm4::SampleDumpBlocks; ++db) {
        const std::uint64_t value = ready | (db == 0 ? total : 0u);
        std::memcpy(block.data() + db * Pm4::SampleDumpStride, &value, std::min<std::size_t>(sizeof(value), Pm4::SampleDumpBlockBytes));
    }
    if (!cpuOnly && bytes % 4 == 0 && WriteLabelOnGpu(address, block, 0, 0, false) == 0) return true;
    for (std::uint64_t db = 0; db < Pm4::SampleDumpBlocks; ++db)
        GuestMemory::Write(address + db * Pm4::SampleDumpStride, std::span<const std::byte>(block).subspan(db * Pm4::SampleDumpStride, Pm4::SampleDumpBlockBytes), 8);
    GuestMemory::MarkWritten(address, bytes);
    return true;
}

VulkanDevice::CopyOutcome VulkanDevice::CopyBuffer(std::uint64_t destination, std::uint64_t source, std::size_t bytes, std::size_t cpuMax, std::size_t gpuMax, std::size_t, std::uint64_t, std::uint32_t, const CopyWriterNote& noteWriter) {
    CopyOutcome out{};
    out.reason = CopyOutcome::None;
    Require(!Overlap(destination, bytes, source, bytes), "CopyBuffer: source and destination overlap");
    auto& r = rt();
    reap();
    // GX-RT-RESIDENT: guarded bytes on either side never take the CPU path (the memcpy would fault on this thread,
    // which holds the device lock, and a retile recorded for the destination would land after it). Parked sources are
    // retiled first, parked destinations retiled or discarded first; the copy is then a blit behind them.
    bool residentGpu = false;
    if (state->textures != nullptr && state->textures->Mode() != Metal::RtMode::Eager && (state->textures->Guarded(source, source + bytes) || state->textures->Guarded(destination, destination + bytes))) {
        residentGpu = state->textures->GuardsOn();
        state->textures->PrepareGpuRead(source, source + bytes);
        state->textures->PrepareGpuStore(destination, destination + bytes, true);
    }
    const auto completed = r.CompletedSerial();
    const auto pending = [&](std::uint64_t a, bool reads) {
        const auto n = state->accesses.NewestAccess(a, a + bytes, reads);
        return n && *n > completed ? n : std::nullopt;
    };
    // The CPU rule (VulkanDevice::CopyBuffer path 0), every test a pure query.
    if (bytes > cpuMax) out.reason = CopyOutcome::Size;
    else if (residentGpu) out.reason = CopyOutcome::DestinationPending;
    else if (pending(source, false)) out.reason = CopyOutcome::SourcePending;
    else if (r.Labels().PendingLabelIn(source, bytes)) out.reason = CopyOutcome::SourceUnsettled;
    else if (pending(destination, false)) out.reason = CopyOutcome::DestinationPending;
    else if (r.Labels().PendingLabelIn(destination, bytes)) out.reason = CopyOutcome::Label;
    else if (const auto reader = pending(destination, true)) {
        out.reason = CopyOutcome::Reader;
        out.readerSerial = *reader;
        out.readerQueue = 0;
        out.readerKind = 0;
        out.readerOpen = r.BatchOpen() && *reader == r.OpenSerial();
    }
    if (out.reason == CopyOutcome::None) {
        // Host VA == guest VA (the runtime maps guest memory 1:1); every GPU access is settled. A plain
        // CPU store stamped for the write watch (VulkanDevice path 0: StoreOwnBytes).
        state->prepareGpuWrite(destination, destination + bytes);
        Metal::ZeroPm4::Note("copy-cpu", destination, destination + bytes, 0, 0, __builtin_return_address(0));
        GuestMemory::StoreOwnBytes(destination, bytes, [&] { std::memcpy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(destination)), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(source)), bytes); });
        state->noteGpuWrite(destination, destination + bytes);  // a driver store: cached copies re-detile
        out.path = 0;
        return out;
    }
    if (!r.Guest().IsGpuMapped(source, bytes) || !r.Guest().IsGpuMapped(destination, bytes)) {
        // GX-RT-RESIDENT: the caller may copy on the CPU now: guarded bytes on either side are made current first.
        if (residentGpu) {
            VulkanDeviceResidentHooks::resolveLocked(this, source, source + bytes, Metal::RtFlush::CpuAccess);
            VulkanDeviceResidentHooks::resolveLocked(this, destination, destination + bytes, Metal::RtFlush::CpuAccess);
        }
        out.path = 2;
        return out;
    }
    if (bytes > gpuMax) {
        out.path = 8;
        return out;
    }
    static const bool copySync = std::getenv("APS5_COPY_SYNC") != nullptr && std::strcmp(std::getenv("APS5_COPY_SYNC"), "1") == 0;
    if (copySync) {
        waitForAccess(source, bytes, false);
        waitForAccess(destination, bytes, false);
        out.synced = true;
    }
    state->prepareGpuWrite(destination, destination + bytes);
    if (noteWriter) noteWriter({}, 0);  // post-copy bytes not known now (allowed by the contract)
    Require(r.Copy(destination, source, bytes), "CopyBuffer: blit between GPU-mapped ranges refused");
    state->accesses.Note(r.OpenSerial(), source, source + bytes, false);
    state->accesses.Note(r.OpenSerial(), destination, destination + bytes, true);
    GuestMemory::MarkWritten(destination, bytes);
    state->noteGpuWrite(destination, destination + bytes);
    out.path = 1;
    return out;
}

VulkanDevice::CopyVerification VulkanDevice::CopyVerifyCounts() { return {}; }  // APS5_COPY_VERIFY is a Vulkan-path debug aid
VulkanDevice::CopyAliasing VulkanDevice::CopyAliasCounts() { return {}; }      // path 3 needs StorageTexture (GX-TEXTURES)

void VulkanDevice::ResolveMemory(std::uint64_t address, std::size_t bytes, bool writable) {
    // Zero copy: GPU writes land in guest memory; the CPU only waits for the batches writing the range
    // (and, before it writes, for the batches reading it in place).
    if (!runtime || bytes == 0) return;
    reap();
    waitForAccess(address, bytes, writable);
}

void* VulkanDevice::Window() const { return window != nullptr ? window->context : nullptr; }

void VulkanDevice::Resize(std::uint32_t width, std::uint32_t height) {
    Require(presenter != nullptr, "cannot resize without a presentation layer");
    Metal::RequirePresenterThread(OnMainThread(), "Resize");
    // Driver::Present passes getDrawableSize every flip: only a change (not 0x0, minimised) touches the
    // layer, and only then are in-flight presents drained, so steady-state flips keep their pipelining.
    const auto size = state->drawable.Update(width, height);
    if (!size) return;
    presenter->Retire(0);
    presenter->Resize(size->first, size->second);
}

bool VulkanDevice::Presentable() const { return presenter != nullptr && presenter->Presentable(); }
bool VulkanDevice::DualSrcBlend() const { return true; }            // [[color(0), index(1)]]
bool VulkanDevice::PrimitiveListRestart() const { return false; }  // Metal restarts strips only: the driver rewrites list indices
bool VulkanDevice::SamplerFilterMinmax() const { return runtime != nullptr && runtime->Facts().apple10; }
bool VulkanDevice::ConservativeRasterization() const { return false; }
VkShaderStageFlags VulkanDevice::SubgroupStages() const {
    // Must agree with MetalSpirvTarget().vertexSubgroups = false.
    return VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT;
}
bool VulkanDevice::ProvokingVertexLast() const { return false; }  // Metal flat varyings take the first vertex
bool VulkanDevice::GraphicsPipelineLibraries() const { return false; }

std::size_t VulkanDevice::FlipInFlight() {
    static const std::size_t value = Metal::ParseFlipInFlight(std::getenv("APS5_FLIP_INFLIGHT"), std::getenv("APS5_SYNC_FLIP"));
    return value;
}

double VulkanDevice::RetirePresents(std::size_t keepInFlight) {
    return presenter ? presenter->Retire(keepInFlight) : 0.0;
}

bool VulkanDevice::PresentWaitsForSlots(const DisplayBuffer*) const {
    // Display buffers are decoded on the GPU into a private texture whose reuse the fence chain orders
    // (GX-PRESENT-GPU), so no presentation of one waits for slots; PresentPixels' shared upload texture
    // retires its own slots (AnyPS5: null buffer -> false).
    return false;
}

bool VulkanDevice::AcquireImage() {
    // CAMetalLayer hands out its drawable at the present itself (nextDrawable); nothing to acquire.
    return Presentable();
}

bool VulkanDevice::PresentClear(std::uint32_t, std::uint32_t, bool opaque) {
    Require(presenter != nullptr, "PresentClear without a presentation layer");
    Metal::RequirePresenterThread(OnMainThread(), "PresentClear");
    reap();
    const bool ok = presenter->Clear(opaque);
    if (ok) counters().presents.fetch_add(1, std::memory_order_relaxed);
    else counters().acquireDrops.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

void VulkanDevice::PresentPixels(std::uint32_t width, std::uint32_t height, std::span<const std::byte> pixels) {
    Require(presenter != nullptr, "PresentPixels without a presentation layer");
    Metal::RequirePresenterThread(OnMainThread(), "PresentPixels");
    reap();
    if (presenter->Pixels(width, height, pixels)) counters().presents.fetch_add(1, std::memory_order_relaxed);
    else counters().acquireDrops.fetch_add(1, std::memory_order_relaxed);
    FinishPresent();
}

bool VulkanDevice::PresentDisplayBuffer(const DisplayBuffer& buffer) {
    Require(presenter != nullptr, "PresentDisplayBuffer without a presentation layer");
    Metal::RequirePresenterThread(OnMainThread(), "PresentDisplayBuffer");
    Metal::Telemetry::Add(Metal::Telemetry::Counter::Flips);
    Metal::Telemetry::Tick();
    Metal::MetalTextures::flipEpoch.fetch_add(1, std::memory_order_relaxed);
    reap();
    StopAutoCrossOnDisplay();
    auto& r = rt();
    const auto size = DisplayBufferSize(buffer);  // validates format, tiling, pitch, alignment (AnyPS5)
    if (state->textures != nullptr && (([] { static const bool set = std::getenv("APS5_DEFER_TARGET_WRITEBACKS") != nullptr; return set; }()) || state->textures->Mode() == Metal::RtMode::Resident))
        state->textures->FlushTargetsForGuestRange(buffer.address, buffer.address + size);
    else if (state->textures != nullptr && state->textures->Mode() == Metal::RtMode::Verify)
        state->textures->PrepareGpuRead(buffer.address, buffer.address + size, Metal::RtFlush::Scanout);
    if (([] { static const bool set = std::getenv("APS5_TRACE_SCANOUT") != nullptr; return set; }())) {
        static std::atomic<std::uint64_t> traceCount{0};
        const auto n = traceCount.fetch_add(1, std::memory_order_relaxed);
        if ((n % 30u) == 0u) {
            std::array<std::byte, 64> sample{};
            std::size_t nonzero = 0;
            if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(buffer.address)), sample.size())) {
                GuestMemory::Read(buffer.address, sample, 4);
                nonzero = static_cast<std::size_t>(std::count_if(sample.begin(), sample.end(), [](std::byte value) { return value != std::byte{0}; }));
            }
            std::fprintf(stderr, "[scanout] #%llu addr=0x%llx size=%llu extent=%ux%u format=%u tiling=%u pitch=%u dcc=0x%llx\n",
                         static_cast<unsigned long long>(n), static_cast<unsigned long long>(buffer.address),
                         static_cast<unsigned long long>(size), buffer.width, buffer.height,
                         static_cast<unsigned>(buffer.pixelFormat), static_cast<unsigned>(buffer.tilingMode),
                         buffer.pitchInPixel, static_cast<unsigned long long>(buffer.dccAddress));
            std::fprintf(stderr, "[scanout] sample_nonzero=%zu/64\n", nonzero);
        }
    }
    bool ok = false;
    bool solid = false;
    if (buffer.dccAddress != 0) {
        // DCC scanout (GX-PRESENT-DCC): AnyPS5 presents uniformly uncompressed keys as a plain scanout and
        // a uniform fast-clear code as its clear colour; anything else throws there (DisplayBufferKeys).
        // The keys are read on the CPU, so the batches writing them are waited for (item GX-PRESENT-DCC-GPU).
        waitForAccess(buffer.dccAddress, DisplayBufferKeyBytes(buffer), false);
        const auto keys = DisplayBufferKeys(buffer);
        if (Graphics::IsDccClear(keys)) {
            const auto pixel = DisplayBufferClearPixel(buffer, keys);
            ok = presenter->SolidColor(buffer.width, buffer.height, {static_cast<std::uint8_t>(pixel[0]), static_cast<std::uint8_t>(pixel[1]), static_cast<std::uint8_t>(pixel[2]), static_cast<std::uint8_t>(pixel[3])});
            solid = true;
        }
    }
    if (!solid) {
        // GPU-side scanout (GX-PRESENT-GPU): decoded in place from the guest window, in the frame's
        // batch, ordered behind its writers by the fence chain; the CPU neither decodes nor waits.
        const auto ref = r.ReferenceGuest(buffer.address, size);
        Require(ref.has_value(), "display buffer at 0x" + Metal::HexDigits(buffer.address) + " is not GPU mapped");
        Metal::ScanoutFormat format;
        format.halfFloat = DisplayHalfFloat(buffer.pixelFormat);
        format.pq = DisplayPq(buffer.pixelFormat);
        format.tenBit = DisplayTenBit(buffer.pixelFormat);
        format.redLow = DisplayRedLow(buffer.pixelFormat);
        const auto params = Metal::MakeScanoutParams(buffer.width, buffer.height, buffer.tilingMode, buffer.pitchInPixel, format);
        // The present submits the batch: note the read under the serial it is recorded in.
        state->accesses.Note(r.OpenSerial(), buffer.address, buffer.address + size, false);
        ok = presenter->Scanout(params, r.WindowBuffer(ref->window), ref->offset, Metal::ResourceUse{ref->window, false, buffer.address, buffer.address + size, false});
    }
    if (ok) counters().presents.fetch_add(1, std::memory_order_relaxed);
    else counters().acquireDrops.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

double VulkanDevice::FinishPresent() { return RetirePresents(0); }

void VulkanDevice::QueuePresent() {
    // The drawable's present was encoded into the frame's command buffer (presentDrawable) and committed
    // by PresentClear/PresentDisplayBuffer/PresentPixels, in queue order after the frame's batches; there
    // is no separate queue step on Metal.
}

void VulkanDevice::FlipBatches(std::uint64_t& submissions, std::uint64_t& unsignaled) const {
    if (!runtime) {
        submissions = unsignaled = 0;
        return;
    }
    submissions = runtime->LastSubmittedSerial();
    const auto completed = runtime->CompletedSerial();
    unsignaled = submissions > completed ? submissions - completed : 0;
}

VulkanDevice::PresentStatistics VulkanDevice::PresentCounts() {
    PresentStatistics s{};
    s.presents = counters().presents.load(std::memory_order_relaxed);
    s.acquireDrops = counters().acquireDrops.load(std::memory_order_relaxed);
    return s;
}

std::shared_ptr<PreparedDispatch> VulkanDevice::PrepareDispatch(const ShaderRecompiler::RecompileResult&, std::span<const Graphics::GuestMemorySnapshot>, std::uint64_t) {
    return nullptr;  // contract: null = nothing prepared; Dispatch builds everything under the mutex
}

std::span<const double, 5> VulkanDevice::PreparePhaseMs(const PreparedDispatch&) {
    static const std::array<double, 5> none{};
    return none;
}

void VulkanDevice::Dispatch(const ShaderRecompiler::RecompileResult& shader, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::span<const Graphics::GuestMemorySnapshot>, std::uint64_t programAddress, std::shared_ptr<PreparedDispatch>, std::shared_ptr<const Recipe>* recipe) {
    const VariantKeyScope variantKeyScope;
    if (recipe != nullptr) recipe->reset();
    dispatch(shader, x, y, z, 0, programAddress);
}

VulkanDevice::IndirectOutcome VulkanDevice::DispatchIndirect(const ShaderRecompiler::RecompileResult& shader, std::uint64_t arguments, std::span<const Graphics::GuestMemorySnapshot>, std::uint64_t programAddress, std::shared_ptr<PreparedDispatch>, std::shared_ptr<const Recipe>* recipe) {
    if (recipe != nullptr) recipe->reset();
    Require(arguments != 0 && arguments % 4 == 0, "DISPATCH_INDIRECT arguments must be a non-null 4-byte aligned address");
    return dispatch(shader, 0, 0, 0, arguments, programAddress);
}

namespace {

// GX-FFT-BYPASS (gfx-bugs diagnostic / workaround, default OFF). The menu's post chain runs an FFT
// convolution bloom just before the tonemap (before-pass 401 of the pass dump): cs 63b2bebfc906fb23
// (row FFT of the scene colour 0x80a7ea0000, 4098x1296 RGBA32F out), cs 62460aa7f7ede1d8 (column FFT x
// kernel spectrum 0x80da370000 4098x4096, inverse column FFT) and cs 5f70809322fb629b (inverse row FFT,
// writes the 3840x2160 R11G11B10F image the tonemap draw 47115aa2 samples). The tonemap input shows the
// dashed horizontal bands / vertical streak bands that the FFT input does not (v1-dump f230 p392 vs p402).
// APS5_FFT_BLOOM_BYPASS=1 skips the three dispatches and blits the FFT input over the FFT output (bloom
// off, scene intact): if the bands vanish the FFT chain is the culprit. APS5_FFT_BLOOM_SHADERS=a,b,c
// overrides the three shader hashes (forward, column, inverse).
struct FftBypassState {
    std::uint64_t inputHandle = 0;
    MTL::Texture* inputView = nullptr;
    std::uint64_t serial = 0;
    // GX-FFT-BYPASS-COPY: the input view retained, so the inverse stage can copy it in a later batch (the forward and
    // inverse dispatches are split by a batch cap / staging submit); released when consumed or replaced.
    Metal::Ref<MTL::Texture> retained;
};
FftBypassState& FftBypass() {
    static FftBypassState s;
    return s;
}
// GX-FFT-BYPASS-COPY: the old rule (same batch, same size and pixel format, else the output is left stale).
bool FftBypassStrict() {
    static const bool on = EnvFlag("APS5_FFT_BYPASS_STRICT");
    return on;
}
// GX-FFT-BYPASS-COPY: UE 4.27's FFT bloom output is scene colour + bloom and the tonemap's only scene input, so the
// inverse stage's output must hold the scene. When the remembered input differs in size or pixel format a blit cannot
// copy it; this kernel resamples (nearest) and converts it instead. Leaving the output stale showed an old frame (or
// garbage) through the tonemap; clearing it would show black.
constexpr const char* kFftBypassCopySource = R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void aps5_fft_bypass_copy(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    const uint dw = dst.get_width(), dh = dst.get_height();
    if (gid.x >= dw || gid.y >= dh) return;
    const uint sx = min(uint((float(gid.x) + 0.5f) * float(src.get_width()) / float(dw)), src.get_width() - 1u);
    const uint sy = min(uint((float(gid.y) + 0.5f) * float(src.get_height()) / float(dh)), src.get_height() - 1u);
    dst.write(src.read(uint2(sx, sy)), gid);
}
)MSL";
MTL::ComputePipelineState* FftBypassCopyPipeline(Metal::MetalRuntime& r) {
    static MTL::ComputePipelineState* pipeline = nullptr;
    static bool failed = false;
    if (pipeline != nullptr || failed) return pipeline;
    auto* pool = NS::AutoreleasePool::alloc()->init();
    NS::Error* error = nullptr;
    auto* options = MTL::CompileOptions::alloc()->init();
    auto* library = r.Device()->newLibrary(NS::String::string(kFftBypassCopySource, NS::UTF8StringEncoding), options, &error);
    options->release();
    if (library != nullptr) {
        if (auto* function = library->newFunction(NS::String::string("aps5_fft_bypass_copy", NS::UTF8StringEncoding)); function != nullptr) {
            pipeline = r.Device()->newComputePipelineState(function, &error);
            function->release();
        }
        library->release();
    }
    if (pipeline == nullptr) {
        failed = true;
        std::fprintf(stderr, "[gpu] GX-FFT-BYPASS-COPY: copy kernel unavailable (%s)\n", error != nullptr ? error->localizedDescription()->utf8String() : "unknown");
    }
    pool->release();
    return pipeline;
}
bool FloatSampleable(MTL::PixelFormat f) {
    switch (f) {
        case MTL::PixelFormatRGBA16Float: case MTL::PixelFormatRGBA32Float: case MTL::PixelFormatRG11B10Float: case MTL::PixelFormatRGB9E5Float:
        case MTL::PixelFormatRGBA8Unorm: case MTL::PixelFormatBGRA8Unorm: case MTL::PixelFormatRGB10A2Unorm: case MTL::PixelFormatRGBA16Unorm:
        case MTL::PixelFormatRG16Float: case MTL::PixelFormatRG32Float: case MTL::PixelFormatR16Float: case MTL::PixelFormatR32Float:
            return true;
        default:
            return false;
    }
}
// 0: not an FFT bloom stage (or the bypass is off); 1 forward row FFT; 2 column FFT; 3 inverse row FFT.
int FftBloomRole(const std::string& mslEntry) {
    static const bool on = EnvFlag("APS5_FFT_BLOOM_BYPASS");
    if (!on) return 0;
    static const std::array<std::string, 3> hashes = [] {
        std::array<std::string, 3> h{"63b2bebfc906fb23", "62460aa7f7ede1d8", "5f70809322fb629b"};
        if (const char* v = std::getenv("APS5_FFT_BLOOM_SHADERS"); v != nullptr && v[0] != '\0') {
            std::string s = v;
            for (std::size_t i = 0; i < 3 && !s.empty(); ++i) {
                const auto comma = s.find(',');
                h[i] = s.substr(0, comma);
                s = comma == std::string::npos ? std::string() : s.substr(comma + 1);
            }
        }
        return h;
    }();
    for (int i = 0; i < 3; ++i)
        if (mslEntry.find(hashes[i]) != std::string::npos) return i + 1;
    return 0;
}

}  // namespace

VulkanDevice::IndirectOutcome VulkanDevice::dispatch(const ShaderRecompiler::RecompileResult& shader, std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint64_t arguments, std::uint64_t) {
    namespace RA = ShaderRecompiler::RuntimeAbi;
    auto& r = rt();
    IndirectOutcome outcome{0, 0.0};
    reap();
    if ((r.StagingNearlyFull() || r.TransientsNearlyFull()) && r.BatchOpen()) {
        const Metal::BatchEndScope why(Metal::BatchEnd::StagingFull);  // GX-BATCH-WHY
        r.Submit();  // safe point: nothing of this dispatch staged yet
    }

    // 1. The AOT variant (never a runtime compile) and its pipeline.
    const auto words = shader.spirv.Words();
    Require(!words.empty(), "dispatch without a compiled SPIR-V module");
    const auto key = CachedVariantKey(shader.spirv);
    const auto* variant = r.Manifest().Find(key);
    if (variant == nullptr) {
        if (SkipMissingVariant(r, key, words)) return outcome;
        throw Metal::VariantMissing(key, DumpMissingModule(key, words));
    }
    const auto& reflection = variant->reflection;
    Require(reflection.stage == "compute", "variant " + reflection.mslEntry + " is not a compute function");
    const int fftRole = FftBloomRole(reflection.mslEntry);
    if (fftRole == 2) {
        // The column stage binds the 272 MB kernel spectrum (re-uploaded every frame) and does the heavy work:
        // nothing to remember from it, skip it entirely (GX-FFT-BYPASS).
        static std::atomic<bool> reported = false;
        if (!reported.exchange(true)) std::fprintf(stderr, "[gpu] GX-FFT-BYPASS: FFT bloom dispatches skipped, scene colour copied over the FFT output (APS5_FFT_BLOOM_BYPASS=1)\n");
        return outcome;
    }
    std::vector<Metal::FunctionConstant> constants;
    for (const auto& c : shader.specialization) {
        const bool declared = std::any_of(reflection.functionConstants.begin(), reflection.functionConstants.end(), [&](const auto& fc) { return fc.id == c.id; });
        if (declared) constants.push_back({c.id, c.value});  // a constant MSL dropped as unused is not set
    }
    auto* pipeline = r.ComputePipeline(Metal::MakeComputePipelineKey(key, std::move(constants)), variant, nullptr);
    const auto& group = reflection.workgroupSize;
    Require(static_cast<std::uint64_t>(group[0]) * group[1] * group[2] <= pipeline->maxTotalThreadsPerThreadgroup(), "workgroup of " + reflection.mslEntry + " exceeds the pipeline's maxTotalThreadsPerThreadgroup");

    // 2. Indirect arguments: GPU-read in place unless the CPU must read them (VulkanDevice reasons).
    std::optional<Metal::GuestReference> argumentRef;
    if (arguments != 0) {
        if (shader.workgroupMemoryDwords != 0) outcome.cpuReason = 8;  // LDS slots sized from the group count
        else if (r.Labels().PendingLabelIn(arguments, 12)) outcome.cpuReason = 2;
        else if (!r.Guest().IsGpuMapped(arguments, 12)) outcome.cpuReason = 3;
        if (outcome.cpuReason != 0) {
            const auto start = std::chrono::steady_clock::now();
            waitForAccess(arguments, 12, false);
            std::uint32_t groups[3];
            std::memcpy(groups, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(arguments)), sizeof(groups));
            outcome.argumentReadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            x = groups[0];
            y = groups[1];
            z = groups[2];
            arguments = 0;
        } else {
            argumentRef = r.ReferenceGuest(arguments, 12);
            Require(argumentRef.has_value(), "indirect dispatch arguments are not GPU mapped");
        }
    }
    if (arguments == 0 && (x == 0 || y == 0 || z == 0)) return outcome;  // an empty grid records nothing

    // 3. Resources: everything staged before the encoder opens (staging back-pressure may submit).
    auto& textures = *state->textures;
    textures.BeginCommand();
    std::vector<std::byte> push(shader.pushConstants.begin(), shader.pushConstants.end());
    if (reflection.pushConstantBytes) {
        Require(push.size() <= *reflection.pushConstantBytes, "push constants larger than the variant's push block");
        push.resize(std::max<std::size_t>(push.size(), *reflection.pushConstantBytes));
    }
    const std::function<void(std::uint64_t, std::uint64_t)> waitForReads = [this](std::uint64_t address, std::uint64_t bytes) { waitForAccess(address, bytes, false); };
    const KnownKeys knownKeys = [this, &r](std::uint64_t address, std::uint64_t bytes) -> std::optional<std::uint8_t> {
        static const bool off = std::getenv("APS5_NO_DCC_KNOWN") != nullptr;
        if (off || !MetaAccessTracker::On()) return std::nullopt;
        return state->accesses.KnownUniform(address, bytes, r.CompletedSerial());
    };
    auto bound = BindStage(&state->bindCache, r, textures, shader, reflection, push, 0, static_cast<std::uint64_t>(x) * y * z, waitForReads, knownKeys);
    if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active())
        dump->FlushDispatch("cs " + reflection.mslEntry + " grid " + std::to_string(x) + "x" + std::to_string(y) + "x" + std::to_string(z) + (arguments != 0 ? " indirect" : ""));
    auto& sets = bound.sets;
    auto& uses = bound.uses;
    auto& accesses = bound.accesses;
    auto& storedImages = bound.storedImages;
    auto& sizeTable = bound.sizeTable;
    auto& fault = bound.fault;

    // 4. Encode. Uses with GPU-written guest ranges order this dispatch behind earlier writers.
    if (argumentRef) uses.push_back(Metal::ResourceUse{argumentRef->window, false, arguments, arguments + 12, false});
    if (r.PassProfiling()) {
        char tag[192];
        std::snprintf(tag, sizeof tag, "cs|%016llx %s", static_cast<unsigned long long>(key), PassEntry(reflection.mslEntry));
        r.PassTag(tag);
    }
    if (fftRole == 1) {
        // GX-FFT-BYPASS forward stage: only remember the sampled scene colour (binding order: the first
        // texture the dispatch does not write), do not encode the FFT and do not write its output back.
        auto& fb = FftBypass();
        fb = FftBypassState{};
        for (const auto& t : bound.textures)
            if (t.view != nullptr && !uses[t.use].write) {
                fb.inputHandle = t.handle;
                fb.inputView = t.view;
                fb.serial = r.OpenSerial();
                if (!FftBypassStrict()) fb.retained = Metal::Ref<MTL::Texture>(t.view->retain());
                break;
            }
        storedImages.clear();
    } else if (fftRole == 3) {
        // GX-FFT-BYPASS inverse stage: copy the remembered scene colour over this dispatch's output image
        // (same size and pixel format); the storage write-back below then publishes it to the tonemap draw.
        const auto& fb = FftBypass();
        const BoundTexture* out = nullptr;
        for (const auto& t : bound.textures)
            if (t.view != nullptr && uses[t.use].write) {
                out = &t;
                break;
            }
        // GX-FFT-BYPASS-COPY: a retained input from an earlier batch is still the scene colour of this frame (only the
        // skipped FFT stages run in between); a size or format mismatch goes through the converting copy kernel.
        static std::atomic<std::uint64_t> copied{0}, converted{0}, stale{0};
        auto& fbm = FftBypass();
        const bool sameBatch = fb.inputView != nullptr && fb.serial == r.OpenSerial();
        MTL::Texture* input = sameBatch ? fb.inputView : fbm.retained.get();
        const bool same = out != nullptr && input != nullptr && input->width() == out->view->width() && input->height() == out->view->height() &&
                          input->pixelFormat() == out->view->pixelFormat() && input->textureType() == out->view->textureType();
        const bool ok = same && (sameBatch || !FftBypassStrict());
        const bool convert = !ok && !FftBypassStrict() && out != nullptr && input != nullptr && input->textureType() == MTL::TextureType2D &&
                             out->view->textureType() == MTL::TextureType2D && FloatSampleable(input->pixelFormat()) && FloatSampleable(out->view->pixelFormat()) &&
                             FftBypassCopyPipeline(r) != nullptr;
        if (ok) {
            auto* blit = r.BlitEncoder({Metal::ResourceUse{fb.inputHandle, true, 0, UINT64_MAX, false}, Metal::ResourceUse{out->handle, true, 0, UINT64_MAX, true}});
            blit->copyFromTexture(input, 0, 0, MTL::Origin(0, 0, 0), MTL::Size(input->width(), input->height(), 1), out->view, 0, 0, MTL::Origin(0, 0, 0));
            copied.fetch_add(1, std::memory_order_relaxed);
        } else if (convert) {
            auto* encoder = r.ComputeEncoder({Metal::ResourceUse{fb.inputHandle, true, 0, UINT64_MAX, false}, Metal::ResourceUse{out->handle, true, 0, UINT64_MAX, true}});
            encoder->setComputePipelineState(FftBypassCopyPipeline(r));
            encoder->setTexture(input, 0);
            encoder->setTexture(out->view, 1);
            encoder->dispatchThreads(MTL::Size::Make(out->view->width(), out->view->height(), 1), MTL::Size::Make(16, 16, 1));
            if (converted.fetch_add(1, std::memory_order_relaxed) == 0)
                std::fprintf(stderr, "[gpu] GX-FFT-BYPASS-COPY: inverse stage output %lux%lu fmt %lu filled by the converting copy from %lux%lu fmt %lu (%s batch)\n",
                             static_cast<unsigned long>(out->view->width()), static_cast<unsigned long>(out->view->height()), static_cast<unsigned long>(out->view->pixelFormat()),
                             static_cast<unsigned long>(input->width()), static_cast<unsigned long>(input->height()), static_cast<unsigned long>(input->pixelFormat()), sameBatch ? "same" : "earlier");
        } else {
            static std::atomic<bool> warned = false;
            stale.fetch_add(1, std::memory_order_relaxed);
            if (!warned.exchange(true)) {
                std::fprintf(stderr, "[gpu] GX-FFT-BYPASS: no matching scene-colour input for the inverse FFT stage (output left stale); batch changed or formats differ:"
                             " out %s in %s same-batch %d strict %d\n", out != nullptr ? (std::to_string(out->view->width()) + "x" + std::to_string(out->view->height()) + " fmt " + std::to_string(out->view->pixelFormat())).c_str() : "none",
                             input != nullptr ? (std::to_string(input->width()) + "x" + std::to_string(input->height()) + " fmt " + std::to_string(input->pixelFormat())).c_str() : "none",
                             sameBatch ? 1 : 0, FftBypassStrict() ? 1 : 0);
            }
        }
        const auto total = copied.load(std::memory_order_relaxed) + converted.load(std::memory_order_relaxed) + stale.load(std::memory_order_relaxed);
        if (total == 1 || total % 600 == 0)
            std::fprintf(stderr, "[gpu] GX-FFT-BYPASS-COPY: inverse stages %llu: blit %llu, converted %llu, left stale %llu\n", static_cast<unsigned long long>(total),
                         static_cast<unsigned long long>(copied.load()), static_cast<unsigned long long>(converted.load()), static_cast<unsigned long long>(stale.load()));
        fbm.retained.reset();  // consumed: the next frame's forward stage remembers a fresh input
    } else {
        auto* encoder = r.ComputeEncoder(uses);
        encoder->setComputePipelineState(pipeline);
        for (const auto& s : sets) encoder->setBuffer(s.slice.buffer, s.slice.offset, shaderc::MslAbi::ArgumentBufferIndex(s.layout->set));
        if (!push.empty()) encoder->setBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
        if (sizeTable) encoder->setBuffer(sizeTable->buffer, sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
        const MTL::Size threads(group[0], group[1], group[2]);
        if (argumentRef) {
            encoder->dispatchThreadgroups(r.WindowBuffer(argumentRef->window), argumentRef->offset, threads);
        } else {
            encoder->dispatchThreadgroups(MTL::Size(x, y, z), threads);
        }
    }

    // Storage images the dispatch wrote go back to guest memory right behind it (eager write-back:
    // guest memory is authoritative again when the batch completes, AnyPS5 StorageTexture semantics).
    for (const auto& stored : storedImages) {
        textures.PrepareGuestWrite(stored.plan.guestBase, stored.plan.guestBase + stored.plan.guestBytes);
        const auto [begin, end] = textures.WriteBack(stored.plan, stored.handle);
        Metal::ZeroPm4::Note("storage-wb", begin, end, r.OpenSerial());
        accesses.push_back({begin, end, true});
    }
    if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->WantsCompute(reflection.mslEntry)) {
        // APS5_DUMP_CS: every image of this dispatch, as it is after the dispatch (debug aid).
        for (const auto& t : bound.textures) {
            if (t.view == nullptr) continue;
            char label[96];
            std::snprintf(label, sizeof label, "%s b%u e%u h%llu", uses[t.use].write ? "img-w" : "tex", static_cast<unsigned>(t.binding), static_cast<unsigned>(t.element), static_cast<unsigned long long>(t.handle));
            auto* blit = r.BlitEncoder({Metal::ResourceUse{t.handle, true, 0, UINT64_MAX, false}});
            if (auto work = dump->CopyImage(blit, r.Device(), t.view, reflection.mslEntry, label)) r.AfterBatch(std::move(work));
        }
    }

    // 5. Bookkeeping: accesses for CPU visibility and labels, fault check at completion.
    const auto batch = r.OpenSerial();
    for (const auto& a : accesses) {
        state->accesses.Note(batch, a.begin, a.end, a.write);
        if (!a.write) continue;
        Metal::ZeroPm4::Note(a.end - a.begin >= (1ull << 20) ? "shader-bda" : "shader-write", a.begin, a.end, batch);  // ranges the shader may store to
        r.Labels().NoteWrite(a.begin, a.end - a.begin);
        // Every range the dispatch may store to, BDA windows included (conservative until the fault
        // buffer's written-page list is consumed, item GX-BDA-WRITES).
        const auto generation = GuestMemory::MarkWritten(a.begin, a.end - a.begin);
        textures.NoteGuestWrite(a.begin, a.end);
        // A storage image's own write-back leaves its host copy current.
        for (const auto& stored : storedImages)
            if (stored.plan.guestBase == a.begin && stored.plan.guestBase + stored.plan.guestBytes == a.end) textures.NoteGuestWrite(a.begin, a.end, stored.handle, generation);
    }
    if (fault) {
        auto* faultWords = reinterpret_cast<const ShaderRecompiler::BdaAbi::Fault*>(fault->cpu);
        const std::string entryName = reflection.mslEntry;
        r.AfterBatch([&r, faultWords, entryName] {
            // Runs in Reap right after the ring retired this batch's slices and before any new Stage()
            // (same thread, GPU mutex held), so the bytes are still the GPU's.
            if (faultWords->state != ShaderRecompiler::BdaAbi::FaultState::Ready) return;
            HandleBdaFault(r, entryName, *faultWords);
        });
    }
    return outcome;
}

std::shared_ptr<RecipeHit> VulkanDevice::PrepareRecipe(const std::shared_ptr<const Recipe>&, bool) {
    return nullptr;  // recipes are off on this build (DispatchRecipes() is false)
}

RecipeOutcome VulkanDevice::DispatchRecipe(const ShaderRecompiler::RecompileResult&, std::uint32_t, std::uint32_t, std::uint32_t, std::uint64_t, std::uint64_t, const std::shared_ptr<RecipeHit>&, IndirectOutcome&, const std::shared_ptr<PreparedDispatch>&, bool) {
    // Unreachable: PrepareRecipe never returns a hit. Reaching it means the driver ignored DispatchRecipes().
    MetalUnported("DispatchRecipe", "GX-RECIPES");
}

bool VulkanDevice::DispatchRecipes() { return false; }
bool VulkanDevice::VerifyRecipes() { return false; }
bool VulkanDevice::TemplateDataRefresh() { return false; }

void VulkanDevice::NoteRecipe(RecipeEvent event, bool) {
    (event == RecipeEvent::Restart ? counters().recipeRestart : counters().recipeAttach).fetch_add(1, std::memory_order_relaxed);
}
void VulkanDevice::NoteRecipe(RecipeEvent event, RecipeKind) { NoteRecipe(event, false); }
void VulkanDevice::NoteDrawRecipeMiss(DrawRecipePrecheck) { counters().drawRecipeMiss.fetch_add(1, std::memory_order_relaxed); }

namespace {

// AnyPS5 Draw.cpp ArraySurfaceForTarget (anonymous there): the 2D-array surface a colour target views.
Graphics::GuestTextureResource ArraySurfaceForTarget(const Graphics::ColorTarget& color) {
    Require(color.arrayLastSlice != 0, "the color target is not a view of a 2D array");
    auto surface = Graphics::SurfaceForTarget(color);
    surface.baseAddress = color.arrayAddress;
    surface.width = color.surfaceExtent.width;
    surface.height = color.surfaceExtent.height;
    surface.depthOrLastArray = color.arrayLastSlice;
    surface.dimension = Graphics::TextureDimension::k2DArray;
    return surface;
}

// Guest bytes the CPU reads at record time (index scans, vertex copies, CMASK/DCC metadata): the address
// space is the guest's own (identity mapped), read after waitForAccess retired their GPU writers.
std::span<const std::byte> GuestBytes(std::uint64_t address, std::uint64_t bytes) {
    return {reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address)), static_cast<std::size_t>(bytes)};
}

// The function constants a stage declares, from AnyPS5's specialisation words.
void AddConstants(std::vector<Metal::FunctionConstant>& out, const ShaderRecompiler::RecompileResult& shader, const Metal::ShaderReflection& reflection) {
    for (const auto& c : shader.specialization) {
        const bool declared = std::any_of(reflection.functionConstants.begin(), reflection.functionConstants.end(), [&](const auto& fc) { return fc.id == c.id; });
        if (!declared) continue;  // a constant MSL dropped as unused is not set
        const auto same = std::find_if(out.begin(), out.end(), [&](const Metal::FunctionConstant& f) { return f.id == c.id; });
        if (same == out.end()) {
            out.push_back({c.id, c.value});
            continue;
        }
        // RenderPipelineKey carries one constant list for both functions (MetalRuntime::RenderPipeline).
        if (same->bits != c.value) throw Metal::NotImplemented("GX-DRAW-SPEC-STAGES", "vertex and fragment stages specialise constant id " + std::to_string(c.id) + " with different values (the render pipeline key needs per-stage constant lists)");
    }
}

}

namespace {
// perf2 GPU-resolved indirect mesh draws (APS5_MESH_GPU_INDIRECT; 1 on, 0 off, unset = default below).
// The CPU used to wait for the GPU writers of the 20-byte indirect record (~19 ms per indirect draw on the
// menu, 24% of the draw CPU). Instead a one-thread kernel turns the guest record into the MeshArguments block
// (PlanMeshDraw on the GPU) plus MTLDispatchThreadgroupsIndirectArguments at +32, and the mesh draw is
// drawMeshThreadgroups(indirectBuffer).
constexpr bool kMeshGpuIndirectDefault = false;
bool MeshGpuIndirectEnabled() {
    static const bool on = [] {
        const char* e = std::getenv("APS5_MESH_GPU_INDIRECT");
        if (e == nullptr || *e == '\0') return kMeshGpuIndirectDefault;
        return *e != '0';
    }();
    return on;
}
constexpr const char* kMeshIndirectSource = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct MeshIndirectParams { uint indexCount; uint inputSize; uint step; uint primitivesPerGroup; uint limit; uint pad0; uint pad1; uint pad2; };
kernel void aps5_mesh_indirect_args(device const uint* record [[buffer(0)]], device uint* out [[buffer(1)]],
                                    constant MeshIndirectParams& p [[buffer(2)]], uint tid [[thread_position_in_grid]]) {
    if (tid != 0) return;
    const uint count = record[0];
    uint instances = record[1];
    const uint first = record[2];
    const uint effective = first < p.indexCount ? min(count, p.indexCount - first) : 0u;
    uint groups = 0;
    if (effective >= p.inputSize && instances != 0 && p.primitivesPerGroup != 0) groups = (effective - p.inputSize) / p.step / p.primitivesPerGroup + 1u;
    if (groups != 0 && ulong(groups) * ulong(instances) > ulong(p.limit)) {
        instances = p.limit / groups;
        if (instances == 0) groups = 0;
    }
    out[0] = groups; out[1] = groups != 0 ? instances : 0u; out[2] = groups != 0 ? 1u : 0u; out[3] = effective; out[4] = first;
    out[8] = groups; out[9] = groups != 0 ? instances : 0u; out[10] = 1u;
}
)MSL";
MTL::ComputePipelineState* MeshIndirectPipeline(Metal::MetalRuntime& r) {
    static MTL::ComputePipelineState* pipeline = nullptr;
    if (pipeline != nullptr) return pipeline;
    auto* pool = NS::AutoreleasePool::alloc()->init();
    NS::Error* error = nullptr;
    auto* options = MTL::CompileOptions::alloc()->init();
    auto* library = r.Device()->newLibrary(NS::String::string(kMeshIndirectSource, NS::UTF8StringEncoding), options, &error);
    options->release();
    if (library == nullptr) {
        const std::string why = error != nullptr ? error->localizedDescription()->utf8String() : "unknown";
        pool->release();
        throw std::runtime_error("aps5_mesh_indirect_args compile failed: " + why);
    }
    auto* function = library->newFunction(NS::String::string("aps5_mesh_indirect_args", NS::UTF8StringEncoding));
    library->release();
    if (function == nullptr) { pool->release(); throw std::runtime_error("aps5_mesh_indirect_args missing"); }
    pipeline = r.Device()->newComputePipelineState(function, &error);
    function->release();
    if (pipeline == nullptr) {
        const std::string why = error != nullptr ? error->localizedDescription()->utf8String() : "unknown";
        pool->release();
        throw std::runtime_error("aps5_mesh_indirect_args pipeline failed: " + why);
    }
    pool->release();
    std::fprintf(stderr, "[perf2] mesh indirect records resolved on the GPU (APS5_MESH_GPU_INDIRECT)\n");
    return pipeline;
}
// Persistent ring of 64-byte slots (MeshArguments at +0, threadgroup counts at +32), resident once. A slot is
// reused after 8192 indirect mesh draws (hundreds of frames), long after its draw completed; never a transient
// (an in-draw submit would release a transient before the draw that reads it ran).
constexpr std::uint64_t kMeshIndirectSlots = 8192, kMeshIndirectSlotBytes = 64;
constexpr std::uint64_t kMeshIndirectRingId = (1ull << 62) | (1ull << 52);
std::pair<MTL::Buffer*, std::uint64_t> MeshIndirectSlot(Metal::MetalRuntime& r) {
    static MTL::Buffer* ring = nullptr;
    static std::uint64_t next = 0;
    if (ring == nullptr) {
        ring = r.Device()->newBuffer(kMeshIndirectSlots * kMeshIndirectSlotBytes, MTL::ResourceStorageModePrivate | MTL::ResourceHazardTrackingModeUntracked);
        if (ring == nullptr) throw std::runtime_error("mesh indirect ring allocation failed");
        r.AddResident(ring);
    }
    return {ring, (next++ % kMeshIndirectSlots) * kMeshIndirectSlotBytes};
}
}  // namespace

// PAR-STEP4 (core/DrawPrep.hpp): the classic vertex path's fragment outputs and its DrawStateInput, as
// VulkanDevice::Draw plans them. Shared with Metal::DrawPrep::Prepare (the run-ahead worker) so both plan with the
// same code; `counted` keeps the worker out of the CP's validate telemetry.
namespace {

std::uint32_t VertexPathFragmentOutputs(std::span<const Graphics::CompiledShader> shaders, const Graphics::State& graphics, VkShaderStageFlags subgroupStages, bool counted) {
    std::uint32_t fragmentOutputs = 0;
    VkPhysicalDeviceSubgroupProperties subgroup{};
    subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    subgroup.subgroupSize = 32;
    subgroup.supportedStages = subgroupStages;
    subgroup.supportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT;
    subgroup.quadOperationsInAllStages = VK_FALSE;
    if (counted) Metal::Telemetry::Add(Metal::Telemetry::Counter::ValidateCalls);
    static const bool noMemo = EnvFlag("APS5_NO_VALIDATE_MEMO");
    std::vector<std::uint64_t> memoKey;
    const bool keyed = !noMemo && ValidateMemoKey(shaders, graphics, static_cast<std::uint32_t>(subgroup.supportedStages), memoKey);
    bool hit = false;
    if (keyed) {
        auto& memo = ValidateMemo();
        const std::lock_guard lock(memo.mutex);
        if (const auto found = memo.entries.find(memoKey); found != memo.entries.end()) {
            fragmentOutputs = found->second;
            hit = true;
        }
    }
    if (hit) {
        if (counted) Metal::Telemetry::Add(Metal::Telemetry::Counter::ValidateMemoHits);
    } else {
        for (const auto output : Graphics::ValidateShaders(shaders, graphics, subgroup, true, true, false, false, true, false, true, false, true)) {
            Require(output < Metal::MaxColorAttachments, "fragment output beyond the attachment limit");
            fragmentOutputs |= 1u << output;
        }
        if (keyed) {
            auto& memo = ValidateMemo();
            const std::lock_guard lock(memo.mutex);
            if (memo.entries.size() >= ValidateMemoCapacity) memo.entries.clear();
            memo.entries.emplace(std::move(memoKey), fragmentOutputs);
        }
    }
    return fragmentOutputs;
}

Metal::DrawStateInput DrawStateInputOf(Metal::DrawPath path, const Graphics::State& graphics, bool indexed, std::uint32_t fragmentOutputs, const Graphics::CompiledShader* fragment) {
    Metal::DrawStateInput in;
    in.path = path;
    in.topology = static_cast<std::uint32_t>(graphics.topology);
    in.rectList = graphics.rectList;
    in.primitiveRestart = graphics.primitiveRestart;
    in.indexed = indexed;
    if (graphics.depth) {
        in.hasDepth = true;
        in.depthVkFormat = static_cast<std::uint32_t>(graphics.depth->format);
        in.stencilPlane = graphics.depth->stencilAddress != 0;
    }
    in.depthTest = graphics.depthTest;
    in.depthWrite = graphics.depthWrite;
    in.depthCompare = static_cast<std::uint32_t>(graphics.depthCompare);
    in.depthBoundsTest = graphics.depthBoundsTest;
    in.minDepthBounds = graphics.minDepthBounds;
    in.maxDepthBounds = graphics.maxDepthBounds;
    in.depthBias = graphics.depthBias;
    in.depthBiasConstant = graphics.depthBiasConstant;
    in.depthBiasSlope = graphics.depthBiasSlope;
    in.depthBiasClamp = graphics.depthBiasClamp;
    in.depthBiasPerFace = graphics.depthBiasPerFace;
    in.backDepthBiasConstant = graphics.backDepthBiasConstant;
    in.backDepthBiasSlope = graphics.backDepthBiasSlope;
    in.stencilTest = graphics.stencilTest;
    const auto face = [](const VkStencilOpState& s) {
        return Metal::StencilFaceState{static_cast<std::uint32_t>(s.failOp), static_cast<std::uint32_t>(s.passOp), static_cast<std::uint32_t>(s.depthFailOp), static_cast<std::uint32_t>(s.compareOp), s.compareMask, s.writeMask, s.reference};
    };
    in.stencilFront = face(graphics.stencilFront);
    in.stencilBack = face(graphics.stencilBack);
    for (const auto& c : graphics.colors) {
        const auto info = Metal::MapFormat(static_cast<std::uint32_t>(c.format));
        Require(info.has_value(), "color target format: " + Metal::FormatGapReason(static_cast<std::uint32_t>(c.format)));
        // AnyPS5 renders a format its device cannot render through an attachment proxy; on Metal that is
        // a format that is not colour-renderable (refused by PlanRenderTargets, GX-RT-PROXY).
        in.colors.push_back({c.exportIndex, static_cast<std::uint32_t>(info->format), c.componentMapping, !info->colorRenderable});
    }
    for (const auto& b : graphics.blends)
        in.blends.push_back({b.blendEnable != VK_FALSE, static_cast<std::uint32_t>(b.srcColorBlendFactor), static_cast<std::uint32_t>(b.dstColorBlendFactor), static_cast<std::uint32_t>(b.colorBlendOp), static_cast<std::uint32_t>(b.srcAlphaBlendFactor), static_cast<std::uint32_t>(b.dstAlphaBlendFactor), static_cast<std::uint32_t>(b.alphaBlendOp), static_cast<std::uint32_t>(b.colorWriteMask)});
    in.dualSourceBlend = graphics.dualSourceBlend;
    in.fragmentOutputs = fragmentOutputs;
    in.fragmentStage = fragment != nullptr;
    in.viewport = {graphics.viewport.x, graphics.viewport.y, graphics.viewport.width, graphics.viewport.height, graphics.viewport.minDepth, graphics.viewport.maxDepth};
    in.negativeOneToOne = graphics.negativeOneToOne;
    in.depthClamp = graphics.depthClamp;
    in.alphaToCoverage = graphics.alphaToCoverage;
    in.ditheredAlphaToCoverage = graphics.ditheredAlphaToCoverage;
    in.conservativeRasterization = graphics.conservativeRasterization != VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT;
    in.provokingVertexLast = graphics.provokingVertexMode == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    in.customSampleLocations = graphics.customSampleLocations;
    in.scissorX = graphics.scissor.offset.x;
    in.scissorY = graphics.scissor.offset.y;
    in.scissorWidth = graphics.scissor.extent.width;
    in.scissorHeight = graphics.scissor.extent.height;
    in.cullMode = static_cast<std::uint32_t>(graphics.cullMode);
    in.frontFace = static_cast<std::uint32_t>(graphics.frontFace);
    in.blendConstants = graphics.blendConstants;
    in.samples = graphics.samples;
    in.renderWidth = graphics.renderExtent.width;
    in.renderHeight = graphics.renderExtent.height;
    in.renderLayers = graphics.renderLayers;
    if (graphics.rectList) {
        in.patchInputControlPoints = 3;
        in.patchOutputControlPoints = 4;
    } else if (graphics.stages.tessellation) {
        in.patchInputControlPoints = graphics.stages.tessellation->inputControlPoints;
        in.patchOutputControlPoints = graphics.stages.tessellation->outputControlPoints;
    }
    return in;
}

// The worker's plan for this very draw (core/DrawPrep.hpp Matches), or nullptr. APS5_VERIFY_DRAW_AHEAD=1 plans again
// and compares; a differing prep is dropped (and counted), the fresh plan is used.
const Metal::DrawPrep::Prep* AheadPrepFor(const Graphics::State& graphics, bool indexed, std::span<const Graphics::CompiledShader> shaders, Metal::DrawPath path, VkShaderStageFlags subgroupStages) {
    const auto* prep = Metal::DrawPrep::Current();
    if (prep == nullptr) return nullptr;
    std::array<Metal::DrawPrep::Stage, 4> stages{};
    if (shaders.size() > stages.size()) {
        Metal::DrawPrep::Count(&Metal::DrawPrep::Counts::unmatched);
        return nullptr;
    }
    for (std::size_t i = 0; i < shaders.size(); ++i) stages[i] = {static_cast<std::uint32_t>(shaders[i].stage), shaders[i].program, shaders[i].pushConstantOffset};
    if (!Metal::DrawPrep::Matches(*prep, &graphics, indexed, path, std::span(stages.data(), shaders.size()))) {
        Metal::DrawPrep::Count(&Metal::DrawPrep::Counts::unmatched);
        return nullptr;
    }
    static const bool verify = EnvFlag("APS5_VERIFY_DRAW_AHEAD");
    if (verify) {
        Metal::DrawPrep::Count(&Metal::DrawPrep::Counts::verified);
        const Graphics::CompiledShader* fragment = nullptr;
        for (const auto& s : shaders)
            if (s.stage == ShaderRecompiler::ShaderStage::Fragment && fragment == nullptr) fragment = &s;
        const auto outputs = VertexPathFragmentOutputs(shaders, graphics, subgroupStages, false);
        const auto plan = Metal::PlanDraw(DrawStateInputOf(path, graphics, indexed, outputs, fragment));
        if (outputs != prep->fragmentOutputs || !Metal::DrawPrep::SamePlan(plan, prep->plan)) {
            Metal::DrawPrep::Count(&Metal::DrawPrep::Counts::verifyMismatches);
            static std::atomic<unsigned> reported{0};
            if (reported.fetch_add(1) < 8) std::fprintf(stderr, "[draw-ahead] verify: the worker's draw plan differs from the device's (fragment outputs 0x%x / 0x%x): the device's is used\n", prep->fragmentOutputs, outputs);
            return nullptr;
        }
    }
    Metal::DrawPrep::Count(&Metal::DrawPrep::Counts::used);
    return prep;
}

}  // namespace

namespace Metal::DrawPrep {

std::shared_ptr<const Prep> Prepare(const Graphics::State& graphics, std::span<const Graphics::CompiledShader> shaders, bool indexed, std::uint32_t subgroupStages) {
    // VulkanDevice::Draw's path selection: only the classic vertex path is planned ahead.
    if (graphics.rectList || graphics.stages.tessellation.has_value() || graphics.stages.path != Graphics::ShaderPath::Vertex || graphics.stages.mesh.has_value() || shaders.size() == 3 || shaders.empty() || shaders.size() > 4) return nullptr;
    auto prep = std::make_shared<Prep>();
    const Graphics::CompiledShader* vertex = nullptr;
    const Graphics::CompiledShader* fragment = nullptr;
    for (const auto& s : shaders) {
        if (s.program == nullptr) return nullptr;
        if (s.stage == ShaderRecompiler::ShaderStage::Vertex && vertex == nullptr) vertex = &s;
        else if (s.stage == ShaderRecompiler::ShaderStage::Fragment && fragment == nullptr) fragment = &s;
        prep->stages.push_back({static_cast<std::uint32_t>(s.stage), s.program, s.pushConstantOffset});
    }
    if (vertex == nullptr) return nullptr;
    try {
        prep->fragmentOutputs = VertexPathFragmentOutputs(shaders, graphics, static_cast<VkShaderStageFlags>(subgroupStages), false);
        prep->plan = Metal::PlanDraw(DrawStateInputOf(DrawPath::Vertex, graphics, indexed, prep->fragmentOutputs, fragment));
    } catch (const std::exception&) {
        return nullptr;  // the CP plans, and refuses, itself
    }
    prep->graphics = &graphics;
    prep->indexed = indexed;
    prep->path = DrawPath::Vertex;
    return prep;
}

}  // namespace Metal::DrawPrep

void VulkanDevice::Draw(const Graphics::State& graphics, const Pm4::DrawParameters& draw, std::span<const Graphics::CompiledShader> shaders, std::span<const Graphics::GuestMemorySnapshot>, std::shared_ptr<const DrawRecipe>* recipe) {
    if (recipe != nullptr) recipe->reset();  // no draw recipes on this backend (GX-RECIPES)
    // GX-DRAW-INDIRECT: an indirect draw on the classic path (the driver's GPU-side classification: its rules are
    // decided, count draws only with DrawIndirectSupport().count) is expanded on the CPU, as AnyPS5's Draw.cpp
    // recordDrawCommands draws CPU-read records: the count dword and the records are read after their GPU writers
    // retired, and each record is drawn as a direct draw (core/DrawDispatch ExpandIndirectDraw), so its index range
    // (vertex fetch sizing, rewrites, scans) is that of the record. The mesh path keeps its own indirect handling
    // below. APS5_NO_DRAW_INDIRECT=1 lets PlanDrawCommand refuse it (the driver drops GX-DRAW-INDIRECT draws).
    static const bool noDrawIndirect = std::getenv("APS5_NO_DRAW_INDIRECT") != nullptr;
    if (draw.indirect.has_value() && !noDrawIndirect && !graphics.stages.mesh.has_value() && graphics.stages.path != Graphics::ShaderPath::Geometry) {
        using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
        const auto& ind = *draw.indirect;
        Metal::Telemetry::Add(Metal::Telemetry::Counter::DrawsIndirect);
        Metal::IndirectDrawInput in;
        in.indexed = draw.indexed;
        in.recordBytes = ind.recordBytes;
        in.stride = ind.stride;
        in.count = ind.count;
        in.vertexInPlace = ind.vertexRule == Rule::InPlace;
        in.instanceInPlace = ind.instanceRule == Rule::InPlace;
        in.vertexConstant = ind.vertexConstant;
        in.instanceConstant = ind.instanceConstant;
        in.indexAddress = draw.indexAddress;
        in.indexCount = draw.indexCount;
        in.indexSize = draw.indexSize;
        in.flags = draw.flags;
        std::vector<Metal::DrawCallInput> calls;
        {
            Metal::Telemetry::Scope waitTimer(Metal::Telemetry::Counter::IndirectWaitUsSum);
            std::optional<std::uint32_t> countWord;
            if (ind.countIndirect) {
                waitForAccess(ind.countAddress, 4, false);
                GuestMemory::CheckRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(ind.countAddress)), 4, 4);
                std::uint32_t word = 0;
                std::memcpy(&word, GuestBytes(ind.countAddress, 4).data(), 4);
                countWord = word;
            }
            const auto records = Metal::IndirectRecordCount(in, countWord);
            const auto bytes = Metal::IndirectRangeBytes(in, records);
            if (bytes == 0) return;
            waitForAccess(ind.arguments, bytes, false);
            GuestMemory::CheckRange(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(ind.arguments)), static_cast<std::size_t>(bytes), 4);
            calls = Metal::ExpandIndirectDraw(in, GuestBytes(ind.arguments, bytes), records);
        }
        for (const auto& c : calls) Draw(graphics, Pm4::DrawParameters{c.indexAddress, c.count, c.indexSize, c.instanceCount, c.flags, c.indexed, c.firstVertex, c.firstInstance, std::nullopt}, shaders);
        return;
    }
    const VariantKeyScope variantKeyScope;
    CountSkip(Skip::Draw);
    Metal::Telemetry::Scope drawCpuTimer(Metal::Telemetry::Counter::DrawCpuUsSum);
    Metal::Telemetry::Tick();
    Metal::Telemetry::Add(Metal::Telemetry::Counter::Draws);
    Metal::Telemetry::Add(draw.indirect.has_value() ? Metal::Telemetry::Counter::DrawsIndirect : Metal::Telemetry::Counter::DrawsDirect);
    if (draw.indexed) Metal::Telemetry::Add(Metal::Telemetry::Counter::DrawsIndexed);
    // Draws that leave before the encoder calls (refusals, retired no-ops, missing variants, throws).
    bool reachedEncode = false;
    struct SkipCounter {
        const bool& reached;
        ~SkipCounter() {
            if (!reached) Metal::Telemetry::Add(Metal::Telemetry::Counter::DrawsSkippedBeforeEncode);
        }
    } skipCounter{reachedEncode};
    // GX-OCCLUSION-REAL: a draw inside a counting query bracket that leaves before its encoder calls (refused, dropped,
    // nothing to draw) has unknown samples: the query then reports "visible" (never culls what may be on screen).
    struct OcclusionTaint {
        const bool& reached;
        Metal::OcclusionQueries* queries;
        ~OcclusionTaint() {
            if (!reached && queries != nullptr && queries->Counting()) queries->Taint();
        }
    } occlusionTaint{reachedEncode, state->occlusion.get()};
    DrawLap lap;
    struct ReportOnExit {
        ~ReportOnExit() { ReportDrawParts(); }
    } reportOnExit;
    auto& r = rt();
    // GX-DRAW-META-CACHE: a target's DCC keys / CMASK known from a pending recorded uniform fill, else
    // nullopt and the caller waits for the writers and reads guest memory as before.
    const auto knownMetadata = [&](std::uint64_t address, std::uint64_t bytes, DrawLap& lap) -> std::optional<std::uint8_t> {
        const auto completed = r.CompletedSerial();
        const auto known = MetaAccessTracker::On() ? state->accesses.KnownUniform(address, bytes, completed) : std::nullopt;
        if (lap.on) {
            if (known) {
                DrawParts().metaKnown.fetch_add(1, std::memory_order_relaxed);
            } else {
                const auto newest = state->accesses.NewestAccess(address, address + bytes, false);
                if (!newest || *newest <= completed) DrawParts().metaNoWait.fetch_add(1, std::memory_order_relaxed);
                else if (r.BatchOpen() && *newest == r.OpenSerial()) DrawParts().metaWaitOpen.fetch_add(1, std::memory_order_relaxed);
                else DrawParts().metaWaitSubmitted.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return known;
    };
    reap();
    if ((r.StagingNearlyFull() || r.TransientsNearlyFull()) && r.BatchOpen()) {
        const Metal::BatchEndScope why(Metal::BatchEnd::StagingFull);  // GX-BATCH-WHY
        r.Submit();  // safe point: nothing of this draw staged yet
    }
    lap.Mark(DrawPart::Reap);

    // 1. Stages. AnyPS5's paths: Vertex, mesh, and tessellation (the latter has a
    // local/vertex stage followed by the TCS/TES pair).
    Require(!shaders.empty(), "draw without compiled shaders");
    const Graphics::CompiledShader* vertex = nullptr;
    const Graphics::CompiledShader* tessellationControl = nullptr;
    const Graphics::CompiledShader* tessellationEvaluation = nullptr;
    const Graphics::CompiledShader* fragment = nullptr;
    for (const auto& s : shaders) {
        Require(s.program != nullptr, "missing compiled shader");
        if (s.stage == ShaderRecompiler::ShaderStage::Vertex && vertex == nullptr) vertex = &s;
        else if (s.stage == ShaderRecompiler::ShaderStage::TessellationControl && tessellationControl == nullptr) tessellationControl = &s;
        else if (s.stage == ShaderRecompiler::ShaderStage::TessellationEvaluation && tessellationEvaluation == nullptr) tessellationEvaluation = &s;
        else if (s.stage == ShaderRecompiler::ShaderStage::Fragment && fragment == nullptr) fragment = &s;
    }
    if (fragment != nullptr && fragment->program != nullptr) {
        TraceFragmentDraw(graphics, draw, fragment, Metal::DrawPath::Vertex);
        const auto fragmentKey = CachedVariantKey(fragment->program->spirv);
        if (IsSosBloomFragment(fragmentKey) || EnvShaderKeySelected("APS5_BLOCK_FRAGMENT", fragmentKey)) {
            CountSkip(Skip::NoEffect);
            LogDroppedDraw(IsSosBloomFragment(fragmentKey) ? "SoS bloom bypass" : "fragment blocked", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
            return;
        }
    }
    // APS5_RECT_DIAG=<n> (ghost-trail hunt): log up to n rect-list draws (default 64) whose colour 0 is one of
    // APS5_RECT_DIAG_TARGET=<hex>[,<hex>...] or, without that list, is 3840 or more wide: the decoded raster state
    // here, and (below, "encoded") what reaches the Metal encoder: draw calls, patches, viewport/scissor, the
    // depth-stencil key and the pass attachment's load/clear.
    bool rectDiagThis = false;
    long rectDiagIndex = 0;
    if (graphics.rectList && std::getenv("APS5_RECT_DIAG") != nullptr) {
        static const long diagLimit = [] { const long n = std::strtol(std::getenv("APS5_RECT_DIAG"), nullptr, 10); return n > 0 ? n : 64L; }();
        static const std::vector<std::uint64_t> diagTargets = [] {
            std::vector<std::uint64_t> v;
            if (const char* e = std::getenv("APS5_RECT_DIAG_TARGET")) {
                for (const char* p = e; *p;) {
                    char* end = nullptr;
                    const auto x = std::strtoull(p, &end, 16);
                    if (end == p) break;
                    v.push_back(x);
                    p = *end == ',' ? end + 1 : end;
                }
            }
            return v;
        }();
        static std::atomic<long> diagCount{0};
        // APS5_RECT_DIAG_WIDTH=<min colour-0 width> (default 3840), APS5_RECT_DIAG_FMT=<VkFormat of colour 0> (0 = any).
        static const unsigned diagWidth = [] { const char* e = std::getenv("APS5_RECT_DIAG_WIDTH"); return e ? static_cast<unsigned>(std::strtoul(e, nullptr, 10)) : 3840u; }();
        static const int diagFmt = [] { const char* e = std::getenv("APS5_RECT_DIAG_FMT"); return e ? static_cast<int>(std::strtol(e, nullptr, 10)) : 0; }();
        bool wanted = false;
        if (!graphics.colors.empty()) {
            const auto& c0 = graphics.colors.front();
            wanted = diagTargets.empty() ? c0.extent.width >= diagWidth && (diagFmt == 0 || static_cast<int>(c0.format) == diagFmt)
                                         : std::find(diagTargets.begin(), diagTargets.end(), c0.address) != diagTargets.end();
        }
        if (wanted && (rectDiagIndex = diagCount.fetch_add(1) + 1) <= diagLimit) {
            rectDiagThis = true;
            std::string cs;
            char b[256];
            for (std::size_t i = 0; i < graphics.colors.size(); ++i) {
                const auto& c = graphics.colors[i];
                const auto& bl = i < graphics.blends.size() ? graphics.blends[i] : VkPipelineColorBlendAttachmentState{};
                std::snprintf(b, sizeof b, " c%u=%llx fmt%d %ux%u cmask%llx/%d dcc%llx blend%d(%d,%d,%d/%d,%d,%d) mask%x", c.slot, static_cast<unsigned long long>(c.address),
                              static_cast<int>(c.format), c.extent.width, c.extent.height, static_cast<unsigned long long>(c.cmaskAddress), c.cmaskFastClear ? 1 : 0,
                              static_cast<unsigned long long>(c.dccAddress), bl.blendEnable, bl.srcColorBlendFactor, bl.dstColorBlendFactor, bl.colorBlendOp,
                              bl.srcAlphaBlendFactor, bl.dstAlphaBlendFactor, bl.alphaBlendOp, bl.colorWriteMask);
                cs += b;
            }
            std::uint64_t psKey = 0;
            for (const auto& s : shaders)
                if (s.stage == ShaderRecompiler::ShaderStage::Fragment && s.program != nullptr && !s.program->spirv.Words().empty()) psKey = CachedVariantKey(s.program->spirv);
            const auto& sf = graphics.stencilFront;
            const auto& sb = graphics.stencilBack;
            std::fprintf(stderr, "[rect-diag] #%ld stencil front fail %d pass %d zfail %d cmp %d rmask %x wmask %x ref %x | back fail %d pass %d zfail %d cmp %d rmask %x wmask %x ref %x | stencil target %llx clear %u\n",
                         rectDiagIndex, sf.failOp, sf.passOp, sf.depthFailOp, sf.compareOp, sf.compareMask, sf.writeMask, sf.reference, sb.failOp, sb.passOp, sb.depthFailOp,
                         sb.compareOp, sb.compareMask, sb.writeMask, sb.reference, static_cast<unsigned long long>(graphics.depth ? graphics.depth->stencilAddress : 0),
                         graphics.depth ? static_cast<unsigned>(graphics.depth->clearStencil) : 0u);
            std::fprintf(stderr, "[rect-diag] #%ld ps %016llx colors %zu%s | depth %llx clear %.3f test %d write %d cmp %d stencil %d bounds %d | vp %.0f,%.0f %.0fx%.0f z %.2f..%.2f sc %d,%d %ux%u extent %ux%u samples %u neg1 %d cull %u a2c %d noop %d\n",
                         rectDiagIndex, static_cast<unsigned long long>(psKey), graphics.colors.size(), cs.c_str(),
                         static_cast<unsigned long long>(graphics.depth ? graphics.depth->address : 0), graphics.depth ? graphics.depth->clearDepth : -1.0f, graphics.depthTest, graphics.depthWrite, static_cast<int>(graphics.depthCompare),
                         graphics.stencilTest, graphics.depthBoundsTest, graphics.viewport.x, graphics.viewport.y, graphics.viewport.width, graphics.viewport.height,
                         graphics.viewport.minDepth, graphics.viewport.maxDepth, graphics.scissor.offset.x, graphics.scissor.offset.y, graphics.scissor.extent.width,
                         graphics.scissor.extent.height, graphics.renderExtent.width, graphics.renderExtent.height, graphics.samples, graphics.negativeOneToOne ? 1 : 0,
                         static_cast<unsigned>(graphics.cullMode), graphics.alphaToCoverage ? 1 : 0, RectListIsNoOp(graphics, shaders) ? 1 : 0);
        }
    }
    // Every early return between here and the encode is a drop: say which one for a diagnosed draw.
    struct RectDiagExit {
        bool& on; long index; bool& encoded;
        ~RectDiagExit() { if (on && !encoded) std::fprintf(stderr, "[rect-diag] #%ld NOT encoded (dropped or retired before the Metal draw)\n", index); }
    };
    bool rectDiagEncoded = false;
    RectDiagExit rectDiagExit{rectDiagThis, rectDiagIndex, rectDiagEncoded};
    if (graphics.rectList && RectListDisabled()) {
        CountSkip(Skip::RectOrTessellation);
        LogDroppedDraw("rect-list disabled", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
        return;
    }
    if (graphics.rectList && !RectListNoOpDisabled() && RectListIsNoOp(graphics, shaders)) {
            CountSkip(Skip::RectNoOp);
            Metal::Telemetry::Add(Metal::Telemetry::Counter::RectNoopRetired);
            if (Metal::Telemetry::Enabled()) {
                // A no-op rect list has no attachments by definition, so the 'target' is its shader pair.
                std::string pair;
                char kb[40];
                for (const auto* s : {vertex, fragment}) {
                    if (s == nullptr || s->program == nullptr || s->program->spirv.Words().empty()) continue;
                    std::snprintf(kb, sizeof(kb), "%s%s:%016llx", pair.empty() ? "" : " ", s == vertex ? "vs" : "ps", static_cast<unsigned long long>(CachedVariantKey(s->program->spirv.Words())));
                    pair += kb;
                }
                Metal::Telemetry::NoteRectNoopTarget(pair.empty() ? std::string("(no vs/ps)") : pair);
            }
            static std::atomic<bool> reportedNoOp = false;
            if (!reportedNoOp.exchange(true)) std::fprintf(stderr, "[gpu] rect-list draw without attachments and without memory writes: nothing to render, retired (GX-RECTLIST)\n");
            return;
    }
    Metal::DrawPath path = Metal::DrawPath::Vertex;
    if (graphics.rectList || graphics.stages.path == Graphics::ShaderPath::Tessellation || graphics.stages.path == Graphics::ShaderPath::TessellationGeometry || graphics.stages.tessellation) path = Metal::DrawPath::Tessellation;
    else if (graphics.stages.path == Graphics::ShaderPath::Geometry || graphics.stages.mesh) path = Metal::DrawPath::Mesh;
    else if (shaders.size() == 3) path = Metal::DrawPath::Geometry;  // barycentric-emulation GS
    // GX-DRAW-MESH: NGG/mesh-path draws run as a Metal mesh pipeline (drawMeshThreadgroups, AnyPS5 Draw.cpp
    // mesh groups + MeshDrawPush words). Indexed draws read through the index-buffer descriptor; a single
    // indirect record is resolved on the CPU (MeshArguments block); LDS-overflow, 8-bit, strip/fan-restart,
    // multi/count-indirect and in-place-rule mesh draws are still dropped (each with its own reason).
    const bool meshPath = path == Metal::DrawPath::Mesh;
    const bool tessellationPath = path == Metal::DrawPath::Tessellation;
    if (tessellationPath && !graphics.rectList) {
        CountSkip(Skip::RectOrTessellation);
        LogDroppedDraw("guest tessellation", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
        return;
    }
    if (meshPath) Metal::Telemetry::Add(Metal::Telemetry::Counter::DrawsMesh);
    const Graphics::CompiledShader* meshStage = nullptr;
    if (meshPath) {
        for (const auto& s : shaders)
            if (s.stage == ShaderRecompiler::ShaderStage::Mesh && meshStage == nullptr) meshStage = &s;
        const char* why = nullptr;
        if (!graphics.stages.mesh) why = "no mesh configuration";
        else if (meshStage == nullptr) why = "no mesh stage";
        else if (draw.indirect.has_value() && (([] { static const bool set = std::getenv("APS5_NO_MESH_INDIRECT") != nullptr; return set; }()) || !draw.indexed || draw.indirect->count != 1 || draw.indirect->recordBytes != 20 || draw.indirect->countIndirect || draw.indirect->vertexRule != Pm4::DrawParameters::IndirectDraw::Rule::Constant || draw.indirect->instanceRule != Pm4::DrawParameters::IndirectDraw::Rule::Constant)) why = "indirect";
        else if (draw.indexed && ([] { static const bool set = std::getenv("APS5_NO_MESH_INDEXED") != nullptr; return set; }())) why = "indexed";
        else if (draw.indexed && draw.indexSize != 2 && draw.indexSize != 4) why = "indexed 8-bit";
        else if (draw.indexed && draw.flags != 0) why = "draw modifiers";
        else if (draw.indexed && ((graphics.stages.registerValue >> 19u) & 3u) != 0) why = "indexed fast-launch";
        else if (draw.indexed && graphics.primitiveRestart && (graphics.stages.mesh->inputPrimitive == 5 || graphics.stages.mesh->inputPrimitive == 6)) why = "indexed strip/fan restart";
        else if (draw.indexed && (draw.indexAddress == 0 || !r.Guest().IsGpuMapped(draw.indexAddress, (static_cast<std::uint64_t>(draw.indexCount) * draw.indexSize + 3u) & ~std::uint64_t{3}))) why = "index buffer not GPU mapped";
        else if (meshStage->program->workgroupMemoryDwords != 0 || (fragment != nullptr && fragment->program->workgroupMemoryDwords != 0)) why = "device-memory LDS";
        else if (graphics.stages.mesh->primitivesPerGroup == 0) why = "no primitives per group";
        if (why != nullptr) {
            CountSkip(Skip::Mesh);
            LogDroppedDraw(why, graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
            static std::atomic<bool> reportedMeshSkip = false;
            if (!reportedMeshSkip.exchange(true)) std::fprintf(stderr, "[gpu] skipping unsupported mesh draw (%s); continuing with classic render paths (GX-DRAW-MESH)\n", why);
            return;
        }
    }
    {
        bool missing = false;
        for (const auto* s : {meshPath ? meshStage : vertex, tessellationControl, tessellationEvaluation, fragment}) {
            if (s == nullptr || s->program == nullptr) continue;
            const auto words = s->program->spirv.Words();
            if (words.empty()) continue;
            const auto key = CachedVariantKey(s->program->spirv);
            if (rt().Manifest().Find(key) == nullptr && SkipMissingVariant(rt(), key, words)) missing = true;
        }
        if (missing) {
            if (meshPath) LogDroppedDraw("mesh (variant missing)", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
            return;
        }
    }
    lap.Mark(DrawPart::VariantCheck);
    // PAR-STEP4 (core/DrawPrep.hpp): the run-ahead worker planned this very draw (its decode's state, its stages).
    const auto* aheadPrep = AheadPrepFor(graphics, draw.indexed, shaders, path, SubgroupStages());
    // The fragment outputs (AnyPS5 CachedFragmentOutputs -> ValidateShaders, with what the Metal target
    // provides: subgroups in fragment/compute/mesh only, barycentrics, argument-buffer indexing, clip
    // distances, layer/viewport export; no 64-bit atomics, geometry stage or cull distances).
    std::uint32_t fragmentOutputs = 0;
    if (aheadPrep != nullptr) {
        fragmentOutputs = aheadPrep->fragmentOutputs;
        Metal::Telemetry::Add(Metal::Telemetry::Counter::ValidateCalls);
        Metal::Telemetry::Add(Metal::Telemetry::Counter::ValidateMemoHits);
    } else if (meshPath) {
        if (fragment != nullptr) {
            // perf: the location mask is a pure function of the module, keyed by its (memoized) content hash; the
            // SPIR-V walk used to run on every draw (2.3% of the CP). APS5_NO_FRAG_OUTPUT_MEMO=1 re-parses.
            static const bool noMemo = std::getenv("APS5_NO_FRAG_OUTPUT_MEMO") != nullptr;
            const auto words = fragment->program->spirv.Words();
            if (noMemo) {
                fragmentOutputs = FragmentOutputLocations(words);
            } else {
                static std::mutex memoMutex;
                static std::unordered_map<std::uint64_t, std::uint32_t> memo;
                const auto key = CachedVariantKey(words);
                std::optional<std::uint32_t> hit;
                {
                    const std::lock_guard lock(memoMutex);
                    if (const auto found = memo.find(key); found != memo.end()) hit = found->second;
                }
                if (hit) {
                    fragmentOutputs = *hit;
                } else {
                    fragmentOutputs = FragmentOutputLocations(words);
                    const std::lock_guard lock(memoMutex);
                    if (memo.size() > 65536) memo.clear();
                    memo.emplace(key, fragmentOutputs);
                }
            }
        }
        Require(fragmentOutputs >> Metal::MaxColorAttachments == 0, "fragment output beyond the attachment limit");
    } else if (path == Metal::DrawPath::Vertex || path == Metal::DrawPath::Tessellation) {
        Require(vertex != nullptr, "vertex-path draw without a vertex stage");
        fragmentOutputs = VertexPathFragmentOutputs(shaders, graphics, SubgroupStages(), true);
    }

    lap.Mark(DrawPart::Validate);
    // 2. Graphics::State -> DrawPlan (core/DrawState: refusals for rect lists, tessellation, GS, ...).
    std::optional<Metal::DrawPlan> plannedHere;
    if (aheadPrep == nullptr) plannedHere.emplace(Metal::PlanDraw(DrawStateInputOf(path, graphics, draw.indexed, fragmentOutputs, fragment)));
    const Metal::DrawPlan& plan = aheadPrep != nullptr ? aheadPrep->plan : *plannedHere;

    // 3. The Metal draw call and its index buffer (core/DrawDispatch: primitive mapping, refusals of mesh
    // and indirect draws, index translation).
    Metal::DrawCallInput call;
    call.indexed = draw.indexed;
    call.indexAddress = draw.indexAddress;
    call.count = draw.indexCount;
    call.indexSize = draw.indexSize;
    call.instanceCount = draw.instanceCount;
    call.firstVertex = draw.firstVertex;
    call.firstInstance = draw.firstInstance;
    call.flags = draw.flags;
    call.indirect = draw.indirect.has_value();
    Metal::DrawCommandPlan command;
    std::uint32_t meshGroups = 0;
    Metal::MeshDrawArgs meshArgs;
    bool meshGpuDeferred = false;          // perf2: indirect record resolved on the GPU (MeshGpuIndirectEnabled)
    MTL::Buffer* meshIndirectBuffer = nullptr;
    std::uint64_t meshIndirectOffset = 0;
    if (meshPath) {
        // AnyPS5 Graphics/Draw.cpp: input primitive size and step (strips/fans step 1), groups of
        // primitivesPerGroup; the instances run as the second grid dimension (Metal::PlanMeshDraw). An indirect
        // draw reads its single record here, after the writers of the argument bytes retired.
        const auto& mc = *graphics.stages.mesh;
        const Metal::MeshPlanConfig planConfig{mc.inputPrimitive, mc.primitivesPerGroup};
        if (draw.indirect.has_value() && MeshGpuIndirectEnabled() && draw.indirect->recordBytes >= 12) {
            // Upper bound over every record (count <= indexCount, first >= 0); the GPU computes the real block.
            meshArgs = Metal::PlanMeshDraw(planConfig, draw.indexCount, {draw.indexCount, 1u, 0u});
            meshGpuDeferred = true;
        } else if (draw.indirect.has_value()) {
            const auto& ind = *draw.indirect;
            {
                Metal::Telemetry::Scope waitTimer(Metal::Telemetry::Counter::IndirectWaitUsSum);
                waitForAccess(ind.arguments, ind.recordBytes, false);
            }
            std::uint32_t record[5]{};
            std::memcpy(record, GuestBytes(ind.arguments, ind.recordBytes).data(), std::min<std::size_t>(sizeof(record), ind.recordBytes));
            meshArgs = Metal::PlanMeshDraw(planConfig, draw.indexCount, {record[0], record[1], record[2]});
        } else {
            meshArgs = Metal::PlanMeshDraw(planConfig, draw.indexCount, {draw.indexCount, draw.instanceCount, 0u});
        }
        if (meshArgs.groups == 0) return;  // no complete primitive / no instances: nothing drawn
        meshGroups = meshArgs.groups;
        command.instanceCount = meshArgs.instances;
        command.baseInstance = draw.indirect.has_value() ? draw.indirect->instanceConstant : draw.firstInstance;
    } else {
        command = Metal::PlanDrawCommand(call, plan, graphics.primitiveRestart, false);
    }
    if (command.nothing) return;
    Require(fragment != nullptr || !plan.rasterizationEnabled || graphics.colors.empty(), "a draw with color targets and no pixel stage");
    lap.Mark(DrawPart::Plan);

    // Guest indices the CPU needs (highest index for the vertex fetch ranges, rewrites, scans): read after
    // their GPU writers (AnyPS5 reads them through the checked guest path / its snapshot cache too).
    std::optional<Metal::HostIndices> hostIndices;
    std::uint32_t maxIndex = 0;
    if (meshPath) {
        // The mesh stage fetches its own vertices (no vertex descriptor, no index rewrite).
    } else if (!command.indexedCall) {
        maxIndex = command.vertexStart + command.vertexCount - 1u;  // overflow checked by PlanDrawCommand
    } else if (command.generatedFan) {
        Require(draw.firstVertex <= std::numeric_limits<std::uint32_t>::max() - (command.guestIndexCount - 1u), "auto draw vertex range overflow");
        maxIndex = draw.firstVertex + command.guestIndexCount - 1u;
        hostIndices = Metal::TranslateIndices(command, {});
    } else {
        Require(r.Guest().IsGpuMapped(command.indexAddress, command.indexBytes) || !command.inPlace, "index buffer is not GPU mapped");
        lap.Sub(DrawPart::IndexWait, [&] { waitForAccess(command.indexAddress, command.indexBytes, false); });
        if (lap.on) {
            DrawParts().indexedScans.fetch_add(1, std::memory_order_relaxed);
            DrawParts().indexBytes.fetch_add(command.indexBytes, std::memory_order_relaxed);
        }
        const auto guestIndices = GuestBytes(command.indexAddress, command.indexBytes);
        const auto highest = Metal::HighestIndex(guestIndices, command.guestIndexSize, command.restart);
        if (!highest) return;  // every index restarts: nothing drawn (AnyPS5 inputs.nothing)
        Require(draw.firstVertex <= std::numeric_limits<std::uint32_t>::max() - *highest, "indexed draw vertex range overflow");
        maxIndex = *highest + draw.firstVertex;
        hostIndices = Metal::TranslateIndices(command, guestIndices);
        if (hostIndices && hostIndices->count == 0) return;  // compaction left no complete primitive
    }

    lap.Mark(DrawPart::IndexScan);
    // 4. Vertex layout (AnyPS5 BuildVertexInputLayout / prepareDrawInputs fetch ranges, zero copy).
    static const std::remove_cvref_t<decltype(vertex->program->vertexAttributes)> noAttributes;
    const auto& attributes = meshPath ? noAttributes : vertex->program->vertexAttributes;
    std::vector<Metal::VertexAttributeInput> fetchInputs;
    std::vector<Metal::VertexFetchRange> fetchRanges;
    for (const auto& a : attributes) {
        const auto format = Graphics::DecodeVertexFormat(a);
        Metal::VertexAttributeInput v;
        v.location = a.location;
        v.vkFormat = static_cast<std::uint32_t>(format.format);
        v.formatBytes = format.bytes;
        const auto& f = a.resource.fields;
        v.address = f[0] | (static_cast<std::uint64_t>(f[1] & 0xffffu) << 32u);
        v.stride = (f[1] >> 16u) & 0x3fffu;
        v.records = f[2];
        v.perInstance = a.fetchIndex == 1;
        v.null = Graphics::NullVertexDescriptor(a) || Graphics::VertexFetchOutOfRange(a);
        Metal::VertexFetchRange range;
        if (!v.null) {
            const auto bytes = Graphics::VertexBufferReadSize(a, maxIndex, draw.instanceCount, draw.firstInstance);
            const auto firstByte = Graphics::VertexBufferReadOffset(a, draw.firstVertex, draw.firstInstance);
            const auto valid = v.stride != 0 ? std::min<std::uint64_t>(static_cast<std::uint64_t>(v.records) * v.stride, bytes) : bytes;
            range.begin = v.address + firstByte;
            range.end = v.address + bytes;
            range.valid = valid > firstByte ? valid - firstByte : 0;
        }
        fetchInputs.push_back(v);
        fetchRanges.push_back(range);
    }
    const auto layout = Metal::PlanVertexLayout(fetchInputs, fetchRanges, shaderc::MslAbi::FirstVertexBufferIndex, 30);
    lap.Mark(DrawPart::VertexLayout);

    // 5. AOT variants and the render pipeline of every recording.
    const auto variantOf = [&](const ShaderRecompiler::RecompileResult& program, const char* stage) -> const Metal::ShaderVariant& {
        const auto words = program.spirv.Words();
        Require(!words.empty(), std::string(stage) + " stage without a compiled SPIR-V module");
        const auto key = CachedVariantKey(program.spirv);
        const auto* found = r.Manifest().Find(key);
        if (found == nullptr) throw Metal::VariantMissing(key, DumpMissingModule(key, words));
        Require(found->reflection.stage == stage, "variant " + found->reflection.mslEntry + " is not a " + stage + " function");
        return *found;
    };
    const Graphics::CompiledShader* front = meshPath ? meshStage : vertex;
    Require(front != nullptr, tessellationPath ? "tessellation draw without a vertex/local stage" : "draw without a front stage");
    const auto& vertexVariant = variantOf(*front->program, meshPath ? "mesh" : "vertex");
    const Metal::ShaderVariant* controlVariant = nullptr;
    const Metal::ShaderVariant* evaluationVariant = nullptr;
    if (tessellationPath) {
        Require(tessellationControl != nullptr && tessellationEvaluation != nullptr, "tessellation draw without control/evaluation stages");
        controlVariant = &variantOf(*tessellationControl->program, "tessellation-control");
        evaluationVariant = &variantOf(*tessellationEvaluation->program, "tessellation-evaluation");
        Require(!vertexVariant.reflection.tessellationEntry.empty(), "vertex variant needs re-harvesting for tessellation");
        for (const auto* variant : {&vertexVariant, controlVariant, evaluationVariant})
            Require(variant->reflection.tessellationAbi == shaderc::MslAbi::TessellationAbiVersion, "tessellation variant needs re-harvesting for the raw stage ABI");
        Require(layout.attributes.empty(), "rect-list compute vertex fetch needs a stage-input descriptor");
    }
    // A pipeline without rasterisation (CULL_MODE_FRONT_AND_BACK on triangles: only the vertex work runs)
    // gets no fragment function, and the pixel stage's resources are not bound.
    if (!plan.rasterizationEnabled) fragment = nullptr;
    const Metal::ShaderVariant* fragmentVariant = fragment != nullptr ? &variantOf(*fragment->program, "fragment") : nullptr;
    std::vector<Metal::FunctionConstant> constants;
    if (!tessellationPath) AddConstants(constants, *front->program, vertexVariant.reflection);
    if (tessellationPath) AddConstants(constants, *tessellationEvaluation->program, evaluationVariant->reflection);
    if (fragment != nullptr) AddConstants(constants, *fragment->program, fragmentVariant->reflection);
    Metal::RenderPipelineInput pipelineInput;
    pipelineInput.kind = meshPath ? Metal::PipelineKind::Mesh : tessellationPath ? Metal::PipelineKind::Tessellation : Metal::PipelineKind::Classic;
    pipelineInput.vertexOrMesh = tessellationPath ? evaluationVariant->key : vertexVariant.key;
    pipelineInput.fragment = fragmentVariant != nullptr ? fragmentVariant->key : 0;
    pipelineInput.colorFormats = plan.colorFormats;
    pipelineInput.depthFormat = static_cast<std::uint32_t>(plan.depthFormat.depthFormat);
    pipelineInput.stencilFormat = static_cast<std::uint32_t>(plan.depthFormat.stencilFormat);
    pipelineInput.sampleCount = plan.sampleCount;
    pipelineInput.alphaToCoverage = plan.alphaToCoverage;
    pipelineInput.rasterizationEnabled = plan.rasterizationEnabled;
    pipelineInput.topologyClass = static_cast<std::uint32_t>(plan.topology.topologyClass);
    pipelineInput.tessellationControlPoints = plan.patchOutputControlPoints;
    pipelineInput.tessellationPartitionMode = MTL::TessellationPartitionModeInteger;
    pipelineInput.tessellationWinding = MTL::WindingClockwise;
    pipelineInput.negativeOneToOne = graphics.negativeOneToOne;
    if (!meshPath) pipelineInput.vertex = Metal::DescribeVertexLayout(layout);
    pipelineInput.constants = constants;
    std::vector<MTL::RenderPipelineState*> pipelines;
    for (const auto& pass : plan.passes) {
        pipelineInput.blends = pass.blends;
        if (!meshPath) {
            pipelines.push_back(r.RenderPipeline(Metal::MakeRenderPipelineKey(pipelineInput), tessellationPath ? *evaluationVariant : vertexVariant, nullptr, fragmentVariant));
            continue;
        }
        // Nothing of this draw is recorded yet: a mesh pipeline Metal refuses (interface mismatch between the
        // mesh and pixel functions, limits) drops the draw with its reason instead of ending the boot.
        try {
            pipelines.push_back(r.RenderPipeline(Metal::MakeRenderPipelineKey(pipelineInput), vertexVariant, nullptr, fragmentVariant));
        } catch (const std::exception& e) {
            CountSkip(Skip::Mesh);
            static std::mutex m;
            static std::unordered_set<std::uint64_t> seen;
            const std::lock_guard lock(m);
            if (seen.insert(vertexVariant.key ^ (fragmentVariant != nullptr ? fragmentVariant->key * 31u : 0u)).second) std::fprintf(stderr, "[gpu] dropped mesh draw: pipeline refused: %s (GX-DRAW-MESH)\n", e.what());
            return;
        }
    }

    // Mesh grid limit: a grid over the pipelines' maxTotalThreadgroupsPerMeshGrid is split into chunks of
    // groupsPerChunk groups (each with its own MeshArguments block, see the push words below).
    if (meshGpuDeferred) {
        std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
        for (auto* pipeline : pipelines) limit = std::min<std::uint64_t>(limit, pipeline->maxTotalThreadgroupsPerMeshGrid());
        const auto& ind = *draw.indirect;
        const auto ref = r.ReferenceGuest(ind.arguments, 12);
        const Metal::MeshPlanConfig cfg{graphics.stages.mesh->inputPrimitive, graphics.stages.mesh->primitivesPerGroup};
        if (limit != 0 && meshGroups <= limit && ref.has_value() && ref->offset % 4 == 0) {
            const auto slot = MeshIndirectSlot(r);
            meshIndirectBuffer = slot.first;
            meshIndirectOffset = slot.second;
            if (r.PassProfiling()) r.PassTag("mesh-indirect");
            auto* compute = r.ComputeEncoder({Metal::ResourceUse{ref->window, false, ind.arguments, ind.arguments + 12, false},
                                              Metal::ResourceUse{kMeshIndirectRingId, false, meshIndirectOffset, meshIndirectOffset + kMeshIndirectSlotBytes, true, true}});
            compute->setComputePipelineState(MeshIndirectPipeline(r));
            compute->setBuffer(r.WindowBuffer(ref->window), ref->offset, 0);
            compute->setBuffer(meshIndirectBuffer, meshIndirectOffset, 1);
            const std::uint32_t params[8] = {draw.indexCount, cfg.InputSize(), cfg.Step(), cfg.primitivesPerGroup, static_cast<std::uint32_t>(std::min<std::uint64_t>(limit, 0xffffffffull)), 0u, 0u, 0u};
            compute->setBytes(params, sizeof params, 2);
            compute->dispatchThreads(MTL::Size::Make(1, 1, 1), MTL::Size::Make(1, 1, 1));
        } else {
            meshGpuDeferred = false;
            {
                Metal::Telemetry::Scope waitTimer(Metal::Telemetry::Counter::IndirectWaitUsSum);
                waitForAccess(ind.arguments, ind.recordBytes, false);
            }
            std::uint32_t record[5]{};
            std::memcpy(record, GuestBytes(ind.arguments, ind.recordBytes).data(), std::min<std::size_t>(sizeof(record), ind.recordBytes));
            meshArgs = Metal::PlanMeshDraw(cfg, draw.indexCount, {record[0], record[1], record[2]});
            if (meshArgs.groups == 0) return;
            meshGroups = meshArgs.groups;
            command.instanceCount = meshArgs.instances;
        }
    }
    std::uint32_t groupsPerChunk = meshGroups;
    if (meshPath) {
        std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
        for (auto* pipeline : pipelines) limit = std::min<std::uint64_t>(limit, pipeline->maxTotalThreadgroupsPerMeshGrid());
        if (limit != 0 && static_cast<std::uint64_t>(meshGroups) * meshArgs.instances > limit) {
            groupsPerChunk = static_cast<std::uint32_t>(std::min<std::uint64_t>(meshGroups, limit / meshArgs.instances));
            if (groupsPerChunk == 0) {
                CountSkip(Skip::Mesh);
                LogDroppedDraw("mesh grid instances over the pipeline limit", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
                return;
            }
            static std::atomic<bool> reportedChunk = false;
            if (!reportedChunk.exchange(true)) std::fprintf(stderr, "[gpu] mesh draw of %u groups x %u instances exceeds the pipeline grid limit %llu: split into chunks of %u groups; gl_PrimitiveID restarts per chunk (GX-DRAW-MESH)\n", meshGroups, meshArgs.instances, static_cast<unsigned long long>(limit), groupsPerChunk);
        }
    }
    const std::uint32_t meshChunks = meshPath ? Metal::MeshChunkCount(meshArgs, groupsPerChunk) : 0;
    Metal::Telemetry::Add(Metal::Telemetry::Counter::MeshChunks, meshChunks);
    // 6. Render targets (core/RenderTargets + HostTargets): metadata readings, host textures (uploads are
    // recorded here, before the pass), then the stages' resources (sampled images may record uploads too).
    lap.Mark(DrawPart::Pipelines);
    auto& textures = *state->textures;
    textures.BeginCommand();
    Metal::RenderTargetInput targets;
    targets.renderWidth = graphics.renderExtent.width;
    targets.renderHeight = graphics.renderExtent.height;
    targets.renderLayers = graphics.renderLayers;
    targets.samples = graphics.samples;
    for (const auto& c : graphics.colors) {
        Metal::ColorTargetInput t;
        t.address = c.address;
        t.width = c.extent.width;
        t.height = c.extent.height;
        t.vkFormat = static_cast<std::uint32_t>(c.format);
        t.elementBytes = c.elementBytes;
        t.exportIndex = c.exportIndex;
        t.surfaceAddress = c.surfaceAddress;
        t.surfaceWidth = c.surfaceExtent.width;
        t.surfaceHeight = c.surfaceExtent.height;
        t.mipCount = c.mipCount;
        t.mip = c.mip;
        t.mipTail = c.mipTail;
        t.depth = c.depth;
        t.depthSlice = c.depthSlice;
        t.arrayAddress = c.arrayAddress;
        t.arrayLastSlice = c.arrayLastSlice;
        t.arraySlice = c.arraySlice;
        t.layers = c.layers;
        t.samples = c.samples;
        t.proxied = !Metal::MapFormat(t.vkFormat)->colorRenderable;
        // DCC keys (AnyPS5 colorKeyCount / ByteKeys) and CMASK (readCmask), read after their writers.
        if (c.dccAddress != 0) {
            const bool r64kbx = Graphics::ColorTextureTileMode(c.tileMode) == Graphics::TextureTileMode::kR64KBX;
            t.dccAddress = c.dccAddress;
            t.dccKeyBytes = Metal::ColorTargetKeyCount(r64kbx, c.elementBytes, c.extent.width, c.extent.height, c.bytes, c.mipCount, c.depth, c.dccPipeAligned);
            Metal::DccKeyState keys{};
            if (const auto known = knownMetadata(t.dccAddress, t.dccKeyBytes, lap)) {
                keys = Metal::ClassifyDccKeys(std::span<const std::uint8_t>(&*known, 1));
            } else {
                lap.Sub(DrawPart::TargetWait, [&] { waitForAccess(t.dccAddress, t.dccKeyBytes, false); });
                const auto keyBytes = GuestBytes(t.dccAddress, t.dccKeyBytes);
                keys = Metal::ClassifyDccKeys(std::span(reinterpret_cast<const std::uint8_t*>(keyBytes.data()), keyBytes.size()));
            }
            if (keys == Metal::DccKeyState::Uncompressed) {
                t.contents = Metal::TargetContents::Stored;
            } else if (Metal::IsDccClearState(keys)) {
                const auto texel = Metal::ClearTexel(t.vkFormat, c.elementBytes, keys, c.dccAlphaOnMsb, c.clearWords);
                Require(texel.has_value(), "the target's format has no encoding of its DCC clear code");
                t.contents = Metal::TargetContents::FastCleared;
                t.clearTexel = *texel;
            } else {
                t.contents = Metal::TargetContents::Compressed;
                // GX-DCC-PASS diagnosis: the key histogram of a target refused as compressed, once per target.
                static std::mutex m;
                static std::unordered_set<std::uint64_t> seen;
                const std::lock_guard lock(m);
                if (seen.insert(t.dccAddress ^ (static_cast<std::uint64_t>(t.dccKeyBytes) << 40)).second) {
                    const auto keyBytes = GuestBytes(t.dccAddress, t.dccKeyBytes);  // read above (a known uniform fill never classifies as compressed)
                    std::array<std::uint64_t, 256> hist{};
                    std::size_t firstOther = keyBytes.size(), lastFf = 0;
                    for (std::size_t i = 0; i < keyBytes.size(); ++i) {
                        const auto v = static_cast<std::uint8_t>(keyBytes[i]);
                        ++hist[v];
                        if (v != static_cast<std::uint8_t>(keyBytes[0]) && firstOther == keyBytes.size()) firstOther = i;
                        if (v == 0xff) lastFf = i;
                    }
                    std::string top;
                    for (int n = 0; n < 6; ++n) {
                        const auto it = std::max_element(hist.begin(), hist.end());
                        if (*it == 0) break;
                        char b[32];
                        std::snprintf(b, sizeof(b), " %02x:%llu", static_cast<unsigned>(it - hist.begin()), static_cast<unsigned long long>(*it));
                        top += b;
                        *it = 0;
                    }
                    std::fprintf(stderr, "[gpu] dcc mixed: rt=%llx dcc=%llx keyBytes=%llu surfBytes=%llu %ux%u d%u mips%u pipeAligned%d tile%u key0=%02x firstOther=%zu lastFF=%zu hist%s\n",
                                 static_cast<unsigned long long>(c.address), static_cast<unsigned long long>(t.dccAddress), static_cast<unsigned long long>(t.dccKeyBytes), static_cast<unsigned long long>(c.bytes),
                                 c.extent.width, c.extent.height, c.depth, c.mipCount, c.dccPipeAligned ? 1 : 0, static_cast<unsigned>(c.tileMode), static_cast<unsigned>(static_cast<std::uint8_t>(keyBytes[0])), firstOther, lastFf, top.c_str());
                }
                // GX-DCC-MIXED: the host never writes compressed DCC data, so mixed keys are uncompressed blocks plus
                // partial clear codes (seen with APS5_DEFER_TARGET_WRITEBACKS, where the keys are not rewritten on
                // write-back). The host texture / guest bytes hold the contents: load them as stored instead of
                // ending the process. APS5_THROW_ON_DCC_MIXED=1 restores the GX-DCC-PASS throw.
                static const bool throwMixed = std::getenv("APS5_THROW_ON_DCC_MIXED") != nullptr;
                if (!throwMixed) t.contents = Metal::TargetContents::Stored;
            }
        }
        if (c.cmaskAddress != 0 && t.contents == Metal::TargetContents::Stored) {
            const Graphics::CmaskLayout cmask(c.extent.width, c.extent.height);
            Require(c.cmaskBytes == cmask.Bytes(), "CMASK size differs from the color target's CMASK layout");
            t.cmaskAddress = c.cmaskAddress;
            t.cmaskBytes = c.cmaskBytes;
            Metal::CmaskState state;
            if (const auto known = knownMetadata(t.cmaskAddress, t.cmaskBytes, lap)) {
                state = Metal::ReadCmask(std::vector<std::byte>(static_cast<std::size_t>(t.cmaskBytes), static_cast<std::byte>(*known)), cmask);
            } else {
                lap.Sub(DrawPart::TargetWait, [&] { waitForAccess(t.cmaskAddress, t.cmaskBytes, false); });
                state = Metal::ReadCmask(GuestBytes(t.cmaskAddress, t.cmaskBytes), cmask);
            }
            if (state.kind == Metal::CmaskState::Kind::Cleared) {
                Require(c.dccAddress == 0, "CMASK fast clear of a DCC color target, whose clear belongs in its DCC keys");
                const auto texel = Metal::ClearTexel(t.vkFormat, c.elementBytes, Metal::DccKeyState::ClearRegister, c.dccAlphaOnMsb, c.clearWords);
                Require(texel.has_value(), "the target's CMASK clear has no texel encoding");
                t.contents = Metal::TargetContents::FastCleared;
                t.clearTexel = *texel;
            } else if (state.kind == Metal::CmaskState::Kind::Partial) {
                t.contents = Metal::TargetContents::PartlyCleared;
            }
        }
        targets.colors.push_back(t);
    }
    Metal::HtileTarget htileTarget;
    Metal::DepthLoad depthLoad;
    if (graphics.depth) {
        const auto& d = *graphics.depth;
        Metal::DepthTargetInput t;
        t.address = d.address;
        t.stencilAddress = d.stencilAddress;
        t.width = d.extent.width;
        t.height = d.extent.height;
        t.vkFormat = static_cast<std::uint32_t>(d.format);
        t.samples = d.samples;
        t.clearDepth = d.clearDepth;
        t.clearStencil = d.clearStencil;
        t.htileAddress = d.htileAddress;
        // HTILE clear state (GX-DRAW-HTILE-CLEAR): AnyPS5's DepthSurface bookkeeping, fed by the Driver's
        // NoteDepthMetadataFill / NoteHtileDepthClear / NoteMemoryValueFill (MetalDepthSurface.cpp). A cleared
        // aspect becomes a Clear load action with this draw's DB_DEPTH_CLEAR / DB_STENCIL_CLEAR (AnyPS5
        // DepthSurfaceView), else Load; partial or unknown state refuses (GX-DRAW-HTILE-PARTIAL / -UNKNOWN).
        htileTarget.htileAddress = d.htileAddress;
        htileTarget.width = d.extent.width;
        htileTarget.height = d.extent.height;
        htileTarget.htileStencil = d.htileStencil;
        htileTarget.hasDepth = plan.depthFormat.depthFormat != Metal::Mtl::PixelFormatInvalid;
        htileTarget.hasStencil = plan.depthFormat.stencilFormat != Metal::Mtl::PixelFormatInvalid;
        htileTarget.clearDepth = d.clearDepth;
        htileTarget.clearStencil = d.clearStencil;
        // First sight of the surface: its guest HTILE words, read after the fills/kernels that wrote them and
        // outside the tracker's lock (waitForAccess may wait for the GPU and reap).
        std::optional<std::span<const std::byte>> htileWords;
        bool readHtile = false;
        {
            std::lock_guard lock(Metal::DepthClearsMutex());
            readHtile = Metal::DepthClears().NeedsGuestRead(htileTarget);
        }
        const auto htileBytes = Metal::HtileMetadataBytes(htileTarget.width, htileTarget.height);
        if (readHtile && r.Guest().IsGpuMapped(htileTarget.htileAddress, htileBytes)) {
            lap.Sub(DrawPart::TargetWait, [&] { waitForAccess(htileTarget.htileAddress, htileBytes, false); });
            htileWords = GuestBytes(htileTarget.htileAddress, htileBytes);
        }
        {
            std::lock_guard lock(Metal::DepthClearsMutex());
            depthLoad = Metal::DepthClears().Plan(htileTarget, [&](std::uint64_t address, std::uint64_t bytes) -> std::optional<std::span<const std::byte>> {
                if (!htileWords || address != htileTarget.htileAddress || bytes != htileBytes) return std::nullopt;
                return htileWords;
            });
        }
        t.depthCleared = depthLoad.depthClear;
        t.stencilCleared = depthLoad.stencilClear;
        targets.depth = t;
    }
    lap.Mark(DrawPart::TargetMeta);
    std::optional<decltype(Metal::PlanRenderTargets(targets, plan))> plannedTargets;
    try {
        plannedTargets.emplace(Metal::PlanRenderTargets(targets, plan));
    } catch (const Metal::MetalBackendError& e) {
        // APS5_MIPTAIL_RT=1 (experimental): a mip-tail target that PlanRenderTargets now accepts can still fail its
        // extent / surface consistency Requires. Drop that draw like the old GX-RT-MIPTAIL path instead of
        // ending the process. NotImplemented (derived) goes through the unchanged handler below.
        static const bool tailRt = EnvFlag("APS5_MIPTAIL_RT");
        const bool hasTail = std::any_of(graphics.colors.begin(), graphics.colors.end(), [](const Graphics::ColorTarget& c) { return c.mipTail; });
        if (dynamic_cast<const Metal::NotImplemented*>(&e) == nullptr && tailRt && hasTail && !meshPath) {
            CountSkip(Skip::MipTail);
            static std::atomic<bool> reportedTailRt = false;
            if (!reportedTailRt.exchange(true)) std::fprintf(stderr, "[gpu] APS5_MIPTAIL_RT: mip-tail draw dropped: %s\n", e.what());
            return;
        }
        const auto* ni = dynamic_cast<const Metal::NotImplemented*>(&e);
        if (ni == nullptr) throw;
        const Metal::NotImplemented& ne = *ni;
        // Best-effort boot (APS5_SKIP_MISSING_VARIANTS): a draw into a packed mip tail (GX-RT-MIPTAIL, still
        // open: the host level would have to be written back into the tail's packed layout) is dropped like
        // the other best-effort skips instead of aborting the frame. Nothing is recorded yet at this point.
        static const bool bestEffort = std::getenv("APS5_SKIP_MISSING_VARIANTS") != nullptr;
        if (!meshPath && bestEffort && std::strcmp(ne.item, "GX-RT-MIPTAIL") == 0) {
            CountSkip(Skip::MipTail);
            if (Metal::Telemetry::Enabled()) {
                const auto tail = std::find_if(graphics.colors.begin(), graphics.colors.end(), [](const Graphics::ColorTarget& c) { return c.mipTail; });
                if (tail != graphics.colors.end()) Metal::Telemetry::NoteMipTailTarget(tail->address);
                else if (!graphics.colors.empty()) Metal::Telemetry::NoteMipTailTarget(graphics.colors.front().address);
                else if (graphics.depth) Metal::Telemetry::NoteMipTailTarget(graphics.depth->address);
                else Metal::Telemetry::NoteMipTailTarget(0);
            }
            LogDroppedDraw("mip tail (GX-RT-MIPTAIL)", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
            static std::atomic<bool> reportedTail = false;
            if (!reportedTail.exchange(true)) std::fprintf(stderr, "[gpu] dropped draw: %s\n", e.what());
            return;
        }
        if (!meshPath) throw;
        // Nothing recorded yet: the mesh draw is dropped with the render-target item that refused it.
        CountSkip(Skip::Mesh);
        LogDroppedDraw("mesh (render targets refused)", graphics, draw, shaders, [&](std::uint64_t key) { return r.Manifest().Find(key) != nullptr; });
        static std::atomic<bool> reported = false;
        if (!reported.exchange(true)) std::fprintf(stderr, "[gpu] dropped mesh draw: %s\n", e.what());
        return;
    }
    const auto& targetPlan = *plannedTargets;
    std::array<std::optional<Metal::HostTargetSurface>, 10> surfaces;
    for (std::size_t slot = 0; slot < Metal::MaxColorAttachments; ++slot) {
        if (!targetPlan.colors[slot]) continue;
        const auto found = std::find_if(graphics.colors.begin(), graphics.colors.end(), [&](const Graphics::ColorTarget& c) { return c.exportIndex == slot; });
        Require(found != graphics.colors.end(), "planned color attachment without its color target");
        const auto surface = found->arrayLastSlice != 0 ? ArraySurfaceForTarget(*found) : Graphics::SurfaceForTarget(*found);
        try {
            surfaces[slot] = Metal::PlanColorTargetSurface(*targetPlan.colors[slot], surface, static_cast<std::uint32_t>(Graphics::ResolveTextureFormat(surface.format)));
        } catch (const Metal::MetalBackendError& e) {
            if (std::string_view(e.what()).find("colour target surface resolves to another MTLPixelFormat") != std::string_view::npos) {
                CountSkip(Skip::ColorMismatch);
                static std::atomic<bool> reportedColorMismatch = false;
                if (!reportedColorMismatch.exchange(true)) std::fprintf(stderr, "[gpu] skipping color-target format mismatch draw; continuing with other render paths\n");
                {
                    static std::mutex m;
                    static std::unordered_set<std::string> seen;
                    const std::lock_guard lock(m);
                    std::string pair = std::string(e.what()).substr(std::string_view(e.what()).find("surface "));
                    if (seen.insert(pair).second) std::fprintf(stderr, "[gpu] colour mismatch: %s (CB VkFormat %u, packing %u, uintExport %d)\n", pair.c_str(), static_cast<unsigned>(found->format), static_cast<unsigned>(found->packing), found->uintExport ? 1 : 0);
                }
                return;
            }
            throw;
        }
    }
    if (targetPlan.depth) surfaces[8] = Metal::PlanDepthTargetSurface(*targetPlan.depth);
    if (targetPlan.stencil && !targetPlan.packedDepthStencil) surfaces[9] = Metal::PlanDepthTargetSurface(*targetPlan.stencil);
    // perf (GX-TARGET-DIRTY): only an attachment the pass can store to becomes authoritative (needs a write-back
    // before it is sampled as a texture / flushed at the batch end). Every bind used to dirty every attachment,
    // so a read-only depth bind (depth test only, sampled as R32F by the same draw) cost a 4K write-back + re-detile
    // per draw. Conservative: any non-zero colour write mask, depth write, stencil test with a write mask, or a
    // pending clear counts as a store. APS5_TARGET_ALWAYS_DIRTY=1 restores the old rule.
    std::array<bool, 10> storesTo;
    storesTo.fill(true);
    static const bool targetAlwaysDirty = std::getenv("APS5_TARGET_ALWAYS_DIRTY") != nullptr;
    if (!targetAlwaysDirty) {
        for (std::size_t slot = 0; slot < Metal::MaxColorAttachments; ++slot) {
            if (!targetPlan.colors[slot]) continue;
            bool stores = targetPlan.colors[slot]->clear.has_value();
            for (const auto& pass : plan.passes) stores = stores || pass.blends[slot].writeMask != 0;
            storesTo[slot] = stores;
        }
        const auto& ds = plan.depthStencil;
        const bool stencilStores = ds.stencilTest && ((ds.front.writeMask | ds.back.writeMask) & 0xffu) != 0;
        bool depthStores = false, stencilPlaneStores = false;
        if (targetPlan.depth) depthStores = targetPlan.depth->clear.has_value() || ds.depthWrite;
        if (targetPlan.stencil) stencilPlaneStores = targetPlan.stencil->clear.has_value() || stencilStores;
        if (targetPlan.packedDepthStencil) {
            storesTo[8] = storesTo[9] = depthStores || stencilPlaneStores;  // one texture carries both aspects
        } else {
            storesTo[8] = depthStores;
            storesTo[9] = stencilPlaneStores;
        }
    }
    // GX-NOEFFECT-DRAW (perf): a draw that cannot change any memory is retired before its targets are provisioned
    // and its resources bound. The gameplay frame (q3 pass dump, flip 1322) holds 527 draws of one shader pair
    // (vs 70ede16.. / ps 65a171a.., 'c0+ds' passes of one draw each, colour writes off, no depth write) that look like
    // UE4 occlusion-query bounding boxes (UNVERIFIED: confirm with the no_effect drop counter and a pass dump).
    // Their only GPU effect is the ZPASS sample count: with synthesized counts (APS5_OCCLUSION_SYNTH) nothing observes
    // it, and with real counts (GX-OCCLUSION-REAL) only the draws inside an open query bracket are observed, so those
    // are never retired here; each was a 1-draw render pass reloading and storing the 720p depth/stencil planes.
    // State-based rule, no shader identity: the draw is retired only when no attachment can be stored (every colour
    // slot: write mask 0 in every recording and no pending clear; depth: no depth write and no pending clear;
    // stencil: no stencil test with a non-zero write mask and no pending clear; i.e. storesTo, the same
    // conservative rule that decides which attachments become authoritative), no metadata expansion is planned,
    // and no stage's SPIR-V can store to memory (storage/physical/uniform/image pointers, image writes, atomics,
    // memory copies; SpirvWritesMemory, unknown pointers count as stores). Mesh draws and APS5_TARGET_ALWAYS_DIRTY
    // are never retired. APS5_NO_NOEFFECT_DRAW=1 restores the old behaviour.
    if (!meshPath && !targetAlwaysDirty && !occlusionCounting.load(std::memory_order_relaxed)) {
        static const bool noEffectOff = std::getenv("APS5_NO_NOEFFECT_DRAW") != nullptr;
        if (!noEffectOff) {
            bool stores = !targetPlan.expand.empty();
            for (std::size_t slot = 0; slot < Metal::MaxColorAttachments; ++slot)
                if (targetPlan.colors[slot]) stores = stores || storesTo[slot];
            if (targetPlan.depth || targetPlan.stencil) stores = stores || storesTo[8] || storesTo[9];
            // Every compiled stage of the draw (also one the pipeline will not run, e.g. the pixel stage of a
            // rasterization-off draw): conservative.
            bool writes = false;
            if (lateObservationArmed) {
                // GX-EARLY-RETIRE observation: every stage is scanned (memoized), split by side, so the driver learns
                // the store property of the vertex program and of the pixel program separately.
                bool vertexWrites = false, fragmentWrites = false;
                for (const auto& s : shaders) {
                    const bool stageWrites = StageWritesMemory(s);
                    if (s.stage == ShaderRecompiler::ShaderStage::Fragment) fragmentWrites = fragmentWrites || stageWrites;
                    else vertexWrites = vertexWrites || stageWrites;
                }
                writes = vertexWrites || fragmentWrites;
                ++lateObservation.evaluations;
                lateObservation.vertexWrites = lateObservation.vertexWrites || vertexWrites;
                lateObservation.fragmentWrites = lateObservation.fragmentWrites || fragmentWrites;
                lateObservation.retired = !stores && !writes;
            } else {
                for (const auto& s : shaders) writes = writes || StageWritesMemory(s);
            }
            if (!stores && !writes) {
                CountSkip(Skip::NoEffect);
                static std::atomic<bool> reported = false;
                if (!reported.exchange(true)) std::fprintf(stderr, "[gpu] draw without attachment stores and without memory writes retired (GX-NOEFFECT-DRAW; APS5_NO_NOEFFECT_DRAW=1 keeps it)\n");
                return;
            }
        }
    }
    const auto provisioned = textures.ProvisionTargets(targetPlan, surfaces, &storesTo);
    lap.Mark(DrawPart::Provision);

    // Both stages read AnyPS5's assembled graphics push block (vertex slot at 0, pixel slot at 128); the
    // guest-buffer adjustment bytes of each stage land at its pushConstantOffset (PatchPushConstants).
    const auto assembled = Graphics::AssemblePushConstants(shaders);
    std::vector<std::byte> push(assembled.begin(), assembled.end());
    std::array<std::uint32_t, ShaderRecompiler::MeshDrawPushBytes / 4> meshWords{};
    std::vector<std::uint64_t> meshChunkAddresses;  // staged MeshArguments per chunk (indirect / chunked draws)
    std::vector<std::uint32_t> meshChunkGroups;
    const auto growPush = [&](const Metal::ShaderReflection& reflection) {
        if (reflection.pushConstantBytes) push.resize(std::max<std::size_t>(push.size(), *reflection.pushConstantBytes));
    };
    growPush(vertexVariant.reflection);
    if (tessellationPath) growPush(controlVariant->reflection);
    if (tessellationPath) growPush(evaluationVariant->reflection);
    if (meshPath) {
        // MeshDrawPush (AnyPS5 pushDrawConstants): indexCount, firstVertex, firstInstance, index size (0: auto
        // draw), mesh-argument address (none: direct, no restart table), at the end of the vertex slot.
        if (push.size() < Graphics::PipelinePushSlotBytes) push.resize(Graphics::PipelinePushSlotBytes);
        const bool indirectDraw = draw.indirect.has_value();
        meshWords = {indirectDraw ? meshArgs.indexCount : draw.indexCount, indirectDraw ? draw.indirect->vertexConstant : draw.firstVertex, indirectDraw ? draw.indirect->instanceConstant : draw.firstInstance, draw.indexed ? draw.indexSize : 0u, 0u, 0u};
        // Indirect draws and chunked grids pass the resolved counts through staged 20-byte MeshArguments blocks
        // (one per chunk, staged before BindShaderResources so the ring stays in the residency set).
        if (meshIndirectBuffer != nullptr) {
            meshChunkAddresses.push_back(meshIndirectBuffer->gpuAddress() + meshIndirectOffset);
            meshChunkGroups.push_back(meshGroups);
            meshWords[4] = static_cast<std::uint32_t>(meshChunkAddresses.front());
            meshWords[5] = static_cast<std::uint32_t>(meshChunkAddresses.front() >> 32u);
        } else if (indirectDraw || meshChunks > 1) {
            for (std::uint32_t c = 0; c < meshChunks; ++c) {
                const auto block = meshChunks > 1 ? Metal::PlanMeshChunk(Metal::MeshPlanConfig{graphics.stages.mesh->inputPrimitive, graphics.stages.mesh->primitivesPerGroup}, meshArgs, groupsPerChunk, c) : meshArgs;
                auto slice = r.Stage(sizeof(Metal::MeshDrawArgs));
                std::memcpy(slice.cpu, &block, sizeof(block));
                meshChunkAddresses.push_back(slice.gpuAddress);
                meshChunkGroups.push_back(block.groups);
            }
            meshWords[4] = static_cast<std::uint32_t>(meshChunkAddresses.front());
            meshWords[5] = static_cast<std::uint32_t>(meshChunkAddresses.front() >> 32u);
        }
        static_assert(ShaderRecompiler::MeshDrawPushOffsetBytes + ShaderRecompiler::MeshDrawPushBytes == Graphics::PipelinePushSlotBytes);
        std::memcpy(push.data() + ShaderRecompiler::MeshDrawPushOffsetBytes, meshWords.data(), sizeof(meshWords));
    }
    if (fragmentVariant != nullptr) growPush(fragmentVariant->reflection);
    Require(front->program->workgroupMemoryDwords == 0 && (fragment == nullptr || fragment->program->workgroupMemoryDwords == 0), "graphics stage with device-memory LDS");
    const std::function<void(std::uint64_t, std::uint64_t)> waitForReads = [this](std::uint64_t address, std::uint64_t bytes) { waitForAccess(address, bytes, false); };
    const KnownKeys knownKeys = [this, &r](std::uint64_t address, std::uint64_t bytes) -> std::optional<std::uint8_t> {
        static const bool off = std::getenv("APS5_NO_DCC_KNOWN") != nullptr;
        if (off || !MetaAccessTracker::On()) return std::nullopt;
        return state->accesses.KnownUniform(address, bytes, r.CompletedSerial());
    };
    if (auto* dump = Metal::PassDump::Get(); dump != nullptr && dump->Active())
        dump->Note("draw vs=" + vertexVariant.reflection.mslEntry + " fs=" + (fragmentVariant != nullptr ? fragmentVariant->reflection.mslEntry : std::string("-")));
    auto vertexBound = BindStage(&state->bindCache, r, textures, *front->program, vertexVariant.reflection, push, front->pushConstantOffset, 0, waitForReads, knownKeys);
    lap.Mark(DrawPart::BindVs);
    std::optional<BoundResources> controlBound;
    std::optional<BoundResources> evaluationBound;
    if (tessellationPath) {
        controlBound = BindStage(nullptr, r, textures, *tessellationControl->program, controlVariant->reflection, push, tessellationControl->pushConstantOffset, 0, waitForReads, knownKeys);
        evaluationBound = BindStage(nullptr, r, textures, *tessellationEvaluation->program, evaluationVariant->reflection, push, tessellationEvaluation->pushConstantOffset, 0, waitForReads, knownKeys);
    }
    std::optional<BoundResources> fragmentBound;
    forceExposureDraw = fragment != nullptr && ForcedExposure() > 0.0f && IsForcedExposureShader(fragmentVariant->reflection.mslEntry);
    if (fragment != nullptr) fragmentBound = BindStage(&state->bindCache, r, textures, *fragment->program, fragmentVariant->reflection, push, fragment->pushConstantOffset, 0, waitForReads, knownKeys);
    forceExposureDraw = false;
    lap.Mark(DrawPart::BindFs);

    // GX-FEEDBACK: a texture the draw samples that is also one of its attachments is read from a copy made
    // before the pass (the contents the guest GPU samples there), so the pass never samples itself. Storage
    // (written) images on an attachment are still refused by EncoderPolicy.
    {
        std::unordered_set<std::uint64_t> attachments;
        for (const auto h : provisioned.handles)
            if (h != 0) attachments.insert(h);
        std::unordered_map<std::uint64_t, std::pair<MTL::Texture*, std::uint64_t>> copies;  // handle -> (copy, use id)
        auto* runtime = &r;
        const auto unalias = [&](BoundResources& bound) {
            for (const auto& t : bound.textures) {
                auto& use = bound.uses[t.use];
                if (use.write || !attachments.count(t.handle)) continue;
                auto* source = t.view->parentTexture() != nullptr ? t.view->parentTexture() : t.view;
                auto found = copies.find(t.handle);
                if (found == copies.end()) {
                    auto* desc = MTL::TextureDescriptor::alloc()->init();
                    desc->setTextureType(source->textureType());
                    desc->setPixelFormat(source->pixelFormat());
                    desc->setWidth(source->width());
                    desc->setHeight(source->height());
                    desc->setDepth(source->depth());
                    desc->setMipmapLevelCount(source->mipmapLevelCount());
                    desc->setArrayLength(source->arrayLength());
                    desc->setSampleCount(source->sampleCount());
                    desc->setStorageMode(MTL::StorageModePrivate);
                    desc->setHazardTrackingMode(MTL::HazardTrackingModeUntracked);
                    desc->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsagePixelFormatView);
                    auto* copy = r.Device()->newTexture(desc);
                    desc->release();
                    Require(copy != nullptr, "newTexture refused the copy of a sampled attachment (GX-FEEDBACK)");
                    static std::atomic<std::uint64_t> feedbackCopies = 0;
                    const std::uint64_t id = (1ull << 61) | ++feedbackCopies;  // disjoint from cache handles and transients
                    if (r.PassProfiling()) r.PassTag("feedback-copy");
                    auto* blit = r.BlitEncoder({Metal::ResourceUse{t.handle, true, 0, UINT64_MAX, false}, Metal::ResourceUse{id, true, 0, UINT64_MAX, true}});
                    blit->copyFromTexture(source, copy);
                    r.AddResident(copy);
                    r.AfterBatch([runtime, copy] { runtime->RemoveResident(copy); copy->release(); });
                    found = copies.emplace(t.handle, std::make_pair(copy, id)).first;
                    CountSkip(Skip::FeedbackCopy);
                    static std::atomic<bool> reported = false;
                    if (!reported.exchange(true)) std::fprintf(stderr, "[gpu] a draw samples its own attachment: sampling a copy made before the pass (GX-FEEDBACK)\n");
                }
                auto* copy = found->second.first;
                MTL::Texture* view = copy;
                if (t.view != source) {
                    const bool cube = t.view->textureType() == MTL::TextureTypeCube || t.view->textureType() == MTL::TextureTypeCubeArray;
                    const auto slices = t.view->textureType() == MTL::TextureType3D ? 1u : static_cast<NS::UInteger>(t.view->arrayLength() * (cube ? 6 : 1));
                    view = copy->newTextureView(t.view->pixelFormat(), t.view->textureType(), NS::Range::Make(t.view->parentRelativeLevel(), t.view->mipmapLevelCount()), NS::Range::Make(t.view->parentRelativeSlice(), slices), t.view->swizzle());
                    Require(view != nullptr, "newTextureView refused the copy of a sampled attachment (GX-FEEDBACK)");
                    r.AddResident(view);
                    r.AfterBatch([runtime, view] { runtime->RemoveResident(view); view->release(); });
                }
                t.writer->SetTexture(t.binding, t.element, view->gpuResourceID()._impl);
                use.resource = found->second.second;
            }
        };
        unalias(vertexBound);
        if (controlBound) unalias(*controlBound);
        if (evaluationBound) unalias(*evaluationBound);
        if (fragmentBound) unalias(*fragmentBound);
    }

    lap.Mark(DrawPart::Feedback);
    // 7. Vertex and index buffers: zero copy over the guest windows, else host copies staged now.
    std::vector<Metal::ResourceUse> uses = vertexBound.uses;
    std::vector<Written> accesses = vertexBound.accesses;
    if (meshIndirectBuffer != nullptr) {
        uses.push_back(Metal::ResourceUse{kMeshIndirectRingId, false, meshIndirectOffset, meshIndirectOffset + kMeshIndirectSlotBytes, false, true});
        accesses.push_back({draw.indirect->arguments, draw.indirect->arguments + 12, false});
    }
    if (fragmentBound) {
        uses.insert(uses.end(), fragmentBound->uses.begin(), fragmentBound->uses.end());
        accesses.insert(accesses.end(), fragmentBound->accesses.begin(), fragmentBound->accesses.end());
    }
    if (controlBound) {
        uses.insert(uses.end(), controlBound->uses.begin(), controlBound->uses.end());
        accesses.insert(accesses.end(), controlBound->accesses.begin(), controlBound->accesses.end());
    }
    if (evaluationBound) {
        uses.insert(uses.end(), evaluationBound->uses.begin(), evaluationBound->uses.end());
        accesses.insert(accesses.end(), evaluationBound->accesses.begin(), evaluationBound->accesses.end());
    }
    struct BoundBuffer {
        MTL::Buffer* buffer;
        std::uint64_t offset;
        std::uint32_t slot;
    };
    std::vector<BoundBuffer> vertexBuffers;
    for (const auto& b : layout.bindings) {
        if (!b.copy) {
            const auto ref = r.ReferenceGuest(b.guestAddress, b.guestEnd - b.guestAddress);
            Require(ref.has_value(), "vertex buffer at 0x" + Metal::HexDigits(b.guestAddress) + " is not GPU mapped");
            vertexBuffers.push_back({r.WindowBuffer(ref->window), ref->offset, b.slot});
            uses.push_back(Metal::ResourceUse{ref->window, false, b.guestAddress, b.guestEnd, false});
            accesses.push_back({b.guestAddress, b.guestEnd, false});
            continue;
        }
        // AnyPS5 CopyZeroPaddedDrawInput / zeroVertexBuffer: the fetched records repacked to the 4-byte
        // stride, zeros past the valid bytes; a null attribute reads one zero element.
        auto slice = r.Stage(std::max<std::uint64_t>(b.copyBytes, 4));
        std::memset(slice.cpu, 0, static_cast<std::size_t>(std::max<std::uint64_t>(b.copyBytes, 4)));
        if (!b.zero && b.copyValid != 0) {
            lap.Sub(DrawPart::BufferWait, [&] { waitForAccess(b.copyBegin, b.copyValid, false); });
            const auto src = GuestBytes(b.copyBegin, b.copyValid);
            if (b.stride == 0 || b.stride == b.sourceStride) {
                std::memcpy(slice.cpu, src.data(), static_cast<std::size_t>(std::min<std::uint64_t>(b.copyValid, b.copyBytes)));
            } else {
                for (std::uint64_t k = 0; k < b.copyRecords; ++k) {
                    const auto from = k * b.sourceStride;
                    if (from >= b.copyValid) break;
                    const auto n = std::min<std::uint64_t>({b.sourceStride, b.stride, b.copyValid - from});
                    std::memcpy(slice.cpu + k * b.stride, src.data() + from, static_cast<std::size_t>(n));
                }
            }
        }
        vertexBuffers.push_back({slice.buffer, slice.offset, b.slot});
    }
    MTL::Buffer* indexBuffer = nullptr;
    std::uint64_t indexOffset = 0;
    auto indexType = command.inPlaceType;
    if (command.indexedCall) {
        if (hostIndices) {
            auto slice = r.Stage(hostIndices->bytes.size());
            std::memcpy(slice.cpu, hostIndices->bytes.data(), hostIndices->bytes.size());
            indexBuffer = slice.buffer;
            indexOffset = slice.offset;
            indexType = hostIndices->type;
        } else {
            Require(command.inPlace, "an indexed draw without host indices must read its guest indices in place");
            const auto ref = r.ReferenceGuest(command.indexAddress, command.indexBytes);
            Require(ref.has_value(), "index buffer is not GPU mapped");
            Require(ref->offset % Metal::IndexBufferOffsetAlignment == 0, "in-place index buffer offset is not 4-byte aligned");
            indexBuffer = r.WindowBuffer(ref->window);
            indexOffset = ref->offset;
            uses.push_back(Metal::ResourceUse{ref->window, false, command.indexAddress, command.indexAddress + command.indexBytes, false});
            accesses.push_back({command.indexAddress, command.indexAddress + command.indexBytes, false});
        }
    }
    const auto indexCount = hostIndices ? hostIndices->count : command.guestIndexCount;

    struct TessellationScratch {
        Metal::MetalRuntime::Staging vertexOutput{};
        Metal::MetalRuntime::Staging controlOutput{};
        Metal::MetalRuntime::Staging factors{};
        Metal::MetalRuntime::Staging indirect{};
        Metal::MetalRuntime::Staging indices{};
        std::uint32_t inputVertices = 0;
        std::uint32_t patches = 0;
    } tessScratch;
    std::vector<Metal::FunctionConstant> vertexComputeConstants;
    std::vector<Metal::FunctionConstant> controlComputeConstants;
    if (tessellationPath) {
        tessScratch.inputVertices = command.indexedCall ? indexCount : command.vertexCount;
        Require(tessScratch.inputVertices != 0 && command.patchCount != 0, "tessellation draw has no complete patches");
        Require(command.patchCount <= UINT32_MAX / command.instanceCount / plan.patchOutputControlPoints, "rect-list patch grid overflow");
        tessScratch.patches = command.patchCount * command.instanceCount;
        constexpr auto StageRecordBytes = shaderc::MslAbi::TessellationRecordBytes;
        tessScratch.vertexOutput = r.Stage(static_cast<std::uint64_t>(tessScratch.inputVertices) * command.instanceCount * StageRecordBytes);
        tessScratch.controlOutput = r.Stage(static_cast<std::uint64_t>(tessScratch.patches) * plan.patchOutputControlPoints * StageRecordBytes);
        tessScratch.factors = r.Stage(std::max<std::uint64_t>(16, static_cast<std::uint64_t>(tessScratch.patches) * sizeof(MTL::QuadTessellationFactorsHalf)));
        tessScratch.indirect = r.Stage(8);
        tessScratch.indices = r.Stage(static_cast<std::uint64_t>(tessScratch.inputVertices) * sizeof(std::uint32_t));
        std::memset(tessScratch.vertexOutput.cpu, 0, static_cast<std::uint64_t>(tessScratch.inputVertices) * command.instanceCount * StageRecordBytes);
        std::memset(tessScratch.controlOutput.cpu, 0, static_cast<std::uint64_t>(tessScratch.patches) * plan.patchOutputControlPoints * StageRecordBytes);
        std::memset(tessScratch.factors.cpu, 0, std::max<std::uint64_t>(16, static_cast<std::uint64_t>(tessScratch.patches) * sizeof(MTL::QuadTessellationFactorsHalf)));
        const std::uint32_t params[2] = {command.patchControlPoints, tessScratch.patches};
        std::memcpy(tessScratch.indirect.cpu, params, sizeof params);
        auto* dst = reinterpret_cast<std::uint32_t*>(tessScratch.indices.cpu);
        if (!command.indexedCall) {
            for (std::uint32_t i = 0; i < tessScratch.inputVertices; ++i) dst[i] = command.vertexStart + i;
        } else if (hostIndices) {
            for (std::uint32_t i = 0; i < indexCount; ++i) {
                if (hostIndices->type == Metal::Mtl::IndexTypeUInt16) {
                    std::uint16_t v = 0;
                    std::memcpy(&v, hostIndices->bytes.data() + i * 2, 2);
                    dst[i] = static_cast<std::uint32_t>(static_cast<std::int64_t>(v) + command.baseVertex);
                } else {
                    std::uint32_t v = 0;
                    std::memcpy(&v, hostIndices->bytes.data() + i * 4, 4);
                    dst[i] = static_cast<std::uint32_t>(static_cast<std::int64_t>(v) + command.baseVertex);
                }
            }
        } else {
            const auto guest = GuestBytes(command.indexAddress, command.indexBytes);
            for (std::uint32_t i = 0; i < indexCount; ++i) {
                std::uint32_t v = 0;
                if (command.guestIndexSize == 2) {
                    std::uint16_t x = 0;
                    std::memcpy(&x, guest.data() + i * 2, 2);
                    v = x;
                } else {
                    std::memcpy(&v, guest.data() + i * 4, 4);
                }
                dst[i] = static_cast<std::uint32_t>(static_cast<std::int64_t>(v) + command.baseVertex);
            }
        }
        AddConstants(vertexComputeConstants, *front->program, vertexVariant.reflection);
        AddConstants(controlComputeConstants, *tessellationControl->program, controlVariant->reflection);
    }

    const auto bindComputeStage = [&](MTL::ComputeCommandEncoder* compute, const BoundResources& bound) {
        for (const auto& s : bound.sets)
            compute->setBuffer(s.slice.buffer, s.slice.offset, shaderc::MslAbi::ArgumentBufferIndex(s.layout->set));
        if (bound.sizeTable) compute->setBuffer(bound.sizeTable->buffer, bound.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
    };
    if (tessellationPath) {
        if (r.PassProfiling()) r.PassTag("tessellation-control");
        auto* vertexCompute = r.ComputeEncoder(uses);
        bindComputeStage(vertexCompute, vertexBound);
        if (vertexVariant.reflection.pushConstantBytes) vertexCompute->setBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
        vertexCompute->setBuffer(tessScratch.vertexOutput.buffer, tessScratch.vertexOutput.offset, shaderc::MslAbi::ShaderOutputBufferIndex);
        vertexCompute->setBuffer(tessScratch.indices.buffer, tessScratch.indices.offset, shaderc::MslAbi::ShaderIndexBufferIndex);
        const std::uint32_t dispatchBase[4] = {0, command.baseInstance, 0, 0};
        vertexCompute->setBytes(dispatchBase, sizeof dispatchBase, shaderc::MslAbi::IndirectParamsBufferIndex);
        vertexCompute->setComputePipelineState(r.ComputePipeline(Metal::MakeComputePipelineKey(vertexVariant.key, vertexComputeConstants), &vertexVariant, nullptr, vertexVariant.reflection.tessellationEntry));
        // SPIRV-Cross's vertex-for-tessellation kernel bounds-checks its invocation against [[grid_size]], which is
        // the encoder's stage-in region, not the dispatch size: without setStageInRegion it is 0, every invocation
        // returns before writing, the control stage sees an all-zero (invalid) rectangle, emits no control points,
        // and the patch rasterises nothing. That dropped every rect-list draw, among them Unity's clear-by-draw of
        // each camera target (SoS ghost trails / white blow-out: frames accumulated in the never-cleared HDR target).
        vertexCompute->setStageInRegion(MTL::Region::Make3D(0, 0, 0, tessScratch.inputVertices, command.instanceCount, 1));
        vertexCompute->dispatchThreads(MTL::Size::Make(tessScratch.inputVertices, command.instanceCount, 1), MTL::Size::Make(1, 1, 1));
        // Stage slices are untracked buffers. End the pass to publish the vertex
        // writes through the runtime's fence chain before the control stage reads.
        r.CloseEncoder();
        auto* controlCompute = r.ComputeEncoder(uses);
        bindComputeStage(controlCompute, *controlBound);
        if (controlVariant->reflection.pushConstantBytes) controlCompute->setBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
        controlCompute->setBuffer(tessScratch.vertexOutput.buffer, tessScratch.vertexOutput.offset, shaderc::MslAbi::ShaderInputBufferIndex);
        controlCompute->setBuffer(tessScratch.controlOutput.buffer, tessScratch.controlOutput.offset, shaderc::MslAbi::ShaderOutputBufferIndex);
        controlCompute->setBuffer(tessScratch.indirect.buffer, tessScratch.indirect.offset, shaderc::MslAbi::IndirectParamsBufferIndex);
        controlCompute->setBuffer(tessScratch.factors.buffer, tessScratch.factors.offset, shaderc::MslAbi::TessFactorBufferIndex);
        controlCompute->setComputePipelineState(r.ComputePipeline(Metal::MakeComputePipelineKey(controlVariant->key, controlComputeConstants), controlVariant, nullptr));
        controlCompute->dispatchThreads(MTL::Size::Make(static_cast<std::uint64_t>(tessScratch.patches) * plan.patchOutputControlPoints, 1, 1), MTL::Size::Make(plan.patchOutputControlPoints, 1, 1));
        r.CloseEncoder();
    }

    // 8. The render encoder (GX-DRAW-RT BindRenderTargets: metadata expansion, clears, pass reuse), the
    // encoder state of the plan, and one draw per recording (AnyPS5 main / second channel / back faces).
    lap.Mark(DrawPart::Buffers);
    if (r.PassProfiling()) {
        char tag[320];
        std::snprintf(tag, sizeof tag, "vs %016llx %s ps %016llx %s", static_cast<unsigned long long>(vertexVariant.key), PassEntry(vertexVariant.reflection.mslEntry),
                      static_cast<unsigned long long>(fragmentVariant != nullptr ? fragmentVariant->key : 0), fragmentVariant != nullptr ? PassEntry(fragmentVariant->reflection.mslEntry) : "-");
        r.PassTag(tag);
    }
    auto* encoder = r.BindRenderTargets(targetPlan, provisioned.handles, provisioned.textures, uses);
    // GX-OCCLUSION-REAL: inside a query bracket this draw counts samples into the query's image; outside, nothing.
    const auto countingOffset = state->occlusion ? state->occlusion->CountingOffset() : std::nullopt;
    std::optional<BoxProbe> boxProbe;  // APS5_OCCLUSION_TRACE: filled for the first counted draw of a traced bracket
    if (state->occlusion) r.CountVisibility(countingOffset);
    if (countingOffset) state->occlusion->NoteCountedDraw();
    if (state->occlusion && OcclusionTraceOn()) {
        if (targetPlan.depth && storesTo[8]) state->depthWriter[targetPlan.depth->target.guestAddress] = provisioned.handles[8];
        const auto image = countingOffset ? *countingOffset : 0;  // the counter offset keys the trace
        if (countingOffset && !state->occlusionTrace.count(image) && state->occlusionTraced < state->occlusionTraceBudget) {
            ++state->occlusionTraced;
            char text[768];
            int n = 0;
            const auto add = [&](const char* format, auto... args) {
                if (n >= 0 && static_cast<std::size_t>(n) < sizeof text) n += std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), format, args...);
            };
            add("image %llu vs %016llx ps %016llx fs %d rast %d recordings %zu cull %u winding %u depthclip %u | depth h%llu at 0x%llx (last depth writer h%lld) clear %d test %d write %d cmp %u stencil %d bounds %d [%.3f %.3f] | vp %.0f,%.0f %.0fx%.0f z[%.2f %.2f] scissor %u,%u %ux%u rt %ux%u",
                static_cast<unsigned long long>(image / Metal::OcclusionCounterBytes), static_cast<unsigned long long>(vertexVariant.key), static_cast<unsigned long long>(fragmentVariant != nullptr ? fragmentVariant->key : 0),
                fragmentVariant != nullptr ? 1 : 0, plan.rasterizationEnabled ? 1 : 0, plan.passes.size(), plan.passes.empty() ? 0u : static_cast<unsigned>(plan.passes[0].cull), static_cast<unsigned>(plan.winding), static_cast<unsigned>(plan.depthClip),
                static_cast<unsigned long long>(provisioned.handles[8]), static_cast<unsigned long long>(targetPlan.depth ? targetPlan.depth->target.guestAddress : 0),
                [&]() -> long long { if (!targetPlan.depth) return -1; const auto w = state->depthWriter.find(targetPlan.depth->target.guestAddress); return w == state->depthWriter.end() ? -1 : static_cast<long long>(w->second); }(),
                depthLoad.depthClear ? 1 : 0, graphics.depthTest ? 1 : 0, graphics.depthWrite ? 1 : 0, static_cast<unsigned>(graphics.depthCompare), graphics.stencilTest ? 1 : 0, plan.depthBoundsTest ? 1 : 0,
                static_cast<double>(plan.depthBounds.minBound), static_cast<double>(plan.depthBounds.maxBound), plan.viewport.originX, plan.viewport.originY, plan.viewport.width, plan.viewport.height, plan.viewport.znear, plan.viewport.zfar,
                plan.scissor.x, plan.scissor.y, plan.scissor.width, plan.scissor.height, plan.renderWidth, plan.renderHeight);
            add(" | %s count %u instances %u base %lld", command.indexedCall ? "indexed" : "auto", command.indexedCall ? indexCount : command.vertexCount, command.instanceCount, static_cast<long long>(command.baseVertex));
            for (std::size_t a = 0; a < layout.attributes.size() && a < 2; ++a) {
                const auto& attr = layout.attributes[a];
                if (attr.binding >= layout.bindings.size()) continue;
                const auto& b = layout.bindings[attr.binding];
                add(" | attr%u fmt %u off %u stride %u %s 0x%llx..0x%llx valid %llu", attr.location, static_cast<unsigned>(attr.format), attr.offset, b.stride, b.zero ? "ZERO" : b.copy ? "copy" : "direct",
                    static_cast<unsigned long long>(b.copy ? b.copyBegin : b.guestAddress), static_cast<unsigned long long>(b.copy ? b.copyBegin + b.copyValid : b.guestEnd), static_cast<unsigned long long>(b.copyValid));
                // The first two vertices the draw fetches (guest bytes as floats), when readable.
                const std::uint64_t vb = b.copy ? b.copyBegin : b.guestAddress;
                const std::uint32_t stride = b.copy ? b.sourceStride : b.stride;
                for (std::uint32_t k = 0; k < 2 && !b.zero && vb != 0; ++k) {
                    std::uint64_t index = k;
                    if (command.indexedCall && command.indexAddress != 0 && command.guestIndexSize != 0 &&
                        GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(command.indexAddress + k * command.guestIndexSize)), command.guestIndexSize, false)) {
                        std::uint32_t word = 0;
                        std::memcpy(&word, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(command.indexAddress + k * command.guestIndexSize)), command.guestIndexSize == 2 ? 2 : 4);
                        index = word;
                    }
                    const auto at = vb + (static_cast<std::uint64_t>(static_cast<std::int64_t>(index) + command.baseVertex)) * stride + (b.copy ? 0 : attr.offset);
                    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(at)), 12, false)) break;
                    float v[3];
                    std::memcpy(v, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(at)), sizeof v);
                    add(" v[%llu]=(%.2f %.2f %.2f)", static_cast<unsigned long long>(index), static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]));
                }
            }
            state->occlusionTrace.emplace(image, std::string(text));
            // The box probe (after the draw is encoded, below).
            boxProbe.emplace();
            boxProbe->image = image / Metal::OcclusionCounterBytes;
            boxProbe->vertexKey = vertexVariant.key;
            if (!layout.attributes.empty() && layout.attributes[0].binding < layout.bindings.size()) {
                const auto& b = layout.bindings[layout.attributes[0].binding];
                if (!b.copy && !b.zero) {
                    boxProbe->vb = b.guestAddress;
                    boxProbe->stride = b.stride;
                    boxProbe->attrOffset = layout.attributes[0].offset;
                    boxProbe->attrFormat = static_cast<std::uint32_t>(layout.attributes[0].format);
                }
            }
            if (command.indexedCall) {
                boxProbe->idx = command.indexAddress;
                boxProbe->idxSize = command.guestIndexSize;
            }
            boxProbe->idxCount = command.indexedCall ? indexCount : command.vertexCount;
            boxProbe->baseVertex = command.baseVertex;
            if (vertexBound.sizeTable)
                for (std::size_t k = 0; k < boxProbe->sizes.size() && (k + 1) * 4 <= vertexBound.sizeTableBytes; ++k) std::memcpy(&boxProbe->sizes[k], vertexBound.sizeTable->cpu + k * 4, 4);
        }
    }
    if (meshIndirectBuffer != nullptr) encoder->useResource(meshIndirectBuffer, MTL::ResourceUsageRead, MTL::RenderStageMesh);
    lap.Mark(DrawPart::BindTargets);
    if (graphics.depth) {
        // The pass is recorded: its depth/stencil attachments hold the data from now on (a clear is consumed).
        std::lock_guard lock(Metal::DepthClearsMutex());
        Metal::DepthClears().Commit(htileTarget, depthLoad);
    }
    const auto batch = r.OpenSerial();
    for (const auto& e : targetPlan.expand) {
        // BindRenderTargets recorded these metadata fills: CPU readers (the next draw's CMASK/DCC reading)
        // wait for them, labels after them are ordered.
        if (e.cmaskAddress != 0) accesses.push_back({e.cmaskAddress, e.cmaskAddress + e.cmaskBytes, true});
        if (e.dccAddress != 0) accesses.push_back({e.dccAddress, e.dccAddress + e.dccKeyBytes, true});
    }
    const auto setStage = [&](const BoundResources& bound, bool fragmentStage) {
        for (const auto& s : bound.sets) {
            const auto index = shaderc::MslAbi::ArgumentBufferIndex(s.layout->set);
            if (fragmentStage) encoder->setFragmentBuffer(s.slice.buffer, s.slice.offset, index);
            else if (meshPath) encoder->setMeshBuffer(s.slice.buffer, s.slice.offset, index);
            else encoder->setVertexBuffer(s.slice.buffer, s.slice.offset, index);
        }
        if (bound.sizeTable) {
            if (fragmentStage) encoder->setFragmentBuffer(bound.sizeTable->buffer, bound.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
            else if (meshPath) encoder->setMeshBuffer(bound.sizeTable->buffer, bound.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
            else encoder->setVertexBuffer(bound.sizeTable->buffer, bound.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
        }
    };
    if (tessellationPath) setStage(*evaluationBound, false);
    else setStage(vertexBound, false);
    if (fragmentBound) setStage(*fragmentBound, true);
    if (!tessellationPath && vertexVariant.reflection.pushConstantBytes) {
        if (meshPath) encoder->setMeshBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
        else encoder->setVertexBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    }
    if (tessellationPath && evaluationVariant->reflection.pushConstantBytes) encoder->setVertexBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    if (fragmentVariant != nullptr && fragmentVariant->reflection.pushConstantBytes) encoder->setFragmentBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    for (const auto& vb : vertexBuffers) encoder->setVertexBuffer(vb.buffer, vb.offset, vb.slot);
    r.NoteRenderState();  // (rhix3 GX-RHI-STATE-SKIP: the PM4 draw sets the encoder's state)
    encoder->setViewport(MTL::Viewport{plan.viewport.originX, plan.viewport.originY, plan.viewport.width, plan.viewport.height, plan.viewport.znear, plan.viewport.zfar});
    encoder->setScissorRect(MTL::ScissorRect{plan.scissor.x, plan.scissor.y, plan.scissor.width, plan.scissor.height});
    encoder->setFrontFacingWinding(static_cast<MTL::Winding>(plan.winding));
    encoder->setDepthClipMode(countingOffset && OcclusionDepthClamp() ? MTL::DepthClipModeClamp : static_cast<MTL::DepthClipMode>(plan.depthClip));
    encoder->setBlendColor(plan.blendColor[0], plan.blendColor[1], plan.blendColor[2], plan.blendColor[3]);
    if (plan.depthFormat.depthFormat != Metal::Mtl::PixelFormatInvalid) {
        auto depthStencil = plan.depthStencil;
        // APS5_RECT_CLEAR_NO_DS=1 (ghost-trail A/B): a rect-list draw into colour targets (Unity's clear-by-draw) runs
        // without depth and stencil tests, so a stale stencil/depth plane cannot mask the clear.
        static const bool rectClearNoDs = std::getenv("APS5_RECT_CLEAR_NO_DS") != nullptr;
        if (rectClearNoDs && graphics.rectList && !graphics.colors.empty() && !depthStencil.depthWrite) {
            depthStencil.depthTest = false;
            depthStencil.stencilTest = false;
        }
        if (countingOffset && OcclusionAlwaysPass() && !depthStencil.depthWrite) {
            depthStencil.depthTest = false;  // diagnostic: every rasterised sample of the box counts
            depthStencil.stencilTest = false;
        }
        encoder->setDepthStencilState(r.DepthStencil(Metal::MakeDepthStencilKey(depthStencil)));
        encoder->setStencilReferenceValues(plan.stencilFrontReference, plan.stencilBackReference);
        // Native depth bounds on Apple10 (M5); the plan's bounds are [0, 1] when the test is off.
        if (plan.depthBoundsTest) {
            Require(r.Facts().apple10, "depth-bounds test needs an Apple10 GPU (setDepthTestBounds)");
            encoder->setDepthTestBounds(plan.depthBounds.minBound, plan.depthBounds.maxBound);
        } else if (r.Facts().apple10) {
            encoder->setDepthTestBounds(0.0f, 1.0f);
        }
    }
    std::uint64_t drawCallsEncoded = 0;
    if (tessellationPath) {
        encoder->setVertexBuffer(tessScratch.controlOutput.buffer, tessScratch.controlOutput.offset, shaderc::MslAbi::ShaderInputBufferIndex);
        encoder->setTessellationFactorBuffer(tessScratch.factors.buffer, tessScratch.factors.offset, 0);
    }
    for (std::size_t i = 0; i < plan.passes.size(); ++i) {
        const auto& pass = plan.passes[i];
        encoder->setRenderPipelineState(pipelines[i]);
        encoder->setCullMode(countingOffset && OcclusionCullNone() ? MTL::CullModeNone : static_cast<MTL::CullMode>(pass.cull));
        encoder->setDepthBias(pass.bias.encoderConstant, pass.bias.slopeScale, pass.bias.clamp);
        if (meshPath) {
            const auto& wg = vertexVariant.reflection.workgroupSize;
            if (meshChunkAddresses.empty()) {
                ++drawCallsEncoded;
                encoder->drawMeshThreadgroups(MTL::Size::Make(meshGroups, command.instanceCount, 1), MTL::Size::Make(1, 1, 1), MTL::Size::Make(wg[0], wg[1], wg[2]));
            } else {
                for (std::size_t c = 0; c < meshChunkAddresses.size(); ++c) {
                    if (meshChunkGroups[c] == 0) continue;
                    meshWords[4] = static_cast<std::uint32_t>(meshChunkAddresses[c]);
                    meshWords[5] = static_cast<std::uint32_t>(meshChunkAddresses[c] >> 32u);
                    std::memcpy(push.data() + ShaderRecompiler::MeshDrawPushOffsetBytes, meshWords.data(), sizeof(meshWords));
                    if (vertexVariant.reflection.pushConstantBytes) encoder->setMeshBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
                    ++drawCallsEncoded;
                    if (meshIndirectBuffer != nullptr) encoder->drawMeshThreadgroups(meshIndirectBuffer, meshIndirectOffset + 32, MTL::Size::Make(1, 1, 1), MTL::Size::Make(wg[0], wg[1], wg[2]));
                    else encoder->drawMeshThreadgroups(MTL::Size::Make(meshChunkGroups[c], command.instanceCount, 1), MTL::Size::Make(1, 1, 1), MTL::Size::Make(wg[0], wg[1], wg[2]));
                }
            }
        } else if (tessellationPath) {
            ++drawCallsEncoded;
            encoder->drawPatches(plan.patchOutputControlPoints, 0, tessScratch.patches, nullptr, 0, 1, command.baseInstance);
        } else if (command.indexedCall) {
            ++drawCallsEncoded;
            encoder->drawIndexedPrimitives(static_cast<MTL::PrimitiveType>(command.primitive), indexCount, static_cast<MTL::IndexType>(indexType), indexBuffer, indexOffset, command.instanceCount, static_cast<NS::Integer>(command.baseVertex), command.baseInstance);
        } else {
            ++drawCallsEncoded;
            encoder->drawPrimitives(static_cast<MTL::PrimitiveType>(command.primitive), command.vertexStart, command.vertexCount, command.instanceCount, command.baseInstance);
        }
    }

    reachedEncode = true;
    if (boxProbe) {
        // The vertex program's inputs: guest bytes now (CPU) and as a blit right behind the draw reads them (GPU).
        std::memcpy(boxProbe->push.data(), push.data(), std::min(push.size(), sizeof boxProbe->push));
        PlanBoxProbe(*boxProbe);
        std::vector<std::vector<std::byte>> cpu;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        for (const auto& [address, bytes] : boxProbe->ranges) {
            ranges.emplace_back(address, bytes);
            const bool readable = bytes != 0 && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), static_cast<std::size_t>(bytes), false);
            cpu.emplace_back();
            if (readable) cpu.back().assign(reinterpret_cast<const std::byte*>(address), reinterpret_cast<const std::byte*>(address) + bytes);
        }
        r.ReadBackGuest(ranges, [probe = *boxProbe, cpu](std::vector<std::vector<std::byte>> gpu) {
            int differ = 0;
            for (std::size_t k = 0; k < cpu.size() && k < gpu.size(); ++k) differ |= (cpu[k] != gpu[k] ? 1 : 0) << k;
            std::fprintf(stderr, "[occlusion-probe] image %llu vs %016llx vb 0x%llx stride %u fmt %u idx 0x%llx x%u size %u | ranges differing CPU@encode vs GPU (idx|vb|ub0|ub1 bits) 0x%x\n  cpu: %s\n  gpu: %s\n",
                         static_cast<unsigned long long>(probe.image), static_cast<unsigned long long>(probe.vertexKey), static_cast<unsigned long long>(probe.vb), probe.stride, probe.attrFormat,
                         static_cast<unsigned long long>(probe.idx), probe.idxCount, probe.idxSize, differ, EmulateBox(probe, cpu).c_str(), EmulateBox(probe, gpu).c_str());
        });
    }
    Metal::Telemetry::Add(Metal::Telemetry::Counter::DrawCallsEncoded, drawCallsEncoded);
    if (rectDiagThis) {
        rectDiagEncoded = true;
        const auto& ds = plan.depthStencil;
        std::string att;
        char b[200];
        for (std::size_t i = 0; i < targetPlan.colors.size(); ++i) {
            if (!targetPlan.colors[i]) continue;
            std::snprintf(b, sizeof b, " c%zu=%llx(handle %llx tex %p) %s", i, static_cast<unsigned long long>(targetPlan.colors[i]->target.guestAddress),
                          static_cast<unsigned long long>(provisioned.handles[i]), static_cast<void*>(provisioned.textures[i]), targetPlan.colors[i]->clear ? "pass-clear" : "load");
            att += b;
        }
        std::snprintf(b, sizeof b, " depth %s", targetPlan.depth ? (targetPlan.depth->clear ? "pass-clear" : "load") : "none");
        att += b;
        std::fprintf(stderr, "[rect-diag] #%ld encoded: path %s calls %llu patches %u ctl-pts %u pipelines %zu | vp %.0f,%.0f %.0fx%.0f z %.2f..%.2f sc %u,%u %ux%u | depthFmt %d test %d write %d cmp %u stencil %d | targets %ux%u%s\n",
                     rectDiagIndex, tessellationPath ? "tess" : meshPath ? "mesh" : "vertex", static_cast<unsigned long long>(drawCallsEncoded), tessellationPath ? tessScratch.patches : 0u,
                     plan.patchOutputControlPoints, pipelines.size(), plan.viewport.originX, plan.viewport.originY, plan.viewport.width, plan.viewport.height,
                     plan.viewport.znear, plan.viewport.zfar, static_cast<unsigned>(plan.scissor.x), static_cast<unsigned>(plan.scissor.y), static_cast<unsigned>(plan.scissor.width),
                     static_cast<unsigned>(plan.scissor.height), static_cast<int>(plan.depthFormat.depthFormat), ds.depthTest, ds.depthWrite, ds.depthCompare, ds.stencilTest,
                     targetPlan.width, targetPlan.height, att.c_str());
        if (tessellationPath) {
            // After the batch: what the vertex compute, the control compute and the tessellation factors held.
            const auto* vo = tessScratch.vertexOutput.cpu;
            const auto* co = tessScratch.controlOutput.cpu;
            const auto* tf = tessScratch.factors.cpu;
            const std::uint32_t nv = tessScratch.inputVertices, np = tessScratch.patches, cp = plan.patchOutputControlPoints;
            const long index = rectDiagIndex;
            r.AfterBatch([vo, co, tf, nv, np, cp, index] {
                constexpr auto R = shaderc::MslAbi::TessellationRecordBytes;
                const auto half = [](std::uint16_t h) {
                    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
                    float v = exp == 0 ? std::ldexp(static_cast<float>(man), -24) : exp == 31 ? (man ? NAN : INFINITY) : std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
                    return sign ? -v : v;
                };
                std::string out;
                char b[160];
                for (std::uint32_t i = 0; i < std::min<std::uint32_t>(nv, 4); ++i) {
                    float f[4];
                    std::memcpy(f, vo + static_cast<std::size_t>(i) * R, sizeof f);
                    std::snprintf(b, sizeof b, " v%u(%.3f,%.3f,%.3f,%.3f)", i, f[0], f[1], f[2], f[3]);
                    out += b;
                }
                out += " | ctl";
                for (std::uint32_t i = 0; i < std::min<std::uint32_t>(np * cp, 4); ++i) {
                    float f[4];
                    std::memcpy(f, co + static_cast<std::size_t>(i) * R, sizeof f);
                    std::snprintf(b, sizeof b, " c%u(%.3f,%.3f,%.3f,%.3f)", i, f[0], f[1], f[2], f[3]);
                    out += b;
                }
                std::uint16_t h[6];
                std::memcpy(h, tf, sizeof h);
                std::snprintf(b, sizeof b, " | factors edge %.2f %.2f %.2f %.2f inside %.2f %.2f", half(h[0]), half(h[1]), half(h[2]), half(h[3]), half(h[4]), half(h[5]));
                out += b;
                std::fprintf(stderr, "[rect-diag] #%ld gpu:%s (record %u bytes)\n", index, out.c_str(), static_cast<unsigned>(R));
            });
        }
    }
    lap.Mark(DrawPart::Encode);
    // RHI-P2 (APS5_RHI_SHADOW=2): hand this draw's encode inputs to the RHI-level native shadow encoder (RhiShadow.hpp).
    if (Metal::RhiShadow::On()) {
        thread_local Metal::RhiShadow::Pm4DrawView view;  // (RHI-P3i: storage reused, no allocation per draw)
        view.Reset();
        view.runtime = &r;
        view.plan = &plan;
        view.command = &command;
        view.pipeline = pipelines.size() == 1 ? pipelines[0] : nullptr;
        view.depth = provisioned.textures[8];
        view.stencil = provisioned.textures[9];
        view.depthHandle = provisioned.handles[8];
        for (int c = 0; c < 8; ++c) view.anyColor = view.anyColor || provisioned.textures[c] != nullptr;
        view.depthClear = depthLoad.depthClear;
        view.stencilClear = depthLoad.stencilClear;
        view.clearDepth = depthLoad.clearDepth;
        view.clearStencil = depthLoad.clearStencil;
        view.meshPath = meshPath;
        view.hostIndices = hostIndices.has_value();
        view.fragmentBindings = fragmentBound && (!fragmentBound->sets.empty() || !fragmentBound->textures.empty());
        view.vsTextures = !vertexBound.textures.empty();
        for (const auto& set : vertexBound.sets) view.vsSets.push_back({set.slice.buffer, set.slice.offset, shaderc::MslAbi::ArgumentBufferIndex(set.layout->set), set.layout->bytes});
        if (vertexBound.sizeTable) view.sizeTable = vertexBound.sizeTable->buffer, view.sizeTableOffset = vertexBound.sizeTable->offset, view.sizeTableBytes = vertexBound.sizeTableBytes;
        view.push = push.data();
        view.pushBytes = push.size();
        view.vsPush = vertexVariant.reflection.pushConstantBytes.has_value();
        view.fsPush = fragmentVariant != nullptr && fragmentVariant->reflection.pushConstantBytes.has_value();
        for (const auto& vb : layout.bindings) view.vertexBuffers.push_back({vb.guestAddress, vb.guestEnd, vb.slot, vb.copy});
        view.uses = &vertexBound.uses;
        view.indexCount = indexCount;
        view.shaders = shaders;
        view.vsProgram = front->program;
        view.vsPushOffset = front->pushConstantOffset;
        view.vsReflection = &vertexVariant.reflection;
        view.fsReflection = fragmentVariant != nullptr ? &fragmentVariant->reflection : nullptr;
        view.targetPlan = &targetPlan;
        view.handles = provisioned.handles;
        view.textures = provisioned.textures;
        view.surfaces = &surfaces;
        view.storesTo = storesTo;
        // RHI-P3e: the pixel stage (the recipe learns its descriptor words; verify re-encodes copy its argument data)
        view.fsProgram = fragment != nullptr ? fragment->program : nullptr;
        view.fsPushOffset = fragment != nullptr ? fragment->pushConstantOffset : 0;
        if (fragmentBound) {
            view.fsStores = !fragmentBound->storedImages.empty() || fragmentBound->fault.has_value();
            for (const auto& set : fragmentBound->sets) view.fsSets.push_back({set.slice.buffer, set.slice.offset, shaderc::MslAbi::ArgumentBufferIndex(set.layout->set), set.layout->bytes});
            if (fragmentBound->sizeTable) view.fsSizeTable = fragmentBound->sizeTable->buffer, view.fsSizeTableOffset = fragmentBound->sizeTable->offset, view.fsSizeTableBytes = fragmentBound->sizeTableBytes;
            for (const auto& t : fragmentBound->textures) {
                view.fsTextures.push_back(t.view);
                view.fsTextureHandles.push_back(t.handle);
                // GX-FEEDBACK rebound this element to a copy that lives for this batch only: not re-encodable later
                if (std::find(provisioned.handles.begin(), provisioned.handles.end(), t.handle) != provisioned.handles.end()) view.fsStores = true;
            }
            view.fsUses = &fragmentBound->uses;
        }
        // RHI-P3f: the mesh path's draw parameters and plan (a native mesh draw: direct, one chunk)
        view.drawIndexAddress = draw.indexAddress;
        view.drawIndexCount = draw.indexCount;
        view.drawInstances = draw.instanceCount;
        view.drawIndexed = draw.indexed;
        view.drawIndirect = draw.indirect.has_value();
        if (meshPath) {
            view.meshSingleChunk = meshChunkAddresses.empty() && meshIndirectBuffer == nullptr;
            view.meshInputPrimitive = graphics.stages.mesh->inputPrimitive;
            view.meshPrimitivesPerGroup = graphics.stages.mesh->primitivesPerGroup;
            view.meshGroups = meshGroups;
            view.meshInstances = command.instanceCount;
            view.meshWorkgroup = {vertexVariant.reflection.workgroupSize[0], vertexVariant.reflection.workgroupSize[1], vertexVariant.reflection.workgroupSize[2]};
        }
        Metal::RhiShadow::Pm4Draw(view);
    }
    // 9. Storage images the stages wrote go back to guest memory right behind the draw (as Dispatch), then
    // the bookkeeping: accesses for CPU visibility and labels, fault buffers checked at completion.
    std::vector<StoredImage> storedImages = vertexBound.storedImages;
    if (fragmentBound) storedImages.insert(storedImages.end(), fragmentBound->storedImages.begin(), fragmentBound->storedImages.end());
    for (const auto& stored : storedImages) {
        textures.PrepareGuestWrite(stored.plan.guestBase, stored.plan.guestBase + stored.plan.guestBytes);
        const auto [begin, end] = textures.WriteBack(stored.plan, stored.handle);
        Metal::ZeroPm4::Note("storage-wb", begin, end, r.OpenSerial());
        accesses.push_back({begin, end, true});
    }
    for (const auto& a : accesses) {
        state->accesses.Note(batch, a.begin, a.end, a.write);
        if (!a.write) continue;
        Metal::ZeroPm4::Note(a.end - a.begin >= (1ull << 20) ? "shader-bda" : "shader-write", a.begin, a.end, batch);  // ranges the shader may store to
        r.Labels().NoteWrite(a.begin, a.end - a.begin);
        const auto generation = GuestMemory::MarkWritten(a.begin, a.end - a.begin);
        textures.NoteGuestWrite(a.begin, a.end);
        for (const auto& stored : storedImages)
            if (stored.plan.guestBase == a.begin && stored.plan.guestBase + stored.plan.guestBytes == a.end) textures.NoteGuestWrite(a.begin, a.end, stored.handle, generation);
    }
    const auto checkFault = [&](const BoundResources& bound, const Metal::ShaderReflection& reflection) {
        if (!bound.fault) return;
        auto* faultWords = reinterpret_cast<const ShaderRecompiler::BdaAbi::Fault*>(bound.fault->cpu);
        const std::string entryName = reflection.mslEntry;
        r.AfterBatch([&r, faultWords, entryName] {
            if (faultWords->state != ShaderRecompiler::BdaAbi::FaultState::Ready) return;
            HandleBdaFault(r, entryName, *faultWords);
        });
    };
    // GX-DRAW-META-CACHE: the expands BindRenderTargets recorded leave CMASK 0xff / DCC keys 0xff (noted
    // after the accesses above, whose write notes drop older records over the same bytes).
    static constexpr std::array<std::uint32_t, 4> MetaOnes{0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    for (const auto& e : targetPlan.expand) {
        if (e.cmaskAddress != 0) state->accesses.NoteFill(batch, e.cmaskAddress, e.cmaskAddress + e.cmaskBytes, MetaOnes);
        if (e.dccAddress != 0) state->accesses.NoteFill(batch, e.dccAddress, e.dccAddress + e.dccKeyBytes, MetaOnes);
    }
    checkFault(vertexBound, vertexVariant.reflection);
    if (meshPath) {
        CountSkip(Skip::MeshDrawn);
        static std::atomic<bool> reportedMesh = false;
        if (!reportedMesh.exchange(true)) std::fprintf(stderr, "[gpu] first mesh-path draw recorded: %u groups x %u instances, %u threads per group (GX-DRAW-MESH)\n", meshGroups, command.instanceCount, vertexVariant.reflection.workgroupSize[0]);
    }
    if (fragmentBound) checkFault(*fragmentBound, fragmentVariant->reflection);
    lap.Mark(DrawPart::Notes);
}

std::optional<std::string> VulkanDevice::KnownDrawRejection(const Graphics::State&, std::span<const Graphics::CompiledShader>) const {
    // No rejection list: a draw the backend cannot record aborts in Draw (never silently skipped).
    return std::nullopt;
}

void VulkanDevice::ColorMetadataPass(const Graphics::ColorMetadataPass& pass) {
    static const bool off = [] { const char* v = std::getenv("APS5_COLOR_METADATA_PASS"); return v != nullptr && std::strcmp(v, "0") == 0; }();
    const auto skip = [](const char* why) {
        CountSkip(Skip::ColorMetadata);
        static std::atomic<bool> reportedColorMetadataSkip = false;
        if (!reportedColorMetadataSkip.exchange(true)) std::fprintf(stderr, "[gpu] skipping unsupported color-metadata pass (%s); continuing with host textures\n", why);
    };
    if (off) return skip("APS5_COLOR_METADATA_PASS=0");
    if (pass.mode == Graphics::ColorMetadataPass::Mode::Resolve) return skip("resolve");
    if (!runtime) return skip("no runtime");
    static std::mutex logMutex;
    static std::unordered_map<std::uint64_t, std::uint32_t> logged;  // target address -> lines printed
    static const bool verbose = std::getenv("APS5_TRACE_CB_META") != nullptr;
    for (const auto& c : pass.targets) {
        const char* action = "nothing to expand";
        std::optional<std::array<std::byte, 16>> texel;
        bool fromCmask = false, fromDcc = false;
        unsigned dccState = 255, cmaskKind = 255;
        std::uint64_t dccBytes = 0;
        const bool simple = c.samples == 1 && c.layers == 1 && c.depth == 1 && c.mip == 0 && !c.mipTail && c.arrayLastSlice == 0;
        if (!simple) {
            action = "skipped (mip/array/3D/MSAA target)";
        } else {
            if (c.dccAddress != 0) {
                const bool r64kbx = Graphics::ColorTextureTileMode(c.tileMode) == Graphics::TextureTileMode::kR64KBX;
                dccBytes = Metal::ColorTargetKeyCount(r64kbx, c.elementBytes, c.extent.width, c.extent.height, c.bytes, c.mipCount, c.depth, c.dccPipeAligned);
                if (dccBytes != 0 && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(c.dccAddress)), dccBytes)) {
                    // perf (GX-CBMETA-KNOWN): Draw and Dispatch take the keys a pending recorded uniform fill leaves (a fast-clear expand in
                    // the open batch) from the access tracker; this pass did not, so the fast-clear-eliminate of every presented frame
                    // waitForAccess'ed on that fill: Submit + wait for the whole GPU queue (MetalRuntime::Wait, 74 of 7633 samples and one
                    // gpu_wait per flip, 8-11 ms each, in the q3-data gameplay sample), then idle GPU while the command processor refilled it.
                    // APS5_NO_CBMETA_KNOWN=1 restores the wait.
                    static const bool noKnown = std::getenv("APS5_NO_CBMETA_KNOWN") != nullptr;
                    const auto known = (noKnown || !MetaAccessTracker::On()) ? std::nullopt : state->accesses.KnownUniform(c.dccAddress, dccBytes, rt().CompletedSerial());
                    Metal::DccKeyState keys{};
                    if (known) {
                        keys = Metal::ClassifyDccKeys(std::span<const std::uint8_t>(&*known, 1));
                    } else {
                        waitForAccess(c.dccAddress, dccBytes, false);
                        const auto keyBytes = GuestBytes(c.dccAddress, dccBytes);
                        keys = Metal::ClassifyDccKeys(std::span(reinterpret_cast<const std::uint8_t*>(keyBytes.data()), keyBytes.size()));
                    }
                    dccState = static_cast<unsigned>(keys);
                    if (Metal::IsDccClearState(keys)) {
                        texel = Metal::ClearTexel(static_cast<std::uint32_t>(c.format), c.elementBytes, keys, c.dccAlphaOnMsb, c.clearWords);
                        fromDcc = texel.has_value();
                        if (!texel) action = "DCC clear without a texel encoding";
                    } else if (keys != Metal::DccKeyState::Uncompressed) {
                        action = "DCC keys compressed/mixed (not modeled)";
                    }
                }
            }
            if (!texel && c.cmaskAddress != 0) {
                const Graphics::CmaskLayout cmask(c.extent.width, c.extent.height);
                if (c.cmaskBytes == cmask.Bytes() && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(c.cmaskAddress)), c.cmaskBytes)) {
                    static const bool noKnownCmask = std::getenv("APS5_NO_CBMETA_KNOWN") != nullptr;
                    const auto knownCmask = (noKnownCmask || !MetaAccessTracker::On()) ? std::nullopt : state->accesses.KnownUniform(c.cmaskAddress, c.cmaskBytes, rt().CompletedSerial());
                    Metal::CmaskState st;
                    if (knownCmask) {
                        st = Metal::ReadCmask(std::vector<std::byte>(static_cast<std::size_t>(c.cmaskBytes), static_cast<std::byte>(*knownCmask)), cmask);
                    } else {
                        waitForAccess(c.cmaskAddress, c.cmaskBytes, false);
                        st = Metal::ReadCmask(GuestBytes(c.cmaskAddress, c.cmaskBytes), cmask);
                    }
                    cmaskKind = static_cast<unsigned>(st.kind);
                    if (st.kind == Metal::CmaskState::Kind::Cleared) {
                        texel = Metal::ClearTexel(static_cast<std::uint32_t>(c.format), c.elementBytes, Metal::DccKeyState::ClearRegister, c.dccAlphaOnMsb, c.clearWords);
                        fromCmask = texel.has_value();
                        if (!texel) action = "CMASK clear without a texel encoding";
                    } else if (st.kind == Metal::CmaskState::Kind::Partial) {
                        action = "CMASK partly cleared (not modeled)";
                    }
                }
            }
        }
        if (texel) {
            const auto pattern = Metal::RepeatTexel(*texel, c.elementBytes);
            if (FillBuffer(c.address, c.bytes, pattern)) {
                action = fromDcc ? "stored DCC clear" : "stored CMASK clear";
                static constexpr std::array<std::uint32_t, 4> Ones{0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
                const auto expand = [&](std::uint64_t address, std::uint64_t bytes) {
                    if (FillBuffer(address, bytes, Ones)) return;
                    // Unaligned metadata: CPU store after its GPU users (small).
                    waitForAccess(address, bytes, false);
                    Metal::ZeroPm4::Note("memset-ff", address, address + bytes);
                    std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)), 0xff, bytes);
                    GuestMemory::MarkWritten(address, bytes);
                };
                if (fromDcc) expand(c.dccAddress, dccBytes);
                if (fromCmask) expand(c.cmaskAddress, c.cmaskBytes);
            } else {
                action = "surface fill refused (unaligned or unmapped)";
            }
        }
        {
            const std::lock_guard lock(logMutex);
            auto& n = logged[c.address];
            if (verbose || n++ < 2) {
                std::uint32_t t[4] = {};
                if (texel) std::memcpy(t, texel->data(), sizeof t);
                std::fprintf(stderr, "[gpu] cb-meta %s 0x%llx vk%u %ux%u bytes %llu dcc 0x%llx keys %u cmask 0x%llx kind %u clear %08x %08x texel %08x %08x: %s\n",
                             pass.mode == Graphics::ColorMetadataPass::Mode::EliminateFastClear ? "fce" : "dcc-decompress",
                             static_cast<unsigned long long>(c.address), static_cast<unsigned>(c.format), c.extent.width, c.extent.height, static_cast<unsigned long long>(c.bytes),
                             static_cast<unsigned long long>(c.dccAddress), dccState, static_cast<unsigned long long>(c.cmaskAddress), cmaskKind, c.clearWords[0], c.clearWords[1], t[0], t[1], action);
            }
        }
    }
}

RecipeOutcome VulkanDevice::DrawFromRecipe(const Graphics::State&, const Pm4::DrawParameters&, std::span<const Graphics::CompiledShader>, std::span<const Graphics::GuestMemorySnapshot>, const std::shared_ptr<const DrawRecipe>&) {
    return RecipeOutcome::Rebuild;  // this device built no draw recipe: nothing recorded, the caller runs Draw
}

VulkanDevice::IndirectDrawSupport VulkanDevice::DrawIndirectSupport() const {
    // drawIndexedPrimitives(indirectBuffer:) reads baseInstance; multi/count draws need an ICB builder
    // (METAL_DESIGN §6.7), so the driver resolves those on the CPU.
    return IndirectDrawSupport{true, false, false};
}

void VulkanDevice::EnqueueDraw(const Graphics::State&, const Pm4::DrawParameters&, std::span<const Graphics::CompiledShader>, std::span<const Graphics::GuestMemorySnapshot>) {
    MetalUnported("EnqueueDraw", "GX-DRAW");
}

bool VulkanDevice::PrebuildGraphicsLibraries(const Graphics::ShaderStages&, std::span<const Graphics::CompiledShader>) {
    return false;  // no pipeline libraries: AOT functions, pipelines built from the manifest on first use
}

// RHI-P3 (RhiShadow.hpp): the PM4 packet loop's native depth-only draw, before any translation. The caller holds the GPU
// mutex and recorded the packet's labels. 0 not a recorded draw, 1 run the PM4 path, 2 drawn natively.
int VulkanDevice::RhiNativeDraw(const Pm4::DrawParameters& draw) {
    if (!runtime || !Metal::RhiShadow::On()) return 0;
    auto& r = rt();
    // APS5_GPU_PASS_TIMING: the native draw's render-encoder acquisition carries this tag (the pixel shader's MSL entry
    // once bindFragment saw it); cleared below so a PM4 fallback draw tags itself.
    const bool profiling = r.PassProfiling();
    if (profiling) r.PassRenderTag("rhi-native no-ps");
    const Metal::RhiShadow::NativeDrawInput in{draw.indexAddress, draw.indexCount, draw.instanceCount, draw.indexed, draw.indirect.has_value()};
    Metal::RhiShadow::NativeHooks hooks;
    hooks.noteAccess = [this, &r](std::uint64_t begin, std::uint64_t end, bool write) { state->accesses.Note(r.OpenSerial(), begin, end, write); };
    // GX-OCCLUSION-REAL inside a query bracket: the native draw counts into the bracket's counter like Draw (step 8)
    hooks.beforeEncode = [this, &r] {
        if (!state->occlusion) return false;
        const auto countingOffset = state->occlusion->CountingOffset();
        r.CountVisibility(countingOffset);
        if (countingOffset) state->occlusion->NoteCountedDraw();
        return countingOffset.has_value();
    };
    hooks.counting = [this] { return state->occlusion && state->occlusion->CountingOffset().has_value(); };
    hooks.pm4OnlyCounting = [this] {
        return state->occlusion && state->occlusion->CountingOffset().has_value() && (OcclusionTraceOn() || OcclusionAlwaysPass() || OcclusionCullNone() || OcclusionDepthClamp());
    };
    // RHI-P3e: the pixel stage of a native draw, bound exactly as Draw binds it (BindStage: bind cache, BindShaderResources)
    // RHI-P3h: through the whole-binding memo of the open batch (GX-FS-BIND-MEMO, FsBindMemo above)
    hooks.bindFragment = [this, &r](const ShaderRecompiler::RecompileResult& program, const Metal::ShaderReflection& reflection, std::vector<std::byte>& push, std::uint32_t pushOffset,
                                    Metal::RhiShadow::NativeHooks::StageBinding& out) {
        if (r.PassProfiling()) r.PassRenderTag(std::string("rhi-native ps ") + PassEntry(reflection.mslEntry));
        if (!state->textures) return false;
        try {
            const std::function<void(std::uint64_t, std::uint64_t)> waitForReads = [this](std::uint64_t address, std::uint64_t bytes) { waitForAccess(address, bytes, false); };
            const KnownKeys knownKeys = [this, &r](std::uint64_t address, std::uint64_t bytes) -> std::optional<std::uint8_t> {
                static const bool off = std::getenv("APS5_NO_DCC_KNOWN") != nullptr;
                if (off || !MetaAccessTracker::On()) return std::nullopt;
                return state->accesses.KnownUniform(address, bytes, r.CompletedSerial());
            };
            return BindNativeFragment(state->bindCache, r, *state->textures, program, reflection, push, pushOffset, out, waitForReads, knownKeys);
        } catch (const std::exception&) {
            forceExposureDraw = false;
            return false;
        }
    };
    hooks.provision = [this](const Metal::RenderTargetPlan& plan, const std::array<std::optional<Metal::HostTargetSurface>, 10>& surfaces, const std::array<bool, 10>& storesTo,
                             std::array<std::uint64_t, 10>& handles, std::array<MTL::Texture*, 10>& textures) {
        if (!state->textures) return false;
        try {
            const auto p = state->textures->ProvisionTargets(plan, surfaces, &storesTo);
            handles = p.handles;
            textures = p.textures;
            return true;
        } catch (const std::exception&) {
            return false;
        }
    };
    struct ClearRenderTag {
        Metal::MetalRuntime& r;
        bool on;
        ~ClearRenderTag() {
            if (on) r.PassRenderTag({});
        }
    } clearRenderTag{r, profiling};
    return static_cast<int>(Metal::RhiShadow::NativeDraw(r, in, hooks));
}

}
