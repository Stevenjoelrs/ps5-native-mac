// PAR-STEP2..4: speculative run-ahead draw translation, consumed after validation (see DrawAhead.hpp and
// internal design notes (not included)).
//
// Translate mirrors, without changing them, the parts of AnyPS5 Driver::draw (Draw/Draw.cpp) that run before its
// stage loop on a draw-entry miss (decodeVertexInfo, the memory / linked vectors, the fragment's default inputs, the
// push cursor) and Driver::cacheDrawStages' variant payload (Draw/DrawCapture.cpp). The decode, the register key and
// every stage's translation are the driver's own functions (Driver::decodeDraw, Driver::drawRegisterKey,
// Driver::materializeDrawStage), called through member pointers. If the mirrored parts drift, slots stop validating
// (a miss), they are never served unvalidated.
// SPDX-License-Identifier: GPL-2.0-only
#include "DrawAhead.hpp"
#include "DrawWarm.hpp"
#include "MetalDrawPrep.hpp"

#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderInputState.hpp"
#include "Optimization/ResourceProgram.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <time.h>

namespace AgcDriver::DriverDetail::DrawAhead {

namespace {

bool flag(const char* name) { return FlagValue(std::getenv(name)); }

struct Counters {
    // worker
    std::atomic<std::uint64_t> published{0}, indirect{0}, mesh{0}, skippedShader{0}, uncacheable{0}, rejected{0}, failed{0}, untaken{0};
    // CP
    std::atomic<std::uint64_t> draws{0}, noSlot{0}, parameterMismatch{0}, injected{0}, present{0}, full{0}, hits{0}, misses{0};
    // verify
    std::atomic<std::uint64_t> verified{0}, keyMismatch{0}, verifyFailed{0}, decodeMismatch{0}, validateNs{0}, stagesValidated{0};
    std::array<std::atomic<std::uint64_t>, 4> classes{};
};

Counters& counters() {
    static Counters& c = *new Counters;
    return c;
}

std::uint64_t take(std::atomic<std::uint64_t>& value) { return value.exchange(0, std::memory_order_relaxed); }
void bump(std::atomic<std::uint64_t>& value, std::uint64_t by = 1) { value.fetch_add(by, std::memory_order_relaxed); }

}

bool Enabled() {
    static const bool enabled = flag("APS5_DRAW_AHEAD");
    return enabled;
}

bool DecodeEnabled() {
    static const bool enabled = !flag("APS5_NO_DRAW_AHEAD_DECODE");
    return enabled;
}

bool PrepEnabled() {
    // The prep matches by the identity of the injected decode's state: without step 3 it never applies.
    static const bool enabled = !flag("APS5_NO_DRAW_PREP") && DecodeEnabled();
    return enabled;
}

int VerifyMode() {
    static const int mode = VerifyLevelValue(std::getenv("APS5_VERIFY_DRAW_AHEAD"));
    return mode;
}

bool SameParameters(const Pm4::DrawParameters& a, const Pm4::DrawParameters& b) {
    return !a.indirect && !b.indirect && a.indexAddress == b.indexAddress && a.indexCount == b.indexCount && a.indexSize == b.indexSize && a.instanceCount == b.instanceCount && a.flags == b.flags && a.indexed == b.indexed && a.firstVertex == b.firstVertex && a.firstInstance == b.firstInstance;
}

bool SameResult(const ShaderRecompiler::RecompileResult& a, const ShaderRecompiler::RecompileResult& b) {
    if (&a == &b) return true;
    if (a.variantId != b.variantId || a.specializationId != b.specializationId || !(a.specialization == b.specialization) || a.pushConstants != b.pushConstants || a.parameterExports != b.parameterExports) return false;
    const auto x = a.spirv.Words();
    const auto y = b.spirv.Words();
    if (x.size() != y.size() || (x.data() != y.data() && !std::equal(x.begin(), x.end(), y.begin()))) return false;
    if (a.bindings.size() != b.bindings.size() || a.vertexAttributes.size() != b.vertexAttributes.size()) return false;
    for (std::size_t i = 0; i < a.bindings.size(); ++i) {
        const auto& p = a.bindings[i];
        const auto& q = b.bindings[i];
        if (p.kind != q.kind || p.role != q.role || p.descriptorSet != q.descriptorSet || p.binding != q.binding || p.count != q.count || p.readOnly != q.readOnly || p.guestDescriptor != q.guestDescriptor) return false;
    }
    for (std::size_t i = 0; i < a.vertexAttributes.size(); ++i) {
        const auto& p = a.vertexAttributes[i];
        const auto& q = b.vertexAttributes[i];
        if (p.location != q.location || p.components != q.components || p.fetchIndex != q.fetchIndex || p.formatComponents != q.formatComponents || p.resource.fields != q.resource.fields) return false;
    }
    return true;
}

Translation Translate(const Hooks& hooks, const Submission& submission, const QueueState& queue, std::span<const std::uint32_t> packet, bool hooked, bool withPrep) {
    using Stage = ShaderRecompiler::ShaderStage;
    using Role = ShaderRecompiler::ProgramRole;
    Translation translation;
    auto& driver = *hooks.driver;
    const auto parameters = Pm4::ResolveDraw(packet, queue);
    if (parameters.indirect) {
        translation.outcome = Translation::Outcome::Indirect;
        return translation;
    }
    std::shared_ptr<DrawDecode> decode = (driver.*hooks.decodeDraw)(queue, submission);
    // Mesh draws patch hidden user words with the index buffer (Driver::draw setMeshIndexBuffer): CP only.
    if (decode->state.stages.mesh) {
        translation.outcome = Translation::Outcome::Mesh;
        return translation;
    }
    const auto& graphics = decode->state;
    const auto& programs = decode->programs;
    const auto& roles = decode->roles;
    if (const auto skipped = SkippedShader(); skipped != 0 && std::any_of(programs.begin(), programs.end(), [&](const DrawProgram& program) { return program.binary.codeAddress == skipped; })) {
        translation.outcome = Translation::Outcome::SkippedShader;
        return translation;
    }
    const auto count = programs.size();
    std::vector<ShaderRecompiler::MemoryRegion> memory;
    std::vector<ShaderRecompiler::LinkedProgram> linked;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& program = programs[i];
        for (const auto& region : program.memory) {
            if (!region.bytes.empty()) memory.push_back(region);
        }
        linked.push_back({roles[i], program.binary, program.userDataBase, program.firstUserSgpr, program.userData});
    }
    // Driver::draw's decodeVertexInfo.
    std::vector<std::optional<ShaderRecompiler::ShaderVertexStageInfo>> vertexInfos(count);
    std::vector<std::vector<Graphics::DecodeRead>> decodeReads(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& program = programs[i];
        if (program.binary.stage == Stage::Fragment || roles[i] == Role::GeometryBack) continue;
        vertexInfos[i] = Graphics::DecodeVertexStageInfo(program.binary.header, program.binary.headerAddress, program.userData, &decodeReads[i], false, 8u - program.firstUserSgpr);
        if (vertexInfos[i]) vertexInfos[i]->paClVsOutCntl = PositionExportLayout(program.snapshot.get(), program.codeOffset, program.binary.code, readRegister(queue.context, 0x207), program.tailContinuation.get()) | graphics.layerExports;
    }
    ShaderMemory shaderMemory(memory, hooked ? hooks.pendingWrite : nullptr, hooked ? hooks.observePendingWrite : nullptr, hooked ? hooks.hookWaits : nullptr);
    std::vector<StageCapture> stageCaptures(count);
    std::vector<bool> recompiled(count, false);
    const std::vector<std::shared_ptr<DispatchVariant>> matched(count);
    const std::vector<std::vector<ShaderRecompiler::MemoryRegion>> matchedRegions(count);
    std::array<double, DrawDriverPhaseCount> phaseMs{};
    auto phaseLap = std::chrono::steady_clock::time_point{};
    DrawPhaseTiming phaseTiming{false, phaseMs, phaseLap};
    std::uint64_t captures = 0;
    std::string rejected;

    auto slot = std::make_shared<Slot>();
    slot->stages.resize(count);
    translation.results.resize(count);
    std::vector<Graphics::CompiledShader> compiled;
    const bool fixedSlots = hooks.device->GraphicsPipelineLibraries();
    auto pixel = decode->pixel;
    std::uint32_t pushCursor = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (roles[i] == Role::GeometryBack) continue;
        const auto& program = programs[i];
        pushCursor = Graphics::StagePushOffset(pushCursor, program.binary.stage, fixedSlots);
        if (program.binary.stage == Stage::Fragment) {
            for (auto previous = i; previous-- > 0;) {
                if (translation.results[previous] == nullptr) continue;
                pixel = Graphics::DefaultUnexportedInputs(decode->pixel, translation.results[previous]->parameterExports);
                break;
            }
        }
        auto result = (driver.*hooks.materializeDrawStage)(i, pushCursor, queue, submission, programs, graphics, pixel, vertexInfos, memory, linked, parameters, hooks.device, shaderMemory, stageCaptures, recompiled, false, matched, matchedRegions, false, 0, 0, captures, phaseTiming, phaseMs, rejected);
        if (!rejected.empty() || result == nullptr) {
            translation.outcome = Translation::Outcome::Rejected;
            return translation;
        }
        // Driver::cacheDrawStages leaves an uncacheable stage out, so such a draw never hits: not published.
        if (!CacheableResult(*result)) {
            translation.outcome = Translation::Outcome::Uncacheable;
            return translation;
        }
        auto variant = std::make_shared<DispatchVariant>();
        variant->compiled = result;
        variant->shader = program.snapshot;
        variant->forgetSerial = stageCaptures[i].forgetSerial;
        variant->pushOffset = stageCaptures[i].pushOffset;
        if (vertexInfos[i]) variant->vertexInfo = std::make_shared<const ShaderRecompiler::ShaderVertexStageInfo>(*vertexInfos[i]);
        std::vector<RegionBytes> regions;
        regions.reserve(stageCaptures[i].regions.size() + decodeReads[i].size());
        for (const auto& region : stageCaptures[i].regions) regions.push_back({region.guestAddress, region.bytes});
        for (const auto& read : decodeReads[i]) regions.push_back({read.address, std::as_bytes(std::span(read.bytes))});
        AppendRuns(std::move(regions), variant->runs, variant->words);
        slot->stages[i] = std::move(variant);
        compiled.push_back({program.binary.stage, result.get(), result->pushConstants.empty() ? 0u : pushCursor});
        pushCursor += static_cast<std::uint32_t>(result->pushConstants.size());
        translation.results[i] = std::move(result);
    }
    slot->key = hooks.drawRegisterKey(queue, *submission.shaders, hooks.device->Serial());
    slot->parameters = parameters;
    // Step 4: Driver::draw hands the device exactly `compiled` on a hit, unless it adds a rect-list or a generated
    // geometry stage (then the prep does not match and the device plans itself).
    const bool barycentric = !translation.results.empty() && translation.results.back() != nullptr && translation.results.back()->barycentricEmulation.active;
    if (withPrep && !graphics.rectList && !barycentric) slot->prep = Metal::DrawPrep::Prepare(graphics, compiled, parameters.indexed, hooks.device->SubgroupStages());
    slot->decode = std::move(decode);
    translation.slot = std::move(slot);
    translation.outcome = Translation::Outcome::Translated;
    return translation;
}

namespace {
std::uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
}

void PrepareEntry(const Hooks& hooks, Slot& slot) {
    auto entry = std::make_shared<DrawEntry>();
    entry->decode = DecodeEnabled() ? slot.decode : nullptr;
    entry->stages.resize(slot.stages.size());
    slot.entryVariants = 0;
    slot.entryVariantBytes = 0;
    for (std::size_t i = 0; i < slot.stages.size(); ++i) {
        if (slot.stages[i] == nullptr) continue;
        entry->stages[i].push_back(slot.stages[i]);
        ++slot.entryVariants;
        slot.entryVariantBytes += hooks.variantBytes(*slot.stages[i]);
    }
    slot.entry = std::move(entry);
}

Consume::Consume(const Hooks& hooks_, std::size_t cursor, std::span<const std::uint32_t> packet, const QueueState& queue, const Submission& submission) : hooks(hooks_) {
    if (DrawWarm::CpTimeEnabled()) startedNs = nowNs();
    Report();
    auto& c = counters();
    bump(c.draws);
    auto taken = DrawWarm::Take(cursor);
    if (taken == nullptr) {
        bump(c.noSlot);
        return;
    }
    // Same submission, same cursor: the same packet. The queue scalars it resolves with (index base / size / type,
    // instances) are the CP's now; the slot's translation used the worker's.
    if (!SameParameters(Pm4::ResolveDraw(packet, queue), taken->parameters)) {
        bump(c.parameterMismatch);
        DrawWarm::Retire(std::move(taken));
        return;
    }
    slot = std::move(taken);
    if (VerifyMode() != 0) {
        verify(queue, submission, packet);
        if (VerifyMode() == 1) return;
    }
    inject();
    if (injected && PrepEnabled() && slot->prep != nullptr) Metal::DrawPrep::Current() = slot->prep.get();
    if (startedNs != 0) {
        const auto now = nowNs();
        DrawWarm::NoteConsumeNs(now - startedNs);
        startedNs = now;
    }
}

Consume::~Consume() {
    // DA-FIX: what the CP is done with (the slot, the erased entry and all they own: decode, variants, words, prep)
    // is destroyed by a draw-ahead worker, not here (DrawWarm::Retire).
    std::shared_ptr<DrawEntry> erased;
    if (injected) {
        Metal::DrawPrep::Current() = nullptr;
        auto& c = counters();
        std::lock_guard lock(*hooks.drawCacheMutex);
        bump(*hooks.drawCacheHits != hitsBefore ? c.hits : c.misses);
        // Driver::draw may have replaced the entry (a miss whose key was admitted inserts its fresh variants into it)
        // or erased it (programs no longer current): whatever is under the key now goes, with its accounting.
        const auto found = hooks.drawCache->find(slot->key);
        if (found != hooks.drawCache->end()) {
            if (found->second == slot->entry) {
                *hooks.drawCacheVariants -= slot->entryVariants;
                *hooks.drawCacheVariantBytes -= slot->entryVariantBytes;
            } else {
                for (const auto& variants : found->second->stages) {
                    for (const auto& variant : variants) {
                        --*hooks.drawCacheVariants;
                        *hooks.drawCacheVariantBytes -= hooks.variantBytes(*variant);
                    }
                }
            }
            hooks.drawOrder->erase(found->second->order);
            erased = std::move(found->second);
            hooks.drawCache->erase(found);
        }
    }
    if (erased != nullptr) DrawWarm::Retire(std::move(erased));
    if (slot != nullptr) DrawWarm::Retire(std::move(slot));
    if (startedNs != 0) DrawWarm::NoteConsumeNs(nowNs() - startedNs);
}

void Consume::inject() {
    auto& c = counters();
    if (slot->entry == nullptr) PrepareEntry(hooks, *slot);  // (never on the worker path; kept for safety)
    std::lock_guard lock(*hooks.drawCacheMutex);
    if (hooks.drawCache->contains(slot->key)) {
        bump(c.present);  // a real entry: Driver::draw validates it as usual
        return;
    }
    if (hooks.drawCache->size() >= hooks.drawCacheCapacity) {
        bump(c.full);  // never evict a real entry for a speculative one
        return;
    }
    // DA-FIX: the worker built the entry; the CP links it in (list node + map node) and adds its accounting.
    *hooks.drawCacheVariants += slot->entryVariants;
    *hooks.drawCacheVariantBytes += slot->entryVariantBytes;
    slot->entry->touched = *hooks.drawCacheHits;
    hooks.drawOrder->push_front(slot->key);
    slot->entry->order = hooks.drawOrder->begin();
    hooks.drawCache->emplace(slot->key, slot->entry);
    hitsBefore = *hooks.drawCacheHits;
    injected = true;
    bump(c.injected);
}

void Consume::verify(const QueueState& queue, const Submission& submission, std::span<const std::uint32_t> packet) {
    auto& c = counters();
    bump(c.verified);
    if (hooks.drawRegisterKey(queue, *submission.shaders, hooks.device->Serial()) != slot->key) {
        bump(c.keyMismatch);  // without verify the CP's own key simply finds no entry
        return;
    }
    Translation fresh;
    try {
        fresh = Translate(hooks, submission, queue, packet, true, false);
    } catch (...) {
    }
    if (fresh.outcome != Translation::Outcome::Translated) {
        bump(c.verifyFailed);
        return;
    }
    if (!hooks.sameDecode(*slot->decode, *fresh.slot->decode)) {
        bump(c.decodeMismatch);
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1) < 20) std::fprintf(stderr, "[draw-ahead] verify: the worker's decode differs from the CP's under the same register key 0x%llx\n", static_cast<unsigned long long>(slot->key));
    }
    const auto& programs = slot->decode->programs;
    for (std::size_t i = 0; i < slot->stages.size() && i < fresh.slot->stages.size(); ++i) {
        const auto& variant = slot->stages[i];
        const auto& other = fresh.slot->stages[i];
        if (variant == nullptr || other == nullptr) continue;
        std::vector<ShaderRecompiler::MemoryRegion> regions;
        regions.reserve(variant->runs.size());
        std::size_t offset = 0;
        for (const auto& [begin, end] : variant->runs) {
            const auto words = static_cast<std::size_t>((end - begin) / sizeof(std::uint32_t));
            regions.push_back({begin, std::as_bytes(std::span<const std::uint32_t>(variant->words).subspan(offset, words))});
            offset += words;
        }
        std::uint64_t imagesFlushed = 0, runsSynced = 0;
        EntryOutcome outcome;
        const auto started = std::chrono::steady_clock::now();
        {
            const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::DrawCache);
            std::optional<SampledReadScope> sampling;
            outcome = (hooks.driver->*hooks.validateVariant)(programs[i].binary.codeAddress, submission.queue, *variant, regions, imagesFlushed, runsSynced, sampling, nullptr);
        }
        bump(c.validateNs, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
        bump(c.stagesValidated);
        const bool equal = variant->runs == other->runs && variant->words == other->words && SameResult(*variant->compiled, *other->compiled);
        const auto verdict = Classify(outcome == EntryOutcome::Equal, equal);
        bump(c.classes[static_cast<std::size_t>(verdict)]);
        if (verdict == VerifyClass::ValidatedDiffering) {
            static std::atomic<unsigned> reported{0};
            if (reported.fetch_add(1) < 20) std::fprintf(stderr, "[draw-ahead] verify: stage %zu (program 0x%llx) validated but differs from the CP's translation (%zu/%zu runs, %zu/%zu words)\n", i, static_cast<unsigned long long>(programs[i].binary.codeAddress), variant->runs.size(), other->runs.size(), variant->words.size(), other->words.size());
        }
    }
}

void CountPublished() { bump(counters().published); }

void CountUntaken(std::size_t slots) { bump(counters().untaken, slots); }

void CountTranslateOutcome(Translation::Outcome outcome) {
    auto& c = counters();
    switch (outcome) {
        case Translation::Outcome::Translated: break;
        case Translation::Outcome::Indirect: bump(c.indirect); break;
        case Translation::Outcome::Mesh: bump(c.mesh); break;
        case Translation::Outcome::SkippedShader: bump(c.skippedShader); break;
        case Translation::Outcome::Uncacheable: bump(c.uncacheable); break;
        case Translation::Outcome::Rejected: bump(c.rejected); break;
        case Translation::Outcome::Failed: bump(c.failed); break;
    }
}

void Report() {
    static const bool stats = flag("APS5_DRAW_AHEAD_STATS") || flag("APS5_PROFILE_DRAW");
    if (!stats) return;
    static std::atomic<std::int64_t> last{0};
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto previous = last.load(std::memory_order_relaxed);
    if (previous == 0) {
        last.compare_exchange_strong(previous, now, std::memory_order_relaxed);
        return;
    }
    if (now - previous < 10000 || !last.compare_exchange_strong(previous, now, std::memory_order_relaxed)) return;
    auto& c = counters();
    const auto prep = Metal::DrawPrep::TakeCounts();
    const auto stages = take(c.stagesValidated);
    const auto validateNs = take(c.validateNs);
    AgcDriver::ProfilePrint_nid_no_patch("[draw-ahead] (10 s) worker: %llu published (not: %llu indirect, %llu mesh, %llu skipped shader, %llu uncacheable, %llu rejected, %llu failed), %llu never taken; CP: %llu draws, %llu without a slot, %llu parameters differed, %llu injected (%llu entry present, %llu cache full) -> %llu hits, %llu misses; prep: %llu used, %llu unmatched\n",
        static_cast<unsigned long long>(take(c.published)), static_cast<unsigned long long>(take(c.indirect)), static_cast<unsigned long long>(take(c.mesh)), static_cast<unsigned long long>(take(c.skippedShader)),
        static_cast<unsigned long long>(take(c.uncacheable)), static_cast<unsigned long long>(take(c.rejected)), static_cast<unsigned long long>(take(c.failed)), static_cast<unsigned long long>(take(c.untaken)),
        static_cast<unsigned long long>(take(c.draws)), static_cast<unsigned long long>(take(c.noSlot)), static_cast<unsigned long long>(take(c.parameterMismatch)), static_cast<unsigned long long>(take(c.injected)),
        static_cast<unsigned long long>(take(c.present)), static_cast<unsigned long long>(take(c.full)), static_cast<unsigned long long>(take(c.hits)), static_cast<unsigned long long>(take(c.misses)),
        static_cast<unsigned long long>(prep.used), static_cast<unsigned long long>(prep.unmatched));
    if (VerifyMode() != 0) {
        AgcDriver::ProfilePrint_nid_no_patch("[draw-ahead] verify (10 s): %llu slots, %llu key differed, %llu fresh translation failed, %llu decodes differed; %llu stages validated in %.2f us each: %llu validated+equal, %llu VALIDATED+DIFFERING, %llu refused+equal, %llu refused+differing; prep %llu compared, %llu DIFFERED\n",
            static_cast<unsigned long long>(take(c.verified)), static_cast<unsigned long long>(take(c.keyMismatch)), static_cast<unsigned long long>(take(c.verifyFailed)), static_cast<unsigned long long>(take(c.decodeMismatch)),
            static_cast<unsigned long long>(stages), stages != 0 ? static_cast<double>(validateNs) / 1000.0 / static_cast<double>(stages) : 0.0,
            static_cast<unsigned long long>(take(c.classes[0])), static_cast<unsigned long long>(take(c.classes[1])), static_cast<unsigned long long>(take(c.classes[2])), static_cast<unsigned long long>(take(c.classes[3])),
            static_cast<unsigned long long>(prep.verified), static_cast<unsigned long long>(prep.verifyMismatches));
    }
}

}
