// RHI-P2 shadow-mode native encode (APS5_RHI_SHADOW=2) and RHI-P3 native depth-only draws (APS5_RHI_NATIVE=1|verify):
// see RhiShadow.hpp and internal design notes (not included).
//
// Threads: aps5_rhi_shadow_submit runs on the title's RHI thread(s) (mutex-guarded pending table). Everything else
// runs on the CP thread inside VulkanDevice::Draw or in the runtime's AfterBatch actions (Reap, CP thread), except the
// depth compare, which runs in our command buffer's completion handler.
//
// GPU ordering: the native draws of PM4 batch k go into OUR command buffer for k, on the runtime's queue. It is committed
// from batch k's AfterBatch action, i.e. after batch k completed, so it never overlaps the PM4 work it shadows, and the
// staging-ring data it uses is deep-copied into our own arena first (the ring slices are recycled when k completes).
// The PM4 side of a depth compare is a blit of the PM4 depth target, inserted into the open PM4 batch right after the
// segment's last draw (rate-limited: at most one compare in flight, one every APS5_RHI_SHADOW_CMP_MS, default 500).
// SPDX-License-Identifier: GPL-2.0-only
#include "RhiShadow.hpp"

#include "ArgumentBuffers.hpp"
#include "Common.hpp"
#include "MetalRuntime.hpp"
#include "MslAbi.hpp"
#include "Optimization/include/Optimization/ShaderStageInputInfo.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Shaders.hpp"
#include "PipelineKeys.hpp"
#include "RhiNativeKeys.hpp"
#include "RhiShadowAbi.h"
#include "Telemetry.hpp"

#include <time.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <optional>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Metal::RhiShadow {
namespace {

// P3g: mach_absolute_time (Telemetry::NowNs, ~9 ns) instead of clock_gettime_nsec_np (~30 ns): the RHI path reads the
// clock ~15 times per native draw for its phase breakdown.
std::uint64_t NowNs() { return Telemetry::NowNs(); }

int Level() {
    static const int level = [] {
        const char* v = std::getenv("APS5_RHI_SHADOW");
        return v != nullptr ? std::atoi(v) : 0;
    }();
    return level;
}
// APS5_RHI_NATIVE: 1 = native depth-only draws replace the PM4 translation; verify (or 2) = PM4 path draws, the
// native draw (binding built from the RHI) goes to a scratch target and is compared.
int NativeMode() {
    static const int mode = [] {
        const char* v = std::getenv("APS5_RHI_NATIVE");
        if (v == nullptr || *v == 0 || std::strcmp(v, "0") == 0) return 0;
        if (std::strcmp(v, "verify") == 0 || std::strcmp(v, "2") == 0) return 2;
        return 1;
    }();
    return mode;
}
bool ShadowEncode() { return Level() >= 2 || NativeMode() == 2; }  // scratch re-encode + depth compares
// P3f: mesh-path (NGG) draws in the native classes; APS5_RHI_NATIVE_MESH=0 keeps them on the PM4 path
bool MeshOn() {
    static const bool on = [] {
        const char* v = std::getenv("APS5_RHI_NATIVE_MESH");
        return v == nullptr || std::strcmp(v, "0") != 0;
    }();
    return on;
}
// Review fixes (internal design notes (not included), "Opus verification"); each on by default, "=0" restores 1127cd6.
bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v == nullptr || std::strcmp(v, "0") != 0;
}
bool RampOn() { static const bool on = EnvOn("APS5_RHI_NATIVE_RAMP"); return on; }        // GX-RHI-CHECK-RAMP
bool CodeKeyOn() { static const bool on = EnvOn("APS5_RHI_NATIVE_CODEKEY"); return on; }  // GX-RHI-CODE-KEY
bool SurfKeyOn() { static const bool on = EnvOn("APS5_RHI_NATIVE_SURFKEY"); return on; }  // GX-RHI-CTX-SURFACES
// rhix (internal design notes (not included)): coverage and per-draw cost; each on by default, "=0" restores ff6b6f7.
bool PgmPickOn() { static const bool on = EnvOn("APS5_RHI_PGM_PICK"); return on; }          // GX-RHI-PGM-PICK
bool HiPinOn() { static const bool on = EnvOn("APS5_RHI_HI_PIN"); return on; }              // GX-RHI-HI-PIN
bool VbCandsOn() { static const bool on = EnvOn("APS5_RHI_VB_CANDS"); return on; }          // GX-RHI-VB-CANDS
bool SparseLearnOn() { static const bool on = EnvOn("APS5_RHI_LEARN_SPARSE"); return on; }  // GX-RHI-LEARN-SPARSE
bool FastBindOn() { static const bool on = EnvOn("APS5_RHI_FAST_BIND"); return on; }        // GX-RHI-FAST-BIND
bool CopyRunsOn() { static const bool on = EnvOn("APS5_RHI_COPY_RUNS"); return on; }        // GX-RHI-COPY-RUNS (+ SRT high-half pins)
bool MemSpansOn() { static const bool on = EnvOn("APS5_RHI_MEM_SPANS"); return on; }        // GX-RHI-MEM-SPANS
bool ResetDecayOn() { static const bool on = EnvOn("APS5_RHI_RESET_DECAY"); return on; }    // GX-RHI-RESET-DECAY
// rhix3 (internal design notes (not included) section 9); each on by default, "=0" restores 7750e6c
bool ExactConstOn() { static const bool on = EnvOn("APS5_RHI_EXACT_CONST"); return on; }    // GX-RHI-EXACT-CONST
bool NativeFirstOn() { static const bool on = EnvOn("APS5_RHI_NATIVE_FIRST"); return on; }  // GX-RHI-NATIVE-FIRST
bool RunMemOn() { static const bool on = EnvOn("APS5_RHI_RUN_MEM"); return on; }            // GX-RHI-RUN-MEM
bool PgmHealOn() { static const bool on = EnvOn("APS5_RHI_PGM_HEAL"); return on; }          // GX-RHI-PGM-HEAL
bool StateSkipOn() { static const bool on = EnvOn("APS5_RHI_STATE_SKIP"); return on; }      // GX-RHI-STATE-SKIP
bool TakeOnceOn() { static const bool on = EnvOn("APS5_RHI_TAKE_ONCE"); return on; }        // GX-RHI-TAKE-ONCE
bool RefMemoOn() { static const bool on = EnvOn("APS5_RHI_REF_MEMO"); return on; }          // GX-RHI-REF-MEMO
bool NoteDedupOn() { static const bool on = EnvOn("APS5_RHI_NOTE_DEDUP"); return on; }      // GX-RHI-NOTE-DEDUP
// APS5_RHI_FAST_BIND_VERIFY=1: every fast VS bind is also built by Build into host memory and compared (structure runs)
bool FastBindVerify() {
    static const bool on = [] {
        const char* v = std::getenv("APS5_RHI_FAST_BIND_VERIFY");
        return v != nullptr && *v != 0 && std::strcmp(v, "0") != 0;
    }();
    return on;
}
// GX-RHI-PHASE-SAMPLE: the per-phase clocks of a native draw (P3g) on 1 draw in 16 (APS5_RHI_PHASE_SAMPLE=1: every
// draw). prof30: mach_absolute_time was 8.4 % of NativeDraw and 3.8 % of the CP thread (~15 reads per native draw).
std::uint32_t PhaseSample() {
    static const std::uint32_t n = [] {
        const char* v = std::getenv("APS5_RHI_PHASE_SAMPLE");
        const unsigned long x = v != nullptr ? std::strtoul(v, nullptr, 10) : 16ul;
        return static_cast<std::uint32_t>(std::clamp<unsigned long>(x, 1ul, 1024ul));
    }();
    return n;
}
// The grid of a direct mesh draw (VulkanDevice::Draw: PlanMeshDraw over {indexCount, instances, 0}).
MeshDrawArgs MeshGroups(const MeshPlanConfig& config, const Aps5RhiDraw& d) {
    return PlanMeshDraw(config, d.indexCount, MeshRecord{d.indexCount, std::max<std::uint32_t>(d.numInstances, 1u), 0u});
}

// ---- RHI records (RHI thread -> CP thread) ----------------------------------------------------------------------
struct Key {
    std::uint64_t indexAddress;
    std::uint32_t indexCount, instances;
    bool operator==(const Key&) const = default;
};
struct KeyHash {
    std::size_t operator()(const Key& k) const {
        std::uint64_t x = k.indexAddress * 0x9e3779b97f4a7c15ull ^ (std::uint64_t(k.indexCount) << 20) ^ k.instances;
        x ^= x >> 31;
        return static_cast<std::size_t>(x * 0xbf58476d1ce4e5b9ull);
    }
};
std::mutex g_pendingLock;
std::unordered_map<Key, std::deque<Aps5RhiDraw>, KeyHash> g_pending;
std::size_t g_pendingCount = 0;
std::atomic<std::uint64_t> g_submitted{0}, g_pendingDropped{0}, g_rhiNsSum{0};

// ---- stats (CP thread) -----------------------------------------------------------------------------------------
struct Stats {
    std::uint64_t views = 0, eligible = 0, matched = 0, unmatched = 0, encoded = 0;
    std::uint64_t notDepthOnly = 0, mesh = 0, passes2 = 0, notIndexed = 0, hostIdx = 0, fragBind = 0, vsTex = 0, layered = 0, copyVb = 0;
    std::uint64_t argsMismatch = 0, vbExact = 0, vbOffset = 0, vbMiss = 0, refFail = 0;
    std::uint64_t encodeNs = 0, encodeMaxNs = 0, stageNs = 0, pm4LookupNs = 0;
    std::uint64_t bindSame = 0, bindChanged = 0, segments = 0, comparableSegments = 0;
    std::uint64_t compares = 0, compareSkipped = 0, tainted = 0;
    // P3
    std::uint64_t predictOk = 0, predictBad = 0, predictedEncodes = 0, copiedEncodes = 0, learnDraws = 0;
    std::uint64_t nativeDrawn = 0, nativeNs = 0, nativeBindNs = 0, pm4ClassDraws = 0, pm4ClassNs = 0;
    std::uint64_t noUserData = 0, learnNs = 0, learnMaxNs = 0, predictNs = 0, predictMaxNs = 0, ctxNs = 0, probeNs = 0, probes = 0, fbProvision = 0, reprovisions = 0;
    std::uint64_t fbFirst = 0, fbQuery = 0, fbNoCtx = 0, fbSerial = 0, fbRecipe = 0, fbBind = 0, fbRef = 0, fbStaging = 0, notCandidate = 0;
    // P3d
    std::uint64_t fbNotOpened = 0, fbUnstable = 0, fbSelfCheck = 0, fbVariant = 0, nativeCounted = 0, nativeRetired = 0;
    std::uint64_t provisionShared = 0, ctxNew = 0, ctxCheckOk = 0, ctxCheckBad = 0, rebuiltAddr = 0, recipeResets = 0, learnSkippedSettled = 0;
    // P3e
    std::uint64_t ctxNoRegs = 0, ctxRearmed = 0, ctxBadWhat[6] = {}, rhiKeySplits = 0, cohered = 0;
    std::uint64_t eligibleBase = 0, fsStores = 0, nativeBase = 0, nativeBaseNs = 0, pm4BaseDraws = 0, pm4BaseNs = 0, fbFeedback = 0, fbFsBind = 0, fbBaseOff = 0;
    std::uint64_t fsPredictOk = 0, fsPredictBad = 0, colorCompares = 0;
    // P3f
    std::uint64_t eligibleMesh = 0, meshOther = 0, eligibleLayered = 0, meshGridOk = 0, meshGridBad = 0, nativeMesh = 0, fbMesh = 0;
    std::uint64_t fbNotOpenedUnseen = 0, nativeEncOpened = 0, nativeEncSplit = 0, nativeLayered = 0;
    // P3g: native phase breakdown per class (0 depth-only, 1 base), variant selection, prediction refusals
    std::array<std::array<std::uint64_t, 10>, 2> phaseNs{};
    std::array<std::uint64_t, 2> phaseDraws{}, phaseNativeNs{}, phaseImages{};
    std::uint64_t predictRefused = 0, learnOtherVariant = 0, variantsOverflow = 0;
    std::uint64_t pickMulti = 0, pickAmbiguous = 0, pickRefused = 0, pickUnsafe = 0, selectOk = 0, selectBad = 0, probeCacheHits = 0;
    // P3h: ps-bind fallback causes, address-only / selector-accepted constant changes, the variant picks and their
    // ambiguity causes, ambiguous-candidate refusals, ambiguous ready recipes that keep learning
    std::uint64_t fbFsChanged = 0, fbFsAmbiguous = 0, fbFsMissing = 0, fbFsThrew = 0, fbFsStores = 0, fbFsWrites = 0;
    std::uint64_t fsAddressOnly = 0, fsSelectorAccepts = 0, pickP3g = 0, pickSelector = 0;
    std::uint64_t pickAmbTwo = 0, pickAmbUnknown = 0, pickAmbNotReady = 0, pickAmbNoClaim = 0, vsAmbiguousRefusals = 0, learnAmbiguousReady = 0;
    // P3i: the observer's own cost and its settled fast path
    std::uint64_t observerNs = 0, observerQuiet = 0, peekReused = 0, predictSkipped = 0, ctxFast = 0, ctxFull = 0;
    // review fixes: ramp checks sent to PM4 / predicted / bad; records whose shader code is not their recipe's; context
    // surface-key changes
    std::uint64_t rampChecks = 0, rampPredicted = 0, rampBad = 0, codeMismatch = 0, ctxSurfBad = 0;
    // rhix: picks by program signature (GX-RHI-PGM-PICK), stream candidates (GX-RHI-VB-CANDS), sparse learning
    // (GX-RHI-LEARN-SPARSE), the fast VS bind (GX-RHI-FAST-BIND), the per-class native share
    std::uint64_t pickProgram = 0, pickProgramNarrowed = 0, pickProgramUnknown = 0, pickProgramNotReady = 0;
    std::uint64_t vbRefined = 0, vbOffsetSlots = 0, fbStreamAmbiguous = 0, learnSparseSkipped = 0, learnHinted = 0;
    std::uint64_t resetDecayed = 0;
    // rhix3: unsourced-constant recipes refused, constant-moved refusals, native first draws, run memory sources, program
    // picks corrected without making the key PM4-only, FS patch refusals by cause
    std::uint64_t stateSkipped = 0, firstDirty = 0;
    std::uint64_t unsourcedRecipes = 0, constMoved = 0, nativeFirst = 0, runMemDisagree = 0, pgmHealed = 0;
    std::uint64_t fastBinds = 0, fastBindRefs = 0, fastBindRefReused = 0, vbRefReused = 0, notesDeduped = 0, fastVerifyOk = 0, fastVerifyBad = 0;
    std::array<std::uint64_t, 2> phaseSampled{};
    std::uint64_t cpFrameAtStart = 0;
    std::uint64_t windowStartNs = NowNs();
} g_s;
// P3h: per RecipeKey, the native candidates refused because no variant recipe of the key was ready (recipe-not-ready)
std::unordered_map<std::uint64_t, std::uint64_t> g_notReady;
// P3i: per RecipeKey, the native candidates whose pick among several variants stayed ambiguous
std::unordered_map<std::uint64_t, std::uint64_t> g_ambiguousKeys;

// ---- our command buffers: one per PM4 batch serial with native work ------------------------------------------------
struct Arena {
    MTL::Buffer* buffer = nullptr;
    std::uint64_t used = 0;
};
struct OurBatch {
    std::uint64_t serial = 0;
    MTL::CommandBuffer* cb = nullptr;
    MTL::RenderCommandEncoder* encoder = nullptr;  // open native encoder (one segment)
    std::vector<Arena> arenas;
    std::vector<NS::Object*> keep;          // retained until our command buffer completed
    std::unordered_set<const void*> used;   // useResource'd in the open encoder
    std::unordered_map<std::uint64_t, std::uint64_t> copied;  // ring GPU address -> our GPU address (this batch)
    std::vector<std::function<void()>> completed;  // run in the completion handler (compare)
};
OurBatch* g_batch = nullptr;  // batch of the open PM4 serial (owned until its commit)

// A segment: the native re-encodes of one RHI render pass into one set of PM4 attachments (verify / shadow modes).
// P3e: colour attachments too. A segment is compared in one of two modes:
//  * cleared (P2, depth-only): the RHI pass and its first PM4 draw clear depth; our scratch starts with the same clear;
//  * seeded (P3e): anything else (colour passes, a segment starting mid-pass). The PM4 attachments are blitted into
//    fresh scratch textures right behind the segment's first PM4 draw (in the PM4 batch), and the native re-encodes
//    start with the next draw. Fresh textures, because our command buffer for a batch runs after that batch completed:
//    a cached scratch re-seeded by a later segment of the same batch would be overwritten before our draws read it.
// The compare slot (one in flight, one per APS5_RHI_SHADOW_CMP_MS) is reserved when a comparable segment starts.
// P3f: the level / slice of each attachment ([0..7] colour slots, [8] depth) a draw renders into (its target plan).
struct Sub {
    std::array<std::uint32_t, 9> level{}, slice{};
    bool operator==(const Sub&) const = default;
};
std::uint64_t SubWidth(MTL::Texture* t, const Sub& sub, std::size_t i) { return std::max<std::uint64_t>(1, t->width() >> sub.level[i]); }
std::uint64_t SubHeight(MTL::Texture* t, const Sub& sub, std::size_t i) { return std::max<std::uint64_t>(1, t->height() >> sub.level[i]); }
// Can the verify / shadow re-encode render this draw into 2D scratch textures (one level / slice of each attachment)?
// Not for 3D or cube attachments, multisampled arrays, a depth plane or layered rendering.
bool Reencodable(const Pm4DrawView& v, Sub& sub) {
    sub = Sub{};
    if (v.targetPlan != nullptr && v.targetPlan->layers > 1) return false;
    const auto plain = [](MTL::Texture* t) {
        const auto type = t->textureType();
        return type == MTL::TextureType2D || type == MTL::TextureType2DArray || type == MTL::TextureType2DMultisample;
    };
    const auto take = [&](MTL::Texture* t, const std::optional<AttachmentPlan>* a, std::size_t i) {
        if (t == nullptr) return true;
        if (!plain(t)) return false;
        if (a != nullptr && a->has_value()) {
            if ((*a)->depthPlane != 0) return false;
            sub.level[i] = (*a)->level;
            sub.slice[i] = (*a)->slice;
        }
        return sub.level[i] < t->mipmapLevelCount() && sub.slice[i] < std::max<NS::UInteger>(t->arrayLength(), 1);
    };
    for (std::size_t c = 0; c < 8; ++c)
        if (!take(v.textures[c], v.targetPlan != nullptr ? &v.targetPlan->colors[c] : nullptr, c)) return false;
    if (!take(v.depth, v.targetPlan != nullptr ? &v.targetPlan->depth : nullptr, 8)) return false;
    if (v.stencil != nullptr && v.stencil != v.depth) {
        Sub st = sub;
        if (!take(v.stencil, v.targetPlan != nullptr ? &v.targetPlan->stencil : nullptr, 8)) return false;
        if (!(st == sub)) return false;  // a separate stencil texture at another level / slice: not re-encoded
    }
    return true;
}

struct Segment {
    Sub sub;                         // P3f: the attachments' level / slice
    MTL::Texture* target = nullptr;  // PM4 depth texture (retained), null for a colour-only pass
    std::uint64_t targetHandle = 0;
    MTL::Texture* depth = nullptr;   // scratch (cache-owned, or owned when `fresh`)
    MTL::Texture* stencil = nullptr;
    std::array<MTL::Texture*, 8> color{};         // P3e: PM4 colour attachments (retained)
    std::array<std::uint64_t, 8> colorHandle{};
    std::array<MTL::Texture*, 8> colorScratch{};
    bool comparable = false, seeded = false, reserved = false;
    std::uint64_t draws = 0;
    bool active = false;
    std::uint64_t passSeq = 0;
    std::vector<MTL::Texture*> owned;  // fresh scratch textures (released when the last batch using them completed)
} g_seg;

struct ScratchKey {
    std::uint64_t w, h, format, samples;
    bool operator==(const ScratchKey&) const = default;
};
struct ScratchHash {
    std::size_t operator()(const ScratchKey& k) const { return static_cast<std::size_t>((k.w * 73856093u) ^ (k.h * 19349663u) ^ (k.format << 8) ^ k.samples); }
};
std::unordered_map<ScratchKey, MTL::Texture*, ScratchHash> g_scratch;
std::unordered_map<const void*, std::uint64_t> g_bindHash;  // pipeline -> hash of the VS argument data of its last draw
std::atomic<bool> g_compareInFlight{false};
std::atomic<std::uint64_t> g_compareOk{0}, g_compareBad{0};
std::uint64_t g_lastCompareNs = 0;

std::uint64_t Fnv(const void* p, std::size_t n, std::uint64_t h = 0xcbf29ce484222325ull) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

MTL::Texture* Scratch(MetalRuntime& r, std::uint64_t width, std::uint64_t height, std::uint64_t samples, MTL::PixelFormat format) {
    const ScratchKey k{width, height, static_cast<std::uint64_t>(format), samples};
    auto it = g_scratch.find(k);
    if (it != g_scratch.end()) return it->second;
    auto* d = MTL::TextureDescriptor::alloc()->init();
    d->setTextureType(samples > 1 ? MTL::TextureType2DMultisample : MTL::TextureType2D);
    d->setPixelFormat(format);
    d->setWidth(width);
    d->setHeight(height);
    d->setSampleCount(samples);
    d->setStorageMode(MTL::StorageModePrivate);
    d->setUsage(MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
    auto* t = r.Device()->newTexture(d);
    d->release();
    g_scratch.emplace(k, t);
    return t;
}

void Keep(OurBatch& b, NS::Object* o) {
    if (o == nullptr) return;
    o->retain();
    b.keep.push_back(o);
}

// Bump allocation in our shared arena (released with the batch).
std::pair<MTL::Buffer*, std::uint64_t> Alloc(MetalRuntime& r, OurBatch& b, std::uint64_t bytes) {
    bytes = (bytes + 255) & ~255ull;
    if (b.arenas.empty() || b.arenas.back().used + bytes > b.arenas.back().buffer->length()) {
        const std::uint64_t size = std::max<std::uint64_t>(4ull << 20, bytes);
        auto* buf = r.Device()->newBuffer(size, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked);
        b.arenas.push_back(Arena{buf, 0});
    }
    auto& a = b.arenas.back();
    const auto off = a.used;
    a.used += bytes;
    return {a.buffer, off};
}

struct Ring {
    std::uint64_t gpu, end;
    const std::byte* cpu;
};

// Copies `n` bytes of staging data into our arena, re-pointing every 8-byte value inside a staging ring (at 4-byte
// steps: push constants hold split dwords) to a copy of up to `blobCap` bytes from that address (one level).
std::uint64_t CopyPatched(MetalRuntime& r, OurBatch& b, const std::vector<Ring>& rings, const std::byte* src, std::size_t n, std::byte* dst, std::size_t blobCap) {
    std::memcpy(dst, src, n);
    std::uint64_t patched = 0;
    for (std::size_t o = 0; o + 8 <= n; o += 4) {
        std::uint64_t v;
        std::memcpy(&v, dst + o, 8);
        for (const auto& ring : rings) {
            if (v < ring.gpu || v >= ring.end) continue;
            auto found = b.copied.find(v);
            std::uint64_t to;
            if (found != b.copied.end()) {
                to = found->second;
            } else {
                const std::uint64_t bytes = std::min<std::uint64_t>(blobCap, ring.end - v);
                auto [buf, off] = Alloc(r, b, bytes);
                std::memcpy(static_cast<std::byte*>(buf->contents()) + off, ring.cpu + (v - ring.gpu), bytes);
                to = buf->gpuAddress() + off;
                b.copied.emplace(v, to);
            }
            std::memcpy(dst + o, &to, 8);
            ++patched;
            o += 4;  // skip the high dword of the pointer just patched
            break;
        }
    }
    return patched;
}

void CloseEncoder(OurBatch& b) {
    if (b.encoder != nullptr) {
        b.encoder->endEncoding();
        b.encoder = nullptr;
        b.used.clear();
    }
}

// Commit of our batch (AfterBatch of the PM4 serial: that batch has completed on the GPU).
void Commit(OurBatch* b) {
    if (g_batch == b) g_batch = nullptr;
    CloseEncoder(*b);
    auto completed = std::move(b->completed);
    b->cb->addCompletedHandler([b, completed](MTL::CommandBuffer* cb) {
        if (cb->status() == MTL::CommandBufferStatusError) {
            static std::atomic<int> n{0};
            if (n++ < 4) std::fprintf(stderr, "[rhi-native] our command buffer failed (status error)\n");
        }
        for (const auto& f : completed) f();
        for (auto* o : b->keep) o->release();
        for (auto& a : b->arenas) a.buffer->release();
        b->cb->release();
        delete b;
    });
    b->cb->commit();
}

OurBatch& Batch(MetalRuntime& r) {
    const std::uint64_t serial = r.OpenSerial();
    if (g_batch != nullptr && g_batch->serial == serial) return *g_batch;
    if (g_batch != nullptr) CloseEncoder(*g_batch);  // its commit is pending on its own AfterBatch
    auto* b = new OurBatch;
    b->serial = serial;
    b->cb = r.Queue()->commandBuffer();
    b->cb->retain();
    g_batch = b;
    r.AfterBatch([b] { Commit(b); });
    return *b;
}

std::uint32_t BytesPerPixel(MTL::PixelFormat f) {
    switch (f) {
        case MTL::PixelFormatDepth16Unorm: return 2;
        case MTL::PixelFormatDepth32Float:
        case MTL::PixelFormatDepth32Float_Stencil8: return 4;
        default: return 0;
    }
}
// P3e: colour formats the colour compare reads back (bytes per texel; 0 = not compared).
std::uint32_t ColorBytesPerPixel(MTL::PixelFormat f) {
    switch (f) {
        case MTL::PixelFormatR8Unorm: case MTL::PixelFormatR8Uint: case MTL::PixelFormatR8Snorm: return 1;
        case MTL::PixelFormatRG8Unorm: case MTL::PixelFormatRG8Uint: case MTL::PixelFormatR16Float: case MTL::PixelFormatR16Unorm: case MTL::PixelFormatR16Uint: return 2;
        case MTL::PixelFormatRGBA8Unorm: case MTL::PixelFormatRGBA8Unorm_sRGB: case MTL::PixelFormatBGRA8Unorm: case MTL::PixelFormatBGRA8Unorm_sRGB:
        case MTL::PixelFormatRGBA8Uint: case MTL::PixelFormatRGBA8Snorm: case MTL::PixelFormatRGB10A2Unorm: case MTL::PixelFormatBGR10A2Unorm:
        case MTL::PixelFormatRG11B10Float: case MTL::PixelFormatRGB9E5Float: case MTL::PixelFormatR32Float: case MTL::PixelFormatR32Uint:
        case MTL::PixelFormatRG16Float: case MTL::PixelFormatRG16Unorm: case MTL::PixelFormatRG16Uint: return 4;
        case MTL::PixelFormatRGBA16Float: case MTL::PixelFormatRGBA16Unorm: case MTL::PixelFormatRGBA16Uint: case MTL::PixelFormatRG32Float: case MTL::PixelFormatRG32Uint: return 8;
        case MTL::PixelFormatRGBA32Float: case MTL::PixelFormatRGBA32Uint: return 16;
        default: return 0;
    }
}
std::uint64_t CompareIntervalNs() {
    static const std::uint64_t intervalNs = [] {
        const char* v = std::getenv("APS5_RHI_SHADOW_CMP_MS");
        return std::uint64_t(v != nullptr ? std::atoi(v) : 500) * 1000000ull;
    }();
    return intervalNs;
}
// The compare slot: one compare in flight, one per interval. Reserved when a comparable segment starts.
bool ReserveCompare() {
    const std::uint64_t now = NowNs();
    if (g_compareInFlight.load() || now - g_lastCompareNs < CompareIntervalNs()) return false;
    g_compareInFlight = true;
    g_lastCompareNs = now;
    return true;
}

// The compare of a closing segment: the PM4 attachment (blit in the open PM4 batch, right behind the segment's last
// PM4 draw) against our scratch (blit in our batch for the open serial, behind the segment's native draws). Depth (as
// P2: |d| > 1e-6) and, P3e, the first colour attachment (texels compared byte for byte). MATCH: <= 0.1 % texels differ.
// The caller holds the compare slot; the completion handler frees it.
void ScheduleCompare(MetalRuntime& r, Segment& seg) {
    struct Job {
        MTL::Buffer* pm4 = nullptr;
        MTL::Buffer* ours = nullptr;
        std::uint64_t w = 0, h = 0;
        std::uint32_t bpp = 0;
        unsigned format = 0;
        bool depth = false;
    };
    std::vector<Job> jobs;
    std::vector<ResourceUse> reads;
    const auto plan = [&](MTL::Texture* pm4, std::uint64_t handle, MTL::Texture* ours, bool depth) {
        if (pm4 == nullptr || ours == nullptr || pm4->sampleCount() != 1) return;
        const auto bpp = depth ? BytesPerPixel(pm4->pixelFormat()) : ColorBytesPerPixel(pm4->pixelFormat());
        if (bpp == 0) return;
        Job j;
        j.w = ours->width();  // P3f: the attachment's level (the scratch is that size)
        j.h = ours->height();
        j.bpp = bpp;
        j.format = static_cast<unsigned>(pm4->pixelFormat());
        j.depth = depth;
        const std::uint64_t bytes = j.w * j.h * bpp;
        j.pm4 = r.Device()->newBuffer(bytes, MTL::ResourceStorageModeShared);
        j.ours = r.Device()->newBuffer(bytes, MTL::ResourceStorageModeShared);
        jobs.push_back(j);
        reads.push_back(ResourceUse{handle, true, 0, UINT64_MAX, false});
    };
    plan(seg.target, seg.targetHandle, seg.depth, true);
    for (std::size_t c = 0; c < seg.color.size(); ++c)
        if (seg.color[c] != nullptr) {
            plan(seg.color[c], seg.colorHandle[c], seg.colorScratch[c], false);
            break;  // the first colour attachment
        }
    if (jobs.empty()) {
        ++g_s.compareSkipped;
        g_compareInFlight = false;
        return;
    }
    const auto copy = [](MTL::BlitCommandEncoder* blit, MTL::Texture* t, const Job& j, MTL::Buffer* to, std::uint32_t slice, std::uint32_t level) {
        const auto opt = j.depth && t->pixelFormat() == MTL::PixelFormatDepth32Float_Stencil8 ? MTL::BlitOptionDepthFromDepthStencil : MTL::BlitOptionNone;
        blit->copyFromTexture(t, slice, level, MTL::Origin(0, 0, 0), MTL::Size(j.w, j.h, 1), to, 0, j.w * j.bpp, j.w * j.h * j.bpp, opt);
    };
    {
        auto* blit = r.BlitEncoder(reads);
        std::size_t k = 0;
        if (seg.target != nullptr && seg.depth != nullptr && jobs[0].depth) copy(blit, seg.target, jobs[k++], jobs[0].pm4, seg.sub.slice[8], seg.sub.level[8]);
        if (k < jobs.size())
            for (std::size_t c = 0; c < seg.color.size(); ++c)
                if (seg.color[c] != nullptr) { copy(blit, seg.color[c], jobs[k], jobs[k].pm4, seg.sub.slice[c], seg.sub.level[c]); break; }
    }
    OurBatch& b = Batch(r);
    CloseEncoder(b);
    auto* blit = b.cb->blitCommandEncoder();
    {
        std::size_t k = 0;
        if (seg.target != nullptr && seg.depth != nullptr && jobs[0].depth) copy(blit, seg.depth, jobs[k++], jobs[0].ours, 0, 0);
        if (k < jobs.size())
            for (std::size_t c = 0; c < seg.color.size(); ++c)
                if (seg.color[c] != nullptr) { copy(blit, seg.colorScratch[c], jobs[k], jobs[k].ours, 0, 0); break; }
    }
    blit->endEncoding();
    const std::uint64_t draws = seg.draws;
    const char* mode = seg.seeded ? "seeded" : "cleared";
    ++g_s.compares;
    for (const auto& j : jobs)
        if (!j.depth) ++g_s.colorCompares;
    b.completed.push_back([jobs, draws, mode] {
        // our command buffer completed; it was committed after the PM4 batch holding the PM4 blit completed
        for (const auto& j : jobs) {
            std::uint64_t bad = 0, written = 0;
            double maxDiff = 0;
            const auto* a = static_cast<const std::uint8_t*>(j.pm4->contents());
            const auto* o = static_cast<const std::uint8_t*>(j.ours->contents());
            for (std::uint64_t i = 0; i < j.w * j.h; ++i) {
                if (!j.depth) {
                    const bool differ = std::memcmp(a + j.bpp * i, o + j.bpp * i, j.bpp) != 0;
                    bad += differ ? 1 : 0;
                    bool zero = true;
                    for (std::uint32_t k = 0; k < j.bpp && zero; ++k) zero = a[j.bpp * i + k] == 0;
                    written += zero ? 0 : 1;
                    continue;
                }
                double x, y;
                if (j.bpp == 4) {
                    float fx, fy;
                    std::memcpy(&fx, a + 4 * i, 4);
                    std::memcpy(&fy, o + 4 * i, 4);
                    x = fx;
                    y = fy;
                } else {
                    std::uint16_t ux, uy;
                    std::memcpy(&ux, a + 2 * i, 2);
                    std::memcpy(&uy, o + 2 * i, 2);
                    x = ux / 65535.0;
                    y = uy / 65535.0;
                }
                const double d = std::fabs(x - y);
                if (d > 1e-6) ++bad;
                if (x != 0.0 && x != 1.0) ++written;
                maxDiff = std::max(maxDiff, d);
            }
            const bool ok = bad <= (j.w * j.h) / 1000;  // <= 0.1 % of texels
            std::fprintf(stderr, "[rhi-native-cmp] %s %s (%s) %llux%llu fmt %u draws %llu: %llu of %llu texels differ (%.4f%%), max |d| %.3g, pm4 non-clear texels %llu\n",
                         ok ? "MATCH" : "DIFF", j.depth ? "depth" : "colour", mode, (unsigned long long)j.w, (unsigned long long)j.h, j.format, (unsigned long long)draws,
                         (unsigned long long)bad, (unsigned long long)(j.w * j.h), 100.0 * double(bad) / double(j.w * j.h), maxDiff, (unsigned long long)written);
            (ok ? g_compareOk : g_compareBad).fetch_add(1);
            j.pm4->release();
            j.ours->release();
        }
        g_compareInFlight = false;
    });
}

void CloseSegment(MetalRuntime& r, bool compareAllowed) {
    if (!g_seg.active) return;
    if (g_seg.reserved) {
        if (g_seg.comparable && compareAllowed && g_seg.draws > 0) ScheduleCompare(r, g_seg);
        else g_compareInFlight = false;  // the reserved slot was not used
    }
    if (g_batch != nullptr) CloseEncoder(*g_batch);  // the next segment opens its own pass (clear / own target)
    if (g_seg.target != nullptr) g_seg.target->release();
    for (auto* c : g_seg.color)
        if (c != nullptr) c->release();
    if (!g_seg.owned.empty()) {
        // fresh scratch: alive until the last of our command buffers that used it (this one, or an earlier) completed
        auto owned = std::move(g_seg.owned);
        Batch(r).completed.push_back([owned] {
            for (auto* t : owned) t->release();
        });
    }
    g_seg = Segment{};
}

static_assert(kShRegs == PacketShRegisters, "the value table holds every SH register the packet loop hands over");
static_assert(kFfRegCount <= 128, "the packet loop reads at most 128 fixed-function registers");

// ==== RHI-P3: the VS binding built without the PM4 translation ===================================================
// Every dword the bind needs (the 4 dwords of each VS guest-buffer V#, the 64 dwords of the assembled push block) is
// learned against a per-draw value table: the record's VS uniform-buffer V#s (UB+0x24) and SRV descriptors (view+0x48)
// from the RHI, and the SH user-data registers the CP holds at the draw packet (the user SGPRs the AgcRHI wrote for
// this draw: loose-parameter / per-draw constant buffers live there). Per target dword: the first table entry equal on
// every learn draw if the dword varied, else its constant. Ready after >= 4 learn draws over >= 2 frames and >= 2
// byte-exact predictions of the PM4 binding, never a mismatch (one disables the key).
std::string TableName(int e) {
    char b[32];
    if (e < kUbDwords) std::snprintf(b, sizeof b, "ub%d.%d", e / 4, e % 4);
    else if (e < kUbDwords + kSrvDwords) std::snprintf(b, sizeof b, "srv%d.%d", (e - kUbDwords) / 4, (e - kUbDwords) % 4);
    else if (e < kPsUbBase) std::snprintf(b, sizeof b, "sh0x%x", e - kUbDwords - kSrvDwords);
    else if (e < kPsSrvBase) std::snprintf(b, sizeof b, "psub%d.%d", (e - kPsUbBase) / 4, (e - kPsUbBase) % 4);
    else std::snprintf(b, sizeof b, "pssrv%d.%d", (e - kPsSrvBase) / 4, (e - kPsSrvBase) % 4);
    return b;
}
struct BufElem {
    std::uint32_t setIndex = 0, binding = 0, element = 0, entryId = 0;
    std::array<Dw, 4> w;
};
// P3e: one descriptor element of the pixel stage: a run of dwords of one binding's guestDescriptor (a V#: 4, a T#: 8,
// an S#: 4, a flattened SRT or shader data: all of it). Sourced whole from memory ([user-data pointer + offset], the
// SRT "flat slot" the resource program resolves) when a position held it on every learn draw, else dword by dword
// from the value table (or constant).
// P3f: a dword the value table has no source for may copy a word of another descriptor element of the same draw (shader
// data image metadata: the T# again), or sit in memory on its own ([user-data pointer (+ second level) + offset]: a
// flattened SRT's dwords are loaded from SRT tables one by one).
struct FsDwAlt {
    std::vector<CopyCand> copy;
    std::vector<MemCand> mem;
    bool memSearched = false;
    // P3i: a constant address-high dword (AddressHighShape) after a dword sourced alone from memory: its low 16 bits are
    // the next dword in memory (a 64-bit pointer the V# was built from). 0 not checked, 1 agreed on every learn draw so
    // far, 2 failed once.
    std::uint8_t hiFromMem = 0;
    // rhix GX-RHI-COPY-RUNS: the copy candidate this dword takes, varied or not (index into `copy`, -1: none): a run of
    // copied words (RhiNativeKeys.hpp CopyRuns), or an address high half next to a copied low half
    std::int8_t pinCopy = -1;
};
struct FsElem {
    std::uint32_t bindingIndex = 0, first = 0, count = 0;
    ShaderRecompiler::DescriptorRole role{};
    std::uint32_t binding = 0, element = 0;
    std::vector<Dw> w;
    std::vector<MemCand> mem;
    bool memSearched = false;
    std::vector<FsDwAlt> alt;  // P3f: per dword (P3i: every element; copies only for shader data / flattened SRT)
    // rhix3 GX-RHI-RUN-MEM: the copied runs of a copy-target element (GX-RHI-COPY-RUNS) also located in memory: the run's
    // words where they sit on every learn draw. A copied T# in image metadata need not track the descriptor element word
    // for word (rhix2: "PS flattened-srt b124 e0 dword 93 (copied run, element 9 word 5): pm4 0x007000a0 rhi 0x00700070",
    // 17 of 40 logged mispredictions): a native build whose memory run and copies disagree refuses, and its PM4 draw
    // learns (the copy that no longer holds is dropped).
    struct RunMem {
        std::uint32_t start = 0, len = 0;
        std::vector<MemCand> mem;
        bool searched = false;
    };
    std::vector<RunMem> runs;
    bool CopyTarget() const { return count > 8; }
};
// GX-RHI-FAST-BIND: what BuildFast precomputes once per recipe (the VS reflection is fixed for its life) and reuses per
// native draw. See BuildFast.
struct FastVs {
    bool tried = false, ok = false;
    std::vector<std::vector<std::byte>> templates;  // per reflection argument buffer: FillUnset over an empty writer
    std::vector<std::uint32_t> sizeSlot;            // per set: byte offset of its buffer-size member (UINT32_MAX: none)
    std::vector<std::uint32_t> elemOffset;          // per recipe element: byte offset of its V# slot in its set
    struct Ref {                                    // the last window translation of the element (CachedBuffer rule)
        std::array<std::uint32_t, 4> words{};
        std::uint64_t serial = 0, mapGeneration = 0;
        GuestReference ref{};
        std::uint64_t size = 0;
        bool valid = false;
    };
    std::vector<Ref> refs;
};
struct Recipe {
    bool capable = true, disabled = false;
    std::string why;
    const ShaderReflection* vsRefl = nullptr;
    const ShaderReflection* fsRefl = nullptr;
    std::uint32_t memoryOffsetDword = 0, vsPushOffset = 0;
    bool vsHasPush = false;
    std::vector<BufElem> elems;
    std::vector<Dw> push;  // the assembled (pre-adjustment) push block, by dword
    std::uint32_t learns = 0, resets = 0, badResets = 0;
    std::uint64_t firstFrame = 0, lastFrame = 0, predictOk = 0, predictBad = 0;
    // P3e: the pixel stage (a PS with bound resources): its program as the learn draws bound it (a template whose
    // descriptor words the native draw rebuilds before the device's BindStage binds it) and its elements
    bool fs = false;
    std::shared_ptr<ShaderRecompiler::RecompileResult> fsTemplate;
    std::uint32_t fsPushOffset = 0;
    std::vector<FsElem> fsElems;
    std::uint64_t fsMemElems = 0;  // elements sourced from memory (stats)
    // P3f (stats / reasons): elements from a second-level pointer, dwords copied from another element, dwords from memory
    std::uint64_t fsViaElems = 0, fsCopyDwords = 0, fsMemDwords = 0;
    bool ambiguous = false;  // P3f: a varied dword with several sources: learn longer (kAmbiguousLearns) before use
    std::string pso;         // P3f: for the per-recipe reason lines
    // P3h: the specialisation selectors (RhiNativeKeys.hpp MixSelector over the PS elements) of the PM4 draws that bound
    // this variant: a memory-sourced element whose variant-selecting constant dwords changed is accepted when the built
    // selector is one of them, and the native pick among several variants claims a draw by them
    std::unordered_set<std::uint64_t> selectors;
    static constexpr std::size_t kMaxSelectors = 8192;
    std::uint32_t observerChecks = 0;  // P3i: PM4 draws of a settled recipe (every 64th is a prediction check)
    // GX-RHI-CHECK-RAMP: once ready, NativeDraw sends the recipe's native candidates to PM4 as prediction checks at gaps
    // 0, 0, 1, 2, 4, 8, 16, 32 (8 checks over its first ~71 candidates), then only the per-context 1-in-64 self-check.
    // A dword that was constant on the 4 learn draws need not be constant (rhi3i-1: pso 0x70e174f380 "ready after 4
    // learns", then reset twice on "push dword 1: pm4 0x00100082 rhi 0x00100081"): until a check reaches PM4, every
    // native draw binds the baked value. Reset with the recipe, so a relearned recipe ramps again.
    std::uint8_t rampStep = 0;
    std::uint32_t rampSince = 0;
    static constexpr std::uint8_t kRampSteps = 8;
    static constexpr std::uint32_t RampGap(std::uint8_t step) { return step < 2 ? 0u : 1u << (step - 2); }
    std::uint64_t vsCode = 0, psCode = 0;  // GX-RHI-CODE-KEY: the record's shader code at the first learn (diagnostic)
    // GX-RHI-PGM-PICK: the program signatures (RhiNativeKeys.hpp ProgramSig) of the PM4 draws that bound this variant.
    // Kept across relearns (they name the variant, not its sources).
    ProgramSigSet pgms;
    std::uint32_t sparseCount = 0;  // GX-RHI-LEARN-SPARSE: PM4 draws of a ready ambiguous recipe (every 8th learns)
    FastVs fast;                    // GX-RHI-FAST-BIND (reset with the recipe)
    bool Ready() const {
        return capable && !disabled && learns >= (ambiguous ? kAmbiguousLearns : 4u) && lastFrame != firstFrame && predictOk >= (ambiguous ? 4u : 2u) && predictBad == 0;
    }
    static constexpr std::uint32_t kAmbiguousLearns = 12;
    // P3h: APS5_RHI_NATIVE=1 stops learning once ready (P3d), except while a varied dword still has several candidates:
    // its PM4 draws keep filtering them (the native build refuses a draw on which they disagree: ResolveDwChecked)
    bool Settled() const { return Ready() && !ambiguous; }
};
// GX-RHI-CODE-KEY: plus the record's VS / PS code (Agc::Shader::code). The PSO pointer alone is a guest heap address: a
// freed PSO's address reused by a PSO with other shaders and the same strides kept the old recipe (PickRecipe returns a
// key's only variant unchecked) and the old contexts (their pipeline), so native draws ran the old shaders until a
// sparse self-check saw the new variant. A PSO's shaders are fixed, so this splits nothing else. Two multiplies.
std::uint64_t RecipeKey(const Aps5RhiDraw& d) {
    std::uint64_t k = d.pso * 0x9e3779b97f4a7c15ull ^ d.nStreams;
    for (std::uint32_t i = 0; i < d.nStreams && i < APS5_RHI_MAX_STREAMS; ++i) k = (k ^ d.streams[i].stride) * 0x100000001b3ull;
    if (CodeKeyOn()) k = ((k ^ d.vsCode) * 0xbf58476d1ce4e5b9ull ^ d.psCode) * 0x94d049bb133111ebull;
    return k;
}
std::unordered_map<std::uint64_t, Recipe> g_recipes;
// P3g: one recipe per (PSO + strides, VS / PS variant pair). The recompiler specialises a PSO's shaders on the resources
// bound, so one PSO is drawn with several PS variants; P3f kept one recipe per PSO, which reset on every variant switch
// ("the PSO key maps to several VS variants" after 3) and whose prediction checks failed on the other variant's
// descriptors ("PS ... changed (constant while learning)": resets and DISABLED recipes). g_variants lists, per
// RecipeKey, the variant recipes seen (registered on their first eligible PM4 draw, capable or not).
std::uint64_t RecipeVariantKey(const Aps5RhiDraw& d, std::uint64_t variant) { return RecipeKey(d) ^ (variant * 0xbf58476d1ce4e5b9ull + 0x94d049bb133111ebull); }
struct VariantSet {
    std::vector<std::uint64_t> keys;  // g_recipes keys, in order of first sight
    bool unsafe = false;              // a native pick disagreed with the PM4 draw's variant: PM4 only from then on
};
std::unordered_map<std::uint64_t, VariantSet> g_variants;
constexpr std::size_t kMaxVariants = 4;
// The recipe of this draw's variant; null when the key already has kMaxVariants other variants.
Recipe* RecipeForVariant(const Aps5RhiDraw& d, std::uint64_t variant, VariantSet** setOut = nullptr) {
    const auto key = RecipeVariantKey(d, variant);
    auto& set = g_variants[RecipeKey(d)];
    if (setOut != nullptr) *setOut = &set;
    if (std::find(set.keys.begin(), set.keys.end(), key) == set.keys.end()) {
        if (set.keys.size() >= kMaxVariants) return nullptr;
        set.keys.push_back(key);
    }
    return &g_recipes[key];
}
std::uint64_t g_mismatchLogs = 0, g_fallbackLogs = 0, g_fsFallbackLogs = 0;  // (P3h: native PS bind fallbacks have their own budget)  // (P3f: separate budgets: bind fallbacks used up the mismatch lines in rhi3e-1)

const char* RoleName(ShaderRecompiler::DescriptorRole r) {
    switch (r) {
        case ShaderRecompiler::DescriptorRole::GuestBuffers: return "guest-buffers";
        case ShaderRecompiler::DescriptorRole::GuestImages: return "guest-images";
        case ShaderRecompiler::DescriptorRole::GuestSamplers: return "guest-samplers";
        case ShaderRecompiler::DescriptorRole::Gds: return "gds";
        case ShaderRecompiler::DescriptorRole::BdaPagetable: return "bda";
        case ShaderRecompiler::DescriptorRole::FaultBuffer: return "fault-buffer";
        case ShaderRecompiler::DescriptorRole::FlattenedSrt: return "flattened-srt";
        case ShaderRecompiler::DescriptorRole::ShaderData: return "shader-data";
    }
    return "?";
}

// The VS guest-buffer elements the bind writes, in BindShaderResources order; false (with why) for roles the native
// binder does not build.
bool CollectElems(const ShaderRecompiler::RecompileResult& prog, const ShaderReflection& refl, std::vector<BufElem>& out, std::vector<std::array<std::uint32_t, 4>>& words, std::string& why) {
    out.clear();
    words.clear();
    for (const auto& b : prog.bindings) {
        std::size_t setIndex = refl.argumentBuffers.size();
        for (std::size_t i = 0; i < refl.argumentBuffers.size(); ++i)
            if (refl.argumentBuffers[i].set == b.descriptorSet) { setIndex = i; break; }
        const ArgumentEntry* entry = setIndex < refl.argumentBuffers.size() ? refl.argumentBuffers[setIndex].Find(b.binding) : nullptr;
        if (entry == nullptr) continue;  // eliminated by SPIRV-Cross: the bind skips it too
        if (b.role != ShaderRecompiler::DescriptorRole::GuestBuffers) {
            why = std::string("VS binds ") + RoleName(b.role);
            return false;
        }
        if (b.guestDescriptor.size() != std::size_t(b.count) * 4) { why = "guest buffer descriptor size"; return false; }
        for (std::uint32_t e = 0; e < b.count && e < entry->count; ++e) {
            if (!(e < b.bufferWritten.size()) || b.bufferWritten[e]) { why = "VS may store to a guest buffer"; return false; }
            BufElem el;
            el.setIndex = static_cast<std::uint32_t>(setIndex);
            el.binding = b.binding;
            el.element = e;
            el.entryId = entry->id;
            out.push_back(el);
            words.push_back({b.guestDescriptor[e * 4], b.guestDescriptor[e * 4 + 1], b.guestDescriptor[e * 4 + 2], b.guestDescriptor[e * 4 + 3]});
        }
    }
    if (prog.workgroupMemoryDwords != 0) { why = "VS uses device LDS"; return false; }
    return true;
}

// The pixel stage's descriptor elements in binding order; false (with why) for what the native binder does not build:
// stores (guest-buffer writes, storage images), GDS / BDA / fault buffers, shader data carrying image metadata, LDS.
bool CollectFs(const ShaderRecompiler::RecompileResult& prog, const ShaderReflection& refl, std::vector<FsElem>& out, std::vector<std::vector<std::uint32_t>>& words, std::string& why) {
    out.clear();
    words.clear();
    using Role = ShaderRecompiler::DescriptorRole;
    for (std::size_t bi = 0; bi < prog.bindings.size(); ++bi) {
        const auto& b = prog.bindings[bi];
        std::size_t setIndex = refl.argumentBuffers.size();
        for (std::size_t i = 0; i < refl.argumentBuffers.size(); ++i)
            if (refl.argumentBuffers[i].set == b.descriptorSet) { setIndex = i; break; }
        const ArgumentEntry* entry = setIndex < refl.argumentBuffers.size() ? refl.argumentBuffers[setIndex].Find(b.binding) : nullptr;
        if (entry == nullptr) continue;  // eliminated by SPIRV-Cross: the bind skips it too
        std::uint32_t per = 0;
        switch (b.role) {
            case Role::GuestBuffers:
                per = 4;
                for (std::uint32_t e = 0; e < b.count; ++e)
                    if (!(e < b.bufferWritten.size()) || b.bufferWritten[e]) { why = "PS may store to a guest buffer"; return false; }
                break;
            case Role::GuestImages:
                if (b.kind != ShaderRecompiler::DescriptorKind::SampledImage) { why = "PS binds a storage image"; return false; }
                per = 8;
                break;
            case Role::GuestSamplers: per = 4; break;
            case Role::FlattenedSrt: per = 0; break;  // one element: all of it
            case Role::ShaderData: per = 0; break;  // P3f: with image metadata too (its T# copies: CopyCand)
            default:
                why = std::string("PS binds ") + RoleName(b.role);
                return false;
        }
        if (per == 0) {
            if (b.guestDescriptor.empty()) { why = "PS shader data / SRT without words"; return false; }
            FsElem el;
            el.bindingIndex = static_cast<std::uint32_t>(bi);
            el.first = 0;
            el.count = static_cast<std::uint32_t>(b.guestDescriptor.size());
            el.role = b.role;
            el.binding = b.binding;
            out.push_back(el);
            words.emplace_back(b.guestDescriptor.begin(), b.guestDescriptor.end());
            continue;
        }
        if (b.guestDescriptor.size() != std::size_t(b.count) * per) { why = std::string("PS ") + RoleName(b.role) + " descriptor size"; return false; }
        for (std::uint32_t e = 0; e < b.count && e < entry->count; ++e) {
            FsElem el;
            el.bindingIndex = static_cast<std::uint32_t>(bi);
            el.first = e * per;
            el.count = per;
            el.role = b.role;
            el.binding = b.binding;
            el.element = e;
            out.push_back(el);
            words.emplace_back(b.guestDescriptor.begin() + el.first, b.guestDescriptor.begin() + el.first + per);
        }
    }
    if (prog.workgroupMemoryDwords != 0) { why = "PS uses device LDS"; return false; }
    return true;
}
bool SameFsLayout(const std::vector<FsElem>& a, const std::vector<FsElem>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].bindingIndex != b[i].bindingIndex || a[i].first != b[i].first || a[i].count != b[i].count) return false;
    return true;
}
// Guest memory the learner and the binder read descriptors from: inside a GPU mapping (Build's own test for buffers)
// and accessible (learn draws: GuestMemory::Accessible; a pointer is any user-data pair, so it is checked).
bool ReadGuest(MetalRuntime& r, std::uint64_t address, std::uint32_t* out, std::size_t dwords, bool checkAccess) {
    const std::uint64_t bytes = std::uint64_t(dwords) * 4u;
    if (address == 0 || (address & 3u) != 0) return false;
    const auto end = r.Guest().MappingEnd(address);
    if (end <= address || end - address < bytes) return false;
    const auto* p = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address));
    if (checkAccess && !GuestMemory::Accessible(p, static_cast<std::size_t>(bytes))) return false;
    // GX-RT-NATIVE: bytes under a resident target's page guard are written back and waited for first, as the PM4 path's
    // GuestMemory reads do (the device's flush hook; a no-op without guards). A raw read of a guarded page faults on
    // this thread, which holds the device lock: the guard then only peeks (stale bytes), and a later guest store to the
    // peeked page breaks the target (its results are discarded).
    GuestMemory::FlushGpuWrites(address, static_cast<std::size_t>(bytes));
    std::memcpy(out, p, static_cast<std::size_t>(bytes));
    return true;
}
std::string FsElemName(const FsElem& el) {
    return std::string(RoleName(el.role)) + " b" + std::to_string(el.binding) + " e" + std::to_string(el.element);
}
// P3h: the specialisation selector of a PS element set (RhiNativeKeys.hpp DescKind / MixSelector)
DescKind KindOf(const FsElem& el) {
    if (el.role == ShaderRecompiler::DescriptorRole::GuestBuffers && el.count == 4) return DescKind::Buffer;
    if (el.role == ShaderRecompiler::DescriptorRole::GuestImages && el.count == 8) return DescKind::Image;
    if (el.role == ShaderRecompiler::DescriptorRole::GuestSamplers && el.count == 4) return DescKind::Sampler;
    return DescKind::Other;
}
std::uint64_t FsSelector(const Recipe& rc, const std::vector<std::vector<std::uint32_t>>& words) {
    std::uint64_t h = 0x84222325cbf29ce4ull ^ rc.fsElems.size();
    for (std::size_t i = 0; i < rc.fsElems.size() && i < words.size(); ++i) {
        const auto kind = KindOf(rc.fsElems[i]);
        if (kind != DescKind::Other) MixSelector(h, kind, std::span<const std::uint32_t>(words[i]));
    }
    return h;
}
// The selector of the PM4 draw's own PS words (over the recipe's element layout). False: the layout does not fit.
// (P3i: FsSelector over the program's words in place, no copies)
bool FsSelectorOfProgram(const Recipe& rc, const ShaderRecompiler::RecompileResult& prog, std::uint64_t& out) {
    std::uint64_t h = 0x84222325cbf29ce4ull ^ rc.fsElems.size();
    for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
        const auto& el = rc.fsElems[i];
        if (el.bindingIndex >= prog.bindings.size()) return false;
        const auto& g = prog.bindings[el.bindingIndex].guestDescriptor;
        if (g.size() < std::size_t(el.first) + el.count) return false;
        const auto kind = KindOf(el);
        if (kind != DescKind::Other) MixSelector(h, kind, std::span<const std::uint32_t>(g.data() + el.first, el.count));
    }
    out = h;
    return true;
}
// P3i: what a "varies with no source" reason adds for the next boot to act on: the element's words in this draw, and the
// table entry nearest to the dword (a source at a constant offset: a pointer plus a field offset) with its delta.
std::string NoSourceDetail(const std::vector<std::uint32_t>& x, std::uint32_t k, const ValueTable& t, std::size_t windows) {
    std::string out = "; words now [";
    char b[64];
    for (std::size_t i = 0; i < x.size() && i < 8; ++i) {
        std::snprintf(b, sizeof b, "%s%08x", i ? " " : "", x[i]);
        out += b;
    }
    out += x.size() > 8 ? " ..]" : "]";
    int best = -1;
    std::uint64_t bestDist = ~0ull;
    for (int e = 0; e < kTable; ++e) {
        if (!t.valid.test(e) || t.v[e] == 0) continue;
        const std::uint64_t d = t.v[e] > x[k] ? std::uint64_t(t.v[e] - x[k]) : std::uint64_t(x[k] - t.v[e]);
        if (d < bestDist) bestDist = d, best = e;
    }
    if (best >= 0) {
        std::snprintf(b, sizeof b, "; nearest entry %s 0x%08x (%+lld)", TableName(best).c_str(), t.v[best], (long long)(std::int64_t(x[k]) - std::int64_t(t.v[best])));
        out += b;
    }
    std::snprintf(b, sizeof b, "; %zu memory windows searched", windows);
    return out + b;
}
// Why the last BuildFs refused (the P3h ps-bind fallback split)
enum class FsRefusal { None, Changed, Ambiguous, Missing };
thread_local FsRefusal t_fsRefusal = FsRefusal::None;
// rhix3 (review): a build of any variant refused for something its PM4 draw can teach (disagreeing ambiguous sources, a
// moved constant, a copied run its memory disagrees with). NativeDraw's pick among several variants turns such refusals
// into "cannot tell", so it marks the packet a learn draw from this (cleared per NativeDraw).
thread_local bool t_buildWantsLearn = false;
// Learns the pixel stage's elements (called by Learn for a draw with a bound PS). False: not capable (rc.why set).
// Per element: a whole run in memory (one or, P3f, two pointer levels), else dword by dword: the value table (RHI,
// user data, draw parameters) or a constant; P3f, for shader data / flattened SRT dwords without such a source: a copy
// of another element's word, or the dword alone in memory.
bool LearnFs(Recipe& rc, const Pm4DrawView& v, const ValueTable& t, bool first) {
    std::vector<FsElem> elems;
    std::vector<std::vector<std::uint32_t>> words;
    std::string why;
    if (!CollectFs(*v.fsProgram, *v.fsReflection, elems, words, why)) {
        rc.why = why;
        return false;
    }
    if (first) {
        rc.fsElems = std::move(elems);
        rc.fsTemplate = std::make_shared<ShaderRecompiler::RecompileResult>(*v.fsProgram);
        rc.fsPushOffset = v.fsPushOffset;
        for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
            rc.fsElems[i].w.assign(rc.fsElems[i].count, Dw{});
            rc.fsElems[i].alt.assign(rc.fsElems[i].count, FsDwAlt{});
        }
    } else if (!SameFsLayout(rc.fsElems, elems)) {
        rc.why = "PS binding layout changed";
        return false;
    }
    MetalRuntime& r = *v.runtime;
    const auto read = [&r](std::uint64_t address, std::uint32_t* out, std::size_t n) { return ReadGuest(r, address, out, n, true); };
    const auto mapped = [&r](std::uint64_t a) { return r.Guest().MappingEnd(a) > a; };
    // this draw's memory windows, read once and only when a search needs them
    std::optional<std::vector<MemWindow>> windows;
    const auto getWindows = [&]() -> const std::vector<MemWindow>& {
        if (!windows) windows = ScanWindows(PointerRegs(t, mapped), read, mapped);
        return *windows;
    };
    // the copy sources: this draw's words of every descriptor element (V#, T#, S#)
    std::vector<std::vector<std::uint32_t>> sources(rc.fsElems.size());
    for (std::size_t i = 0; i < rc.fsElems.size(); ++i)
        if (!rc.fsElems[i].CopyTarget()) sources[i] = words[i];
    rc.fsMemElems = rc.fsViaElems = rc.fsCopyDwords = rc.fsMemDwords = 0;
    constexpr int kMaxDwordSearches = 32;  // single-dword memory searches per learn draw (each scans every window)
    int searches = 0;
    for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
        auto& el = rc.fsElems[i];
        const auto& x = words[i];
        for (std::uint32_t k = 0; k < el.count; ++k) LearnDw(el.w[k], x[k], t, first);
        LearnMem(el.mem, el.memSearched, std::span<const std::uint32_t>(x), t, getWindows, read);
        if (!el.mem.empty()) {
            ++rc.fsMemElems;
            if (el.mem.front().via != kNoVia) ++rc.fsViaElems;
            continue;
        }
        if (el.count <= 8) CohereRun(el.w.data(), static_cast<int>(el.count), HiPinOn());
        for (std::uint32_t k = 0; k < el.count; ++k) {
            // P3i: a V# / T# / S# dword without a table source may sit alone in memory too (a descriptor the shader
            // builds from a pointer it loads: dword 0 = the pointer's low half); P3f searched shader data / SRT dwords only
            {
                auto& alt = el.alt[k];
                if (el.CopyTarget()) LearnCopy(alt.copy, first, x[k], sources);
                if (el.w[k].varied && el.w[k].source < 0 && alt.copy.empty()) {
                    // alone in memory: searched when the dword first varies (with no other source), then filtered
                    const std::array<std::uint32_t, 1> one{x[k]};
                    if (!alt.memSearched) {
                        if (++searches > kMaxDwordSearches) {
                            rc.why = "PS " + FsElemName(el) + ": more than " + std::to_string(kMaxDwordSearches) + " dwords without a source started varying in one learn draw";
                            return false;
                        }
                        alt.memSearched = true;
                        alt.mem = FindInWindows(std::span<const std::uint32_t>(one), getWindows());
                    } else {
                        FilterMem(alt.mem, std::span<const std::uint32_t>(one), t, read);
                    }
                } else if (alt.memSearched) {
                    const std::array<std::uint32_t, 1> one{x[k]};
                    FilterMem(alt.mem, std::span<const std::uint32_t>(one), t, read);
                }
                if (el.w[k].varied && el.w[k].source < 0) {
                    if (!alt.copy.empty()) ++rc.fsCopyDwords;
                    else if (!alt.mem.empty()) ++rc.fsMemDwords;
                }
            }
            const bool sourced = !el.w[k].varied || el.w[k].source >= 0 || !el.alt[k].copy.empty() || !el.alt[k].mem.empty();
            if (!sourced) {
                char value[48];
                std::snprintf(value, sizeof value, " (0x%08x -> 0x%08x)", el.w[k].first, x[k]);
                rc.why = "PS " + FsElemName(el) + " dword " + std::to_string(k) + " of " + std::to_string(el.count) + " varies with no memory, RHI, user-data" +
                         (el.CopyTarget() ? ", copy" : "") + " source" + value + NoSourceDetail(x, k, t, getWindows().size());
                return false;
            }
        }
        // P3i: the address high half of a dword sourced alone from memory (see FsDwAlt::hiFromMem)
        for (std::uint32_t k = 1; k < el.count; ++k) {
            auto& alt = el.alt[k];
            const auto& lo = el.alt[k - 1];
            if (el.w[k].varied || !el.w[k - 1].varied || el.w[k - 1].source >= 0 || !lo.copy.empty() || lo.mem.empty() || !(CopyRunsOn() ? AddressHighLike(el.w[k].first, el.w[k - 1].first) : AddressHighShape(el.w[k].first))) {
                if (el.w[k].varied) alt.hiFromMem = 0;
                continue;
            }
            if (alt.hiFromMem == 2) continue;
            std::uint32_t next = 0;
            const auto address = MemAddress(lo.mem.front(), t, read);
            const bool agrees = address && read(*address + 4u, &next, 1) && (next & 0xffffu) == (x[k] & 0xffffu);
            alt.hiFromMem = agrees ? 1 : 2;
        }
        if (el.CopyTarget()) {
            // a T# copied into image metadata is a run: a dword with several copy positions takes the one that continues
            // its predecessor's (element e word w -> word w + 1), as CohereRun does for table sources
            for (std::uint32_t k = 1; k < el.count; ++k) {
                auto& cur = el.alt[k].copy;
                const auto& prev = el.alt[k - 1].copy;
                if (cur.size() < 2 || prev.empty()) continue;
                const CopyCand want{prev.front().element, static_cast<std::uint16_t>(prev.front().word + 1)};
                const auto it = std::find(cur.begin(), cur.end(), want);
                if (it != cur.end()) std::rotate(cur.begin(), it, it + 1);
            }
            if (CopyRunsOn()) {
                // GX-RHI-COPY-RUNS: whole copied runs, then an address high half constant next to a varied low half:
                // copied -> the next word of the same element; from the value table -> pinned there (CohereRun on the pair)
                thread_local std::vector<std::vector<CopyCand>> copies;
                thread_local std::vector<int> pinned;
                copies.resize(el.count);
                for (std::uint32_t k = 0; k < el.count; ++k) copies[k] = el.alt[k].copy;
                CopyRuns(std::span<const std::vector<CopyCand>>(copies.data(), el.count), pinned);
                // a run is evidence only when it carries information: some word not zero, and either a dword of it varied or
                // its source element can change at native time (memory-sourced, or with varied dwords); a run of zeros or
                // of fixed words could match padding by coincidence (review)
                const auto canVary = [&](std::size_t e) {
                    if (e >= rc.fsElems.size()) return false;
                    const auto& src = rc.fsElems[e];
                    if (!src.mem.empty()) return true;
                    return std::any_of(src.w.begin(), src.w.end(), [](const Dw& d) { return d.varied; });
                };
                for (std::uint32_t k = 0; k < el.count;) {
                    if (pinned[k] < 0) {
                        ++k;
                        continue;
                    }
                    const auto e = el.alt[k].copy[static_cast<std::size_t>(pinned[k])].element;
                    std::uint32_t end = k + 1;
                    while (end < el.count && pinned[end] >= 0 && el.alt[end].copy[static_cast<std::size_t>(pinned[end])].element == e &&
                           el.alt[end].copy[static_cast<std::size_t>(pinned[end])].word == el.alt[end - 1].copy[static_cast<std::size_t>(pinned[end - 1])].word + 1)
                        ++end;
                    bool nonZero = false, varied = false;
                    for (std::uint32_t q = k; q < end; ++q) nonZero = nonZero || el.w[q].first != 0, varied = varied || el.w[q].varied;
                    if (!nonZero || !(varied || canVary(e)))
                        for (std::uint32_t q = k; q < end; ++q) pinned[q] = -1;
                    k = end;
                }
                for (std::uint32_t k = 0; k < el.count; ++k) el.alt[k].pinCopy = static_cast<std::int8_t>(pinned[k]);
                if (RunMemOn()) {
                    // the runs as they stand now; one seen before keeps its (filtered) memory candidates
                    std::vector<FsElem::RunMem> runs;
                    for (std::uint32_t k = 0; k < el.count;) {
                        if (pinned[k] < 0) {
                            ++k;
                            continue;
                        }
                        const auto& c0 = el.alt[k].copy[static_cast<std::size_t>(pinned[k])];
                        std::uint32_t end = k + 1;
                        while (end < el.count && pinned[end] >= 0 && el.alt[end].copy[static_cast<std::size_t>(pinned[end])].element == c0.element &&
                               el.alt[end].copy[static_cast<std::size_t>(pinned[end])].word == c0.word + (end - k))
                            ++end;
                        FsElem::RunMem run;
                        run.start = k;
                        run.len = end - k;
                        for (auto& old : el.runs)
                            if (old.start == k && old.len == run.len) run = std::move(old);
                        LearnMem(run.mem, run.searched, std::span<const std::uint32_t>(x.data() + k, run.len), t, getWindows, read);
                        runs.push_back(std::move(run));
                        k = end;
                    }
                    el.runs = std::move(runs);
                }
                for (std::uint32_t k = 1; k < el.count; ++k) {
                    auto& alt = el.alt[k];
                    if (alt.pinCopy >= 0 || el.w[k].varied || !el.w[k - 1].varied || !AddressHighLike(el.w[k].first, el.w[k - 1].first)) continue;
                    const auto& lo = el.alt[k - 1];
                    if (el.w[k - 1].source < 0 && !lo.copy.empty()) {
                        const auto& c = lo.pinCopy >= 0 ? lo.copy[static_cast<std::size_t>(lo.pinCopy)] : lo.copy.front();
                        const auto it = std::find(alt.copy.begin(), alt.copy.end(), CopyCand{c.element, static_cast<std::uint16_t>(c.word + 1)});
                        if (it != alt.copy.end()) alt.pinCopy = static_cast<std::int8_t>(it - alt.copy.begin());
                    } else if (el.w[k - 1].source >= 0) {
                        CohereRun(&el.w[k - 1], 2, HiPinOn());
                    }
                }
            }
        }
    }
    return true;
}
// The pixel stage's descriptor words for this draw, into the template (or `out` per element). False (why): a source
// is missing, or a memory-sourced element changed a dword that was constant on every learn draw (its format, type,
// dimensions or sampler state: the PS variant and pipeline were learned for the old values).
// P3f: descriptor elements first, then the shader data / flattened SRT dwords that copy them.
// P3h: (1) a changed constant dword of a memory-sourced V# / T# that selects no variant (the base address, a buffer's
// record count; RhiNativeKeys.hpp SameSpecialisation) is accepted: rhi3g-1's "PS guest-images b66 e0 dword 0 changed
// (constant while learning)" fallbacks were other textures of the same format and size. (2) A change of a selecting
// field is accepted when the built words' selector is one the PM4 path drew with this variant (Recipe::selectors).
// (3) An ambiguous table-sourced dword resolves only when its candidates agree (ResolveDwChecked). `selector` (optional):
// the built words' selector; `constChanged` (optional): whether any memory constant changed (the P3g refusal rule, which
// the pick among several variants still applies first).
bool BuildFs(Recipe& rc, const ValueTable& t, MetalRuntime& r, std::vector<std::vector<std::uint32_t>>* out, std::string& why, std::uint64_t* selector = nullptr, bool* constChanged = nullptr) {
    thread_local std::vector<std::vector<std::uint32_t>> built;
    thread_local std::vector<std::uint32_t> learned;
    t_fsRefusal = FsRefusal::None;
    if (constChanged != nullptr) *constChanged = false;
    built.resize(rc.fsElems.size());
    const auto read = [&r](std::uint64_t a, std::uint32_t* o, std::size_t n) { return ReadGuest(r, a, o, n, false); };
    // GX-RHI-MEM-SPANS: the spans this build reads (every memory run, memory dword and address high half from memory)
    thread_local MemSpans spans;
    spans.Reset();
    const bool useSpans = MemSpansOn();
    if (useSpans)
        for (const auto& el : rc.fsElems) {
            if (!el.mem.empty()) {
                spans.Need(el.mem.front().reg, el.mem.front().via, static_cast<std::uint32_t>(el.mem.front().offset) + el.count);
                continue;
            }
            for (std::uint32_t k = 0; k < el.count && k < el.alt.size(); ++k)
                if (!el.alt[k].mem.empty()) spans.Need(el.alt[k].mem.front().reg, el.alt[k].mem.front().via, static_cast<std::uint32_t>(el.alt[k].mem.front().offset) + 2u);
            for (const auto& run : el.runs)
                if (!run.mem.empty()) spans.Need(run.mem.front().reg, run.mem.front().via, static_cast<std::uint32_t>(run.mem.front().offset) + run.len);
        }
    const auto memRead = [&](const MemCand& c, std::uint32_t offset, std::uint32_t* o, std::size_t n) {
        if (useSpans) return spans.Get(c, offset, o, n, t, read);
        const auto address = MemAddress(c, t, read);
        return address && read(*address + std::uint64_t(offset) * 4u, o, n);
    };
    std::string changedWhy;  // the first variant-selecting constant that changed
    bool otherChanged = false;  // ... of a shader data / SRT element (not in the selector: always refused, as in P3g)
    std::uint64_t addressOnly = 0;
    for (int pass = 0; pass < 2; ++pass)
        for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
            const auto& el = rc.fsElems[i];
            if ((pass == 1) != (el.CopyTarget() && el.mem.empty())) continue;
            auto& w = built[i];
            w.resize(el.count);
            if (!el.mem.empty()) {
                if (!memRead(el.mem.front(), 0, w.data(), el.count)) {
                    why = "PS " + FsElemName(el) + " memory source not readable";
                    t_fsRefusal = FsRefusal::Missing;
                    return false;
                }
                int changed = -1;
                for (std::uint32_t k = 0; k < el.count && changed < 0; ++k)
                    if (!el.w[k].varied && w[k] != el.w[k].first) changed = static_cast<int>(k);
                if (changed >= 0) {
                    if (constChanged != nullptr) *constChanged = true;
                    learned.assign(w.begin(), w.end());
                    for (std::uint32_t k = 0; k < el.count; ++k)
                        if (!el.w[k].varied) learned[k] = el.w[k].first;
                    if (SameSpecialisation(KindOf(el), std::span<const std::uint32_t>(learned), std::span<const std::uint32_t>(w))) {
                        ++addressOnly;
                    } else {
                        if (KindOf(el) == DescKind::Other) otherChanged = true;
                        if (changedWhy.empty() || KindOf(el) == DescKind::Other)
                            changedWhy = "PS " + FsElemName(el) + " dword " + std::to_string(changed) + " changed (constant while learning)";
                    }
                }
                continue;
            }
            if (ExactConstOn() && el.count >= 2 && (KindOf(el) == DescKind::Image || KindOf(el) == DescKind::Buffer) && (!ConstStillHolds(el.w[0], t) || !ConstStillHolds(el.w[1], t))) {
                ++g_s.constMoved;  // GX-RHI-EXACT-CONST: the descriptor names another resource now (refused; its PM4 draw learns)
                why = "PS " + FsElemName(el) + ": a constant address word's source moved";
                t_fsRefusal = FsRefusal::Ambiguous;
                t_buildWantsLearn = true;
                return false;
            }
            for (std::uint32_t k = 0; k < el.count; ++k) {
                if (k > 0 && !el.alt.empty() && el.alt[k].hiFromMem == 1 && !el.alt[k - 1].mem.empty()) {  // (P3i)
                    std::uint32_t next = 0;
                    w[k] = memRead(el.alt[k - 1].mem.front(), 1, &next, 1) ? (next & 0xffffu) | (el.w[k].first & 0xffff0000u) : el.w[k].first;
                    continue;
                }
                // GX-RHI-COPY-RUNS: a dword of a copied run (or the high half of a copied address) takes its copy
                if (!el.alt.empty() && el.alt[k].pinCopy >= 0 && !(el.w[k].varied && el.w[k].source >= 0)) {
                    const auto& c = el.alt[k].copy[static_cast<std::size_t>(el.alt[k].pinCopy)];
                    if (c.element < built.size() && c.word < built[c.element].size()) {
                        w[k] = built[c.element][c.word];
                        continue;
                    }
                }
                if (ResolveDwChecked(el.w[k], t, w[k])) continue;
                if (ResolveDw(el.w[k], t, w[k])) {  // present, but its candidates disagree in this draw
                    why = "PS " + FsElemName(el) + " dword " + std::to_string(k) + ": its ambiguous sources disagree in this draw";
                    t_fsRefusal = FsRefusal::Ambiguous;
                    t_buildWantsLearn = true;
                    return false;
                }
                if (!el.alt.empty()) {  // (P3i: memory dwords of every element, copies of shader data / SRT dwords)
                    const auto& alt = el.alt[k];
                    if (!alt.copy.empty()) {
                        const auto& c = alt.copy.front();
                        if (c.element < built.size() && c.word < built[c.element].size()) {
                            w[k] = built[c.element][c.word];
                            continue;
                        }
                    }
                    if (!alt.mem.empty() && memRead(alt.mem.front(), 0, &w[k], 1)) continue;
                }
                why = "PS " + FsElemName(el) + " dword " + std::to_string(k) + " source " + TableName(el.w[k].source) + " not present in this draw";
                t_fsRefusal = FsRefusal::Missing;
                return false;
            }
            // GX-RHI-RUN-MEM: a copied run that also sits in memory must read the same there
            for (const auto& run : el.runs) {
                if (run.mem.empty() || run.start + run.len > el.count) continue;
                thread_local std::vector<std::uint32_t> got;
                got.resize(run.len);
                if (!memRead(run.mem.front(), 0, got.data(), run.len)) continue;  // (unreadable: the copies stand)
                if (!std::equal(got.begin(), got.end(), w.begin() + run.start)) {
                    ++g_s.runMemDisagree;
                    why = "PS " + FsElemName(el) + " dwords " + std::to_string(run.start) + ".." + std::to_string(run.start + run.len - 1) + ": the copied run and its memory disagree";
                    t_fsRefusal = FsRefusal::Ambiguous;
                    t_buildWantsLearn = true;
                    return false;
                }
            }
        }
    const bool needSelector = selector != nullptr || !changedWhy.empty();
    const std::uint64_t sel = needSelector ? FsSelector(rc, built) : 0;
    if (!changedWhy.empty()) {
        if (otherChanged || rc.selectors.count(sel) == 0) {
            why = changedWhy;
            t_fsRefusal = FsRefusal::Changed;
            return false;
        }
        ++g_s.fsSelectorAccepts;
    }
    g_s.fsAddressOnly += addressOnly;
    if (selector != nullptr) *selector = sel;
    if (out != nullptr) {
        out->resize(rc.fsElems.size());
        for (std::size_t i = 0; i < rc.fsElems.size(); ++i) (*out)[i] = built[i];
        return true;
    }
    for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
        const auto& el = rc.fsElems[i];
        std::copy(built[i].begin(), built[i].end(), rc.fsTemplate->bindings[el.bindingIndex].guestDescriptor.begin() + el.first);
    }
    return true;
}
// The push-block adjustments the device's bind writes for the PS's unaligned guest buffers (BindShaderResources
// GuestBuffers: 16-byte bind alignment, the byte adjustment at pushBase + memoryOffsetDword * 4 + element), applied to a
// predicted push block so it compares with the PM4 path's final one.
void ApplyFsAdjustments(const Recipe& rc, const std::vector<std::vector<std::uint32_t>>& words, MetalRuntime& r, std::vector<std::byte>& push) {
    if (rc.fsTemplate == nullptr || rc.fsTemplate->pushConstants.empty()) return;  // adjustments then go to shader data
    for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
        const auto& el = rc.fsElems[i];
        if (el.role != ShaderRecompiler::DescriptorRole::GuestBuffers || words[i].size() != 4) continue;
        const ShaderRecompiler::ShaderBufferResource descriptor{{words[i][0], words[i][1], words[i][2], words[i][3]}};
        const auto address = descriptor.Base48();
        if (address == 0 || TrimStructuredOverhang(address, descriptor.GetSize(), descriptor.Stride(), r.Guest().MappingEnd(address)) == 0) continue;
        const auto adjustment = static_cast<std::uint8_t>(address - AlignDown(address, 16));
        const auto position = rc.fsPushOffset + rc.fsTemplate->memoryOffsetDword * 4u + el.element;
        if (adjustment != 0 && position < push.size()) push[position] = static_cast<std::byte>(adjustment);
    }
}
// The PS words the recipe predicts against the PM4 draw's (exact). Empty when identical.
std::string CompareFs(const Recipe& rc, const std::vector<std::vector<std::uint32_t>>& words, const ShaderRecompiler::RecompileResult& pm4) {
    for (std::size_t i = 0; i < rc.fsElems.size(); ++i) {
        const auto& el = rc.fsElems[i];
        if (el.bindingIndex >= pm4.bindings.size()) return "PS binding count";
        const auto& g = pm4.bindings[el.bindingIndex].guestDescriptor;
        if (g.size() < el.first + el.count) return "PS " + FsElemName(el) + " descriptor size";
        for (std::uint32_t k = 0; k < el.count; ++k)
            if (g[el.first + k] != words[i][k]) {
                char t[240];
                std::string src = !el.mem.empty() ? (el.mem.front().via != kNoVia ? "memory, 2 levels" : "memory")
                                  : el.w[k].varied && el.w[k].source >= 0 ? TableName(el.w[k].source)
                                  : !el.alt.empty() && el.alt[k].pinCopy >= 0 && !(el.w[k].varied && el.w[k].source >= 0)
                                      ? "copied run, element " + std::to_string(el.alt[k].copy[static_cast<std::size_t>(el.alt[k].pinCopy)].element) + " word " + std::to_string(el.alt[k].copy[static_cast<std::size_t>(el.alt[k].pinCopy)].word)
                                  : el.w[k].varied && el.CopyTarget() && !el.alt[k].copy.empty() ? "copy of element " + std::to_string(el.alt[k].copy.front().element) + " word " + std::to_string(el.alt[k].copy.front().word)
                                  : el.w[k].varied && !el.alt.empty() && !el.alt[k].mem.empty() ? std::string("dword in memory")
                                  : !el.alt.empty() && el.alt[k].hiFromMem == 1 ? std::string("address high half from memory")
                                  : el.w[k].pinnedLo16 ? "address high half of " + TableName(el.w[k].source)
                                  : el.w[k].pinned ? "pinned " + TableName(el.w[k].source) : std::string("constant");
                std::snprintf(t, sizeof t, "PS %s dword %u of %u: pm4 0x%08x rhi 0x%08x (%s)", FsElemName(el).c_str(), k, el.count, g[el.first + k], words[i][k], src.c_str());
                return t;
            }
    }
    return {};
}

void Learn(Recipe& rc, const Pm4DrawView& v, const Aps5RhiDraw& d, const ValueTable& t) {
    if (!rc.capable || rc.disabled || v.vsProgram == nullptr || v.vsReflection == nullptr) return;
    if (rc.pso.empty()) {  // P3f: the name of the per-recipe reason lines
        char name[200];
        std::snprintf(name, sizeof name, "pso 0x%llx (%s / %s)%s", (unsigned long long)d.pso, v.vsReflection->mslEntry.c_str(), v.fsReflection != nullptr ? v.fsReflection->mslEntry.c_str() : "-",
                      v.meshPath ? " mesh" : "");
        rc.pso = name;
    }
    const auto& prog = *v.vsProgram;
    if (v.vsReflection->pushConstantBytes && *v.vsReflection->pushConstantBytes > Graphics::PipelinePushConstantBytes) {
        rc.capable = false;
        rc.why = "push block above 256 bytes";
        return;
    }
    std::vector<BufElem> elems;
    std::vector<std::array<std::uint32_t, 4>> words;
    std::string why;
    if (!CollectElems(prog, *v.vsReflection, elems, words, why)) {
        rc.capable = false;
        rc.why = why;
        return;
    }
    const auto assembled = Graphics::AssemblePushConstants(v.shaders);
    std::array<std::uint32_t, Graphics::PipelinePushConstantBytes / 4> dw{};
    std::memcpy(dw.data(), assembled.data(), sizeof dw);
    // P3f: the mesh path's MeshDrawPush words (index count, first vertex, first instance, index size, MeshArguments
    // address) are part of the bound push block: learned like the rest (sources: the record's draw parameters)
    if (v.meshPath && v.push != nullptr && v.pushBytes >= ShaderRecompiler::MeshDrawPushOffsetBytes + ShaderRecompiler::MeshDrawPushBytes)
        std::memcpy(dw.data() + ShaderRecompiler::MeshDrawPushOffsetBytes / 4, v.push + ShaderRecompiler::MeshDrawPushOffsetBytes, ShaderRecompiler::MeshDrawPushBytes);
    const bool fs = v.fsProgram != nullptr && v.fsReflection != nullptr && v.fragmentBindings;
    bool same = rc.learns > 0 && rc.vsRefl == v.vsReflection && rc.fsRefl == v.fsReflection && rc.elems.size() == elems.size() && rc.memoryOffsetDword == prog.memoryOffsetDword &&
                rc.vsPushOffset == v.vsPushOffset && rc.fs == fs && (!fs || rc.fsPushOffset == v.fsPushOffset);
    for (std::size_t i = 0; same && i < elems.size(); ++i) same = rc.elems[i].binding == elems[i].binding && rc.elems[i].element == elems[i].element && rc.elems[i].setIndex == elems[i].setIndex;
    if (rc.learns > 0 && !same) {  // another VS variant for the same RHI key: start over (few resets allowed)
        if (++rc.resets > 3) {
            rc.capable = false;
            rc.why = "the PSO key maps to several VS variants";
            return;
        }
        const auto resets = rc.resets, badResets = rc.badResets;
        auto pso = std::move(rc.pso);
        auto pgms = std::move(rc.pgms);
        rc = Recipe{};
        rc.resets = resets;
        rc.badResets = badResets;
        rc.pso = std::move(pso);
        rc.pgms = std::move(pgms);
    }
    const bool first = rc.learns == 0;
    if (first) {
        rc.vsRefl = v.vsReflection;
        rc.fsRefl = v.fsReflection;
        rc.memoryOffsetDword = prog.memoryOffsetDword;
        rc.vsPushOffset = v.vsPushOffset;
        rc.vsHasPush = !prog.pushConstants.empty();
        rc.elems = elems;
        rc.push.assign(dw.size(), Dw{});
        rc.firstFrame = d.frame;
        rc.fs = fs;
        rc.vsCode = d.vsCode;
        rc.psCode = d.psCode;
    }
    for (std::size_t i = 0; i < elems.size(); ++i)
        for (int k = 0; k < 4; ++k) {
            auto& x = rc.elems[i].w[k];
            LearnDw(x, words[i][k], t, first);
            if (x.varied && x.source < 0) {
                rc.capable = false;
                rc.why = "VS buffer b" + std::to_string(rc.elems[i].binding) + "e" + std::to_string(rc.elems[i].element) + " V# dword " + std::to_string(k) +
                         " varies with no RHI or user-data source";
                return;
            }
        }
    for (std::size_t k = 0; k < dw.size(); ++k) {
        LearnDw(rc.push[k], dw[k], t, first);
        if (rc.push[k].varied && rc.push[k].source < 0) {
            rc.capable = false;
            rc.why = "push dword " + std::to_string(k) + " varies with no RHI or user-data source";
            return;
        }
    }
    if (rc.fs && !LearnFs(rc, v, t, first)) {
        rc.capable = false;
        return;
    }
    // P3e: a V# (and a 64-bit value in the push block) is sourced from one place when its dwords allow it
    for (auto& el : rc.elems)
        if (CohereRun(el.w.data(), 4, HiPinOn())) ++g_s.cohered;
    for (std::size_t k = 0; k + 1 < rc.push.size();) {
        // P3f: a pointer's or address's constant half comes from the same place as its varied half (pinned)
        if ((rc.push[k].varied || rc.push[k + 1].varied) && CohereRun(&rc.push[k], 2, HiPinOn())) {
            ++g_s.cohered;
            k += 2;
        } else {
            ++k;
        }
    }
    // rhix3: the pairs above start at the first varied dword; one consumed by an unrelated varied neighbour left the next
    // address high half a constant (rhix2: "push dword 9: pm4 0x00100081 rhi 0x00100080", DISABLED). Each constant high
    // half still unpinned after a varied dword gets its own pair.
    if (HiPinOn())
        for (std::size_t k = 1; k < rc.push.size(); ++k)
            if (!rc.push[k].varied && !rc.push[k].pinned && !rc.push[k].pinnedLo16 && rc.push[k - 1].varied && AddressHighLike(rc.push[k].first, rc.push[k - 1].first)) CohereRun(&rc.push[k - 1], 2, true);
    // GX-RHI-EXACT-CONST: a V# / T# whose address never varied and that no entry of the RHI record, the user data or the
    // draw parameters held (nor memory, for a PS element) cannot be checked by a native draw: a later resource there is
    // invisible until a PM4 check (rhix2: VS "b0 e1 ... (sources const const const const)" mispredicted after the buffer
    // was reallocated; PS "guest-images b66 e0 dword 0 (constant)" after another texture). Not capable: the PM4 path draws it.
    if (ExactConstOn()) {
        const auto vNonNull = [](const std::vector<Dw>& w) { return w.size() >= 2 && (w[0].first != 0u || (w[1].first & 0xffffu) != 0u); };
        for (const auto& el : rc.elems) {
            const std::vector<Dw> w(el.w.begin(), el.w.end());
            if (UnsourcedConstant(el.w[0], vNonNull(w))) {
                rc.capable = false;
                rc.why = "VS buffer b" + std::to_string(el.binding) + "e" + std::to_string(el.element) + " V# constant with no source (exactness; APS5_RHI_EXACT_CONST=0 allows)";
                ++g_s.unsourcedRecipes;
                return;
            }
        }
        for (const auto& el : rc.fsElems) {
            if (!el.mem.empty() || el.w.size() < 2) continue;
            const auto kind = KindOf(el);
            const bool nonNull = kind == DescKind::Image ? (el.w[0].first != 0u || (el.w[1].first & 0xffu) != 0u) : kind == DescKind::Buffer ? vNonNull(el.w) : false;
            if (UnsourcedConstant(el.w[0], nonNull) && (el.alt.empty() || el.alt[0].mem.empty())) {
                rc.capable = false;
                rc.why = "PS " + FsElemName(el) + " constant with no source (exactness; APS5_RHI_EXACT_CONST=0 allows)";
                ++g_s.unsourcedRecipes;
                return;
            }
        }
    }
    ++rc.learns;
    rc.lastFrame = d.frame;
    // P3f: a varied dword with more than one source on every learn draw so far (VS V#s, push, PS table dwords)
    rc.ambiguous = false;
    for (const auto& el : rc.elems)
        for (const auto& x : el.w) rc.ambiguous = rc.ambiguous || Ambiguous(x);
    for (const auto& x : rc.push) rc.ambiguous = rc.ambiguous || Ambiguous(x);
    for (const auto& el : rc.fsElems)
        if (el.mem.empty())
            for (std::size_t k = 0; k < el.w.size(); ++k) {
                const auto& x = el.w[k];
                rc.ambiguous = rc.ambiguous || Ambiguous(x);
                // a copied dword with several positions that its run does not settle
                if (el.CopyTarget() && x.varied && x.source < 0 && el.alt[k].copy.size() > 1 && el.alt[k].pinCopy < 0) {
                    const bool chained = k > 0 && !el.alt[k - 1].copy.empty() && el.alt[k].copy.front().element == el.alt[k - 1].copy.front().element &&
                                         el.alt[k].copy.front().word == el.alt[k - 1].copy.front().word + 1;
                    rc.ambiguous = rc.ambiguous || !chained;
                }
            }
}

// P3g: the recipe a native draw of this record uses. One variant seen for the key: its recipe when ready. Several: the
// ready recipe whose PS build accepts the draw while the build of every other variant refuses it (a memory-sourced
// descriptor dword that was constant while that variant learned, i.e. the T# / S# / V# fields the variant was
// specialised for, differs). A variant that cannot refuse (not capable, disabled, no PS stage) makes it ambiguous:
// the PM4 path draws it. `t` / `r` null (Probe, before the GPU mutex): only the single-variant answer, else Ambiguous.
// Every PM4 draw of a key checks the pick against the variant it bound (selection check): a disagreement makes the
// key PM4-only (VariantSet::unsafe).
enum class PickWhy { Picked, NoneReady, Ambiguous, Refused, Unsafe, UnknownProgram };
// GX-RHI-PGM-PICK outcome of a pick among several variants (Pick::pgm): not used, picked by the program signature,
// narrowed to the variants that drew it, no variant drew it, the one that drew it is not ready
enum class PgmPick : std::uint8_t { None, Picked, Narrowed, Unknown, NotReady };
struct Pick {
    Recipe* rc = nullptr;
    PickWhy why = PickWhy::NoneReady;
    bool built = false;                             // fsWords holds rc's PS words for this draw (several variants)
    std::vector<std::vector<std::uint32_t>> fsWords;
    PgmPick pgm = PgmPick::None;
};
// `pgmSig` (GX-RHI-PGM-PICK): the packet's program signature; null when unknown (no packet registers).
Pick PickRecipe(const Aps5RhiDraw& d, const ValueTable* t, MetalRuntime* r, const std::uint64_t* pgmSig = nullptr) {
    Pick p;
    const auto it = g_variants.find(RecipeKey(d));
    if (it == g_variants.end()) return p;
    if (it->second.unsafe) {
        p.why = PickWhy::Unsafe;
        return p;
    }
    thread_local std::vector<Recipe*> known;
    known.clear();
    std::size_t ready = 0;
    for (const auto key : it->second.keys) {
        const auto rit = g_recipes.find(key);
        if (rit == g_recipes.end()) continue;
        known.push_back(&rit->second);
        if (rit->second.Ready()) ++ready;
    }
    if (ready == 0) return p;
    if (known.size() == 1) {
        p.rc = known.front();
        p.why = PickWhy::Picked;
        return p;
    }
    // GX-RHI-PGM-PICK: the variants that drew this draw's programs on the PM4 path; one of them: that one
    if (pgmSig != nullptr && PgmPickOn()) {
        std::array<std::uint8_t, kMaxVariants> has{};
        const std::size_t n = std::min(known.size(), kMaxVariants);
        for (std::size_t i = 0; i < n; ++i) has[i] = known[i]->pgms.Has(*pgmSig);
        const int byProgram = PickByProgram(std::span<const std::uint8_t>(has.data(), n));
        if (byProgram == kPgmUnknown) {
            p.why = PickWhy::UnknownProgram;
            p.pgm = PgmPick::Unknown;
            return p;
        }
        if (byProgram >= 0) {
            Recipe* rc = known[static_cast<std::size_t>(byProgram)];
            if (!rc->Ready()) {
                p.pgm = PgmPick::NotReady;
                return p;  // NoneReady: the PM4 path draws it (and teaches the recipe)
            }
            p.rc = rc;
            p.why = PickWhy::Picked;
            p.pgm = PgmPick::Picked;
            return p;
        }
        // several drew it: only those go on to the PS-build rules below
        std::size_t m = 0;
        for (std::size_t i = 0; i < n; ++i)
            if (has[i] != 0) known[m++] = known[i];
        known.resize(m);
        p.pgm = m < n ? PgmPick::Narrowed : PgmPick::None;
        if (std::none_of(known.begin(), known.end(), [](const Recipe* x) { return x->Ready(); })) return p;
    }
    p.why = PickWhy::Ambiguous;
    if (t == nullptr || r == nullptr) return p;
    thread_local std::vector<std::vector<std::vector<std::uint32_t>>> words;
    thread_local std::vector<std::uint8_t> builds;  // 0 refuses, 1 accepts, 2 cannot tell
    thread_local std::vector<std::uint8_t> strict;  // the same under P3g's rule (any memory constant that changed refuses)
    std::array<std::uint64_t, kMaxVariants> sels{};
    std::array<bool, kMaxVariants> claims{};
    words.resize(known.size());
    builds.assign(known.size(), 2);
    strict.assign(known.size(), 2);
    std::string why;
    for (std::size_t i = 0; i < known.size() && i < kMaxVariants; ++i) {
        auto& rc = *known[i];
        if (!rc.fs || !rc.capable || rc.disabled || rc.learns == 0 || rc.fsTemplate == nullptr) continue;
        bool changed = false;
        builds[i] = BuildFs(rc, *t, *r, &words[i], why, &sels[i], &changed) ? 1 : 0;
        // (a refusal for an absent source or disagreeing ambiguous candidates says nothing about the variant)
        if (builds[i] == 0 && t_fsRefusal != FsRefusal::Changed) builds[i] = 2;
        strict[i] = builds[i] == 2 ? 2 : builds[i] == 1 && !changed ? 1 : 0;
        claims[i] = builds[i] == 1 && rc.selectors.count(sels[i]) != 0;
    }
    std::array<bool, kMaxVariants> readyArr{};  // (known.size() <= kMaxVariants: RecipeForVariant)
    const std::size_t n = std::min(known.size(), kMaxVariants);
    for (std::size_t i = 0; i < n; ++i) readyArr[i] = known[i]->Ready();
    // P3g's rule first (validated: selection checks bad 0 in rhi3g-verify), on the strict builds
    int pick = PickAmong(std::span<const std::uint8_t>(strict.data(), n), std::span<const bool>(readyArr.data(), n));
    if (pick >= 0) {
        // P3h: unless another variant drew this very selector on the PM4 path
        for (std::size_t j = 0; j < n; ++j)
            if (j != static_cast<std::size_t>(pick) && claims[j]) pick = kPickAmbiguous;
        if (pick >= 0) ++g_s.pickP3g;
        else ++g_s.pickAmbTwo;
    } else if (pick == kPickAmbiguous) {
        // P3h: by selector (RhiNativeKeys.hpp PickBySelector): the one variant that drew this selector on the PM4 path
        const auto ruledOut = [&](std::size_t i, std::size_t j) {
            const Recipe& a = *known[i];
            const Recipe& b = *known[j];
            // selectors not comparable: another PS element layout, or another VS (the selector covers the PS only)
            if (b.fsElems.empty() || !SameFsLayout(a.fsElems, b.fsElems) || b.vsRefl != a.vsRefl) return false;
            if (builds[j] == 1) return sels[j] == sels[i] && !claims[j];
            return b.selectors.count(sels[i]) == 0;  // cannot build: it never drew this selector
        };
        const int bySelector = PickBySelector(std::span<const std::uint8_t>(builds.data(), n), std::span<const bool>(claims.data(), n), std::span<const bool>(readyArr.data(), n), ruledOut);
        if (bySelector >= 0) {
            pick = bySelector;
            ++g_s.pickSelector;
        } else {
            // why it stays ambiguous (counters)
            std::size_t accepts = 0, unknown = 0, claimsN = 0;
            for (std::size_t i = 0; i < n; ++i) {
                accepts += builds[i] == 1;
                unknown += builds[i] == 2;
                claimsN += claims[i];
            }
            if (claimsN == 0) ++g_s.pickAmbNoClaim;
            else if (claimsN > 1 || accepts > 1) ++g_s.pickAmbTwo;
            else if (unknown != 0) ++g_s.pickAmbUnknown;
            else ++g_s.pickAmbNotReady;
        }
    }
    if (pick == kPickAmbiguous) return p;
    if (pick < 0) {
        p.why = PickWhy::Refused;
        return p;
    }
    p.rc = known[static_cast<std::size_t>(pick)];
    p.why = PickWhy::Picked;
    p.built = true;
    p.fsWords = std::move(words[static_cast<std::size_t>(pick)]);
    return p;
}
// The picked recipe's PS words into its program template (BuildFs with out = nullptr does this for one variant).
void ApplyFsWords(Recipe& rc, const std::vector<std::vector<std::uint32_t>>& w) {
    for (std::size_t i = 0; i < rc.fsElems.size() && i < w.size(); ++i) {
        const auto& el = rc.fsElems[i];
        std::copy(w[i].begin(), w[i].end(), rc.fsTemplate->bindings[el.bindingIndex].guestDescriptor.begin() + el.first);
    }
}

// Allocation for the built binding: real mode stages in the runtime's ring (same batch); verify mode in our arena; the
// prediction check in host memory.
struct Slice {
    std::byte* cpu = nullptr;
    std::uint64_t gpuAddress = 0;
    MTL::Buffer* buffer = nullptr;
    std::uint64_t offset = 0;
};
using SliceAlloc = std::function<Slice(std::uint64_t bytes)>;
struct BuiltBinding {
    struct Set {
        Slice slice;
        std::uint32_t index = 0, bytes = 0;
        const ArgumentBufferLayout* layout = nullptr;
    };
    std::vector<Set> sets;
    std::optional<Slice> sizeTable;
    std::uint64_t sizeTableBytes = 0;
    std::vector<std::byte> push;
    std::vector<ResourceUse> uses;
    struct Access {
        std::uint64_t begin, end;
    };
    std::vector<Access> accesses;
    std::vector<std::array<std::uint32_t, 4>> elemWords;  // the V# built for each recipe element (rc.elems order)
    std::string why;
    void Reset() {  // (P3g: the native path reuses one per thread: no allocation per draw)
        sets.clear();
        sizeTable.reset();
        sizeTableBytes = 0;
        push.clear();
        uses.clear();
        accesses.clear();
        elemWords.clear();
        why.clear();
    }
};

// The push block a VS build binds: constants and RHI-sourced dwords (Build and BuildFast); false with out.why.
bool BuildPush(const Recipe& rc, const ValueTable& t, BuiltBinding& out) {
    std::array<std::uint32_t, Graphics::PipelinePushConstantBytes / 4> dw{};
    for (std::size_t k = 0; k < dw.size(); ++k)
        if (!ResolveDwChecked(rc.push[k], t, dw[k])) {
            const bool present = ResolveDw(rc.push[k], t, dw[k]);
            if (present) ++g_s.vsAmbiguousRefusals;
            out.why = "push dword " + std::to_string(k) + (present ? ": its ambiguous sources disagree in this draw" : " source " + TableName(rc.push[k].source) + " not present in this draw");
            return false;
        }
    std::size_t pushBytes = Graphics::PipelinePushConstantBytes;
    if (rc.vsRefl->pushConstantBytes) pushBytes = std::max<std::size_t>(pushBytes, *rc.vsRefl->pushConstantBytes);
    if (rc.fsRefl != nullptr && rc.fsRefl->pushConstantBytes) pushBytes = std::max<std::size_t>(pushBytes, *rc.fsRefl->pushConstantBytes);
    out.push.assign(pushBytes, std::byte{0});
    std::memcpy(out.push.data(), dw.data(), sizeof dw);
    return true;
}
// BindShaderResources' GuestBuffers path (MetalDevice.cpp), fed with the V#s the recipe sources from the RHI record.
bool Build(const Recipe& rc, const ValueTable& t, MetalRuntime& r, const SliceAlloc& alloc, BuiltBinding& out) {
    const auto& refl = *rc.vsRefl;
    for (const auto& layout : refl.argumentBuffers) {
        BuiltBinding::Set set;
        set.slice = alloc(std::max<std::uint64_t>(layout.bytes, 8));
        set.index = shaderc::MslAbi::ArgumentBufferIndex(layout.set);
        set.bytes = layout.bytes;
        set.layout = &layout;
        std::memset(set.slice.cpu, 0, std::max<std::uint64_t>(layout.bytes, 8));
        out.sets.push_back(set);
    }
    std::vector<ArgumentBufferWriter> writers;
    writers.reserve(out.sets.size());
    for (auto& set : out.sets) writers.emplace_back(*set.layout, std::span<std::byte>(set.slice.cpu, set.layout->bytes));
    // the push block: constants, RHI-sourced dwords, then the binder's alignment adjustments
    if (!BuildPush(rc, t, out)) return false;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes;
    constexpr std::uint64_t BindAlignment = 16;
    for (const auto& el : rc.elems) {
        std::array<std::uint32_t, 4> w{};
        for (int k = 0; k < 4; ++k)
            if (!ResolveDwChecked(el.w[k], t, w[k])) {
                const bool present = ResolveDw(el.w[k], t, w[k]);
                if (present) ++g_s.vsAmbiguousRefusals;
                out.why = present ? "buffer V# dword " + std::to_string(k) + ": its ambiguous sources disagree in this draw" : "buffer V# source " + TableName(el.w[k].source) + " not present in this draw";
                return false;
            }
        if (ExactConstOn() && (!ConstStillHolds(el.w[0], t) || !ConstStillHolds(el.w[1], t))) {  // GX-RHI-EXACT-CONST
            ++g_s.constMoved;
            ++g_s.vsAmbiguousRefusals;  // (NativeDraw sends the draw to PM4 as a learn draw)
            out.why = "buffer V# b" + std::to_string(el.binding) + "e" + std::to_string(el.element) + ": a constant address word's source moved";
            return false;
        }
        out.elemWords.push_back(w);
        const ShaderRecompiler::ShaderBufferResource descriptor{{w[0], w[1], w[2], w[3]}};
        if ((w[1] & 0x40000000u) != 0 || descriptor.Type() != 0u) { out.why = "unsupported V#"; return false; }
        const auto address = descriptor.Base48();
        const auto size = TrimStructuredOverhang(address, descriptor.GetSize(), descriptor.Stride(), r.Guest().MappingEnd(address));
        if (address == 0 || size == 0) {
            sizes.emplace_back(el.entryId + el.element, 0u);
            continue;
        }
        const auto base = AlignDown(address, BindAlignment);
        const auto adjustment = static_cast<std::uint8_t>(address - base);
        const auto view = GuestBufferViewBytes(size, adjustment);
        const auto ref = r.ReferenceGuest(base, std::max<std::uint64_t>(view, address + size - base));
        if (!ref) { out.why = "guest buffer not GPU mapped"; return false; }
        writers[el.setIndex].SetBuffer(el.binding, el.element, ref->gpuAddress);
        sizes.emplace_back(el.entryId + el.element, static_cast<std::uint32_t>(std::min<std::uint64_t>(view, 0xffffffffull)));
        out.uses.push_back(ResourceUse{ref->window, false, base, address + size, false});
        out.accesses.push_back({base, address + size});
        if (adjustment != 0) {
            if (!rc.vsHasPush) { out.why = "unaligned buffer in a VS without push constants (shader data)"; return false; }
            const auto position = rc.vsPushOffset + rc.memoryOffsetDword * 4u + el.element;
            if (position >= out.push.size()) { out.why = "adjustment outside the push block"; return false; }
            out.push[position] = static_cast<std::byte>(adjustment);
        }
    }
    if (refl.needsBufferSizeBuffer) {
        std::uint32_t count = 1;
        for (const auto& [index, bytes] : sizes) count = std::max(count, index + 1);
        out.sizeTable = alloc(count * 4ull);
        out.sizeTableBytes = count * 4ull;
        std::memset(out.sizeTable->cpu, 0, count * 4ull);
        for (const auto& [index, bytes] : sizes) std::memcpy(out.sizeTable->cpu + index * 4ull, &bytes, 4);
        bool bound = false;
        for (std::size_t i = 0; i < out.sets.size(); ++i) {
            bool has = false;
            for (const auto& e : out.sets[i].layout->entries) has = has || e.kind == ArgumentKind::BufferSizes;
            if (!has) continue;
            writers[i].SetBufferSizeTable(out.sizeTable->gpuAddress);
            bound = true;
        }
        if (!bound) { out.why = "no set declares the buffer-size member"; return false; }
    }
    try {
        for (auto& w : writers) {
            w.FillUnset(r.ArgumentPlaceholders());
            w.RequireComplete();
        }
    } catch (const std::exception& e) {
        out.why = e.what();
        return false;
    }
    return true;
}

// GX-RHI-FAST-BIND (APS5_RHI_FAST_BIND=0: Build): the native draw's VS binding, the same bytes as Build. Build constructs an
// ArgumentBufferWriter per set, writes the elements, then FillUnset / RequireComplete walk every entry of the layout,
// and each V# is translated (TrimStructuredOverhang: a mapping lookup; ReferenceGuest: a window walk) on every draw
// (prof30: vs-build 1.8 us of a native base draw). Here each set starts as a copy of its template (FillUnset over an
// empty writer, made once per recipe: every element its placeholder, which is what Build leaves in a null element), the
// recipe's elements overwrite their own slots, the size-table pointer its member. A V#'s translation is reused while
// its words, the batch serial and the mapping generation are those of the translation and its window lives (the PM4
// bind's GX-BIND-CACHE CachedBuffer rule: same window, offset, gpuAddress and trimmed size).
bool BuildFast(Recipe& rc, const ValueTable& t, MetalRuntime& r, BuiltBinding& out) {
    const auto& refl = *rc.vsRefl;
    auto& f = rc.fast;
    if (!f.tried) {
        f.tried = true;
        try {
            for (const auto& layout : refl.argumentBuffers) {
                std::vector<std::byte> bytes(std::max<std::uint64_t>(layout.bytes, 8), std::byte{0});
                ArgumentBufferWriter w(layout, std::span<std::byte>(bytes.data(), layout.bytes));
                w.FillUnset(r.ArgumentPlaceholders());
                w.RequireComplete();
                f.templates.push_back(std::move(bytes));
                std::uint32_t slot = UINT32_MAX;
                for (const auto& e : layout.entries)
                    if (e.kind == ArgumentKind::BufferSizes) { slot = e.id * 8u; break; }
                f.sizeSlot.push_back(slot);
            }
            for (const auto& el : rc.elems) {
                const auto& layout = refl.argumentBuffers.at(el.setIndex);
                const ArgumentEntry* entry = layout.Find(el.binding);
                if (entry == nullptr || entry->kind != ArgumentKind::Buffer || el.element >= entry->count || (entry->id + el.element + 1) * 8u > layout.bytes) throw std::runtime_error("layout");
                f.elemOffset.push_back((entry->id + el.element) * 8u);
            }
            f.refs.assign(rc.elems.size(), FastVs::Ref{});
            f.ok = true;
        } catch (const std::exception&) {
            f.ok = false;
        }
    }
    if (!f.ok) {
        const SliceAlloc ring = [&](std::uint64_t n) {
            const auto st = r.Stage(n);
            return Slice{st.cpu, st.gpuAddress, st.buffer, st.offset};
        };
        return Build(rc, t, r, ring, out);
    }
    ++g_s.fastBinds;
    if (!BuildPush(rc, t, out)) return false;
    for (std::size_t i = 0; i < refl.argumentBuffers.size(); ++i) {
        const auto& layout = refl.argumentBuffers[i];
        const auto& bytes = f.templates[i];
        const auto st = r.Stage(bytes.size());
        std::memcpy(st.cpu, bytes.data(), bytes.size());
        BuiltBinding::Set set;
        set.slice = Slice{st.cpu, st.gpuAddress, st.buffer, st.offset};
        set.index = shaderc::MslAbi::ArgumentBufferIndex(layout.set);
        set.bytes = layout.bytes;
        set.layout = &layout;
        out.sets.push_back(set);
    }
    thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes;
    sizes.clear();
    constexpr std::uint64_t BindAlignment = 16;
    for (std::size_t i = 0; i < rc.elems.size(); ++i) {
        const auto& el = rc.elems[i];
        std::array<std::uint32_t, 4> w{};
        for (int k = 0; k < 4; ++k)
            if (!ResolveDwChecked(el.w[k], t, w[k])) {
                const bool present = ResolveDw(el.w[k], t, w[k]);
                if (present) ++g_s.vsAmbiguousRefusals;
                out.why = present ? "buffer V# dword " + std::to_string(k) + ": its ambiguous sources disagree in this draw" : "buffer V# source " + TableName(el.w[k].source) + " not present in this draw";
                return false;
            }
        if (ExactConstOn() && (!ConstStillHolds(el.w[0], t) || !ConstStillHolds(el.w[1], t))) {  // GX-RHI-EXACT-CONST
            ++g_s.constMoved;
            ++g_s.vsAmbiguousRefusals;  // (NativeDraw sends the draw to PM4 as a learn draw)
            out.why = "buffer V# b" + std::to_string(el.binding) + "e" + std::to_string(el.element) + ": a constant address word's source moved";
            return false;
        }
        out.elemWords.push_back(w);
        const ShaderRecompiler::ShaderBufferResource descriptor{{w[0], w[1], w[2], w[3]}};
        if ((w[1] & 0x40000000u) != 0 || descriptor.Type() != 0u) { out.why = "unsupported V#"; return false; }
        const auto address = descriptor.Base48();
        auto& memo = f.refs[i];
        const bool hit = memo.valid && memo.words == w && r.BatchOpen() && memo.serial == r.OpenSerial() && memo.mapGeneration == r.Guest().Generation() && r.Guest().Window(memo.ref.window) != nullptr;
        const auto size = hit ? memo.size : TrimStructuredOverhang(address, descriptor.GetSize(), descriptor.Stride(), r.Guest().MappingEnd(address));
        if (address == 0 || size == 0) {
            sizes.emplace_back(el.entryId + el.element, 0u);
            continue;  // the template's placeholder
        }
        const auto base = AlignDown(address, BindAlignment);
        const auto adjustment = static_cast<std::uint8_t>(address - base);
        const auto view = GuestBufferViewBytes(size, adjustment);
        std::optional<GuestReference> ref;
        if (hit) {
            ref = memo.ref;
            ++g_s.fastBindRefReused;
        } else {
            ref = r.ReferenceGuest(base, std::max<std::uint64_t>(view, address + size - base));
            ++g_s.fastBindRefs;
            if (ref && r.BatchOpen()) memo = FastVs::Ref{w, r.OpenSerial(), r.Guest().Generation(), *ref, size, ref->gpuAddress != 0};
        }
        if (!ref) { out.why = "guest buffer not GPU mapped"; return false; }
        if (ref->gpuAddress == 0) { out.why = "guest buffer window not wrapped"; return false; }  // (Build: SetBuffer throws)
        std::memcpy(out.sets[el.setIndex].slice.cpu + f.elemOffset[i], &ref->gpuAddress, 8);
        sizes.emplace_back(el.entryId + el.element, static_cast<std::uint32_t>(std::min<std::uint64_t>(view, 0xffffffffull)));
        out.uses.push_back(ResourceUse{ref->window, false, base, address + size, false});
        out.accesses.push_back({base, address + size});
        if (adjustment != 0) {
            if (!rc.vsHasPush) { out.why = "unaligned buffer in a VS without push constants (shader data)"; return false; }
            const auto position = rc.vsPushOffset + rc.memoryOffsetDword * 4u + el.element;
            if (position >= out.push.size()) { out.why = "adjustment outside the push block"; return false; }
            out.push[position] = static_cast<std::byte>(adjustment);
        }
    }
    if (refl.needsBufferSizeBuffer) {
        std::uint32_t count = 1;
        for (const auto& [index, bytes] : sizes) count = std::max(count, index + 1);
        const auto st = r.Stage(count * 4ull);
        out.sizeTable = Slice{st.cpu, st.gpuAddress, st.buffer, st.offset};
        out.sizeTableBytes = count * 4ull;
        std::memset(out.sizeTable->cpu, 0, count * 4ull);
        for (const auto& [index, bytes] : sizes) std::memcpy(out.sizeTable->cpu + index * 4ull, &bytes, 4);
        bool bound = false;
        for (std::size_t i = 0; i < out.sets.size(); ++i) {
            if (f.sizeSlot[i] == UINT32_MAX) continue;
            if (out.sizeTable->gpuAddress == 0) { out.why = "null buffer-size table"; return false; }
            std::memcpy(out.sets[i].slice.cpu + f.sizeSlot[i], &out.sizeTable->gpuAddress, 8);
            bound = true;
        }
        if (!bound) { out.why = "no set declares the buffer-size member"; return false; }
    }
    return true;
}

// APS5_RHI_FAST_BIND_VERIFY: BuildFast's binding against Build's for the same draw: every argument-buffer byte except the
// buffer-size member (another staging slice) and the V# slots of elements whose words are equal (a reused translation
// may name an older window over the same bytes: the PM4 CachedBuffer rule, CompareBinding's "rebuilt"), the size
// table's contents, the push block, the V# words, the ranges of uses and accesses. Empty when identical.
std::string CompareBuilt(const BuiltBinding& fast, const BuiltBinding& slow, const Recipe& rc) {
    const auto& f = rc.fast;
    if (fast.sets.size() != slow.sets.size()) return "set count";
    if (fast.elemWords != slow.elemWords) return "V# words";
    for (std::size_t i = 0; i < fast.sets.size(); ++i) {
        const auto bytes = fast.sets[i].bytes;
        if (bytes != slow.sets[i].bytes) return "set bytes";
        for (std::uint32_t o = 0; o + 8 <= bytes; o += 8) {
            if (i < f.sizeSlot.size() && o == f.sizeSlot[i]) continue;
            bool element = false;
            for (std::size_t k = 0; k < rc.elems.size() && k < f.elemOffset.size() && !element; ++k) element = rc.elems[k].setIndex == i && f.elemOffset[k] == o;
            if (element) {
                std::uint64_t a = 0, b = 0;
                std::memcpy(&a, fast.sets[i].slice.cpu + o, 8);
                std::memcpy(&b, slow.sets[i].slice.cpu + o, 8);
                if ((a == 0) != (b == 0)) return "set " + std::to_string(i) + " element slot +0x" + std::to_string(o) + " null in one";
                continue;
            }
            if (std::memcmp(fast.sets[i].slice.cpu + o, slow.sets[i].slice.cpu + o, 8) != 0) return "set " + std::to_string(i) + " +0x" + std::to_string(o);
        }
    }
    if (fast.sizeTable.has_value() != slow.sizeTable.has_value() || fast.sizeTableBytes != slow.sizeTableBytes) return "size table presence";
    if (fast.sizeTable && std::memcmp(fast.sizeTable->cpu, slow.sizeTable->cpu, fast.sizeTableBytes) != 0) return "size table contents";
    if (fast.push != slow.push) return "push block";
    if (fast.uses.size() != slow.uses.size() || fast.accesses.size() != slow.accesses.size()) return "uses / accesses";
    for (std::size_t i = 0; i < fast.uses.size(); ++i) {
        const auto& a = fast.uses[i];
        const auto& b = slow.uses[i];
        if (a.begin != b.begin || a.end != b.end || a.write != b.write) return "use " + std::to_string(i);
    }
    for (std::size_t i = 0; i < fast.accesses.size(); ++i)
        if (fast.accesses[i].begin != slow.accesses[i].begin || fast.accesses[i].end != slow.accesses[i].end) return "access " + std::to_string(i);
    return {};
}
// Compares the built binding with what the PM4 path bound for the same draw (argument buffers minus the size-table
// pointer, the size table, the final push block). Empty when identical.
// P3d: a guest-buffer element is compared by its V# (the PM4 draw's descriptor words for that element against the V# the
// recipe built), not by the 8-byte GPU address in the argument buffer. That address is rebuilt on every bind: the PM4
// path may replay a GX-BIND-CACHE memo of an older window over the same guest bytes (a window grown or re-created since
// then keeps its old wrap alive until the batch completes), or a staged copy. Same V#, other address = same binding
// ("rebuilt" counter); a different V# is a real mismatch. (rhi3c-1 disabled recipe anyps5_miss_258c4203a76ce42a on
// "set 0 +0x0: pm4 0x1001790b000 rhi 0x10058f24000": two windows, see rhi-p0-p2.md section 9.)
std::string CompareBinding(const BuiltBinding& b, const Recipe& rc, const Pm4DrawView& v, std::uint64_t* rebuilt) {
    if (b.sets.size() != v.vsSets.size()) return "set count " + std::to_string(b.sets.size()) + " vs " + std::to_string(v.vsSets.size());
    // the PM4 draw's V# words per element, in the recipe's element order
    std::vector<BufElem> pm4Elems;
    std::vector<std::array<std::uint32_t, 4>> pm4Words;
    std::string collectWhy;
    const bool havePm4Words = v.vsProgram != nullptr && v.vsReflection != nullptr && CollectElems(*v.vsProgram, *v.vsReflection, pm4Elems, pm4Words, collectWhy) &&
                              pm4Elems.size() == rc.elems.size() && b.elemWords.size() == rc.elems.size();
    const auto elementAt = [&](std::size_t set, std::uint32_t slot) -> int {
        for (std::size_t k = 0; k < rc.elems.size(); ++k)
            if (rc.elems[k].setIndex == set && rc.elems[k].entryId + rc.elems[k].element == slot) return static_cast<int>(k);
        return -1;
    };
    for (std::size_t i = 0; i < b.sets.size(); ++i) {
        const auto* pm4 = static_cast<const std::byte*>(v.vsSets[i].buffer->contents()) + v.vsSets[i].offset;
        const auto& set = b.sets[i];
        if (set.bytes != v.vsSets[i].bytes) return "set " + std::to_string(i) + " bytes";
        std::vector<bool> skip(set.bytes / 8 + 1, false);
        for (const auto& e : set.layout->entries)
            if (e.kind == ArgumentKind::BufferSizes && e.byteOffset / 8 < skip.size()) skip[e.byteOffset / 8] = true;
        for (std::uint32_t o = 0; o + 8 <= set.bytes; o += 8) {
            if (skip[o / 8]) continue;
            if (std::memcmp(pm4 + o, set.slice.cpu + o, 8) != 0) {
                std::uint64_t a, c;
                std::memcpy(&a, pm4 + o, 8);
                std::memcpy(&c, set.slice.cpu + o, 8);
                const int k = havePm4Words ? elementAt(i, o / 8) : -1;
                if (k >= 0 && pm4Words[k] == b.elemWords[k]) {  // same guest buffer through another window / copy
                    if (rebuilt != nullptr) ++*rebuilt;
                    continue;
                }
                char t[480];
                if (k >= 0) {
                    // (rhix: where each built dword came from, for the next boot to act on)
                    std::string src;
                    for (int q = 0; q < 4; ++q) {
                        const auto& dw = rc.elems[k].w[q];
                        src += q ? " " : "";
                        src += dw.varied ? TableName(dw.source) + (dw.cands.size() > 1 ? "+" + std::to_string(dw.cands.size() - 1) : "") : dw.pinned ? "pin " + TableName(dw.source) : dw.pinnedLo16 ? "lo16 " + TableName(dw.source) : "const";
                    }
                    std::snprintf(t, sizeof t, "set %zu +0x%x (b%u e%u): pm4 0x%llx rhi 0x%llx, V# pm4 %08x %08x %08x %08x rhi %08x %08x %08x %08x (sources %s)", i, o, rc.elems[k].binding,
                                  rc.elems[k].element, (unsigned long long)a, (unsigned long long)c, pm4Words[k][0], pm4Words[k][1], pm4Words[k][2], pm4Words[k][3],
                                  b.elemWords[k][0], b.elemWords[k][1], b.elemWords[k][2], b.elemWords[k][3], src.c_str());
                }
                else
                    std::snprintf(t, sizeof t, "set %zu +0x%x: pm4 0x%llx rhi 0x%llx%s", i, o, (unsigned long long)a, (unsigned long long)c,
                                  havePm4Words ? " (not a guest-buffer element)" : " (no PM4 V# words)");
                return t;
            }
        }
    }
    if (b.sizeTable.has_value() != (v.sizeTable != nullptr && v.sizeTableBytes != 0)) return "size table presence";
    if (b.sizeTable) {
        const auto* pm4 = static_cast<const std::byte*>(v.sizeTable->contents()) + v.sizeTableOffset;
        if (b.sizeTableBytes != v.sizeTableBytes || std::memcmp(pm4, b.sizeTable->cpu, b.sizeTableBytes) != 0) return "size table contents";
    }
    if (b.push.size() != v.pushBytes) return "push size " + std::to_string(b.push.size()) + " vs " + std::to_string(v.pushBytes);
    for (std::size_t k = 0; k + 4 <= b.push.size(); k += 4)
        if (std::memcmp(b.push.data() + k, v.push + k, 4) != 0) {
            std::uint32_t a, c;
            std::memcpy(&a, v.push + k, 4);
            std::memcpy(&c, b.push.data() + k, 4);
            char t[120];
            std::snprintf(t, sizeof t, "push dword %zu: pm4 0x%08x rhi 0x%08x", k / 4, a, c);
            return t;
        }
    return {};
}

// ---- pass contexts: what a native draw reuses from the PM4 draws of the same (pass, PSO, state) ----
// P3c keyed them by (RHI pass sequence number, PSO, state-command count): new every frame and every state command, so
// the first draw of each PSO in each pass instance (and every draw after a SetStencilRef / SetViewport) fell back to
// PM4 ("no-ctx", ~520 of ~850 depth-only draws per frame). P3d keys them by values that are stable across frames:
// the RHI pass signature (render-target objects, slices, mips, load/store actions), the recipe key (PSO + stream
// strides) and the hash of the fixed-function state VALUES. A context learned in frame N serves the same pass in
// frame N+1; its targets are re-provisioned once per batch (the P3b hook).
// Self-validation: every PM4 draw that finds an existing context compares the PM4 path's pipeline, fixed-function
// state, target attachments and vertex-buffer map with it. A difference relearns the context and counts as a context
// mismatch; a key that changed twice is "unstable" and never drawn natively again. In APS5_RHI_NATIVE=1 the probe
// routes every 64th native candidate of a context through PM4 for this check (and the recipe's prediction check).
struct CtxKey {
    std::uint64_t passSig, recipe, state;
    bool operator==(const CtxKey&) const = default;
};
// P3e: `state` is the CP's fixed-function register key (RhiNativeKeys.hpp FfRegKey) and the RHI primitive type: the
// inputs the PM4 decode derives the fixed-function state from, read from the packet's register file. The RHI state
// hash (stateEpoch) stays in the record for the APS5_RHI_NATIVE_CTXLOG diagnostic only.
struct CtxKeyHash {
    std::size_t operator()(const CtxKey& k) const {
        std::uint64_t x = k.passSig * 0x9e3779b97f4a7c15ull ^ k.recipe * 0xbf58476d1ce4e5b9ull ^ k.state;
        x ^= x >> 31;
        return static_cast<std::size_t>(x * 0x94d049bb133111ebull);
    }
};
struct PipeCtx {
    std::uint64_t serial = 0, provEpoch = 0;           // batch and pass instance the handles / textures were provisioned for
    MTL::RenderPipelineState* pipeline = nullptr;      // null: not usable (no plain stream binding)
    const ShaderReflection* vsRefl = nullptr;          // the VS variant the pipeline was built from (must match the recipe)
    const ShaderReflection* fsRefl = nullptr;          // P3e: and the PS variant
    DrawPlan plan;
    Mtl::PrimitiveType primitive = Mtl::PrimitiveTypeTriangle;
    std::uint64_t ffSig = 0, targetSig = 0;            // fixed-function state / target attachments of the learn draw
    FfFields ffFields;                                 // the same state field by field (P3e: change logs name the field)
    FfRegs regs;                                       // the CP registers the context was learned under
    std::uint64_t rhiState = 0;                        // the RHI state hash of the learn draw (logs)
    std::uint32_t okStreak = 0;                        // checks that agreed since the last change
    RenderTargetPlan cont;  // the pass's target plan without clears and metadata expands (a continuation of the pass)
    std::array<std::uint64_t, 10> handles{};
    std::array<MTL::Texture*, 10> textures{};
    std::array<std::optional<HostTargetSurface>, 10> surfaces{};  // to re-provision the targets in a later batch
    std::array<bool, 10> storesTo{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> vbMap;  // Metal vertex buffer slot -> RHI stream
    std::vector<VbSlot> vbSlots;  // GX-RHI-VB-CANDS: per Metal slot, the candidate streams and offsets (replaces vbMap)
    std::uint32_t changes = 0;                                    // learn draws that disagreed with the stored context
    bool unstable = false;                                        // changed twice: the key does not determine the state
                                                                  // (P3e: re-armed after kRearmStreak agreeing checks)
    std::uint32_t probes = 0;                                     // native candidates seen (sparse self-check)
    std::uint32_t agreed = 0;                                     // P3i: full checks in a row that agreed
    std::uint32_t obsChecks = 0;                                  // P3i: PM4 draws on the fast refresh (every 64th: full check)
    std::uint64_t used = 0;                                       // LRU stamp
    // P3f: a mesh-path context (the pipeline is a mesh pipeline; the grid follows from the record and this plan)
    bool mesh = false;
    MeshPlanConfig meshConfig;
    std::array<std::uint32_t, 3> meshWorkgroup{};
    std::uint64_t meshGridLimit = 0;  // maxTotalThreadgroupsPerMeshGrid of the pipeline (one chunk only)
    // rhix3 GX-RHI-NATIVE-FIRST: the pass-first PM4 draws of this context: without any clear, expand or depth / stencil
    // load clear in a row (firstClean; one with a clear starts over), the RHI frame of the first of them, and the native
    // first-draw candidates seen (every kFirstCheckEvery-th goes to PM4 as an observation)
    std::uint32_t firstClean = 0, firstProbes = 0;
    std::uint64_t firstCleanFrame = 0, lastCleanFrame = 0;
};
std::unordered_map<CtxKey, PipeCtx, CtxKeyHash> g_ctx;
std::uint64_t g_ctxStamp = 0;
constexpr std::size_t kMaxContexts = 4096;
std::uint64_t g_ctxMismatchLogs = 0;

constexpr std::uint32_t kRearmStreak = 128;

// P3g: plus the vertex-stream address order (StreamOrderSig: the PM4 vertex layout and the pipeline's vertex descriptor
// follow it) and the variant pair (VariantId: the pipeline is built from it). Both are functions of what the native draw
// knows (the record; the picked recipe's variant).
CtxKey ContextKey(const Aps5RhiDraw& d, const FfRegs& ff, std::uint64_t variant) {
    Sig state;
    state << ff.key << d.prim << StreamOrderSig(d) << variant;
    return CtxKey{d.passSig, RecipeKey(d), state.h};
}
PipeCtx* FindContext(const Aps5RhiDraw& d, const FfRegs& ff, std::uint64_t variant) {
    if (!ff.valid) return nullptr;
    auto it = g_ctx.find(ContextKey(d, ff, variant));
    if (it == g_ctx.end()) return nullptr;
    it->second.used = ++g_ctxStamp;
    return &it->second;
}

bool CtxLogOn() {
    static const bool on = [] {
        const char* v = std::getenv("APS5_RHI_NATIVE_CTXLOG");
        return v != nullptr && *v != 0 && std::strcmp(v, "0") != 0;
    }();
    return on;
}
// APS5_RHI_NATIVE_CTXLOG=1 (diagnostic): which CP registers differ between draws that the P3d key (RHI pass signature,
// PSO + strides, RHI state-value hash) put into ONE context. Each differing register here is state the RHI-side key
// misses (the reason for the P3d "unstable" fallbacks); the 10 s line counts them by register.
struct RhiKeyDiag {
    FfRegs regs;
    std::uint32_t passFirst = 0;
};
std::unordered_map<CtxKey, RhiKeyDiag, CtxKeyHash> g_rhiKeyDiag;
std::array<std::uint64_t, kFfRegCount> g_rhiKeySplitRegs{};
std::uint64_t g_rhiKeyDiagLogs = 0;
void DiagRhiKey(const Aps5RhiDraw& d, const FfRegs& ff) {
    if (!ff.valid) return;
    if (g_rhiKeyDiag.size() > 16384) g_rhiKeyDiag.clear();
    auto [it, inserted] = g_rhiKeyDiag.try_emplace(CtxKey{d.passSig, RecipeKey(d), d.stateEpoch});
    if (!inserted && it->second.regs.key != ff.key) {
        std::uint64_t mask = 0;
        const std::string diff = DiffFfRegs(it->second.regs, ff, &mask);
        for (std::size_t i = 0; i < kFfRegCount && i < 64; ++i)
            if ((mask >> i) & 1u) ++g_rhiKeySplitRegs[i];
        ++g_s.rhiKeySplits;
        if (g_rhiKeyDiagLogs++ < 64)
            std::fprintf(stderr, "[rhi-native-ctxlog] P3d key pso 0x%llx pass sig %016llx rhi state %016llx: pass first %u -> %u, CP registers %s\n", (unsigned long long)d.pso,
                         (unsigned long long)d.passSig, (unsigned long long)d.stateEpoch, it->second.passFirst, d.passFirst, diff.empty() ? "(used set differs only)" : diff.c_str());
    }
    it->second.regs = ff;
    it->second.passFirst = d.passFirst;
}

// Pass instances the PM4 path has drawn into (RhiNativeKeys.hpp OpenedPasses).
OpenedPasses g_opened;

// The targets provisioned for the open batch AND the open pass instance (g_passEpoch: bumped when a PM4 draw opens a new
// pass instance, so handles never carry over from an earlier pass over the same targets, e.g. across a clear or a
// dispatch writing them), shared by every context with the same attachments and stores (the contexts of one pass
// differ by PSO / state only): one ProvisionTargets per pass and batch instead of one per context.
std::uint64_t g_passEpoch = 0;
struct Provisioned {
    std::uint64_t serial = 0, epoch = 0;
    std::array<std::uint64_t, 10> handles{};
    std::array<MTL::Texture*, 10> textures{};
};
std::unordered_map<std::uint64_t, Provisioned> g_provisioned;
std::uint64_t ProvisionKey(std::uint64_t targetSig, const std::array<bool, 10>& storesTo) {
    std::uint64_t bits = 0;
    for (std::size_t i = 0; i < storesTo.size(); ++i) bits |= std::uint64_t(storesTo[i]) << i;
    return targetSig ^ (bits + 1) * 0x9e3779b97f4a7c15ull;
}
void NoteProvisioned(std::uint64_t key, std::uint64_t serial, const std::array<std::uint64_t, 10>& handles, const std::array<MTL::Texture*, 10>& textures) {
    if (g_provisioned.size() > 512) g_provisioned.clear();
    g_provisioned[key] = Provisioned{serial, g_passEpoch, handles, textures};
}

// Learns the context of this PM4 draw, or checks it against the one learned before (and refreshes its handles).
// P3i: `tsig` is TargetSig(*v.targetPlan) (computed once by the caller). `fast` (APS5_RHI_NATIVE=1, a settled recipe, not
// a self-check packet): a context that agreed on its last kFastAfter full checks, is stable and is not a mesh context
// only has its per-batch handles refreshed when the pipeline, variants and attachments are the stored ones; every 64th
// such draw runs the full check (fixed-function fields, stream map) as before.
constexpr std::uint32_t kFastAfter = 32;
// GX-RHI-CTX-SURFACES: the surfaces a native draw re-provisions its targets from in a later batch (c->surfaces) are not
// in TargetSig (tile mode, pipe/bank xor, Vulkan format of the guest surface): a context whose attachments kept their
// address, format and extent but not their surface would provision another host texture than the PM4 path. Compared
// by TextureKey (10 slots, no copies) on every check, fast or full; a difference is a target change. storesTo needs no
// check: with the pipeline (colour write masks) and the fixed-function state (depth / stencil writes) equal it differs
// only by a pending clear, which makes the stored one a superset (a conservative dirty mark, never a lost store).
bool SameSurfaceKeys(const std::array<std::optional<HostTargetSurface>, 10>& a, const std::array<std::optional<HostTargetSurface>, 10>& b) {
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].has_value() != b[i].has_value()) return false;
        if (a[i] && (a[i]->kind != b[i]->kind || !(a[i]->key == b[i]->key))) return false;
    }
    return true;
}
// GX-RHI-VB-CANDS: a stream map for the change log ("slot 16: s0 s2+4 | slot 17: s3; streams [va/stride ..]")
std::string StreamMapText(const std::vector<VbSlot>& slots, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& map, const Aps5RhiDraw& d) {
    std::string out;
    char t[64];
    if (VbCandsOn()) {
        for (const auto& s : slots) {
            std::snprintf(t, sizeof t, "%sslot %u:", out.empty() ? "" : " | ", s.slot);
            out += t;
            for (std::size_t j = 0; j < s.delta.size(); ++j) {
                if (s.delta[j] < 0) continue;
                std::snprintf(t, sizeof t, s.delta[j] ? " s%zu+%d" : " s%zu", j, s.delta[j]);
                out += t;
            }
        }
    } else {
        for (const auto& [slot, j] : map) {
            std::snprintf(t, sizeof t, "%sslot %u: s%u", out.empty() ? "" : " | ", slot, j);
            out += t;
        }
    }
    out += "; streams [";
    for (std::uint32_t j = 0; j < d.nStreams && j < APS5_RHI_MAX_STREAMS; ++j) {
        std::snprintf(t, sizeof t, "%s%llx/%u", j ? " " : "", (unsigned long long)d.streams[j].va, d.streams[j].stride);
        out += t;
    }
    return out + "]";
}
// GX-RHI-NATIVE-FIRST (APS5_RHI_NATIVE_FIRST=0: off): the first draw of an RHI pass went to PM4 because the PM4 path
// provisions the targets with their clears and metadata expands (rhix2: first-of-pass 3059 per 10 s). A pass whose first
// draws, under this context (pass signature: render targets and load actions; PSO; registers), never had a clear or an
// expand on kFirstCleanMin PM4 observations and whose record does not clear depth begins like a continuation: the native
// draw opens the pass instance itself (OpenedPasses, a new provisioning epoch) and provisions its continuation plan.
constexpr std::uint32_t kFirstCleanMin = 8;
bool FirstClean(const Pm4DrawView& v) {
    if (v.depthClear || v.stencilClear || v.targetPlan == nullptr || !v.targetPlan->expand.empty()) return false;
    for (const auto& a : v.targetPlan->colors)
        if (a && a->clear) return false;
    return !(v.targetPlan->depth && v.targetPlan->depth->clear) && !(v.targetPlan->stencil && v.targetPlan->stencil->clear);
}
// (review) the observations must span two RHI frames, and one in kFirstCheckEvery candidates stays a PM4 observation: the
// PM4 decode takes a clear from the guest's HTILE / CMASK state, which the RHI record does not carry, so a pass that starts
// cleared now and then is caught within kFirstCheckEvery first draws and goes back to PM4 until it is clean kFirstCleanMin
// times in a row again
constexpr std::uint32_t kFirstCheckEvery = 8;
bool NativeFirstAllowed(const PipeCtx& c, const Aps5RhiDraw& d) {
    return NativeFirstOn() && c.firstClean >= kFirstCleanMin && c.lastCleanFrame != c.firstCleanFrame && !d.depthClear;
}
void LearnContext(const Pm4DrawView& v, const Aps5RhiDraw& d, const FfRegs& regs, std::uint64_t tsig, bool fast) {
    if (v.targetPlan == nullptr || v.surfaces == nullptr) return;
    Stats& s = g_s;
    if (!regs.valid) {  // the packet loop did not hand over the registers: no key
        ++s.ctxNoRegs;
        return;
    }
    const std::uint64_t variant = VariantId(v.vsReflection, v.fsReflection);
    if (fast) {
        PipeCtx* c = FindContext(d, regs, variant);
        if (c != nullptr && c->pipeline != nullptr && !c->mesh && !c->unstable && c->agreed >= kFastAfter && (++c->obsChecks & 63u) != 0 && c->pipeline == v.pipeline &&
            c->vsRefl == v.vsReflection && c->fsRefl == v.fsReflection && c->targetSig == tsig && (!SurfKeyOn() || SameSurfaceKeys(c->surfaces, *v.surfaces))) {
            ++s.ctxFast;
            c->serial = v.runtime->OpenSerial();
            c->provEpoch = g_passEpoch;
            c->handles = v.handles;
            c->textures = v.textures;
            NoteProvisioned(ProvisionKey(tsig, v.storesTo), c->serial, c->handles, c->textures);
            return;
        }
    }
    ++s.ctxFull;
    const FfFields fields = FixedFunctionFields(*v.plan, v.command->primitive);
    const std::uint64_t ff = FixedFunctionSig(fields);
    thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> vbMap;
    thread_local std::vector<VbSlot> vbSlots;
    vbMap.clear();
    vbSlots.clear();
    bool plainStreams = true;
    if (VbCandsOn()) {
        for (const auto& vb : v.vertexBuffers) {
            vbSlots.push_back(VbCandidates(d, vb.slot, vb.guestAddress));
            if (!vbSlots.back().any()) {  // no stream base at or within one stride below it: not placeable
                plainStreams = false;
                break;
            }
        }
    } else {
        for (const auto& vb : v.vertexBuffers) {
            std::uint32_t j = 0;
            while (j < d.nStreams && d.streams[j].va != vb.guestAddress) ++j;
            if (j >= d.nStreams) {  // not a plain stream base: the native draw cannot place this binding
                plainStreams = false;
                break;
            }
            vbMap.emplace_back(vb.slot, j);
        }
    }
    // the stored stream map against this draw's (GX-RHI-VB-CANDS: keeps the candidates both agree on)
    const auto sameStreams = [&](PipeCtx& c) {
        if (!plainStreams) return false;
        if (!VbCandsOn()) return c.vbMap == vbMap;
        bool refined = false;
        if (!IntersectVbSlots(c.vbSlots, vbSlots, &refined)) return false;
        if (refined) ++g_s.vbRefined;
        return true;
    };
    PipeCtx* c = FindContext(d, regs, variant);
    if (c != nullptr && c->pipeline != nullptr) {
        const char* what = nullptr;
        int whatIndex = 0;
        if (c->pipeline != v.pipeline) what = "pipeline", whatIndex = 0;
        else if (c->vsRefl != v.vsReflection) what = "vs variant", whatIndex = 1;
        else if (c->ffSig != ff) what = "fixed-function state", whatIndex = 2;
        else if (c->targetSig != tsig) what = "target attachments", whatIndex = 3;
        else if (SurfKeyOn() && !SameSurfaceKeys(c->surfaces, *v.surfaces)) what = "target surfaces", whatIndex = 3, ++s.ctxSurfBad;
        else if (!sameStreams(*c)) what = "vertex stream map", whatIndex = 4;
        else if (c->fsRefl != v.fsReflection) what = "ps variant", whatIndex = 5;
        else if (c->mesh && (c->meshConfig.inputPrimitive != v.meshInputPrimitive || c->meshConfig.primitivesPerGroup != v.meshPrimitivesPerGroup || c->meshWorkgroup != v.meshWorkgroup))
            what = "pipeline", whatIndex = 0;  // (P3f: the mesh plan)
        if (what == nullptr && c->mesh) {
            // P3f: the grid the native draw would compute for this draw's record (index count, instances) is the PM4 one
            const auto grid = MeshGroups(c->meshConfig, d);
            if (grid.groups != v.meshGroups || grid.instances != v.meshInstances) {
                ++s.meshGridBad;
                c->unstable = true;
                c->okStreak = 0;
            } else {
                ++s.meshGridOk;
            }
        }
        if (what == nullptr) {  // agrees: refresh what is per batch
            ++s.ctxCheckOk;
            ++c->agreed;
            if (c->unstable && ++c->okStreak >= kRearmStreak) {  // a one-off transition, not a key that misses state
                c->unstable = false;
                c->changes = 0;
                ++s.ctxRearmed;
            }
            c->serial = v.runtime->OpenSerial();
            c->provEpoch = g_passEpoch;
            c->handles = v.handles;
            c->textures = v.textures;
            NoteProvisioned(ProvisionKey(tsig, v.storesTo), c->serial, c->handles, c->textures);
            return;
        }
        ++s.ctxCheckBad;
        ++s.ctxBadWhat[whatIndex];
        c->okStreak = 0;
        c->agreed = 0;
        if (++c->changes >= 2) c->unstable = true;
        if (g_ctxMismatchLogs++ < 40) {
            // P3e: what changed, field by field; the CP registers of the key are equal by construction, so a register
            // listed here is a hash collision, and a field without a register difference is state outside kFfRegs
            std::string detail;
            if (whatIndex == 2) detail = DiffFixedFunction(c->ffFields, fields);
            if (whatIndex == 4) {
                detail = StreamMapText(c->vbSlots, c->vbMap, d) + " -> " + (plainStreams ? StreamMapText(vbSlots, vbMap, d) : std::string("a binding at no stream base"));
                if (!plainStreams) {  // (rhix: the PM4 bindings, for the next boot to act on)
                    detail += "; pm4 bindings";
                    char t[64];
                    for (const auto& vb : v.vertexBuffers) {
                        std::snprintf(t, sizeof t, " %u:%llx-%llx%s", vb.slot, (unsigned long long)vb.guestAddress, (unsigned long long)vb.guestEnd, vb.copy ? "c" : "");
                        detail += t;
                    }
                    std::snprintf(t, sizeof t, "; base vertex %d", d.baseVertex);
                    detail += t;
                }
            }
            const std::string regDiff = DiffFfRegs(c->regs, regs);
            std::fprintf(stderr, "[rhi-native] context pso 0x%llx pass sig %016llx rhi state %016llx -> %016llx changed (%s%s%s)%s%s, pass first %u, %u change(s)%s\n",
                         (unsigned long long)d.pso, (unsigned long long)d.passSig, (unsigned long long)c->rhiState, (unsigned long long)d.stateEpoch, what,
                         detail.empty() ? "" : ": ", detail.c_str(), regDiff.empty() ? "" : "; registers ", regDiff.c_str(), d.passFirst, c->changes,
                         c->unstable ? ": unstable, PM4 path until it agrees again" : "");
        }
    }
    if (c == nullptr) {
        if (g_ctx.size() >= kMaxContexts) {  // drop the older half (LRU stamps)
            std::vector<std::uint64_t> stamps;
            stamps.reserve(g_ctx.size());
            for (const auto& [k, x] : g_ctx) stamps.push_back(x.used);
            std::nth_element(stamps.begin(), stamps.begin() + stamps.size() / 2, stamps.end());
            const std::uint64_t median = stamps[stamps.size() / 2];
            for (auto it = g_ctx.begin(); it != g_ctx.end();) it = it->second.used < median ? g_ctx.erase(it) : std::next(it);
        }
        c = &g_ctx[ContextKey(d, regs, variant)];
        ++s.ctxNew;
    }
    c->used = ++g_ctxStamp;
    c->serial = v.runtime->OpenSerial();
    c->provEpoch = g_passEpoch;
    c->pipeline = plainStreams ? v.pipeline : nullptr;
    c->vsRefl = v.vsReflection;
    c->fsRefl = v.fsReflection;
    c->plan = *v.plan;
    c->primitive = v.command->primitive;
    c->ffSig = ff;
    c->ffFields = fields;
    c->regs = regs;
    c->rhiState = d.stateEpoch;
    c->targetSig = tsig;
    c->cont = *v.targetPlan;
    c->cont.expand.clear();
    for (auto& a : c->cont.colors)
        if (a) a->clear.reset();
    if (c->cont.depth) c->cont.depth->clear.reset();
    if (c->cont.stencil) c->cont.stencil->clear.reset();
    c->handles = v.handles;
    c->textures = v.textures;
    c->surfaces = *v.surfaces;
    c->storesTo = v.storesTo;
    c->vbMap = vbMap;
    c->vbSlots = vbSlots;
    for (const auto& slot : vbSlots)
        if (slot.delta != VbSlot{}.delta && std::none_of(slot.delta.begin(), slot.delta.end(), [](std::int32_t x) { return x == 0; })) ++g_s.vbOffsetSlots;
    c->mesh = v.meshPath;
    if (c->mesh) {
        c->meshConfig = MeshPlanConfig{v.meshInputPrimitive, v.meshPrimitivesPerGroup};
        c->meshWorkgroup = v.meshWorkgroup;
        c->meshGridLimit = v.pipeline != nullptr ? v.pipeline->maxTotalThreadgroupsPerMeshGrid() : 0;
        // the grid the native draw computes from the record must be the PM4 draw's: else the context is not usable
        const auto grid = MeshGroups(c->meshConfig, d);
        if (grid.groups != v.meshGroups || grid.instances != v.meshInstances) {
            c->pipeline = nullptr;
            ++s.meshGridBad;
        } else {
            ++s.meshGridOk;
        }
    }
    NoteProvisioned(ProvisionKey(tsig, v.storesTo), c->serial, c->handles, c->textures);
}
// The fixed-function state VulkanDevice::Draw sets for the plan (setStage .. setDepthTestBounds), for one recording.
void SetFixedFunction(MetalRuntime& r, MTL::RenderCommandEncoder* e, const DrawPlan& plan) {
    const auto& p0 = plan.passes[0];
    e->setViewport(MTL::Viewport{plan.viewport.originX, plan.viewport.originY, plan.viewport.width, plan.viewport.height, plan.viewport.znear, plan.viewport.zfar});
    e->setScissorRect(MTL::ScissorRect{plan.scissor.x, plan.scissor.y, plan.scissor.width, plan.scissor.height});
    e->setFrontFacingWinding(static_cast<MTL::Winding>(plan.winding));
    e->setDepthClipMode(static_cast<MTL::DepthClipMode>(plan.depthClip));
    e->setBlendColor(plan.blendColor[0], plan.blendColor[1], plan.blendColor[2], plan.blendColor[3]);
    if (plan.depthFormat.depthFormat != Mtl::PixelFormatInvalid) {
        e->setDepthStencilState(r.DepthStencil(MakeDepthStencilKey(plan.depthStencil)));
        e->setStencilReferenceValues(plan.stencilFrontReference, plan.stencilBackReference);
        if (plan.depthBoundsTest) e->setDepthTestBounds(plan.depthBounds.minBound, plan.depthBounds.maxBound);
        else if (r.Facts().apple10) e->setDepthTestBounds(0.0f, 1.0f);
    }
    e->setCullMode(static_cast<MTL::CullMode>(p0.cull));
    e->setDepthBias(p0.bias.encoderConstant, p0.bias.slopeScale, p0.bias.clamp);
}

// Records of draws the PM4 path consumed without reaching Draw (early-retired, dropped) would sit at the front of their
// key. RHI passes may be translated on several threads (their sequence numbers interleave in the stream), so staleness
// is judged by frame: a record more than 3 RHI frames older than the newest one matched is dropped.
std::uint64_t g_cpFrame = 0;
std::uint64_t g_stale = 0;
void PurgeStaleLocked(std::deque<Aps5RhiDraw>& q) {
    while (!q.empty() && q.front().frame + 3 < g_cpFrame) {
        q.pop_front();
        --g_pendingCount;
        ++g_stale;
    }
}
// The SH registers of the draw packet being executed (the packet loop sets them for a recorded draw before the PM4 path
// runs, so the PM4 draw's learning sees the same user data a native draw of the packet would).
struct PacketUserData {
    bool valid = false;
    Key key{};
    std::array<std::uint32_t, kShRegs> sh{};
    ShPresentWords presentWords{};  // GX-RHI-TABLE-WORDS: the registers present, as words (P3i: a bitset set bit by bit)
    PixelSkipRegs pixelSkip;        // GX-RHI-PGM-PICK: SPI_SHADER_Z_FORMAT / DB_SHADER_CONTROL (SetPacketProgramRegisters)
    FfRegs ff;  // P3e: the fixed-function context registers (the context key)
    std::uint64_t pgmSig = 0;  // GX-RHI-PGM-PICK: the packet's program signature (RhiNativeKeys.hpp ProgramSig)
};
thread_local PacketUserData t_packet;
// P3g: what Probe found for the packet (record, single-variant recipe and its context), reused by NativeDraw of the same
// packet; cleared at every packet (Recorded) and by every PM4 draw (whose learning may erase contexts).
struct ProbeCache {
    bool valid = false;
    Key key{};
    Recipe* rc = nullptr;
    PipeCtx* ctx = nullptr;
};
thread_local ProbeCache t_probe;
// P3i: the record Probe found for the packet (its only copy), whether Probe sent the packet to PM4 as a context's
// sparse self-check, and whether NativeDraw (or the observer) consumed it. The PM4-draw observer of the same packet pops
// this record from its queue without a second search and copy, and runs its full checks only for a self-check packet.
struct PeekCache {
    bool valid = false;
    Key key{};
    Aps5RhiDraw rec{};
    bool selfCheck = false;
    bool ramp = false;  // GX-RHI-CHECK-RAMP: NativeDraw sent it (selfCheck is set too)
    bool learn = false;  // GX-RHI-LEARN-SPARSE: NativeDraw fell back on disagreeing ambiguous sources: the PM4 draw learns
    // GX-RHI-TAKE-ONCE: Probe took `rec` off its queue (one lock and search for the packet; P3i peeked in Probe and popped
    // again in NativeDraw or the observer). The packet's draw is its consumer whichever path draws it.
    bool taken = false;
};
thread_local PeekCache t_peek;
thread_local int t_phased = -1;  // the class of the native draw NativeDraw just completed with phases (NoteNativeNs)

// P3e: does a record belong to this draw packet? Records are keyed by (index range, count, instances), which a mesh
// drawn in several passes shares (prepass, base pass, shadow): a record left by a draw the PM4 path retired before Draw
// (GX-EARLY-RETIRE), or one another RHI thread queued for a later pass, could be taken by the wrong packet. The record's
// VS / PS code (Agc::Shader::code) is checked against the packet's program registers as DecodeGraphicsPrograms reads
// them (SPI_SHADER_PGM_LO/HI: vertex 0xc8/0xc9, pixel 0x008/0x009; address = LO << 8 | HI[7:0] << 40), within the
// registered code (ProgramSnapshot accepts an address inside it). Absent / zero registers do not count against it.
// Self-calibrating: enforced after the first 512 checks agreed >= 90 %, else switched off (logged), so a wrong
// assumption here cannot take the native path down. APS5_RHI_RECORD_CHECK=0 turns it off.
enum class RecordCheck { Calibrating, On, Off };
RecordCheck g_recordCheck = [] {
    const char* v = std::getenv("APS5_RHI_RECORD_CHECK");
    return v != nullptr && std::strcmp(v, "0") == 0 ? RecordCheck::Off : RecordCheck::Calibrating;
}();
std::uint64_t g_recordCheckOk = 0, g_recordCheckBad = 0, g_recordSkipped = 0, g_recordForeign = 0;
bool RecordMatchesPacket(const Aps5RhiDraw& d, const PacketUserData& p) { return RecordMatchesPrograms(d, p.sh.data(), p.presentWords); }
bool SameRecord(const Aps5RhiDraw& a, const Aps5RhiDraw& b) {
    return a.passSeq == b.passSeq && a.pso == b.pso && a.frame == b.frame && a.baseVertex == b.baseVertex && a.firstInstance == b.firstInstance && a.captureNs == b.captureNs;
}
// The record of a draw: the first of its key's queue, or (P3e, with the packet's registers and the check on) the first
// one whose programs are the packet's.
// (P3i: the queue position, under g_pendingLock; PeekRecord copies it, TakeRecord copies and removes it in one lock)
std::deque<Aps5RhiDraw>::iterator FindRecordLocked(std::deque<Aps5RhiDraw>& q, const PacketUserData* packet) {
    if (packet == nullptr || g_recordCheck == RecordCheck::Off) return q.begin();
    const bool frontOk = RecordMatchesPacket(q.front(), *packet);
    if (g_recordCheck == RecordCheck::Calibrating) {
        ++(frontOk ? g_recordCheckOk : g_recordCheckBad);
        if (g_recordCheckOk + g_recordCheckBad >= 512) {
            g_recordCheck = g_recordCheckOk * 10 >= (g_recordCheckOk + g_recordCheckBad) * 9 ? RecordCheck::On : RecordCheck::Off;
            std::fprintf(stderr, "[rhi-native] record/program check %s: %llu of %llu record fronts matched their packet's VS/PS programs\n",
                         g_recordCheck == RecordCheck::On ? "on" : "OFF (below 90 %)", (unsigned long long)g_recordCheckOk,
                         (unsigned long long)(g_recordCheckOk + g_recordCheckBad));
        }
        return q.begin();
    }
    if (frontOk) return q.begin();
    for (auto e = q.begin(); e != q.end(); ++e)
        if (RecordMatchesPacket(*e, *packet)) {
            ++g_recordSkipped;
            return e;
        }
    ++g_recordForeign;
    return q.end();  // records of this key, none for this packet's programs: not this draw's
}
// P3i: is there a record for this key at all (Recorded: no copy of the ~2 KB record)
bool HasRecord(const Key& k) {
    std::lock_guard lock(g_pendingLock);
    auto it = g_pending.find(k);
    if (it == g_pending.end()) return false;
    PurgeStaleLocked(it->second);
    if (it->second.empty()) {
        g_pending.erase(it);
        return false;
    }
    return true;
}
// P3i: the record of a draw, removed from its queue (the PM4-draw observer: P3h peeked, copied twice, then searched the
// queue again under a second lock to pop it)
bool TakeRecord(const Key& k, const PacketUserData* packet, Aps5RhiDraw& out) {
    std::lock_guard lock(g_pendingLock);
    auto it = g_pending.find(k);
    if (it == g_pending.end()) return false;
    PurgeStaleLocked(it->second);
    auto& q = it->second;
    const auto e = q.empty() ? q.end() : FindRecordLocked(q, packet);
    if (e == q.end()) {
        if (q.empty()) g_pending.erase(it);
        return false;
    }
    out = *e;
    q.erase(e);
    --g_pendingCount;
    if (q.empty()) g_pending.erase(it);
    return true;
}
std::optional<Aps5RhiDraw> PeekRecord(const Key& k, const PacketUserData* packet = nullptr) {
    std::lock_guard lock(g_pendingLock);
    auto it = g_pending.find(k);
    if (it == g_pending.end()) return std::nullopt;
    PurgeStaleLocked(it->second);
    if (it->second.empty()) {
        g_pending.erase(it);
        return std::nullopt;
    }
    const auto e = FindRecordLocked(it->second, packet);
    if (e == it->second.end()) return std::nullopt;
    return *e;
}
bool PopRecord(const Key& k, const Aps5RhiDraw& rec) {
    std::lock_guard lock(g_pendingLock);
    auto it = g_pending.find(k);
    if (it == g_pending.end()) return false;
    auto& q = it->second;
    bool popped = false;
    for (auto e = q.begin(); e != q.end(); ++e)
        if (SameRecord(*e, rec)) {
            q.erase(e);
            --g_pendingCount;
            popped = true;
            break;
        }
    if (q.empty()) g_pending.erase(it);
    return popped;
}
void NoteConsumed(const Aps5RhiDraw& d) { g_cpFrame = std::max(g_cpFrame, d.frame); }


// P3f: one line per recipe whose state changed since it was last printed (capable / ready / reason), so every
// "not capable" reason of every PS recipe is in the log once (the 10 s summary only counts them). 64 lines per window.
std::unordered_map<std::uint64_t, std::uint64_t> g_recipePrinted;
void PrintRecipeReasons() {
    int lines = 0;
    for (const auto& [k, rc] : g_recipes) {
        if (rc.pso.empty()) continue;
        const int state = rc.disabled ? 3 : !rc.capable ? 2 : rc.Ready() ? 1 : 0;
        const std::uint64_t h = Fnv(rc.why.data(), rc.why.size(), 0xcbf29ce484222325ull ^ std::uint64_t(state)) ^ (rc.fsMemElems << 40) ^ (rc.fsCopyDwords << 20);
        const auto it = g_recipePrinted.find(k);
        if (it != g_recipePrinted.end() && it->second == h) continue;
        if (state == 0 && rc.learns < 2) continue;  // still learning: printed when it settles
        if (lines++ >= 64) break;
        g_recipePrinted[k] = h;
        std::fprintf(stderr, "[rhi-native] recipe %s: %s after %u learns (predictions ok %llu bad %llu)%s; PS elements %zu (memory %llu, 2-level %llu), PS dwords copied %llu, in memory %llu%s%s\n",
                     rc.pso.c_str(), state == 3 ? "DISABLED" : state == 2 ? "NOT CAPABLE" : state == 1 ? "ready" : "learning", rc.learns, (unsigned long long)rc.predictOk,
                     (unsigned long long)rc.predictBad, rc.ambiguous ? ", ambiguous sources (learns longer)" : "", rc.fsElems.size(), (unsigned long long)rc.fsMemElems,
                     (unsigned long long)rc.fsViaElems, (unsigned long long)rc.fsCopyDwords, (unsigned long long)rc.fsMemDwords, rc.why.empty() ? "" : ": ", rc.why.c_str());
    }
}

void MaybePrint() {
    // P3i: the clock is read on every 256th call only (called per recorded packet and per PM4 draw of the class)
    static thread_local std::uint32_t calls = 0;
    if ((++calls & 255u) != 0) return;
    const std::uint64_t now = NowNs();
    if (now - g_s.windowStartNs < 10'000'000'000ull) return;
    const double secs = double(now - g_s.windowStartNs) / 1e9;
    Stats& s = g_s;
    const double E = s.encoded ? double(s.encoded) : 1.0;
    std::fprintf(stderr,
                 "[rhi-native] %.1fs: pm4 draws seen %llu, depth-only eligible %llu, matched to an RHI record %llu (unmatched %llu), natively encoded %llu; "
                 "native encode avg %.2f us max %.1f us per draw (+ shadow-only staging copy %.2f us, record lookup %.2f us, RHI record build %.0f ns)\n",
                 secs, (unsigned long long)s.views, (unsigned long long)s.eligible, (unsigned long long)s.matched, (unsigned long long)s.unmatched,
                 (unsigned long long)s.encoded, double(s.encodeNs) / E / 1000.0, double(s.encodeMaxNs) / 1000.0, double(s.stageNs) / E / 1000.0,
                 double(s.pm4LookupNs) / (s.views ? double(s.views) : 1.0) / 1000.0,
                 double(g_rhiNsSum.load()) / std::max<double>(1.0, double(g_submitted.load())));
    std::fprintf(stderr,
                 "[rhi-native] RHI-derived args mismatch %llu; vertex buffers exact %llu, offset (pm4-derived) %llu, no stream %llu, ref fail %llu; "
                 "VS argument data per pipeline same %llu / changed %llu; segments %llu (comparable %llu, tainted %llu); compares %llu (total ok %llu diff %llu) skipped %llu; "
                 "ineligible: not-depth-only %llu mesh %llu 2-pass %llu not-indexed %llu host-indices %llu fs-bindings %llu vs-textures %llu layered (verify re-encode skipped) %llu copied-vb %llu; "
                 "rhi records submitted %llu dropped %llu stale %llu pending %zu\n",
                 (unsigned long long)s.argsMismatch, (unsigned long long)s.vbExact, (unsigned long long)s.vbOffset, (unsigned long long)s.vbMiss,
                 (unsigned long long)s.refFail, (unsigned long long)s.bindSame, (unsigned long long)s.bindChanged, (unsigned long long)s.segments,
                 (unsigned long long)s.comparableSegments, (unsigned long long)s.tainted, (unsigned long long)s.compares, (unsigned long long)g_compareOk.load(), (unsigned long long)g_compareBad.load(),
                 (unsigned long long)s.compareSkipped, (unsigned long long)s.notDepthOnly, (unsigned long long)s.mesh, (unsigned long long)s.passes2,
                 (unsigned long long)s.notIndexed, (unsigned long long)s.hostIdx, (unsigned long long)s.fragBind, (unsigned long long)s.vsTex,
                 (unsigned long long)s.layered, (unsigned long long)s.copyVb, (unsigned long long)g_submitted.load(), (unsigned long long)g_pendingDropped.load(),
                 (unsigned long long)g_stale, g_pendingCount);
    {
        std::size_t ready = 0, capable = 0, disabled = 0;
        std::unordered_map<std::string, std::size_t> whys;
        for (const auto& [k, rc] : g_recipes) {
            if (rc.Ready()) ++ready;
            if (rc.capable) ++capable;
            if (rc.disabled) ++disabled;
            if (!rc.capable) ++whys[rc.why];
        }
        std::string why;
        for (const auto& [w, n] : whys) why += " [" + std::to_string(n) + "x " + w + "]";
        const double N = s.nativeDrawn ? double(s.nativeDrawn) : 1.0, P = s.pm4ClassDraws ? double(s.pm4ClassDraws) : 1.0;
        const double nativeUs = double(s.nativeNs) / N / 1000.0, pm4Us = double(s.pm4ClassNs) / P / 1000.0;
        std::fprintf(stderr,
                     "[rhi-native] P3 costs: probe %.2f us x %llu packets; PM4-draw observer: lookup %.2f us, learn %.2f us (max %.1f), predict %.2f us (max %.1f), ctx %.2f us per eligible; "
                     "learn draws without user data %llu; re-provisions %llu (failed %llu, shared %llu)\n",
                     double(s.probeNs) / std::max<double>(1.0, double(s.probes)) / 1000.0, (unsigned long long)s.probes,
                     double(s.pm4LookupNs) / std::max<double>(1.0, double(s.views)) / 1000.0, double(s.learnNs) / std::max<double>(1.0, double(s.matched)) / 1000.0,
                     double(s.learnMaxNs) / 1000.0, double(s.predictNs) / std::max<double>(1.0, double(s.matched)) / 1000.0, double(s.predictMaxNs) / 1000.0,
                     double(s.ctxNs) / std::max<double>(1.0, double(s.matched)) / 1000.0, (unsigned long long)s.noUserData, (unsigned long long)s.reprovisions,
                     (unsigned long long)s.fbProvision, (unsigned long long)s.provisionShared);
        std::fprintf(stderr,
                     "[rhi-native] P3 mode %d: native drawn %llu (CP %.2f us/draw incl. lock+labels, bind %.2f us) vs PM4 path for the same class %llu draws %.2f us/draw "
                     "-> saved %.2f us/draw, %.2f ms CP per 10 s window; fallback: first-of-pass %llu in-query %llu no-ctx %llu new-batch %llu recipe-not-ready %llu "
                     "bind %llu ref %llu staging %llu; recipe predictions ok %llu bad %llu (verify encodes rhi-bound %llu / pm4-copied %llu); recipes %zu ready %zu "
                     "capable %zu disabled %zu; not capable:%s\n",
                     NativeMode(), (unsigned long long)s.nativeDrawn, nativeUs, double(s.nativeBindNs) / N / 1000.0, (unsigned long long)s.pm4ClassDraws, pm4Us,
                     s.nativeDrawn ? pm4Us - nativeUs : 0.0, s.nativeDrawn ? double(s.nativeDrawn) * (pm4Us - nativeUs) / 1000.0 : 0.0,
                     (unsigned long long)s.fbFirst, (unsigned long long)s.fbQuery, (unsigned long long)s.fbNoCtx, (unsigned long long)s.fbSerial,
                     (unsigned long long)s.fbRecipe, (unsigned long long)s.fbBind, (unsigned long long)s.fbRef, (unsigned long long)s.fbStaging,
                     (unsigned long long)s.predictOk, (unsigned long long)s.predictBad, (unsigned long long)s.predictedEncodes, (unsigned long long)s.copiedEncodes,
                     g_recipes.size(), ready, capable, disabled, why.empty() ? " none" : why.c_str());
        // P3d: cross-frame contexts, self-checks, and the CP time saved per RHI frame consumed in this window
        const std::uint64_t frames = g_cpFrame > s.cpFrameAtStart ? g_cpFrame - s.cpFrameAtStart : 0;
        const double savedMs = s.nativeDrawn ? double(s.nativeDrawn) * (pm4Us - nativeUs) / 1000.0 : 0.0;
        std::size_t unstable = 0;
        for (const auto& [k, c] : g_ctx) unstable += c.unstable ? 1 : 0;
        std::fprintf(stderr,
                     "[rhi-native] P3d: frames %llu, native %.1f/frame (%llu counted into occlusion queries, %llu retired as no-effect), PM4 class %.1f/frame, saved %.2f ms CP per frame; "
                     "fallback: not-opened %llu unstable %llu self-check %llu variant %llu; contexts %zu (new %llu, checks ok %llu bad %llu, unstable %zu); "
                     "recipe resets %llu, rebuilt addresses (same V#) %llu, learn skipped (settled) %llu\n",
                     (unsigned long long)frames, frames ? double(s.nativeDrawn) / double(frames) : 0.0, (unsigned long long)s.nativeCounted, (unsigned long long)s.nativeRetired,
                     frames ? double(s.pm4ClassDraws) / double(frames) : 0.0, frames ? savedMs / double(frames) : 0.0, (unsigned long long)s.fbNotOpened,
                     (unsigned long long)s.fbUnstable, (unsigned long long)s.fbSelfCheck, (unsigned long long)s.fbVariant, g_ctx.size(), (unsigned long long)s.ctxNew,
                     (unsigned long long)s.ctxCheckOk, (unsigned long long)s.ctxCheckBad, unstable, (unsigned long long)s.recipeResets, (unsigned long long)s.rebuiltAddr,
                     (unsigned long long)s.learnSkippedSettled);
    }
    {
        std::string splits;
        if (CtxLogOn()) {
            std::vector<std::pair<std::uint64_t, std::size_t>> byReg;
            for (std::size_t i = 0; i < kFfRegCount; ++i)
                if (g_rhiKeySplitRegs[i] != 0) byReg.emplace_back(g_rhiKeySplitRegs[i], i);
            std::sort(byReg.rbegin(), byReg.rend());
            char t[48];
            for (std::size_t k = 0; k < byReg.size() && k < 12; ++k) {
                std::snprintf(t, sizeof t, " 0x%03x x%llu", kFfRegs[byReg[k].second], (unsigned long long)byReg[k].first);
                splits += t;
            }
            g_rhiKeySplitRegs.fill(0);
        }
        std::fprintf(stderr,
                     "[rhi-native] P3e: contexts keyed by CP fixed-function registers; learn draws without registers %llu; checks bad by cause: pipeline %llu vs-variant %llu "
                     "fixed-function %llu targets %llu streams %llu ps-variant %llu; unstable re-armed %llu; V# / pointer runs sourced from one place %llu; record/program check %s "
                     "(fronts ok %llu bad %llu), records taken out of order %llu, packets whose key had only other draws' records %llu%s%s\n",
                     (unsigned long long)s.ctxNoRegs, (unsigned long long)s.ctxBadWhat[0], (unsigned long long)s.ctxBadWhat[1], (unsigned long long)s.ctxBadWhat[2],
                     (unsigned long long)s.ctxBadWhat[3], (unsigned long long)s.ctxBadWhat[4], (unsigned long long)s.ctxBadWhat[5], (unsigned long long)s.ctxRearmed, (unsigned long long)s.cohered,
                     g_recordCheck == RecordCheck::On ? "on" : g_recordCheck == RecordCheck::Off ? "off" : "calibrating", (unsigned long long)g_recordCheckOk,
                     (unsigned long long)g_recordCheckBad, (unsigned long long)g_recordSkipped, (unsigned long long)g_recordForeign,
                     CtxLogOn() ? "; ctxlog: P3d keys split by CP registers " : "", CtxLogOn() ? (std::to_string(s.rhiKeySplits) + (splits.empty() ? "" : " (by register:" + splits + ")")).c_str() : "");
        // P3e base class (colour passes and draws with a bound pixel stage)
        std::size_t fsRecipes = 0, fsReady = 0, fsCapable = 0;
        std::uint64_t memElems = 0, fsElems = 0;
        for (const auto& [k, rc] : g_recipes) {
            if (!rc.fs) continue;
            ++fsRecipes;
            if (rc.Ready()) ++fsReady;
            if (rc.capable) ++fsCapable;
            memElems += rc.fsMemElems;
            fsElems += rc.fsElems.size();
        }
        const double NB = s.nativeBase ? double(s.nativeBase) : 1.0, PB = s.pm4BaseDraws ? double(s.pm4BaseDraws) : 1.0;
        std::fprintf(stderr,
                     "[rhi-native] P3e base: %s; eligible %llu, native %llu (CP %.2f us/draw) vs PM4 %llu (%.2f us/draw); PS predictions ok %llu bad %llu; PS recipes %zu (ready %zu, "
                     "capable %zu), PS elements %llu (from memory %llu); fallback: ps-bind %llu feedback %llu base-off %llu; ineligible: ps-stores/feedback %llu; colour compares %llu\n",
                     BaseOn() ? "on" : "off (APS5_RHI_NATIVE_BASE=0)", (unsigned long long)s.eligibleBase, (unsigned long long)s.nativeBase, double(s.nativeBaseNs) / NB / 1000.0,
                     (unsigned long long)s.pm4BaseDraws, double(s.pm4BaseNs) / PB / 1000.0, (unsigned long long)s.fsPredictOk, (unsigned long long)s.fsPredictBad, fsRecipes, fsReady,
                     fsCapable, (unsigned long long)fsElems, (unsigned long long)memElems, (unsigned long long)s.fbFsBind, (unsigned long long)s.fbFeedback, (unsigned long long)s.fbBaseOff,
                     (unsigned long long)s.fsStores, (unsigned long long)s.colorCompares);
        // P3f: array / mip attachments, mesh draws, PS sources, not-opened split, encoder churn
        std::uint64_t viaElems = 0, copyDw = 0, memDw = 0;
        std::size_t meshRecipes = 0, meshReady = 0, ambiguous = 0;
        for (const auto& [k, rc] : g_recipes) {
            viaElems += rc.fsViaElems;
            copyDw += rc.fsCopyDwords;
            memDw += rc.fsMemDwords;
            ambiguous += rc.ambiguous ? 1 : 0;
            if (rc.pso.find(" mesh") != std::string::npos) {
                ++meshRecipes;
                meshReady += rc.Ready() ? 1 : 0;
            }
        }
        std::fprintf(stderr,
                     "[rhi-native] P3f: eligible with array/mip attachments %llu (native %llu); mesh %s: eligible %llu, native %llu, other mesh draws (indirect / chunked) %llu, "
                     "grid checks ok %llu bad %llu, fallback %llu, mesh recipes %zu (ready %zu); PS sources: 2-level elements %llu, copied dwords %llu, memory dwords %llu; "
                     "recipes learning longer (ambiguous) %zu; not-opened: pass instance unseen %llu, other attachments %llu; native draws that began a render encoder: "
                     "after a close %llu, split %llu\n",
                     (unsigned long long)s.eligibleLayered, (unsigned long long)s.nativeLayered, MeshOn() ? "on" : "off (APS5_RHI_NATIVE_MESH=0)", (unsigned long long)s.eligibleMesh,
                     (unsigned long long)s.nativeMesh, (unsigned long long)s.meshOther, (unsigned long long)s.meshGridOk, (unsigned long long)s.meshGridBad, (unsigned long long)s.fbMesh,
                     meshRecipes, meshReady, (unsigned long long)viaElems, (unsigned long long)copyDw, (unsigned long long)memDw, ambiguous, (unsigned long long)s.fbNotOpenedUnseen,
                     (unsigned long long)(s.fbNotOpened - s.fbNotOpenedUnseen), (unsigned long long)s.nativeEncOpened, (unsigned long long)s.nativeEncSplit);
        // P3g: where a native draw's CP time goes (per class), and the variant picks
        {
            static const char* const names[9] = {"lookup", "provision", "table", "streams", "vs-build", "ps-build", "ps-bind", "encode", "notes"};
            std::string line;
            char t[160];
            for (int cls = 0; cls < 2; ++cls) {
                const double n = s.phaseDraws[cls] ? double(s.phaseDraws[cls]) : 1.0;
                std::uint64_t sum = 0;
                std::snprintf(t, sizeof t, "%s%s %llu:", cls ? " | " : "", cls ? "base" : "depth-only", (unsigned long long)s.phaseSampled[cls]);
                line += t;
                for (int i = 0; i < 9; ++i) {
                    sum += s.phaseNs[cls][i];
                    if (cls == 0 && (i == 5 || i == 6)) continue;
                    std::snprintf(t, sizeof t, " %s %.2f", names[i], double(s.phaseNs[cls][i]) / n / 1000.0);
                    line += t;
                }
                const double whole = double(s.phaseNativeNs[cls]) / n / 1000.0, inside = double(sum) / n / 1000.0;
                if (cls) {
                    std::snprintf(t, sizeof t, " (%.2f images/draw)", double(s.phaseImages[cls]) / n);
                    line += t;
                }
                std::snprintf(t, sizeof t, "; NativeDraw %.2f, outside it (resolve, probe, GPU mutex, labels) %.2f, packet total %.2f", inside, whole - inside, whole);
                line += t;
            }
            std::size_t multiKeys = 0, multiRecipes = 0, unsafeKeys = 0;
            for (const auto& [k, vs] : g_variants) {
                if (vs.keys.size() > 1) {
                    ++multiKeys;
                    multiRecipes += vs.keys.size();
                }
                unsafeKeys += vs.unsafe ? 1 : 0;
            }
            std::fprintf(stderr, "[rhi-native] P3g phases (us per native draw, timed on 1 in %u) %s; probe record reused %llu\n", PhaseSample(), line.c_str(), (unsigned long long)s.probeCacheHits);
            std::fprintf(stderr,
                         "[rhi-native] P3g variants: keys %zu, with several variants %zu (%zu recipes), PM4-only after a wrong pick %zu; native picks among variants %llu "
                         "(ambiguous %llu, all refused %llu, key PM4-only %llu); selection checks ok %llu bad %llu; prediction refusals (native falls back too) %llu; "
                         "draws of a fifth variant (not learned) %llu\n",
                         g_variants.size(), multiKeys, multiRecipes, unsafeKeys, (unsigned long long)s.pickMulti, (unsigned long long)s.pickAmbiguous,
                         (unsigned long long)s.pickRefused, (unsigned long long)s.pickUnsafe, (unsigned long long)s.selectOk, (unsigned long long)s.selectBad,
                         (unsigned long long)s.predictRefused, (unsigned long long)s.variantsOverflow);
        }
        // P3h: ps-bind fallback causes, the variant picks, and the keys behind recipe-not-ready
        std::fprintf(stderr,
                     "[rhi-native] P3h: ps-bind fallbacks %llu: selecting constant changed (selector not drawn by PM4) %llu, ambiguous sources disagree %llu, source missing %llu, "
                     "bind threw %llu, stores %llu, writes %llu; memory constants changed in address only (accepted) %llu, by a PM4-drawn selector (accepted) %llu; "
                     "picks among variants: P3g rule %llu, by selector %llu, still ambiguous: no claim %llu, two claim / accept %llu, an unknown variant %llu, claimant not ready %llu; "
                     "VS ambiguous-source refusals %llu; ready ambiguous recipes learning on their PM4 draws %llu\n",
                     (unsigned long long)s.fbFsBind, (unsigned long long)s.fbFsChanged, (unsigned long long)s.fbFsAmbiguous, (unsigned long long)s.fbFsMissing,
                     (unsigned long long)s.fbFsThrew, (unsigned long long)s.fbFsStores, (unsigned long long)s.fbFsWrites, (unsigned long long)s.fsAddressOnly,
                     (unsigned long long)s.fsSelectorAccepts, (unsigned long long)s.pickP3g, (unsigned long long)s.pickSelector, (unsigned long long)s.pickAmbNoClaim,
                     (unsigned long long)s.pickAmbTwo, (unsigned long long)s.pickAmbUnknown, (unsigned long long)s.pickAmbNotReady, (unsigned long long)s.vsAmbiguousRefusals,
                     (unsigned long long)s.learnAmbiguousReady);
        if (!g_notReady.empty()) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> top(g_notReady.begin(), g_notReady.end());
            std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string line;
            for (std::size_t k = 0; k < top.size() && k < 10; ++k) {
                char t[64];
                std::snprintf(t, sizeof t, "%s[%llux", k ? " " : "", (unsigned long long)top[k].second);
                line += t;
                const auto vit = g_variants.find(top[k].first);
                if (vit == g_variants.end() || vit->second.keys.empty()) {
                    line += " no recipe]";
                    continue;
                }
                for (const auto key : vit->second.keys) {
                    const auto rit = g_recipes.find(key);
                    if (rit == g_recipes.end()) continue;
                    const auto& rc = rit->second;
                    std::snprintf(t, sizeof t, " %s L%u ok%llu", rc.disabled ? "DISABLED" : !rc.capable ? "NOT-CAPABLE" : rc.Ready() ? "ready" : "learning", rc.learns,
                                  (unsigned long long)rc.predictOk);
                    line += t;
                    if (!rc.pso.empty()) line += " " + rc.pso.substr(0, 90);
                    if (!rc.why.empty()) line += ": " + rc.why.substr(0, 110);
                    line += ";";
                }
                if (vit->second.unsafe) line += " (PM4-only)";
                line += "]";
            }
            std::fprintf(stderr, "[rhi-native] P3h recipe-not-ready top keys (%zu keys): %s\n", g_notReady.size(), line.c_str());
            g_notReady.clear();
        }
        // P3i: the observer's cost and its fast path; the keys behind the ambiguous picks
        {
            const double V = s.views ? double(s.views) : 1.0;
            std::fprintf(stderr,
                         "[rhi-native] P3i observer: %.2f us per PM4 draw seen (%llu draws, %.1f ms per window); quiet (settled / not capable / disabled) %llu; "
                         "record from the probe %llu; predictions skipped (settled, not a self-check) %llu; contexts refreshed only %llu, fully checked %llu\n",
                         double(s.observerNs) / V / 1000.0, (unsigned long long)s.views, double(s.observerNs) / 1e6, (unsigned long long)s.observerQuiet,
                         (unsigned long long)s.peekReused, (unsigned long long)s.predictSkipped, (unsigned long long)s.ctxFast, (unsigned long long)s.ctxFull);
            std::fprintf(stderr,
                         "[rhi-native] review checks: ramp checks %llu (predicted %llu, bad %llu)%s; records with another shader code than their recipe %llu%s; "
                         "context surface changes %llu%s\n",
                         (unsigned long long)s.rampChecks, (unsigned long long)s.rampPredicted, (unsigned long long)s.rampBad, RampOn() ? "" : " (ramp off)",
                         (unsigned long long)s.codeMismatch, CodeKeyOn() ? "" : " (code key off)", (unsigned long long)s.ctxSurfBad, SurfKeyOn() ? "" : " (surface check off)");
        }
        // rhix: the native share and what keeps the rest on PM4 (every fallback cause, largest first), with the CP cost
        // per draw of both paths and the counters of the rhix changes
        {
            const std::uint64_t frames = g_cpFrame > s.cpFrameAtStart ? g_cpFrame - s.cpFrameAtStart : 0;
            const double F = frames ? double(frames) : 1.0;
            const double recorded = double(s.nativeDrawn + s.pm4ClassDraws), all = double(s.nativeDrawn + s.views);
            const double N = s.nativeDrawn ? double(s.nativeDrawn) : 1.0, P = s.pm4ClassDraws ? double(s.pm4ClassDraws) : 1.0;
            const std::uint64_t nativeDepth = s.nativeDrawn - std::min(s.nativeDrawn, s.nativeBase);
            const double ND = nativeDepth ? double(nativeDepth) : 1.0, NB = s.nativeBase ? double(s.nativeBase) : 1.0;
            const std::pair<const char*, std::uint64_t> causes[] = {
                {"first-of-pass", s.fbFirst}, {"recipe-not-ready", s.fbRecipe}, {"program-unseen", s.pickProgramUnknown}, {"ambiguous-pick", s.pickAmbiguous},
                {"unstable", s.fbUnstable}, {"no-ctx", s.fbNoCtx}, {"self-check", s.fbSelfCheck}, {"ramp", s.rampChecks}, {"not-opened", s.fbNotOpened},
                {"ref", s.fbRef}, {"vs-bind", s.fbBind}, {"ps-bind", s.fbFsBind}, {"feedback", s.fbFeedback}, {"stream-ambiguous", s.fbStreamAmbiguous},
                {"staging", s.fbStaging}, {"provision", s.fbProvision}, {"in-query", s.fbQuery}, {"variant", s.fbVariant}, {"mesh", s.fbMesh},
                {"key-pm4-only", s.pickUnsafe}, {"all-refused", s.pickRefused}, {"new-batch", s.fbSerial}, {"base-off", s.fbBaseOff}};
            std::vector<std::pair<std::uint64_t, const char*>> sorted;
            for (const auto& [name, n] : causes)
                if (n != 0) sorted.emplace_back(n, name);
            std::sort(sorted.rbegin(), sorted.rend());
            std::string why;
            for (const auto& [n, name] : sorted) why += std::string(why.empty() ? "" : ", ") + name + " " + std::to_string(n);
            std::fprintf(stderr,
                         "[rhi-native] rhix: native %llu (%.1f/frame) = %.1f%% of recorded draws, %.1f%% of all draws (PM4 %llu, of them recorded %llu = %.1f/frame); CP us/draw "
                         "native %.2f (depth-only %llu at %.2f, base %llu at %.2f) vs PM4 class %.2f; PM4 causes: %s; program picks %llu (narrowed %llu, unseen %llu, not ready %llu); "
                         "stream candidates refined %llu, offset slots %llu; sparse learning skipped %llu, hinted %llu; fast VS bind %llu (window refs %llu, reused %llu; verify ok %llu bad %llu); "
                         "stream/index refs reused %llu; access notes skipped as repeats %llu; resets after a long good run (not counted) %llu; "
                         "rhix3: unsourced-constant recipes refused %llu, constant sources moved (refused) %llu, first draws begun natively %llu, copied runs and memory disagree %llu, "
                         "program picks healed %llu, encoder state skipped %llu, first draws observed with a clear %llu%s\n",
                         (unsigned long long)s.nativeDrawn, double(s.nativeDrawn) / F, recorded > 0 ? 100.0 * double(s.nativeDrawn) / recorded : 0.0, all > 0 ? 100.0 * double(s.nativeDrawn) / all : 0.0,
                         (unsigned long long)s.views, (unsigned long long)s.pm4ClassDraws, double(s.pm4ClassDraws) / F, double(s.nativeNs) / N / 1000.0, (unsigned long long)nativeDepth,
                         double(s.nativeNs - std::min(s.nativeNs, s.nativeBaseNs)) / ND / 1000.0, (unsigned long long)s.nativeBase, double(s.nativeBaseNs) / NB / 1000.0, double(s.pm4ClassNs) / P / 1000.0, why.empty() ? "none" : why.c_str(),
                         (unsigned long long)s.pickProgram, (unsigned long long)s.pickProgramNarrowed, (unsigned long long)s.pickProgramUnknown, (unsigned long long)s.pickProgramNotReady,
                         (unsigned long long)s.vbRefined, (unsigned long long)s.vbOffsetSlots, (unsigned long long)s.learnSparseSkipped, (unsigned long long)s.learnHinted,
                         (unsigned long long)s.fastBinds, (unsigned long long)s.fastBindRefs, (unsigned long long)s.fastBindRefReused, (unsigned long long)s.fastVerifyOk,
                         (unsigned long long)s.fastVerifyBad, (unsigned long long)s.vbRefReused, (unsigned long long)s.notesDeduped, (unsigned long long)s.resetDecayed,
                         (unsigned long long)s.unsourcedRecipes, (unsigned long long)s.constMoved, (unsigned long long)s.nativeFirst, (unsigned long long)s.runMemDisagree,
                         (unsigned long long)s.pgmHealed, (unsigned long long)s.stateSkipped, (unsigned long long)s.firstDirty,
                         PgmPickOn() && HiPinOn() && VbCandsOn() && SparseLearnOn() && FastBindOn() ? "" : " (some rhix switches off)");
        }
        if (!g_ambiguousKeys.empty()) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> top(g_ambiguousKeys.begin(), g_ambiguousKeys.end());
            std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string line;
            for (std::size_t k = 0; k < top.size() && k < 6; ++k) {
                char t[160];
                std::snprintf(t, sizeof t, "%s[%llux", k ? " " : "", (unsigned long long)top[k].second);
                line += t;
                const auto vit = g_variants.find(top[k].first);
                if (vit == g_variants.end()) { line += "]"; continue; }
                const Recipe* first = nullptr;
                for (const auto key : vit->second.keys) {
                    const auto rit = g_recipes.find(key);
                    if (rit == g_recipes.end()) continue;
                    const auto& rc = rit->second;
                    if (first == nullptr) first = &rc;
                    std::snprintf(t, sizeof t, " %s L%u ok%llu sel%zu elems%zu%s%s", rc.disabled ? "DISABLED" : !rc.capable ? "NOT-CAPABLE" : rc.Ready() ? "ready" : "learning",
                                  rc.learns, (unsigned long long)rc.predictOk, rc.selectors.size(), rc.fsElems.size(),
                                  &rc != first && !SameFsLayout(rc.fsElems, first->fsElems) ? " other-layout" : "", &rc != first && rc.vsRefl != first->vsRefl ? " other-vs" : "");
                    line += t;
                    if (!rc.pso.empty()) line += " " + rc.pso.substr(0, 80);
                    if (!rc.capable && !rc.why.empty()) line += ": " + rc.why.substr(0, 90);
                    line += ";";
                }
                line += "]";
            }
            std::fprintf(stderr, "[rhi-native] P3i ambiguous-pick top keys (%zu keys): %s\n", g_ambiguousKeys.size(), line.c_str());
            g_ambiguousKeys.clear();
        }
        PrintRecipeReasons();
    }
    std::fflush(stderr);
    s = Stats{};
    s.windowStartNs = now;
    s.cpFrameAtStart = g_cpFrame;
}

}  // namespace

bool On() { return Level() >= 2 || NativeMode() != 0; }
bool NativeOn() { return NativeMode() == 1; }
bool BaseOn() {
    static const bool on = [] {
        const char* v = std::getenv("APS5_RHI_NATIVE_BASE");
        return v == nullptr || std::strcmp(v, "0") != 0;
    }();
    return on;
}
namespace {
thread_local bool t_baseClass = false;  // the class of the packet's record (Probe): a bound pixel stage / colour pass
}
void NotePm4ClassNs(std::uint64_t ns) {
    ++g_s.pm4ClassDraws;
    g_s.pm4ClassNs += ns;
    if (t_baseClass) {
        ++g_s.pm4BaseDraws;
        g_s.pm4BaseNs += ns;
    }
}
void NoteNativeNs(std::uint64_t ns) {
    g_s.nativeNs += ns;
    if (t_baseClass) g_s.nativeBaseNs += ns;
    if (t_phased >= 0) g_s.phaseNativeNs[static_cast<std::size_t>(t_phased)] += ns;
    t_phased = -1;
}

namespace {
void Pm4DrawImpl(const Pm4DrawView& v);
}
// The observer never fails the PM4 draw it watches (that draw is already encoded): anything it trips over is logged.
void Pm4Draw(const Pm4DrawView& v) {
    try {
        Pm4DrawImpl(v);
    } catch (const std::exception& e) {
        static std::atomic<unsigned> logged{0};
        if (logged.fetch_add(1) < 8) std::fprintf(stderr, "[rhi-native] observer skipped a draw: %s\n", e.what());
    }
}
namespace {
void Pm4DrawImpl(const Pm4DrawView& v) {
    Stats& s = g_s;
    ++s.views;
    MaybePrint();
    t_probe.valid = false;
    // P3i: the observer's whole CP time per PM4 draw (the 10 s P3i line). GX-RHI-PHASE-SAMPLE: 1 draw in PhaseSample(),
    // scaled (t0 0: not timed)
    static thread_local std::uint32_t observerTick = 0;
    struct ObserverTimer {
        Stats& s;
        std::uint64_t t0;
        ~ObserverTimer() {
            if (t0 != 0) s.observerNs += (NowNs() - t0) * PhaseSample();
        }
    } observerTimer{s, ++observerTick % PhaseSample() == 0 ? NowNs() : 0};
    MetalRuntime& r = *v.runtime;
    // A PM4 draw into the open segment's target that is not natively encoded makes the segment's scratch incomplete.
    // (P3e: into any of its attachments, depth or colour)
    const auto taint = [&] {
        if (!g_seg.active || !g_seg.comparable) return;
        bool hits = g_seg.target != nullptr && v.depth == g_seg.target;
        for (std::size_t c = 0; c < 8 && !hits; ++c) hits = v.textures[c] != nullptr && std::find(g_seg.color.begin(), g_seg.color.end(), v.textures[c]) != g_seg.color.end();
        if (hits) {
            g_seg.comparable = false;
            ++s.tainted;
        }
    };
    // the RHI record of this draw: consumed by every PM4 draw that has one, eligible or not
    const std::uint64_t tl = observerTimer.t0;
    thread_local Aps5RhiDraw taken;
    const Aps5RhiDraw* recp = nullptr;
    bool selfCheck = false;  // P3i: Probe sent this packet to PM4 as a context's sparse self-check
    bool rampCheck = false;  // GX-RHI-CHECK-RAMP: NativeDraw sent it as a check of a newly ready recipe
    bool learnHint = false;  // GX-RHI-LEARN-SPARSE: NativeDraw fell back on disagreeing ambiguous sources
    std::uint64_t pgmSig = 0;  // GX-RHI-PGM-PICK: the packet's program signature (valid with sh)
    const std::uint32_t* sh = nullptr;  // the packet's SH registers (set by the packet loop for a recorded draw)
    const FfRegs* ffRegs = nullptr;     // the packet's fixed-function context registers (P3e context key)
    std::uint64_t tsig = 0;             // TargetSig of this draw (P3i: computed once)
    bool tsigValid = false;
    // P3f: the mesh path keys its record by the draw's own parameters (its DrawCommandPlan has no index range)
    const bool meshKey = v.meshPath && v.drawIndexed && !v.drawIndirect;
    if ((v.command != nullptr && v.command->indexedCall) || meshKey) {
        const Key k = meshKey ? Key{v.drawIndexAddress, v.drawIndexCount, std::max<std::uint32_t>(v.drawInstances, 1)}
                              : Key{v.command->indexAddress, v.command->guestIndexCount, v.command->instanceCount};
        const bool packet = t_packet.valid && t_packet.key == k;
        // P3i: the record Probe found for this packet is popped as is (one lock, no copy); else one locked take
        if (packet && t_peek.valid && t_peek.key == k && (t_peek.taken || PopRecord(k, t_peek.rec))) {
            recp = &t_peek.rec;
            selfCheck = t_peek.selfCheck;
            rampCheck = t_peek.ramp;
            learnHint = t_peek.learn;
            ++s.peekReused;
        } else if (TakeRecord(k, packet ? &t_packet : nullptr, taken)) {
            recp = &taken;
        }
        t_peek.valid = false;
        if (recp != nullptr) {
            NoteConsumed(*recp);
            // P3d: the pass instance is open on the PM4 path (a new one invalidates provisioned handles of earlier passes)
            if (v.targetPlan != nullptr) {
                tsig = TargetSig(*v.targetPlan);
                tsigValid = true;
                if (g_opened.Note(recp->passSeq, tsig)) ++g_passEpoch;
            }
        }
        if (packet) {
            sh = t_packet.sh.data();
            ffRegs = &t_packet.ff;
            pgmSig = t_packet.pgmSig;
        }
    }
    static const FfRegs kNoRegs{};
    static const Aps5RhiDraw kNoRecord{};
    const bool found = recp != nullptr;
    const Aps5RhiDraw& rec = found ? *recp : kNoRecord;
    // (t_packet stays readable for this draw: invalid for any later draw of the packet)
    t_packet.valid = false;
    if (tl != 0) s.pm4LookupNs += (NowNs() - tl) * PhaseSample();
    // eligibility: the depth-only class the native path covers
    const bool depthOnly = !v.anyColor && v.depth != nullptr && v.plan->depthFormat.depthFormat != Mtl::PixelFormatInvalid;
    // P3e classes: depth-only without pixel-stage bindings (P3c/P3d), and "base": colour targets or a bound pixel stage
    // (base pass, masked depth), with the PS binding rebuilt by the recipe (APS5_RHI_NATIVE_BASE=0: PM4 only)
    const bool base = !depthOnly || v.fragmentBindings;
    if (base && !BaseOn()) {
        if (!depthOnly) ++s.notDepthOnly;
        else ++s.fragBind;
        taint();
        return;
    }
    if (!v.anyColor && v.depth == nullptr) { ++s.notDepthOnly; taint(); return; }  // no attachment
    // P3f: mesh-path draws (NGG) of one direct grid: the mesh stage is bound like the VS, drawn with drawMeshThreadgroups
    if (v.meshPath && !MeshOn()) { ++s.mesh; taint(); return; }
    if (v.meshPath && (!v.drawIndexed || v.drawIndirect || !v.meshSingleChunk || v.meshGroups == 0)) { ++s.meshOther; taint(); return; }
    if (v.plan->passes.size() != 1 || v.pipeline == nullptr) { ++s.passes2; taint(); return; }
    if (!v.meshPath && (!v.command->indexedCall || !v.command->inPlace)) { ++s.notIndexed; taint(); return; }
    if (v.hostIndices) { ++s.hostIdx; taint(); return; }
    if (v.fragmentBindings && (v.fsProgram == nullptr || v.fsReflection == nullptr)) { ++s.fragBind; taint(); return; }
    if (v.fsStores) { ++s.fsStores; taint(); return; }
    if (v.vsTextures) { ++s.vsTex; taint(); return; }
    // P3f: array / mip / 3D attachments are eligible. The native draw binds the context's continuation plan (level, slice,
    // depth plane and layers as the PM4 draw's) through the same BindRenderTargets. rhi3e excluded every attachment
    // that was not a 2D texture of one layer ("layered", ~75k per 10 s: every colour target surface is a 2D-array
    // texture, HostTargets.cpp), so almost no base-pass draw ever reached the base class. Only the verify re-encode
    // into scratch textures needs a plain 2D slice (Reencodable below).
    for (const auto& vb : v.vertexBuffers)
        if (vb.copy) { ++s.copyVb; taint(); return; }
    ++s.eligible;
    if (base) ++s.eligibleBase;
    if (v.meshPath) ++s.eligibleMesh;
    // (a statistic: P3i samples every 16th eligible draw in APS5_RHI_NATIVE=1, three Objective-C calls per attachment)
    if (NativeMode() != 1 || (s.eligible & 15u) == 0)
        for (const auto* t : v.textures)
            if (t != nullptr && (t->textureType() != MTL::TextureType2D || t->arrayLength() > 1 || t->mipmapLevelCount() > 1)) {
                s.eligibleLayered += NativeMode() == 1 ? 16 : 1;
                break;
            }

    if (!found) {
        ++s.unmatched;
        taint();
        return;
    }
    ++s.matched;
    if (!v.meshPath && (rec.baseVertex != v.command->baseVertex || rec.firstInstance != v.command->baseInstance)) ++s.argsMismatch;

    // ---- P3: learn the binding recipe and the pass context from this PM4 draw; check the recipe's prediction ----
    // P3g: the recipe of the variant pair this PM4 draw bound (see RecipeForVariant)
    VariantSet* variants = nullptr;
    Recipe* const variantRecipe = RecipeForVariant(rec, VariantId(v.vsReflection, v.fsReflection), &variants);
    thread_local Recipe overflow;  // a fifth variant of one key: not learned
    if (variantRecipe == nullptr) {
        // a variant the native pick cannot know about: it could take one of the four for this draw, so the key is PM4-only
        ++s.variantsOverflow;
        variants->unsafe = true;
        overflow = Recipe{};
        overflow.capable = false;
    }
    Recipe& rc = variantRecipe != nullptr ? *variantRecipe : overflow;
    // GX-RHI-CODE-KEY diagnostic: a record whose shader code is not the one its recipe learned under (0 with the key on;
    // with APS5_RHI_NATIVE_CODEKEY=0 it counts the PSO-address reuse the key now separates)
    if (rc.learns > 0 && (rec.vsCode != rc.vsCode || rec.psCode != rc.psCode)) ++s.codeMismatch;
    const bool multi = variants->keys.size() > 1;  // several variant recipes for this key (the native pick builds them)
    // P3i: the value table is filled only when something reads it (learning, a prediction, a pick among variants)
    thread_local ValueTable table;
    bool tableFilled = false;
    const auto fill = [&] {
        if (tableFilled) return;
        table.valid.reset();  // (FillTable sets every entry it marks valid)
        if (sh != nullptr) FillTable(table, rec, sh, t_packet.presentWords);
        else FillTable(table, rec, nullptr);
        tableFilled = true;
    };
    if (sh == nullptr) ++s.noUserData;
    // P3i: once a recipe is settled (ready, no ambiguous source), not capable or disabled, a PM4 draw of it has nothing to
    // teach (APS5_RHI_NATIVE=1). The observer then only pops the record, notes the pass as opened and refreshes the
    // context's per-batch handles; the prediction and the full context check run on the probe's 1-in-64 self-check
    // packets and on every 64th other PM4 draw of the recipe. Verify mode keeps every check on every draw.
    const bool native = NativeMode() == 1;
    const bool dead = !rc.capable || rc.disabled;
    // APS5_RHI_NATIVE=1: a ready recipe stops learning (P3d). Its PM4 draws are then sparse (first-of-pass, the probe's
    // 1-in-64 self-check, other fallbacks) and each one is a prediction check of the recipe.
    const bool settled = native && rc.Settled();
    // GX-RHI-LEARN-SPARSE: a ready recipe whose sources are still ambiguous learned on every PM4 draw (P3h; prof30: 48k
    // draws per 10 s, Learn 54 % of the observer, ~10 us each). Ambiguity is harmless to native draws (ResolveDwChecked
    // takes a value only where every candidate agrees, else the draw falls back), so such a recipe now learns on every
    // 8th PM4 draw, on self-check / ramp packets, and on every draw NativeDraw sent back for disagreeing candidates
    // (t_peek.learn): those are the draws that drop a wrong candidate. Its other PM4 draws are quiet like a settled one's.
    const bool sparse = native && SparseLearnOn() && !dead && rc.Ready() && rc.ambiguous && !selfCheck && !learnHint && (++rc.sparseCount & 7u) != 0;
    if (sparse) ++s.learnSparseSkipped;
    if (learnHint) ++s.learnHinted;
    const bool quiet = native && (dead || settled || sparse);
    if (native && rc.Ready() && !settled) ++s.learnAmbiguousReady;
    if (quiet) ++s.observerQuiet;
    if ((settled || sparse) && !learnHint) {  // (rhix3: a draw NativeDraw sent back to learn from learns, settled or not)
        ++s.learnSkippedSettled;
    } else if (!dead && sh != nullptr) {  // no user data (the packet loop did not see the record): nothing to learn from
        const std::uint64_t tLearn = NowNs();
        fill();
        Learn(rc, v, rec, table);
        ++s.learnDraws;
        const std::uint64_t dt = NowNs() - tLearn;
        s.learnNs += dt;
        s.learnMaxNs = std::max(s.learnMaxNs, dt);
    }
    const bool predictable = sh != nullptr && rc.capable && !rc.disabled && rc.learns >= 2;
    // (GX-RHI-LEARN-SPARSE: a sparse draw skips the learn only; its prediction still runs, as before)
    const bool predictDue = !quiet || sparse || selfCheck || (++rc.observerChecks & 63u) == 0;
    if (predictable && !predictDue) ++s.predictSkipped;
    if (predictable && predictDue) {
        const std::uint64_t tPredict = NowNs();
        fill();
        BuiltBinding pred;
        std::vector<std::vector<std::byte>> host;
        host.reserve(8);
        const SliceAlloc hostAlloc = [&](std::uint64_t n) {
            host.emplace_back(n);
            return Slice{host.back().data(), 0x10000ull * host.size(), nullptr, 0};
        };
        std::string why;
        std::vector<std::vector<std::uint32_t>> fsWords;
        // P3g: a build the recipe refuses (a source absent in this draw, a memory dword that was constant while learning
        // changed) is what the native path does too: it falls back. Not a misprediction; counted, the recipe kept.
        bool refused = false;
        if (!Build(rc, table, r, hostAlloc, pred)) {
            why = "build failed: " + pred.why;
            refused = true;
        } else if (rc.fs && (v.fsProgram == nullptr || !BuildFs(rc, table, r, &fsWords, why))) {
            refused = v.fsProgram != nullptr;
            why = v.fsProgram == nullptr ? std::string("no PS program in the PM4 draw") : "PS build failed: " + why;
        } else {
            if (rc.fs) ApplyFsAdjustments(rc, fsWords, r, pred.push);
            why = CompareBinding(pred, rc, v, &s.rebuiltAddr);
            if (why.empty() && rc.fs) {
                why = CompareFs(rc, fsWords, *v.fsProgram);
                ++(why.empty() ? s.fsPredictOk : s.fsPredictBad);
            }
        }
        if (rampCheck && !refused) ++s.rampPredicted;
        if (refused) {
            ++s.predictRefused;
            if (g_fallbackLogs++ < 40)
                std::fprintf(stderr, "[rhi-native] recipe pso 0x%llx (%s) refuses a PM4 draw (the native path falls back for it): %s\n", (unsigned long long)rec.pso,
                             rc.vsRefl != nullptr ? rc.vsRefl->mslEntry.c_str() : "?", why.c_str());
        } else if (why.empty()) {
            ++rc.predictOk;
            ++s.predictOk;
        } else {
            ++rc.predictBad;
            ++s.predictBad;
            if (rampCheck) ++s.rampBad;
            // P3d: relearn from scratch twice (a source that only matched by coincidence on the learn draws), then disable.
            // GX-RHI-RESET-DECAY (APS5_RHI_RESET_DECAY=0: off): a mismatch after >= 256 good predictions is a source that
            // moved (rhix boot: a VS buffer reallocated larger, "reset after 479 learns / 1062 ok ... V# pm4 50d30000
            // 00100080 00002400 .. rhi 45b00000 00100080 00012000"), not a coincidence: relearned without counting
            // towards the disable (it was DISABLED on the third such event: 4192 draws per 10 s on PM4)
            const bool longRun = ResetDecayOn() && rc.predictOk >= 256;
            if (longRun) ++s.resetDecayed;
            const bool reset = rc.badResets < 2 || longRun;
            if (g_mismatchLogs++ < 40)
                std::fprintf(stderr, "[rhi-native] recipe pso 0x%llx (%s) %s after %u learns / %llu ok: %s\n", (unsigned long long)rec.pso,
                             rc.vsRefl != nullptr ? rc.vsRefl->mslEntry.c_str() : "?", reset ? "reset" : "disabled", rc.learns, (unsigned long long)rc.predictOk, why.c_str());
            if (reset) {
                const auto resets = rc.resets, badResets = rc.badResets + (longRun ? 0u : 1u);
                auto pso = std::move(rc.pso);
                auto pgms = std::move(rc.pgms);
                rc = Recipe{};
                rc.resets = resets;
                rc.badResets = badResets;
                rc.pso = std::move(pso);
                rc.pgms = std::move(pgms);
                rc.why = "reset after a mismatch: " + why;  // (shown on the reason line while it relearns)
                ++s.recipeResets;
            } else {
                rc.disabled = true;
                rc.why = "disabled: " + why;
            }
        }
        const std::uint64_t dt = NowNs() - tPredict;
        s.predictNs += dt;
        s.predictMaxNs = std::max(s.predictMaxNs, dt);
    }
    // P3g: the selection check: the recipe a native draw of this record would use must be this draw's variant. (P3i: with
    // one variant the pick is that recipe by construction: counted without building.)
    if (sh != nullptr && variantRecipe != nullptr) {
        if (!multi) {
            if (rc.Ready()) ++s.selectOk;
        } else {
            fill();
            const Pick pk = PickRecipe(rec, &table, &r, &pgmSig);
            if (pk.rc != nullptr) {
                if (pk.rc == variantRecipe) {
                    ++s.selectOk;
                } else {
                    ++s.selectBad;
                    // GX-RHI-PGM-HEAL (APS5_RHI_PGM_HEAL=0: PM4-only as before): a program-signature pick is wrong when two
                    // variants share the signature; recording this draw's signature with its variant (below) makes the
                    // signature "several" from now on (the P3g / P3h rules decide it), so the key need not go PM4-only
                    // (rhix2: 7 keys, 1075 draws per 10 s PM4-only)
                    const bool heal = PgmHealOn() && pk.pgm == PgmPick::Picked;
                    if (heal) ++s.pgmHealed;
                    else variants->unsafe = true;
                    static std::uint32_t pickLogs = 0;  // (its own budget: mispredictions used up the shared one in rhix2)
                    if (pickLogs++ < 40)
                        std::fprintf(stderr, "[rhi-native] variant pick of pso 0x%llx: native would draw %s / %s, the PM4 draw bound %s / %s: %s\n", (unsigned long long)rec.pso,
                                     pk.rc->vsRefl != nullptr ? pk.rc->vsRefl->mslEntry.c_str() : "?", pk.rc->fsRefl != nullptr ? pk.rc->fsRefl->mslEntry.c_str() : "-",
                                     v.vsReflection != nullptr ? v.vsReflection->mslEntry.c_str() : "?", v.fsReflection != nullptr ? v.fsReflection->mslEntry.c_str() : "-",
                                     heal ? "program signature shared, picks by signature end for it" : pk.pgm == PgmPick::None ? "the key is PM4-only" : "the key is PM4-only (program rule off)");
                }
            }
        }
    }
    // P3h: this draw's specialisation selector belongs to the variant it bound (after the selection check, so that check
    // stays a prediction). P3i: only where a selector is ever read: the picks among several variants, and the builds of
    // a recipe with memory-sourced elements (BuildFs accepts a changed selecting constant by it) or still learning.
    // GX-RHI-PGM-PICK: this draw's programs belong to the variant it bound (after the selection check, which stays a
    // prediction)
    if (sh != nullptr && variantRecipe != nullptr) rc.pgms.Insert(pgmSig);
    const bool selectorsRead = multi || (!dead && (rc.fsMemElems != 0 || !settled));
    if (variantRecipe != nullptr && selectorsRead && rc.fs && !rc.fsElems.empty() && v.fsProgram != nullptr && rc.selectors.size() < Recipe::kMaxSelectors) {
        std::uint64_t sel = 0;
        if (FsSelectorOfProgram(rc, *v.fsProgram, sel)) rc.selectors.insert(sel);
    }
    // P3i: the context of a recipe the native path never draws (not capable, disabled) is not kept up (APS5_RHI_NATIVE=1)
    if (!(native && dead)) {
        const std::uint64_t tCtx = quiet ? 0 : NowNs();  // (P3i: no clock reads on a quiet draw)
        if (!tsigValid && v.targetPlan != nullptr) tsig = TargetSig(*v.targetPlan);
        LearnContext(v, rec, ffRegs != nullptr ? *ffRegs : kNoRegs, tsig, (settled || sparse) && !selfCheck);
        if (rec.passFirst && ffRegs != nullptr)  // GX-RHI-NATIVE-FIRST: what this context's PM4 first draws did
            if (PipeCtx* fc = FindContext(rec, *ffRegs, VariantId(v.vsReflection, v.fsReflection))) {
                if (FirstClean(v)) {
                    if (fc->firstClean++ == 0) fc->firstCleanFrame = rec.frame;
                    fc->lastCleanFrame = rec.frame;
                } else {
                    fc->firstClean = 0;  // a clear: PM4 first draws again until kFirstCleanMin clean ones
                    ++s.firstDirty;
                }
            }
        if (!quiet) s.ctxNs += NowNs() - tCtx;
    }
    if (!ShadowEncode()) return;  // APS5_RHI_NATIVE=1: the PM4 draws only teach the native path
    // the verify / shadow re-encode renders into 2D scratch textures (one level / slice of the PM4 attachment): a 3D,
    // cube or multisampled-array attachment or layered rendering is not re-encoded (the learning above still ran)
    Sub sub;
    if (!Reencodable(v, sub)) {
        ++s.layered;
        taint();
        return;
    }

    // VS argument data constancy per pipeline (would a per-key cache of the PM4 binding be valid?)
    {
        std::uint64_t hsh = Fnv(v.push, v.pushBytes);
        for (const auto& set : v.vsSets) hsh = Fnv(static_cast<const std::byte*>(set.buffer->contents()) + set.offset, set.bytes, hsh);
        auto [it, inserted] = g_bindHash.try_emplace(v.pipeline, hsh);
        if (!inserted) {
            if (it->second == hsh) ++s.bindSame;
            else ++s.bindChanged;
            it->second = hsh;
        }
    }

    // segment = the native draws of one RHI render pass into one set of PM4 attachments (see Segment for the two compare
    // modes). Every PM4 draw into its attachments meanwhile must be natively re-encoded, else it is not comparable.
    // P3f: an attachment is one level / slice of its texture (Sub); the scratch textures are 2D at that level's size.
    std::array<MTL::Texture*, 8> colors{};
    for (std::size_t c = 0; c < 8; ++c) colors[c] = v.textures[c];
    if (g_seg.active && (g_seg.target != v.depth || g_seg.color != colors || g_seg.passSeq != rec.passSeq || !(g_seg.sub == sub))) CloseSegment(r, false);
    OurBatch& b = Batch(r);
    bool seedDraw = false;  // this PM4 draw is in the seed blit: not re-encoded
    if (!g_seg.active) {
        g_seg.passSeq = rec.passSeq;
        g_seg.active = true;
        g_seg.sub = sub;
        g_seg.target = v.depth;
        if (g_seg.target != nullptr) g_seg.target->retain();
        g_seg.targetHandle = v.depthHandle;
        g_seg.color = colors;
        for (std::size_t c = 0; c < 8; ++c) {
            g_seg.colorHandle[c] = v.handles[c];
            if (colors[c] != nullptr) colors[c]->retain();
        }
        const bool anyColor = std::any_of(colors.begin(), colors.end(), [](MTL::Texture* t) { return t != nullptr; });
        const bool cleared = !anyColor && v.depth != nullptr && rec.passFirst && rec.depthClear && v.depthClear;
        // seeded: single-sampled attachments without a stencil plane (a copy of each attachment's level / slice), into
        // fresh scratch
        bool seedable = !cleared && v.stencil == nullptr;
        if (v.depth != nullptr) seedable = seedable && v.depth->sampleCount() == 1 && BytesPerPixel(v.depth->pixelFormat()) != 0 && v.depth->pixelFormat() != MTL::PixelFormatDepth32Float_Stencil8;
        for (auto* t : colors) seedable = seedable && (t == nullptr || t->sampleCount() == 1);
        if (cleared || seedable) {
            g_seg.reserved = ReserveCompare();
            if (!g_seg.reserved) ++s.compareSkipped;
        }
        g_seg.comparable = g_seg.reserved;
        g_seg.seeded = g_seg.reserved && !cleared;
        const auto fresh = [&](MTL::Texture* like, std::size_t i) {
            auto* d = MTL::TextureDescriptor::alloc()->init();
            d->setTextureType(MTL::TextureType2D);
            d->setPixelFormat(like->pixelFormat());
            d->setWidth(SubWidth(like, sub, i));
            d->setHeight(SubHeight(like, sub, i));
            d->setStorageMode(MTL::StorageModePrivate);
            d->setUsage(MTL::TextureUsageRenderTarget | MTL::TextureUsageShaderRead);
            auto* t = r.Device()->newTexture(d);
            d->release();
            if (t != nullptr) g_seg.owned.push_back(t);
            return t;
        };
        if (g_seg.seeded) {
            if (v.depth != nullptr) g_seg.depth = fresh(v.depth, 8);
            for (std::size_t c = 0; c < 8; ++c)
                if (colors[c] != nullptr) g_seg.colorScratch[c] = fresh(colors[c], c);
            bool ok = v.depth == nullptr || g_seg.depth != nullptr;
            for (std::size_t c = 0; c < 8; ++c) ok = ok && (colors[c] == nullptr || g_seg.colorScratch[c] != nullptr);
            if (ok) {
                // the PM4 attachments as this draw left them, into the scratch (in the PM4 batch, right behind the draw)
                std::vector<ResourceUse> reads;
                if (v.depth != nullptr) reads.push_back(ResourceUse{v.depthHandle, true, 0, UINT64_MAX, false});
                for (std::size_t c = 0; c < 8; ++c)
                    if (colors[c] != nullptr) reads.push_back(ResourceUse{v.handles[c], true, 0, UINT64_MAX, false});
                auto* blit = r.BlitEncoder(reads);
                const auto seed = [&](MTL::Texture* from, MTL::Texture* to, std::size_t i) {
                    blit->copyFromTexture(from, sub.slice[i], sub.level[i], MTL::Origin(0, 0, 0), MTL::Size(to->width(), to->height(), 1), to, 0, 0, MTL::Origin(0, 0, 0));
                };
                if (v.depth != nullptr) seed(v.depth, g_seg.depth, 8);
                for (std::size_t c = 0; c < 8; ++c)
                    if (colors[c] != nullptr) seed(colors[c], g_seg.colorScratch[c], c);
                seedDraw = true;
            } else {
                g_seg.comparable = false;
            }
        }
        if (!seedDraw) {
            if (v.depth != nullptr) {
                g_seg.depth = Scratch(r, SubWidth(v.depth, sub, 8), SubHeight(v.depth, sub, 8), v.depth->sampleCount(), v.depth->pixelFormat());
                if (v.stencil != nullptr)
                    g_seg.stencil = v.stencil == v.depth ? g_seg.depth : Scratch(r, SubWidth(v.stencil, sub, 8), SubHeight(v.stencil, sub, 8), v.stencil->sampleCount(), v.stencil->pixelFormat());
            }
            for (std::size_t c = 0; c < 8; ++c)
                if (colors[c] != nullptr) g_seg.colorScratch[c] = Scratch(r, SubWidth(colors[c], sub, c), SubHeight(colors[c], sub, c), colors[c]->sampleCount(), colors[c]->pixelFormat());
            g_seg.seeded = false;
        }
        ++s.segments;
        if (g_seg.comparable) ++s.comparableSegments;
    }
    if (seedDraw) {
        if (rec.passLast) CloseSegment(r, true);
        return;
    }

    // ---- staging copies (shadow-only: the PM4 ring slices are recycled before our command buffer runs) ----
    const std::uint64_t t0 = NowNs();
    std::vector<Ring> rings;
    auto addRing = [&](MTL::Buffer* buf) {
        if (buf == nullptr) return;
        for (const auto& ring : rings)
            if (ring.gpu == buf->gpuAddress()) return;
        rings.push_back(Ring{buf->gpuAddress(), buf->gpuAddress() + buf->length(), static_cast<const std::byte*>(buf->contents())});
    };
    for (const auto& set : v.vsSets) addRing(set.buffer);
    addRing(v.sizeTable);
    for (const auto& set : v.fsSets) addRing(set.buffer);
    addRing(v.fsSizeTable);
    struct BoundArg {
        MTL::Buffer* buffer;
        std::uint64_t offset;
        std::uint32_t index;
    };
    std::vector<BoundArg> sets, fsSets;
    std::optional<BoundArg> sizeTable, fsSizeTable;
    std::vector<std::byte> push;
    BuiltBinding built;
    bool usePredicted = false;
    if (NativeMode() == 2 && rc.Ready() && sh != nullptr) {
        // verify: the scratch draw gets the VS binding the recipe builds from the RHI record (what APS5_RHI_NATIVE=1
        // binds). The PS binding is the PM4 one copied: the recipe's PS words were compared with it word for word
        // (prediction check), and the native path binds them through the same device bind.
        const SliceAlloc arenaAlloc = [&](std::uint64_t n) {
            auto [buf, off] = Alloc(r, b, n);
            return Slice{static_cast<std::byte*>(buf->contents()) + off, buf->gpuAddress() + off, buf, off};
        };
        fill();
        usePredicted = Build(rc, table, r, arenaAlloc, built);
        if (usePredicted && rc.fs) {
            std::vector<std::vector<std::uint32_t>> fsWords;
            std::string why;
            usePredicted = BuildFs(rc, table, r, &fsWords, why);
            if (usePredicted) ApplyFsAdjustments(rc, fsWords, r, built.push);
        }
    }
    if (usePredicted) {
        ++s.predictedEncodes;
        for (const auto& set : built.sets) sets.push_back({set.slice.buffer, set.slice.offset, set.index});
        if (built.sizeTable) sizeTable = BoundArg{built.sizeTable->buffer, built.sizeTable->offset, 0};
        push = built.push;
    } else {
        ++s.copiedEncodes;
        for (const auto& set : v.vsSets) {
            auto [buf, off] = Alloc(r, b, set.bytes);
            CopyPatched(r, b, rings, static_cast<const std::byte*>(set.buffer->contents()) + set.offset, set.bytes, static_cast<std::byte*>(buf->contents()) + off, 64u << 10);
            sets.push_back({buf, off, set.index});
        }
        if (v.sizeTable != nullptr && v.sizeTableBytes != 0) {
            auto [buf, off] = Alloc(r, b, v.sizeTableBytes);
            std::memcpy(static_cast<std::byte*>(buf->contents()) + off, static_cast<const std::byte*>(v.sizeTable->contents()) + v.sizeTableOffset, v.sizeTableBytes);
            sizeTable = BoundArg{buf, off, 0};
        }
        push.assign(v.pushBytes, std::byte{0});
        if (v.pushBytes != 0) CopyPatched(r, b, rings, v.push, v.pushBytes, push.data(), 4u << 10);
    }
    for (const auto& set : v.fsSets) {
        auto [buf, off] = Alloc(r, b, set.bytes);
        CopyPatched(r, b, rings, static_cast<const std::byte*>(set.buffer->contents()) + set.offset, set.bytes, static_cast<std::byte*>(buf->contents()) + off, 64u << 10);
        fsSets.push_back({buf, off, set.index});
    }
    if (v.fsSizeTable != nullptr && v.fsSizeTableBytes != 0) {
        auto [buf, off] = Alloc(r, b, v.fsSizeTableBytes);
        std::memcpy(static_cast<std::byte*>(buf->contents()) + off, static_cast<const std::byte*>(v.fsSizeTable->contents()) + v.fsSizeTableOffset, v.fsSizeTableBytes);
        fsSizeTable = BoundArg{buf, off, 0};
    }
    const std::uint64_t t1 = NowNs();
    s.stageNs += t1 - t0;

    // ---- native encode from the RHI record (timed) ----
    if (b.encoder == nullptr) {
        auto* pass = MTL::RenderPassDescriptor::alloc()->init();
        const bool first = g_seg.draws == 0 && !g_seg.seeded;
        if (g_seg.depth != nullptr) {
            auto* d = pass->depthAttachment();
            d->setTexture(g_seg.depth);
            d->setLoadAction(first ? MTL::LoadActionClear : MTL::LoadActionLoad);
            d->setClearDepth(v.depthClear ? v.clearDepth : 0.0);
            d->setStoreAction(MTL::StoreActionStore);
        }
        if (g_seg.stencil != nullptr) {
            auto* st = pass->stencilAttachment();
            st->setTexture(g_seg.stencil);
            st->setLoadAction(first ? MTL::LoadActionClear : MTL::LoadActionLoad);
            st->setClearStencil(v.stencilClear ? v.clearStencil : 0);
            st->setStoreAction(MTL::StoreActionStore);
        }
        MTL::Texture* any = g_seg.depth;
        for (std::size_t c = 0; c < 8; ++c) {
            if (g_seg.colorScratch[c] == nullptr) continue;
            auto* ca = pass->colorAttachments()->object(c);
            ca->setTexture(g_seg.colorScratch[c]);
            ca->setLoadAction(MTL::LoadActionLoad);  // seeded, or garbage in a segment that is not compared
            ca->setStoreAction(MTL::StoreActionStore);
            if (any == nullptr) any = g_seg.colorScratch[c];
        }
        pass->setRenderTargetWidth(any->width());
        pass->setRenderTargetHeight(any->height());
        b.encoder = b.cb->renderCommandEncoder(pass);
        pass->release();
    }
    auto* e = b.encoder;
    const auto& plan = *v.plan;
    e->setRenderPipelineState(v.pipeline);
    Keep(b, v.pipeline);
    SetFixedFunction(r, e, plan);
    const bool mesh = v.meshPath;  // P3f: the mesh stage takes the "VS" binding
    const auto stages = MTL::RenderStageVertex | MTL::RenderStageFragment | (mesh ? MTL::RenderStageMesh : MTL::RenderStages(0));
    for (const auto& a : sets) mesh ? e->setMeshBuffer(a.buffer, a.offset, a.index) : e->setVertexBuffer(a.buffer, a.offset, a.index);
    if (sizeTable) mesh ? e->setMeshBuffer(sizeTable->buffer, sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex) : e->setVertexBuffer(sizeTable->buffer, sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
    for (const auto& a : fsSets) e->setFragmentBuffer(a.buffer, a.offset, a.index);
    if (fsSizeTable) e->setFragmentBuffer(fsSizeTable->buffer, fsSizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
    if (v.vsPush) mesh ? e->setMeshBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex) : e->setVertexBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    if (v.fsPush) e->setFragmentBytes(push.data(), push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    for (auto& a : b.arenas)
        if (b.used.insert(a.buffer).second) e->useResource(a.buffer, MTL::ResourceUsageRead, stages);
    // windows the argument data reaches (BDA): resident for our encoder, alive until our buffer completed
    std::vector<ResourceUse> windows = v.uses != nullptr ? *v.uses : std::vector<ResourceUse>{};
    windows.insert(windows.end(), built.uses.begin(), built.uses.end());
    if (v.fsUses != nullptr) windows.insert(windows.end(), v.fsUses->begin(), v.fsUses->end());
    {
        for (const auto& u : windows) {
            if (u.texture || u.host) continue;
            auto* wb = r.WindowBuffer(u.resource);
            if (wb == nullptr || !b.used.insert(wb).second) continue;
            Keep(b, wb);
            e->useResource(wb, MTL::ResourceUsageRead, stages);
        }
    }
    // P3e: the textures the PS argument buffers reference (copied above): resident, alive until our buffer completed
    for (auto* t : v.fsTextures) {
        if (t == nullptr || !b.used.insert(t).second) continue;
        Keep(b, t);
        e->useResource(t, MTL::ResourceUsageRead, MTL::RenderStageFragment);
    }
    // vertex streams: the RHI V#s mapped onto the PM4 layout's slots (binding = stream base, Metal adds stride * index)
    bool ok = true;
    for (const auto& vb : v.vertexBuffers) {
        std::uint64_t va = 0;
        for (std::uint32_t j = 0; j < rec.nStreams && j < APS5_RHI_MAX_STREAMS; ++j) {
            const auto& st = rec.streams[j];
            if (st.va == vb.guestAddress) { va = st.va; ++s.vbExact; break; }
            const std::uint64_t span = std::max<std::uint64_t>(std::uint64_t(st.stride) * st.records, st.stride);
            if (vb.guestAddress > st.va && vb.guestAddress < st.va + span) { va = vb.guestAddress; ++s.vbOffset; break; }
        }
        if (va == 0) { ++s.vbMiss; va = vb.guestAddress; }
        const auto ref = r.ReferenceGuest(va, vb.guestEnd - vb.guestAddress);
        auto* buf = ref ? r.WindowBuffer(ref->window) : nullptr;
        if (buf == nullptr) { ok = false; break; }
        if (b.used.insert(buf).second) Keep(b, buf);
        e->setVertexBuffer(buf, ref->offset, vb.slot);
    }
    if (mesh) {
        // P3f: the grid the native path computes from the record and the context's mesh plan (checked against the PM4 one)
        const auto groups = MeshGroups(MeshPlanConfig{v.meshInputPrimitive, v.meshPrimitivesPerGroup}, rec);
        if (groups.groups != v.meshGroups || groups.instances != v.meshInstances) ok = false;  // (counted by LearnContext)
        if (ok) {
            e->drawMeshThreadgroups(MTL::Size::Make(groups.groups, groups.instances, 1), MTL::Size::Make(1, 1, 1), MTL::Size::Make(v.meshWorkgroup[0], v.meshWorkgroup[1], v.meshWorkgroup[2]));
            ++g_seg.draws;
            ++s.encoded;
        } else {
            ++s.refFail;
        }
        const std::uint64_t dt = NowNs() - t1;
        s.encodeNs += dt;
        s.encodeMaxNs = std::max(s.encodeMaxNs, dt);
        if (!ok && g_seg.comparable) { g_seg.comparable = false; ++s.tainted; }
        if (rec.passLast) CloseSegment(r, true);
        return;
    }
    const std::uint64_t indexBytes = std::uint64_t(rec.indexCount) * (rec.index32 ? 4 : 2);
    const auto iref = ok ? r.ReferenceGuest(rec.indexAddress, indexBytes) : std::nullopt;
    auto* ib = iref ? r.WindowBuffer(iref->window) : nullptr;
    if (ib == nullptr || (iref->offset & 3) != 0) ok = false;
    if (!ok) {
        ++s.refFail;
    } else {
        if (b.used.insert(ib).second) Keep(b, ib);
        e->drawIndexedPrimitives(static_cast<MTL::PrimitiveType>(v.command->primitive), rec.indexCount, rec.index32 ? MTL::IndexTypeUInt32 : MTL::IndexTypeUInt16, ib,
                                 iref->offset, rec.numInstances, rec.baseVertex, rec.firstInstance);
        ++g_seg.draws;
        ++s.encoded;
    }
    const std::uint64_t dt = NowNs() - t1;
    s.encodeNs += dt;
    s.encodeMaxNs = std::max(s.encodeMaxNs, dt);
    if (!ok && g_seg.comparable) { g_seg.comparable = false; ++s.tainted; }
    // the RHI pass's last draw: the PM4 attachments now hold exactly this pass's result -> compare (rate-limited)
    if (rec.passLast) CloseSegment(r, true);
}


}  // namespace

namespace {
// Probe timing (Recorded + Probe of a packet), with the window print. (GX-RHI-PHASE-SAMPLE: 1 call in PhaseSample(),
// scaled)
struct ProbeTimer {
    Stats& s;
    std::uint64_t t0;
    static std::uint64_t Start() {
        static thread_local std::uint32_t tick = 0;
        return ++tick % PhaseSample() == 0 ? NowNs() : 0;
    }
    ProbeTimer() : s(g_s), t0(Start()) {}
    ~ProbeTimer() {
        if (t0 != 0) s.probeNs += (NowNs() - t0) * PhaseSample();
    }
};
}  // namespace

bool Recorded(const NativeDrawInput& in) {
    Stats& s = g_s;
    ProbeTimer timer;
    ++s.probes;
    MaybePrint();
    t_probe.valid = false;
    t_peek.valid = false;
    if (!in.indexed || in.indirect) { ++s.notCandidate; return false; }
    const Key key{in.indexAddress, in.indexCount, std::max<std::uint32_t>(in.instanceCount, 1)};
    if (!HasRecord(key)) { ++s.notCandidate; return false; }  // not a recorded draw (P3i: no record copy)
    return true;
}

std::span<const std::uint16_t> FixedFunctionRegisters() { return kFfRegs; }

NativeResult Probe(const NativeDrawInput& in) {
    Stats& s = g_s;
    ProbeTimer timer;
    t_probe.valid = false;
    const Key key{in.indexAddress, in.indexCount, std::max<std::uint32_t>(in.instanceCount, 1)};
    if (!t_packet.valid || !(t_packet.key == key)) return NativeResult::Fallback;
    t_peek.valid = false;
    if (TakeOnceOn()) {
        if (!TakeRecord(key, &t_packet, t_peek.rec)) return NativeResult::Fallback;
        t_peek.taken = true;
    } else {
        auto rec = PeekRecord(key, &t_packet);
        if (!rec) return NativeResult::Fallback;
        t_peek.rec = *rec;
        t_peek.taken = false;
    }
    t_peek.valid = true;
    t_peek.key = key;
    t_peek.selfCheck = false;
    t_peek.ramp = false;
    t_peek.learn = false;
    const auto& d = t_peek.rec;
    if (CtxLogOn()) DiagRhiKey(d, t_packet.ff);
    // the class of the record: a colour pass, or a PSO whose (first) recipe binds a pixel stage
    bool fsKey = false;
    if (const auto vit = g_variants.find(RecipeKey(d)); vit != g_variants.end() && !vit->second.keys.empty())
        if (const auto rit = g_recipes.find(vit->second.keys.front()); rit != g_recipes.end()) fsKey = rit->second.fs;
    t_baseClass = d.colorTargets > 0 || fsKey;
    if (NativeMode() != 1) return NativeResult::Fallback;                // verify / shadow: classification + timing only
    if (t_baseClass && !BaseOn()) { ++s.fbBaseOff; return NativeResult::Fallback; }
    if (d.passFirst && !NativeFirstOn()) { ++s.fbFirst; return NativeResult::Fallback; }    // the pass's first draw sets targets / clears up
    // (P3d: draws inside an occlusion query bracket are drawn natively too; NativeDraw counts them like Draw does)
    // P3g: the recipe (and so the variant, and the context) first. Several variants: decided by NativeDraw (it builds).
    const Pick pk = PickRecipe(d, nullptr, nullptr, &t_packet.pgmSig);
    if (pk.why == PickWhy::Unsafe) { ++s.pickUnsafe; return NativeResult::Fallback; }
    // GX-RHI-PGM-PICK counters (one per native candidate: NativeDraw reuses a pick made here)
    switch (pk.pgm) {
        case PgmPick::Picked: ++s.pickProgram; break;
        case PgmPick::Narrowed: ++s.pickProgramNarrowed; break;
        case PgmPick::Unknown: ++s.pickProgramUnknown; break;
        case PgmPick::NotReady: ++s.pickProgramNotReady; break;
        case PgmPick::None: break;
    }
    if (pk.why == PickWhy::UnknownProgram) return NativeResult::Fallback;  // no variant drew these programs yet: PM4 teaches
    Recipe* rc = pk.rc;
    PipeCtx* c = nullptr;
    if (rc == nullptr && pk.why == PickWhy::Ambiguous) {
        // several variants: the first ready one with a usable context stands in for the checks below
        for (const auto k : g_variants[RecipeKey(d)].keys) {
            const auto rit = g_recipes.find(k);
            if (rit == g_recipes.end() || !rit->second.Ready()) continue;
            if (PipeCtx* x = FindContext(d, t_packet.ff, VariantId(rit->second.vsRefl, rit->second.fsRefl)); x != nullptr && x->pipeline != nullptr) {
                c = x;
                break;
            }
        }
        if (c == nullptr) { ++s.fbNoCtx; return NativeResult::Fallback; }
    } else {
        if (rc == nullptr) {
            ++s.fbRecipe;
            if (g_notReady.size() < 4096) ++g_notReady[RecipeKey(d)];
            return NativeResult::Fallback;
        }
        c = FindContext(d, t_packet.ff, VariantId(rc->vsRefl, rc->fsRefl));
        if (c == nullptr || c->pipeline == nullptr) { ++s.fbNoCtx; return NativeResult::Fallback; }
    }
    if (c->unstable) { ++s.fbUnstable; return NativeResult::Fallback; }
    if (d.passFirst && (!NativeFirstAllowed(*c, d) || (++c->firstProbes % kFirstCheckEvery) == 0)) { ++s.fbFirst; return NativeResult::Fallback; }  // (GX-RHI-NATIVE-FIRST)
    if (!d.passFirst && !g_opened.Opened(d.passSeq, c->targetSig)) {
        ++s.fbNotOpened;
        if (!g_opened.Seen(d.passSeq)) ++s.fbNotOpenedUnseen;  // (P3f: no PM4 draw of this pass instance yet, vs. other attachments)
        return NativeResult::Fallback;
    }
    if (c->mesh && !MeshOn()) { ++s.fbMesh; return NativeResult::Fallback; }
    if (rc != nullptr && (rc->vsRefl != c->vsRefl || rc->fsRefl != c->fsRefl)) { ++s.fbVariant; return NativeResult::Fallback; }  // (by construction now)
    if ((++c->probes & 63) == 0) {  // sparse self-check on the PM4 path
        ++s.fbSelfCheck;
        t_peek.selfCheck = true;  // (P3i: the observer runs its full checks for this packet)
        return NativeResult::Fallback;
    }
    // P3g: NativeDraw of this packet reuses the record and, for one variant, the recipe and context found here
    t_probe.valid = true;
    t_probe.key = key;
    t_probe.rc = rc;
    t_probe.ctx = rc != nullptr ? c : nullptr;
    return NativeResult::Drawn;  // worth taking the GPU mutex for
}

void SetPacketUserData(const NativeDrawInput& in, const std::uint32_t* sh, const bool* present, const std::uint32_t* ff, const bool* ffPresent) {
    t_packet.valid = true;
    t_packet.key = Key{in.indexAddress, in.indexCount, std::max<std::uint32_t>(in.instanceCount, 1)};
    std::memcpy(t_packet.sh.data(), sh, sizeof(std::uint32_t) * kShRegs);
    // (GX-RHI-TABLE-WORDS: presence as words, 8 bools at a time; P3i set a 512-bit bitset bit by bit)
    auto& words = t_packet.presentWords;
    for (std::size_t k = 0; k < words.size(); ++k) {
        std::uint64_t x = 0;
        for (std::size_t g = 0; g < 8; ++g) {
            // 8 bools (bytes 0 / 1) -> 8 bits: the multiply gathers each byte's low bit into the top byte
            std::uint64_t b8;
            std::memcpy(&b8, present + k * 64 + g * 8, 8);
            x |= (((b8 & 0x0101010101010101ull) * 0x0102040810204080ull) >> 56) << (g * 8);
        }
        words[k] = x;
    }
    t_packet.ff = FfRegs{};
    if (ff != nullptr && ffPresent != nullptr) {
        for (std::size_t i = 0; i < kFfRegCount; ++i) {
            t_packet.ff.v[i] = ff[i];
            if (ffPresent[i]) t_packet.ff.present.set(i);
        }
        FfRegKey(t_packet.ff);
    }
    t_packet.pixelSkip = PixelSkipRegs{};
    t_packet.pgmSig = ProgramSig(t_packet.sh.data(), words, t_packet.ff, t_packet.pixelSkip);
}
std::span<const std::uint16_t> ProgramRegisters() { return kPixelSkipRegs; }
void SetPacketProgramRegisters(const std::uint32_t* v, const bool* present) {
    if (!t_packet.valid) return;
    auto& px = t_packet.pixelSkip;
    for (std::size_t i = 0; i < kPixelSkipRegs.size(); ++i) {
        px.v[i] = v[i];
        px.present[i] = present[i];
    }
    px.valid = true;
    t_packet.pgmSig = ProgramSig(t_packet.sh.data(), t_packet.presentWords, t_packet.ff, px);
}

namespace {
// GX-RHI-REF-MEMO (APS5_RHI_REF_MEMO=0: off): the vertex / index buffer window references of native draws by (address,
// requested end), reused while the batch serial and the mapping generation are those of the translation and the window
// lives (the GX-BIND-CACHE CachedBuffer rule: the same window, offset and clipped size). prof30: ReferenceGuest
// (GuestMemoryMap::Reference + spanOf + MappingEnd) was 8.5 % of NativeDraw. Direct-mapped, 256 entries, CP thread only.
struct RefMemoEntry {
    std::uint64_t address = 0, end = 0, serial = 0, generation = 0, bytes = 0;
    GuestReference ref{};
    bool clip = false;
};
std::array<RefMemoEntry, 256> g_refMemo;
// [address, min(end, the mapping's end)): the reference and its byte count; nullopt when not GPU mapped
std::optional<std::pair<GuestReference, std::uint64_t>> MemoReference(MetalRuntime& r, std::uint64_t address, std::uint64_t end, bool clip) {
    auto& m = g_refMemo[static_cast<std::size_t>(((address >> 4) ^ (end * 0x9e3779b97f4a7c15ull >> 40)) & 255u)];
    const std::uint64_t generation = r.Guest().Generation();
    if (RefMemoOn() && r.BatchOpen() && m.serial == r.OpenSerial() && m.address == address && m.end == end && m.clip == clip && m.generation == generation && r.Guest().Window(m.ref.window) != nullptr) {
        ++g_s.vbRefReused;
        return std::make_pair(m.ref, m.bytes);
    }
    std::uint64_t stop = end;
    if (clip)
        if (const auto mapEnd = r.Guest().MappingEnd(address); mapEnd > address && stop > mapEnd) stop = mapEnd;
    if (stop <= address) return std::nullopt;
    const auto ref = r.ReferenceGuest(address, stop - address);
    if (!ref) return std::nullopt;
    if (RefMemoOn() && r.BatchOpen()) m = RefMemoEntry{address, end, r.OpenSerial(), r.Guest().Generation(), stop - address, *ref, clip};
    return std::make_pair(*ref, stop - address);
}
// GX-RHI-NOTE-DEDUP (APS5_RHI_NOTE_DEDUP=0: off): AccessTracker::Note merges a range into its batch's sorted list (a
// binary search and often a vector insert, ~80 ns; rhix bench); a range the same batch already holds is a no-op there.
// The ranges native draws noted in the open serial, direct-mapped: a repeat (mesh streams, index ranges and UB ring
// slots recur within a batch) skips the call.
struct NotedRange {
    std::uint64_t serial = 0, begin = 0, end = 0;
    bool write = false;
};
std::array<NotedRange, 512> g_noted;
bool NotedBefore(std::uint64_t serial, std::uint64_t begin, std::uint64_t end, bool write) {
    if (!NoteDedupOn() || serial == 0) return false;
    auto& n = g_noted[static_cast<std::size_t>(((begin >> 4) ^ (end * 0x9e3779b97f4a7c15ull >> 41) ^ (write ? 0x155u : 0u)) & 511u)];
    if (n.serial == serial && n.begin == begin && n.end == end && n.write == write) return true;
    n = NotedRange{serial, begin, end, write};
    return false;
}
}  // namespace

NativeResult NativeDraw(MetalRuntime& r, const NativeDrawInput& in, const NativeHooks& hooks) {
    Stats& s = g_s;
    t_phased = -1;
    t_buildWantsLearn = false;
    if (NativeMode() != 1 || !in.indexed || in.indirect || !t_packet.valid) return NativeResult::Fallback;
    const Key key{in.indexAddress, in.indexCount, std::max<std::uint32_t>(in.instanceCount, 1)};
    if (!(t_packet.key == key)) return NativeResult::Fallback;
    // P3g phase clock: [0] lookup [1] provision [2] table [3] streams [4] vs-build [5] ps-build [6] ps-bind [7] encode [8] notes
    // (GX-RHI-PHASE-SAMPLE: on 1 native candidate in PhaseSample(); the line's averages are over the sampled draws)
    static thread_local std::uint32_t phaseTick = 0;
    const bool timed = ++phaseTick % PhaseSample() == 0;
    std::array<std::uint64_t, 10> ph{};
    std::uint64_t tp = timed ? NowNs() : 0;
    const auto mark = [&](int i) {
        if (!timed) return;
        const auto now = NowNs();
        ph[static_cast<std::size_t>(i)] += now - tp;
        tp = now;
    };
    // the record, recipe and context Probe found for this packet (no second queue lookup / record copy)
    std::optional<Aps5RhiDraw> fresh;
    const Aps5RhiDraw* dp = nullptr;
    const bool cached = t_probe.valid && t_probe.key == key && t_peek.valid && t_peek.key == key;
    if (cached) {
        dp = &t_peek.rec;
        ++s.probeCacheHits;
    } else {
        fresh = PeekRecord(key, &t_packet);
        if (!fresh) return NativeResult::Fallback;
        dp = &*fresh;
    }
    const auto& d = *dp;
    if (d.passFirst && !NativeFirstOn()) return NativeResult::Fallback;
    // a candidate NativeDraw hands to the PM4 path with a note for the observer (ramp / stream check, learn draw): an
    // uncached record is still in its queue, every note starts clear
    const auto peekForPm4 = [&] {
        if (!cached) {
            t_peek.rec = d;
            t_peek.key = key;
            t_peek.valid = true;
            t_peek.taken = false;
            t_peek.selfCheck = t_peek.ramp = t_peek.learn = false;
        }
    };
    thread_local ValueTable table;
    bool tableFilled = false;
    Pick pk;
    if (cached && t_probe.rc != nullptr) {
        pk.rc = t_probe.rc;
        pk.why = PickWhy::Picked;
    } else {
        pk = PickRecipe(d, nullptr, nullptr, &t_packet.pgmSig);
        if (pk.why == PickWhy::Ambiguous) {
            // several variants of the key: the recipe whose PS build accepts the draw while the others refuse it
            table.valid.reset();  // (FillTable sets every entry it marks valid: no 16 KiB clear per draw)
            FillTable(table, d, t_packet.sh.data(), t_packet.presentWords);
            tableFilled = true;
            ++s.pickMulti;
            pk = PickRecipe(d, &table, &r, &t_packet.pgmSig);
        }
    }
    if (pk.rc == nullptr) {
        if (t_buildWantsLearn) {  // (rhix3: a variant's build refused for something the PM4 draw teaches)
            peekForPm4();
            t_peek.learn = true;
        }
        if (pk.why == PickWhy::Ambiguous) {
            ++s.pickAmbiguous;
            if (g_ambiguousKeys.size() < 4096) ++g_ambiguousKeys[RecipeKey(d)];
        }
        else if (pk.why == PickWhy::Refused) ++s.pickRefused;
        else if (pk.why == PickWhy::Unsafe) ++s.pickUnsafe;
        return NativeResult::Fallback;
    }
    Recipe& rc = *pk.rc;
    PipeCtx* c = cached && t_probe.ctx != nullptr && t_probe.rc == pk.rc ? t_probe.ctx : FindContext(d, t_packet.ff, VariantId(rc.vsRefl, rc.fsRefl));
    t_probe.valid = false;
    if (c == nullptr || c->pipeline == nullptr || c->unstable || !rc.Ready() || rc.vsRefl != c->vsRefl || rc.fsRefl != c->fsRefl) return NativeResult::Fallback;
    if (rc.fs && (!BaseOn() || !hooks.bindFragment || rc.fsTemplate == nullptr || rc.fsRefl == nullptr)) return NativeResult::Fallback;
    if (d.passFirst ? !NativeFirstAllowed(*c, d) : !g_opened.Opened(d.passSeq, c->targetSig)) return NativeResult::Fallback;
    // occlusion diagnostics (trace / always-pass / cull-none / depth-clamp) change counted draws: those stay on PM4
    if (hooks.pm4OnlyCounting && hooks.pm4OnlyCounting()) { ++s.fbQuery; return NativeResult::Fallback; }
    // GX-NOEFFECT-DRAW / GX-EARLY-RETIRE parity (RhiNativeKeys.hpp ContinuationStores): no attachment store and not
    // counting = no effect, retired here exactly as the PM4 path would (P3c drew these: extra GPU work, no result).
    static const bool noEffectOff = std::getenv("APS5_NO_NOEFFECT_DRAW") != nullptr || std::getenv("APS5_TARGET_ALWAYS_DIRTY") != nullptr;
    if (!noEffectOff && !ContinuationStores(c->plan, c->cont) && !(hooks.counting && hooks.counting())) {
        if (d.passFirst && g_opened.Note(d.passSeq, c->targetSig)) ++g_passEpoch;  // (GX-RHI-NATIVE-FIRST: the pass is open)
        if (!(cached && t_peek.taken)) PopRecord(key, d);
        NoteConsumed(d);
        t_packet.valid = false;
        t_peek.valid = false;
        ++s.nativeRetired;
        ++s.nativeDrawn;
        return NativeResult::Drawn;
    }
    // GX-RHI-CHECK-RAMP (see Recipe::rampStep): this candidate goes to PM4 as a prediction check of the newly ready recipe
    // (and a full context check). The observer finds it by t_peek.selfCheck. Steady state: one compare per draw.
    if (RampOn() && rc.rampStep < Recipe::kRampSteps) {
        if (rc.rampSince >= Recipe::RampGap(rc.rampStep)) {
            rc.rampSince = 0;
            ++rc.rampStep;
            ++s.rampChecks;
            peekForPm4();
            t_peek.selfCheck = true;
            t_peek.ramp = true;
            return NativeResult::Fallback;
        }
        ++rc.rampSince;
    }
    if (r.StagingNearlyFull() || r.TransientsNearlyFull()) { ++s.fbStaging; return NativeResult::Fallback; }  // the PM4 path submits here
    // GX-RHI-NATIVE-FIRST: this draw opens its pass instance (a new provisioning epoch: the targets are provisioned below)
    if (d.passFirst) {
        if (g_opened.Note(d.passSeq, c->targetSig)) ++g_passEpoch;
        ++s.nativeFirst;
    }
    mark(0);
    // a later batch: the pass's targets are provisioned again for this batch (a continuation, no clears)
    if (!r.BatchOpen() || c->serial != r.OpenSerial() || c->provEpoch != g_passEpoch) {
        const auto pkey = ProvisionKey(c->targetSig, c->storesTo);
        const auto shared = g_provisioned.find(pkey);
        if (r.BatchOpen() && shared != g_provisioned.end() && shared->second.serial == r.OpenSerial() && shared->second.epoch == g_passEpoch) {
            c->handles = shared->second.handles;  // another context of the pass (or its PM4 draw) provisioned them in this batch
            c->textures = shared->second.textures;
            ++s.provisionShared;
        } else {
            if (!hooks.provision || !hooks.provision(c->cont, c->surfaces, c->storesTo, c->handles, c->textures)) { ++s.fbProvision; return NativeResult::Fallback; }
            ++s.reprovisions;
            NoteProvisioned(pkey, r.OpenSerial(), c->handles, c->textures);
        }
        c->serial = r.OpenSerial();
        c->provEpoch = g_passEpoch;
    }
    mark(1);
    if (!tableFilled) {
        table.valid.reset();
        FillTable(table, d, t_packet.sh.data(), t_packet.presentWords);
    }
    mark(2);
    // vertex and index buffers: the RHI stream V#s and index range
    struct Vb {
        MTL::Buffer* buffer;
        std::uint64_t offset;
        std::uint32_t slot;
    };
    thread_local std::vector<Vb> vbs;
    thread_local std::vector<ResourceUse> uses;
    thread_local std::vector<BuiltBinding::Access> reads;
    vbs.clear();
    uses.clear();
    reads.clear();
    // a stream binding [address, its V# extent clipped to the guest mapping) (a records count past the allocation made
    // ReferenceGuest fail: "ref"); GX-RHI-VB-CANDS: `address` may lie past the stream's base by the attribute offset
    const auto bindStream = [&](std::uint32_t slot, std::uint64_t address, std::uint64_t extentEnd) {
        const auto ref = MemoReference(r, address, extentEnd, true);
        auto* buf = ref ? r.WindowBuffer(ref->first.window) : nullptr;
        if (buf == nullptr || (VbCandsOn() && (ref->first.offset & 3u) != 0)) return false;  // (Metal: 4-byte vertex buffer offsets)
        const std::uint64_t end = address + ref->second;
        vbs.push_back({buf, ref->first.offset, slot});
        uses.push_back(ResourceUse{ref->first.window, false, address, end, false});
        reads.push_back({address, end});
        return true;
    };
    if (VbCandsOn()) {
        for (const auto& vs : c->vbSlots) {
            std::uint64_t extentEnd = 0;
            const auto address = ResolveVbSlot(vs, d, extentEnd);
            if (!address) {
                // the candidate streams disagree in this draw: the PM4 draw's full context check drops the wrong ones
                ++s.fbStreamAmbiguous;
                peekForPm4();
                t_peek.selfCheck = true;
                return NativeResult::Fallback;
            }
            if ((*address & 3u) != 0 || !bindStream(vs.slot, *address, extentEnd)) { ++s.fbRef; return NativeResult::Fallback; }
        }
    } else {
        for (const auto& [slot, j] : c->vbMap) {
            const auto& st = d.streams[j];
            if (!bindStream(slot, st.va, st.va + std::max<std::uint64_t>(std::uint64_t(st.stride) * st.records, 16))) { ++s.fbRef; return NativeResult::Fallback; }
        }
    }
    const std::uint64_t indexBytes = std::uint64_t(d.indexCount) * (d.index32 ? 4 : 2);
    MTL::Buffer* ib = nullptr;
    std::uint64_t ibOffset = 0;
    MeshDrawArgs grid{};
    if (c->mesh) {
        // P3f: the mesh stage reads the indices through the index-buffer V# the recipe built (hidden user words 4..7);
        // one direct grid within the pipeline's limit (the PM4 path splits larger grids into chunks)
        grid = MeshGroups(c->meshConfig, d);
        if (grid.groups == 0 || (c->meshGridLimit != 0 && std::uint64_t(grid.groups) * grid.instances > c->meshGridLimit)) { ++s.fbMesh; return NativeResult::Fallback; }
    } else {
        const auto iref = MemoReference(r, d.indexAddress, d.indexAddress + indexBytes, false);
        ib = iref ? r.WindowBuffer(iref->first.window) : nullptr;
        if (ib == nullptr || (iref->first.offset & 3) != 0) { ++s.fbRef; return NativeResult::Fallback; }
        ibOffset = iref->first.offset;
        uses.push_back(ResourceUse{iref->first.window, false, d.indexAddress, d.indexAddress + indexBytes, false});
    }
    reads.push_back({d.indexAddress, d.indexAddress + indexBytes});
    mark(3);
    // the VS binding (recipe over the RHI record + the packet's user data), staged in the open batch like the PM4 bind
    const std::uint64_t tb = timed ? NowNs() : 0;
    thread_local BuiltBinding bb;
    bb.Reset();
    const SliceAlloc ring = [&](std::uint64_t n) {
        const auto st = r.Stage(n);
        return Slice{st.cpu, st.gpuAddress, st.buffer, st.offset};
    };
    // GX-RHI-LEARN-SPARSE: a draw refused for disagreeing ambiguous candidates goes to PM4 as a learn draw
    const auto learnOnPm4 = [&] {
        peekForPm4();
        t_peek.learn = true;
    };
    const std::uint64_t ambiguousBefore = s.vsAmbiguousRefusals;
    if (!(FastBindOn() ? BuildFast(rc, table, r, bb) : Build(rc, table, r, ring, bb))) {
        ++s.fbBind;
        if (s.vsAmbiguousRefusals != ambiguousBefore) learnOnPm4();
        if (g_fallbackLogs++ < 40) std::fprintf(stderr, "[rhi-native] native bind fell back: %s\n", bb.why.c_str());
        return NativeResult::Fallback;
    }
    if (FastBindOn() && FastBindVerify() && rc.fast.ok) {
        BuiltBinding slow;
        std::vector<std::vector<std::byte>> host;
        host.reserve(8);
        const SliceAlloc hostAlloc = [&](std::uint64_t n) {
            host.emplace_back(n);
            return Slice{host.back().data(), 0x10000ull * host.size(), nullptr, 0};
        };
        const bool built = Build(rc, table, r, hostAlloc, slow);
        const std::string why = built ? CompareBuilt(bb, slow, rc) : "Build refused: " + slow.why;
        ++(why.empty() ? s.fastVerifyOk : s.fastVerifyBad);
        if (!why.empty() && g_mismatchLogs++ < 40) std::fprintf(stderr, "[rhi-native] GX-RHI-FAST-BIND verify: %s differs (pso 0x%llx)\n", why.c_str(), (unsigned long long)d.pso);
    }
    mark(4);
    // P3e: the pixel stage: the recipe's descriptor words into the PS program template, bound by the device's own stage
    // bind (texture-cache Prepare, DCC key state, sampler min-LOD, bind cache), which also writes the PS push adjustments
    thread_local NativeHooks::StageBinding fsb;
    fsb.sets.clear();
    fsb.sizeTable.reset();
    fsb.uses.clear();
    fsb.accesses.clear();
    fsb.textureHandles.clear();
    fsb.stores = false;
    if (rc.fs) {
        std::string why;
        if (pk.built) {
            ApplyFsWords(rc, pk.fsWords);  // (several variants: built while picking)
        } else if (!BuildFs(rc, table, r, nullptr, why)) {
            ++s.fbFsBind;
            ++(t_fsRefusal == FsRefusal::Changed ? s.fbFsChanged : t_fsRefusal == FsRefusal::Ambiguous ? s.fbFsAmbiguous : s.fbFsMissing);
            if (t_fsRefusal == FsRefusal::Ambiguous) learnOnPm4();
            if (g_fsFallbackLogs++ < 40) std::fprintf(stderr, "[rhi-native] native PS bind fell back: %s\n", why.c_str());
            return NativeResult::Fallback;
        }
        mark(5);
        if (!hooks.bindFragment(*rc.fsTemplate, *rc.fsRefl, bb.push, rc.fsPushOffset, fsb)) { ++s.fbFsBind; ++s.fbFsThrew; return NativeResult::Fallback; }
        if (fsb.stores) { ++s.fbFsBind; ++s.fbFsStores; return NativeResult::Fallback; }
        // a write (Draw then notes labels, MarkWritten, texture-cache invalidation): the recipe refuses storing PS,
        // so this would be a bind it did not expect
        for (const auto& a : fsb.accesses)
            if (a.write) { ++s.fbFsBind; ++s.fbFsWrites; return NativeResult::Fallback; }
        // GX-FEEDBACK: the PM4 path samples a copy of an attachment the PS reads; the native draw leaves that to it
        for (const auto h : fsb.textureHandles)
            if (h != 0 && std::find(c->handles.begin(), c->handles.end(), h) != c->handles.end()) { ++s.fbFeedback; return NativeResult::Fallback; }
        mark(6);
    }
    if (timed) s.nativeBindNs += (NowNs() - tb) * PhaseSample();
    if (!r.BatchOpen() || c->serial != r.OpenSerial()) { ++s.fbSerial; return NativeResult::Fallback; }  // staging back-pressure submitted
    uses.insert(uses.end(), bb.uses.begin(), bb.uses.end());
    uses.insert(uses.end(), fsb.uses.begin(), fsb.uses.end());
    // nothing can fail from here: encode into the pass's real target at this stream position
    auto* const before = r.OpenRenderEncoder();
    auto* e = r.BindRenderTargets(c->cont, c->handles, c->textures, uses);
    // P3f (batch / encoder churn): did this native draw begin a render encoder? Closed before (a blit, compute or label
    // flush, a new batch) or split (other attachments or a hazard with the draw's uses)?
    if (e != before) ++(before == nullptr ? s.nativeEncOpened : s.nativeEncSplit);
    // occlusion: the counting offset of the open bracket (or none) on the encoder, the draw noted as counted (as Draw)
    if (hooks.beforeEncode && hooks.beforeEncode()) ++s.nativeCounted;
    const bool mesh = c->mesh;
    for (const auto& set : bb.sets) mesh ? e->setMeshBuffer(set.slice.buffer, set.slice.offset, set.index) : e->setVertexBuffer(set.slice.buffer, set.slice.offset, set.index);
    if (bb.sizeTable)
        mesh ? e->setMeshBuffer(bb.sizeTable->buffer, bb.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex) : e->setVertexBuffer(bb.sizeTable->buffer, bb.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
    if (rc.vsRefl->pushConstantBytes)
        mesh ? e->setMeshBytes(bb.push.data(), bb.push.size(), shaderc::MslAbi::PushConstantBufferIndex) : e->setVertexBytes(bb.push.data(), bb.push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    if (rc.fsRefl != nullptr && rc.fsRefl->pushConstantBytes) e->setFragmentBytes(bb.push.data(), bb.push.size(), shaderc::MslAbi::PushConstantBufferIndex);
    for (const auto& set : fsb.sets) e->setFragmentBuffer(set.buffer, set.offset, set.index);
    if (fsb.sizeTable) e->setFragmentBuffer(fsb.sizeTable->buffer, fsb.sizeTable->offset, shaderc::MslAbi::BufferSizeBufferIndex);
    for (const auto& vb : vbs) e->setVertexBuffer(vb.buffer, vb.offset, vb.slot);
    // GX-RHI-STATE-SKIP (APS5_RHI_STATE_SKIP=0: always set): the fixed-function state and the pipeline are what the last
    // native draw set on this encoder when nothing else set state since (MetalRuntime::RenderStateEpoch: a new encoder, a PM4
    // draw) and its pipeline and fixed-function signature (every field SetFixedFunction sets that the draw can observe)
    // are this draw's: 11 encoder calls less for a run of draws of one PSO and state
    static thread_local struct {
        MTL::RenderCommandEncoder* encoder = nullptr;
        std::uint64_t epoch = 0, ffSig = 0;
        MTL::RenderPipelineState* pipeline = nullptr;
    } lastState;
    if (StateSkipOn() && lastState.encoder == e && lastState.epoch == r.RenderStateEpoch() && lastState.pipeline == c->pipeline && lastState.ffSig == c->ffSig) {
        ++s.stateSkipped;
    } else {
        SetFixedFunction(r, e, c->plan);
        e->setRenderPipelineState(c->pipeline);
        lastState = {e, r.RenderStateEpoch(), c->ffSig, c->pipeline};
    }
    if (mesh) {
        e->drawMeshThreadgroups(MTL::Size::Make(grid.groups, grid.instances, 1), MTL::Size::Make(1, 1, 1), MTL::Size::Make(c->meshWorkgroup[0], c->meshWorkgroup[1], c->meshWorkgroup[2]));
        ++s.nativeMesh;
    } else {
        e->drawIndexedPrimitives(static_cast<MTL::PrimitiveType>(c->primitive), d.indexCount, d.index32 ? MTL::IndexTypeUInt32 : MTL::IndexTypeUInt16, ib, ibOffset, d.numInstances,
                                 d.baseVertex, d.firstInstance);
    }
    if (timed)  // (a statistic, sampled: three Objective-C calls per attachment)
        for (const auto* t : c->textures)
            if (t != nullptr && (t->textureType() != MTL::TextureType2D || t->arrayLength() > 1 || t->mipmapLevelCount() > 1)) {
                s.nativeLayered += PhaseSample();
                break;
            }
    mark(7);
    if (hooks.noteAccess) {
        const std::uint64_t serial = r.BatchOpen() ? r.OpenSerial() : 0;  // (the serial the hook notes under)
        const auto note = [&](std::uint64_t begin, std::uint64_t end, bool write) {
            if (NotedBefore(serial, begin, end, write)) {
                ++s.notesDeduped;
                return;
            }
            hooks.noteAccess(begin, end, write);
        };
        for (const auto& a : reads) note(a.begin, a.end, false);
        for (const auto& a : bb.accesses) note(a.begin, a.end, false);
        for (const auto& a : fsb.accesses) note(a.begin, a.end, a.write);
    }
    const bool base = rc.fs || d.colorTargets > 0;
    const std::size_t images = fsb.textureHandles.size();
    if (!(cached && t_peek.taken)) PopRecord(key, d);
    NoteConsumed(d);
    t_packet.valid = false;
    t_peek.valid = false;
    ++s.nativeDrawn;
    if (base) ++s.nativeBase;
    mark(8);
    const int cls = base ? 1 : 0;
    ++s.phaseSampled[cls];  // (every native draw of the class: the phase line's draw count)
    if (timed) {
        for (std::size_t i = 0; i < ph.size(); ++i) s.phaseNs[cls][i] += ph[i];
        ++s.phaseDraws[cls];
        s.phaseImages[cls] += images;
        t_phased = cls;  // NoteNativeNs adds this draw's whole packet time to the class (outside = whole - phases)
    }
    return NativeResult::Drawn;
}

}  // namespace AgcDriver::Metal::RhiShadow

extern "C" int aps5_rhi_shadow_wanted(void) { return AgcDriver::Metal::RhiShadow::On() ? 1 : 0; }

extern "C" void aps5_rhi_shadow_submit(const Aps5RhiDraw* d) {
    using namespace AgcDriver::Metal::RhiShadow;
    if (d == nullptr || d->abi != APS5_RHI_SHADOW_ABI || !On()) return;
    g_submitted.fetch_add(1, std::memory_order_relaxed);
    g_rhiNsSum.fetch_add(d->captureNs, std::memory_order_relaxed);
    std::lock_guard lock(g_pendingLock);
    if (g_pendingCount > 65536) {  // the PM4 side is not consuming (retired / different class): start over
        g_pendingDropped.fetch_add(g_pendingCount, std::memory_order_relaxed);
        g_pending.clear();
        g_pendingCount = 0;
    }
    g_pending[Key{d->indexAddress, d->indexCount, d->numInstances}].push_back(*d);
    ++g_pendingCount;
}
