// PAR-STEP2..4 (internal design notes (not included), steps 2-4): speculative run-ahead draw translation with
// validation by the command processor (CP) at consume time.
//
// The DrawWarm worker (DrawWarm.hpp) walks the queue-0 submission ahead of the CP on its own register state. With
// APS5_DRAW_AHEAD=1 it does not only warm the result memo (step 1): for each plain draw it publishes a slot holding
//   - step 2: per stage, the draw-entry variant (DispatchVariant: compiled result, runs/words of every guest dword the
//     translation read, push offset, vertex stage info), built exactly as Driver::cacheDrawStages builds one, from
//     the CP's own Driver::materializeDrawStage run on the worker (no pending-write hook: guest memory as it is now);
//   - step 3: the draw's decode (Driver::decodeDraw on the worker's state) and its register key (Driver::drawRegisterKey);
//   - step 4: the device's pure planning of the draw (core/DrawPrep.hpp: fragment outputs, DrawPlan).
//
// Consume (CP thread, right before Driver::draw): the slot for this packet's cursor is taken (never waited for). When
// the draw parameters the CP resolves equal the worker's, the slot is put into the draw-entry cache under the worker's
// register key (only when no entry is there), Driver::draw runs unchanged and finds it with its own key: equal keys
// mean equal register state, the contract the cache already relies on for its decodes; the existing lookupDraw then
// validates every stage with Driver::validateVariant (pending GPU writes synced, words compared with guest memory
// now, forget/publish/pending serials, queued labels) and only on Equal for every stage takes the drawHit path that
// skips materializeDrawStage. A key or validation miss translates as before. The entry is removed again after the
// draw, so the cache holds what it held without the run-ahead.
//
// Correctness therefore rests on code already in production (the draw-entry cache's key + validateVariant); the slot
// adds no new trust. The worker records no GPU work, takes no device lock, lands no wait or label and writes no guest
// memory.
//
// Switches (read once):
//   APS5_DRAW_AHEAD=1            steps 2-4 (implies the DrawWarm worker; default off)
//   APS5_NO_DRAW_AHEAD_DECODE=1  step 3 off: the entry carries no decode, the CP decodes itself
//   APS5_NO_DRAW_PREP=1          step 4 off: no device planning ahead
//   APS5_VERIFY_DRAW_AHEAD=1     per slot on the CP: its own key and a fresh hooked translation of the draw, the slot's
//                                validation verdict per stage (and its cost), compared ([draw-ahead] verify counts;
//                                differences reported); the draw then runs the CP's own translation. =2: compare, then
//                                draw through the slot as without verify. The device compares the prep (DrawPrep.hpp).
//   APS5_DRAW_AHEAD_STATS=1      a [draw-ahead] line every 10 s (also with APS5_PROFILE_DRAW)
//   APS5_DRAW_AHEAD_WORKERS=<n>  DA-FIX: worker threads (default 2, 1..4), draw ordinals striped across them
//   APS5_DRAW_AHEAD_QOS=<class>  DA-FIX: utility (default) | background | default | initiated | interactive
//   APS5_CP_TIME=1               DA-FIX: the [cp-time] line every 10 s (also with APS5_DRAW_AHEAD_STATS), on or off
//
// DA-FIX (why the first version made the CP slower; internal design notes (not included)/): the CP freed every slot,
// decode, variant and entry the worker had allocated, while the worker (at user-interactive QoS, on the CP's
// performance cluster) allocated the next ones. With macOS's per-CPU malloc magazines that makes every allocation
// and free on the CP thread contend with the worker: an allocation-heavy CP loop runs 2.3x slower in the bench, the
// same 1.5-3x seen on every allocating VulkanDevice::Draw phase (reap, the batch frees, 5x). The CP also paid a
// mutex + condition-variable broadcast per draw to wake the worker (2.5-3.5 us/draw in the bench). Now: what the
// CP consumed is destroyed by a worker (DrawWarm::Retire), the entry is pre-built by the worker, the workers run at
// utility QoS (efficiency cores, their own malloc magazines) and are woken once per half lead.
// APS5_VERIFY_DRAW_ENTRIES=1 (the cache's own verify) also applies: an injected hit is translated again and compared.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "DrawAheadCore.hpp"
#include "DrawPrep.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace AgcDriver::DriverDetail::DrawAhead {

bool Enabled();
bool DecodeEnabled();
bool PrepEnabled();
int VerifyMode();

// The Driver members the run-ahead uses, handed over by Driver::execute (the one place with member access): member
// function pointers, the draw-entry cache's containers and its lock. Valid for one submission.
struct Hooks {
    Driver* driver = nullptr;
    std::shared_ptr<DrawDecode> (Driver::*decodeDraw)(const QueueState&, const Submission&) = nullptr;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> (Driver::*materializeDrawStage)(std::size_t, std::uint32_t, const QueueState&, const Submission&, const std::vector<DrawProgram>&, const Graphics::State&, const ShaderRecompiler::ShaderPixelStageInfo&, const std::vector<std::optional<ShaderRecompiler::ShaderVertexStageInfo>>&, std::vector<ShaderRecompiler::MemoryRegion>&, const std::vector<ShaderRecompiler::LinkedProgram>&, const Pm4::DrawParameters&, const std::shared_ptr<VulkanDevice>&, ShaderMemory&, std::vector<StageCapture>&, std::vector<bool>&, bool, const std::vector<std::shared_ptr<DispatchVariant>>&, const std::vector<std::vector<ShaderRecompiler::MemoryRegion>>&, bool, std::uint64_t, std::uint64_t, std::uint64_t&, DrawPhaseTiming&, std::array<double, DrawDriverPhaseCount>&, std::string&) = nullptr;
    EntryOutcome (Driver::*validateVariant)(std::uint64_t, std::uint32_t, const DispatchVariant&, std::span<const ShaderRecompiler::MemoryRegion>, std::uint64_t&, std::uint64_t&, std::optional<SampledReadScope>&, std::vector<std::pair<std::uint32_t, std::uint32_t>>*) = nullptr;
    std::uint64_t (*drawRegisterKey)(const QueueState&, const ShaderRegistry&, std::uint64_t) = nullptr;
    bool (*sameDecode)(const DrawDecode&, const DrawDecode&) = nullptr;
    ShaderMemory::PendingWriteQuery pendingWrite = nullptr;
    ShaderMemory::PendingWriteObserver observePendingWrite = nullptr;
    ShaderMemory::HookWaitCounter hookWaits = nullptr;
    // Driver::drawCache and friends, under drawCacheMutex.
    std::unordered_map<std::uint64_t, std::shared_ptr<DrawEntry>>* drawCache = nullptr;
    std::list<std::uint64_t>* drawOrder = nullptr;
    std::mutex* drawCacheMutex = nullptr;
    std::uint64_t* drawCacheHits = nullptr;
    std::uint64_t* drawCacheVariants = nullptr;
    std::uint64_t* drawCacheVariantBytes = nullptr;
    std::uint64_t (*variantBytes)(const DispatchVariant&) = nullptr;
    std::size_t drawCacheCapacity = 0;
    // The device the submission started with (its Target(), serial and SubgroupStages()).
    std::shared_ptr<VulkanDevice> device;
};

// One translated draw.
struct Slot {
    std::uint64_t key = 0;                                   // drawRegisterKey on the worker's register state
    Pm4::DrawParameters parameters{};                        // Pm4::ResolveDraw on the worker's state
    std::shared_ptr<const DrawDecode> decode;                // step 3
    std::vector<std::shared_ptr<DispatchVariant>> stages;    // per program (nullptr: GeometryBack)
    std::shared_ptr<const Metal::DrawPrep::Prep> prep;       // step 4 (may be null)
    // DA-FIX: the draw-cache entry the CP injects, built by the worker (PrepareEntry), with its accounting.
    std::shared_ptr<DrawEntry> entry;
    std::uint64_t entryVariants = 0;
    std::uint64_t entryVariantBytes = 0;
};

// Worker: builds slot.entry (decode per DecodeEnabled, one variant per translated stage) and its accounting.
void PrepareEntry(const Hooks& hooks, Slot& slot);

// A draw translated with Driver::materializeDrawStage, on the calling thread. `hooked`: through the CP's
// pending-write hook (verify mode on the CP); otherwise guest memory is read as it is (the worker).
struct Translation {
    std::shared_ptr<Slot> slot;
    std::vector<std::shared_ptr<const ShaderRecompiler::RecompileResult>> results;
    enum class Outcome : std::uint8_t { Translated, Indirect, Mesh, SkippedShader, Uncacheable, Rejected, Failed } outcome = Outcome::Failed;
};
Translation Translate(const Hooks& hooks, const Submission& submission, const QueueState& queue, std::span<const std::uint32_t> packet, bool hooked, bool withPrep);

// Whether two resolved direct draws are the same draw for translation.
bool SameParameters(const Pm4::DrawParameters& a, const Pm4::DrawParameters& b);
// Whether two results translate a stage alike (variant, specialization, push constants, bindings with their guest
// descriptors, vertex attributes, parameter exports).
bool SameResult(const ShaderRecompiler::RecompileResult& a, const ShaderRecompiler::RecompileResult& b);

// CP thread: the slot of the draw packet at `cursor`, consumed for the next Driver::draw call and undone (entry
// removed, prep cleared, hit counted) when this object goes out of scope.
class Consume {
public:
    Consume(const Hooks& hooks, std::size_t cursor, std::span<const std::uint32_t> packet, const QueueState& queue, const Submission& submission);
    ~Consume();
    Consume(const Consume&) = delete;
    Consume& operator=(const Consume&) = delete;

private:
    void verify(const QueueState& queue, const Submission& submission, std::span<const std::uint32_t> packet);
    void inject();

    const Hooks& hooks;
    std::shared_ptr<Slot> slot;
    bool injected = false;
    std::uint64_t hitsBefore = 0;
    std::uint64_t startedNs = 0;  // DA-FIX: [cp-time] consume cost (ctor + dtor), when DrawWarm::CpTimeEnabled
};

// Every 10 s with APS5_DRAW_AHEAD_STATS=1 or APS5_PROFILE_DRAW: the [draw-ahead] line. Worker-side counts are added
// with the Count* functions.
void Report();
void CountPublished();
void CountTranslateOutcome(Translation::Outcome outcome);
void CountUntaken(std::size_t slots);

}
