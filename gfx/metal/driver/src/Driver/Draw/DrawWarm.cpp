// PAR-STEP1: speculative draw-translation cache warmer (see DrawWarm.hpp and internal design notes (not included)).
//
// The per-draw work below mirrors, without changing them, AnyPS5 Driver::decodeDraw (Draw/DrawDecode.cpp), the stage
// loop of Driver::draw (Draw/Draw.cpp, the !drawHit branch) and the request Driver::materializeDrawStage builds
// (Draw/DrawCapture.cpp). If those drift, the worker's requests stop matching the CP's memo keys and the warmer
// only stops helping: a different request has a different key and is never served to the CP.
// SPDX-License-Identifier: GPL-2.0-only
#include "DrawWarm.hpp"
#include "DrawAhead.hpp"
#include "GuestGuardHooks.hpp"

#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderInputState.hpp"
#include "Optimization/ResourceProgram.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <iterator>
#include <libproc.h>
#include <mach/mach_time.h>
#include <string>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <pthread/qos.h>
#include <thread>
#include <vector>

namespace AgcDriver::DriverDetail::DrawWarm {

namespace {

bool flag(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

std::size_t aheadLimit() {
    static const std::size_t ahead = [] {
        const char* text = std::getenv("APS5_DRAW_WARM_AHEAD");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 0ull;
        return parsed == 0 ? std::size_t{16} : static_cast<std::size_t>(std::min<unsigned long long>(parsed, 256));
    }();
    return ahead;
}

struct Counters {
    std::atomic<std::uint64_t> submissions{0};
    std::atomic<std::uint64_t> draws{0};        // draw packets the worker reached
    std::atomic<std::uint64_t> warmed{0};       // draws whose every stage was materialized ahead of the CP
    std::atomic<std::uint64_t> stages{0};       // stages materialized (memo inserts or hits)
    std::atomic<std::uint64_t> behind{0};       // draws the CP had already started when the worker reached them
    std::atomic<std::uint64_t> skipped{0};      // indirect, mesh or skipped-shader draws (not warmed)
    std::atomic<std::uint64_t> failed{0};       // decode or translation threw (the CP reports its own errors)
    std::atomic<std::uint64_t> leadWaits{0};    // the worker reached its lead limit and waited for the CP
    std::atomic<std::uint64_t> endWaitNs{0};    // CP time spent in End() waiting for the worker to let go
    std::atomic<std::uint64_t> workNs{0};       // worker time in decode + translation
};

Counters& counters() {
    static Counters& c = *new Counters;
    return c;
}

void report() {
    static const bool stats = flag("APS5_DRAW_WARM_STATS") || flag("APS5_PROFILE_DRAW");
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
    const auto draws = c.draws.exchange(0, std::memory_order_relaxed);
    const auto warmed = c.warmed.exchange(0, std::memory_order_relaxed);
    AgcDriver::ProfilePrint_nid_no_patch("[draw-warm] (10 s) %llu submissions, %llu draws reached: %llu warmed (%llu stages), %llu behind the CP, %llu skipped, %llu failed; %llu lead waits; worker busy %.2f s; CP waited %.2f ms in End\n",
        static_cast<unsigned long long>(c.submissions.exchange(0, std::memory_order_relaxed)), static_cast<unsigned long long>(draws), static_cast<unsigned long long>(warmed),
        static_cast<unsigned long long>(c.stages.exchange(0, std::memory_order_relaxed)), static_cast<unsigned long long>(c.behind.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long long>(c.skipped.exchange(0, std::memory_order_relaxed)), static_cast<unsigned long long>(c.failed.exchange(0, std::memory_order_relaxed)),
        static_cast<unsigned long long>(c.leadWaits.exchange(0, std::memory_order_relaxed)), c.workNs.exchange(0, std::memory_order_relaxed) / 1e9,
        c.endWaitNs.exchange(0, std::memory_order_relaxed) / 1e6);
}

// The opcodes whose Pm4::Execute (cp/src/Pm4.cpp) changes nothing but the QueueState it is given: NOP (markers,
// context save/restore, reset), SET_BASE, CLEAR_STATE, INDEX_BUFFER_SIZE, SET_PREDICATION (the state only),
// INDEX_BASE, CONTEXT_CONTROL, INDEX_TYPE, NUM_INSTANCES, SET_CONFIG/CONTEXT/SH/UCONFIG(_INDEX)_REG, WRITE_CONST_RAM.
// A whitelist: ATOMIC_GDS (0x1d), for one, is not in Pm4::AccessesMemory yet writes the shared GDS.
bool QueueStateOnly(std::uint32_t opcode) {
    switch (opcode) {
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x20: case 0x26: case 0x28: case 0x2a: case 0x2f:
        case 0x68: case 0x69: case 0x76: case 0x79: case 0x7a: case 0x81: return true;
        default: return false;
    }
}

// One submission handed to the workers. `submission` is borrowed: End() does not return while a worker uses it.
// The register state is copied once here (CP thread) and once per worker on the worker's own thread.
struct Job {
    const Submission* submission = nullptr;
    std::optional<QueueState> state;
    std::optional<ShaderRecompiler::SpirvTarget> target;
    bool fixedSlots = false;
    // PAR-STEP2: set in ahead mode (DrawAhead.hpp).
    std::optional<DrawAhead::Hooks> hooks;
};

std::uint64_t wallNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
std::uint64_t threadCpuNs() { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

// DA-FIX instrumentation: which kind of core the calling thread is on. Apple Silicon numbers the efficiency cores
// first (checked on the M5: cpus 0-5 E, 6-9 P with pthread_cpu_number_np under UI vs background QoS), so a cpu
// number below hw.perflevel1.logicalcpu (perflevel1 = the efficiency level when there are two levels) is an E-core.
bool onEfficiencyCore() {
    static const std::size_t efficiency = [] {
        int levels = 0, count = 0;
        std::size_t size = sizeof(levels);
        if (sysctlbyname("hw.nperflevels", &levels, &size, nullptr, 0) != 0 || levels < 2) return std::size_t{0};
        size = sizeof(count);
        if (sysctlbyname("hw.perflevel1.logicalcpu", &count, &size, nullptr, 0) != 0 || count <= 0) return std::size_t{0};
        return static_cast<std::size_t>(count);
    }();
    std::size_t cpu = 0;
    return efficiency != 0 && pthread_cpu_number_np(&cpu) == 0 && cpu < efficiency;
}

struct CpCounters {
    std::atomic<std::uint64_t> submissions{0}, busyNs{0}, cpuNs{0}, draws{0}, drawsOnE{0}, consumeNs{0}, beginNs{0}, endNs{0};
    std::atomic<std::uint64_t> workerCpuNs{0}, workerWallNs{0}, workerDraws{0}, workerDrawsOnE{0}, workerTranslateNs{0}, leadWaits{0}, wakes{0}, retired{0};
};

CpCounters& cpCounters() {
    static CpCounters& c = *new CpCounters;
    return c;
}

std::uint64_t takeCount(std::atomic<std::uint64_t>& value) { return value.exchange(0, std::memory_order_relaxed); }

std::size_t workerCount() {
    static const std::size_t count = [] {
        const char* text = std::getenv("APS5_DRAW_AHEAD_WORKERS");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 0ull;
        return parsed == 0 ? std::size_t{2} : static_cast<std::size_t>(std::min<unsigned long long>(parsed, 4));
    }();
    return DrawAhead::Enabled() ? count : 1;
}

// APS5_DRAW_AHEAD_QOS (ahead mode only; the step-1 warmer keeps the default QoS).
qos_class_t aheadQos() {
    const char* text = std::getenv("APS5_DRAW_AHEAD_QOS");
    const std::string value = text != nullptr ? text : "";
    if (value == "interactive" || value == "ui") return QOS_CLASS_USER_INTERACTIVE;
    if (value == "initiated") return QOS_CLASS_USER_INITIATED;
    if (value == "default") return QOS_CLASS_DEFAULT;
    if (value == "background") return QOS_CLASS_BACKGROUND;
    return QOS_CLASS_UTILITY;
}

const char* qosName(qos_class_t qos) {
    switch (qos) {
        case QOS_CLASS_USER_INTERACTIVE: return "interactive";
        case QOS_CLASS_USER_INITIATED: return "initiated";
        case QOS_CLASS_DEFAULT: return "default";
        case QOS_CLASS_BACKGROUND: return "background";
        default: return "utility";
    }
}

// What the CP retired (DA-FIX): destroyed by a worker between draws.
struct Graveyard {
    std::mutex mutex;
    std::vector<std::shared_ptr<const void>> items;
    std::atomic<std::size_t> count{0};

    void Add(std::vector<std::shared_ptr<const void>>& batch) {
        std::lock_guard lock(mutex);
        if (items.empty()) items.swap(batch);
        else std::move(batch.begin(), batch.end(), std::back_inserter(items));
        count.store(items.size(), std::memory_order_release);
        batch.clear();
    }
    void Drain() {
        if (count.load(std::memory_order_acquire) == 0) return;
        std::vector<std::shared_ptr<const void>> dead;
        {
            std::lock_guard lock(mutex);
            dead.swap(items);
            count.store(0, std::memory_order_release);
        }
        cpCounters().retired.fetch_add(dead.size(), std::memory_order_relaxed);
        dead.clear();  // the destructors run here, on the worker
    }
};

Graveyard& graveyard() {
    static Graveyard& g = *new Graveyard;
    return g;
}

// The CP's cursor in the current submission, shared by every worker.
std::atomic<std::size_t> cpCursor{0};
std::atomic<bool> cpStarted{false};

// Whether the CP has started the draw at `cursor` (or one after it).
bool passed(std::size_t cursor) {
    return cpStarted.load(std::memory_order_seq_cst) && cpCursor.load(std::memory_order_seq_cst) >= cursor;
}

class Worker {
public:
    Worker(std::size_t index_, std::size_t stride_) : index(index_), stride(stride_), thread([this] { loop(); }) { thread.detach(); }

    void Begin(std::shared_ptr<const Job> job) {
        std::unique_lock lock(mutex);
        idle.wait(lock, [&] { return !busy; });
        pending = std::move(job);
        stop.store(false, std::memory_order_seq_cst);
        busy = true;
        CountUntakenSlots(slots.Clear());
        wake.notify_all();
    }

    std::shared_ptr<DrawAhead::Slot> Take(std::size_t cursor) {
        auto taken = slots.Take(cursor);
        if (taken.dropped != 0) CountUntakenSlots(taken.dropped);
        return taken.found ? std::move(taken.slot) : nullptr;
    }

    // CP: wakes this worker only when it sleeps for a point the CP has now reached.
    void Progress(std::size_t cursor) {
        if (!waiting.load(std::memory_order_seq_cst) || cursor < wakeAt.load(std::memory_order_seq_cst)) return;
        cpCounters().wakes.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(mutex);
        wake.notify_all();
    }

    void RequestStop() {
        std::lock_guard lock(mutex);
        stop.store(true, std::memory_order_seq_cst);
        wake.notify_all();
    }

    void AwaitIdle() {
        std::unique_lock lock(mutex);
        idle.wait(lock, [&] { return !busy; });
        CountUntakenSlots(slots.Clear());
    }

private:
    bool stopping() const { return stop.load(std::memory_order_acquire); }

    // Waits while the worker's translated draws the CP has not reached fill the lead limit. With the lead full it
    // sleeps until the CP has passed half of it (hysteresis: the CP signals once per lead/2 draws). False: stop.
    bool awaitLead(std::deque<std::size_t>& lead) {
        for (;;) {
            while (!lead.empty() && passed(lead.front())) lead.pop_front();
            if (lead.size() < aheadLimit()) return true;
            counters().leadWaits.fetch_add(1, std::memory_order_relaxed);
            cpCounters().leadWaits.fetch_add(1, std::memory_order_relaxed);
            const auto target = lead[lead.size() / 2];
            wakeAt.store(target, std::memory_order_seq_cst);
            waiting.store(true, std::memory_order_seq_cst);
            {
                std::unique_lock lock(mutex);
                wake.wait_for(lock, std::chrono::milliseconds(2), [&] { return stopping() || passed(target); });
            }
            waiting.store(false, std::memory_order_seq_cst);
            if (stopping()) return false;
        }
    }

    static void CountUntakenSlots(std::size_t count) {
        if (count != 0) DrawAhead::CountUntaken(count);
    }

    void loop() {
        // DA-FIX: ahead mode used QOS_CLASS_USER_INTERACTIVE here, competing with the CP (also user-interactive) and
        // pushing the game's default-QoS threads off the 4 performance cores. The workers now default to utility.
        if (DrawAhead::Enabled()) {
            pthread_set_qos_class_self_np(aheadQos(), 0);
            char name[32];
            std::snprintf(name, sizeof(name), "aps5-draw-ahead-%zu", index);
            pthread_setname_np(name);
        }
        for (;;) {
            std::shared_ptr<const Job> job;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return busy && pending != nullptr; });
                job = std::move(pending);
                pending = nullptr;
            }
            const auto wallStart = wallNs();
            const auto cpuStart = threadCpuNs();
            try {
                run(*job);
            } catch (...) {
                counters().failed.fetch_add(1, std::memory_order_relaxed);
            }
            if (CpTimeEnabled()) {
                cpCounters().workerWallNs.fetch_add(wallNs() - wallStart, std::memory_order_relaxed);
                cpCounters().workerCpuNs.fetch_add(threadCpuNs() - cpuStart, std::memory_order_relaxed);
            }
            job.reset();
            {
                std::lock_guard lock(mutex);
                busy = false;
                idle.notify_all();
            }
            graveyard().Drain();
            report();
        }
    }

    void run(const Job& job) {
        // No GPU-write flush, no resolve of a guarded resident target from this thread (GuestGuardHooks.hpp).
        const GuestMemory::SpeculativeReadScope speculative;
        if (index == 0) counters().submissions.fetch_add(1, std::memory_order_relaxed);
        const auto& submission = *job.submission;
        QueueState scratch = *job.state;
        const auto& commands = submission.commands;
        std::deque<std::size_t> lead;
        std::size_t packets = 0;
        std::size_t ordinal = 0;
        const bool timed = CpTimeEnabled();
        for (std::size_t cursor = 0; cursor < commands.size();) {
            // End() sets `stop`; checked at every draw and every 256 packets so it never waits for a long tail.
            if ((++packets & 255u) == 0 && stopping()) return;
            const auto header = commands[cursor];
            if (Pm4::FillerPacket(header)) {
                ++cursor;
                continue;
            }
            const auto count = Pm4::PacketWords(header);
            if (cursor + count > commands.size()) break;
            const auto packet = std::span(commands).subspan(cursor, count);
            const auto opcode = (header >> 8u) & 0xffu;
            const auto next = cursor + count;
            if (header == FlipPacketHeader || header == RenderingWaitPacketHeader) {
                cursor = next;
                continue;
            }
            if (Pm4::IndirectDrawOpcode(opcode)) {
                // Its parameters live in guest memory the CP reads after the draw's GPU writers: not warmed.
                if (ordinal++ % stride == index) {
                    counters().draws.fetch_add(1, std::memory_order_relaxed);
                    counters().skipped.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (Pm4::DrawOpcode(opcode)) {
                if (stopping()) return;
                // DA-FIX: worker k of n translates the draws whose ordinal is k mod n (the others only track state).
                if (ordinal++ % stride == index) {
                    counters().draws.fetch_add(1, std::memory_order_relaxed);
                    if (passed(cursor)) {
                        counters().behind.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        if (!awaitLead(lead)) return;
                        if (passed(cursor)) {
                            counters().behind.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            const auto started = std::chrono::steady_clock::now();
                            if (job.hooks ? aheadDraw(job, scratch, packet, cursor) : warmDraw(job, scratch, packet)) lead.push_back(cursor);
                            const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
                            counters().workNs.fetch_add(ns, std::memory_order_relaxed);
                            if (timed) {
                                auto& cp = cpCounters();
                                cp.workerTranslateNs.fetch_add(ns, std::memory_order_relaxed);
                                cp.workerDraws.fetch_add(1, std::memory_order_relaxed);
                                if (onEfficiencyCore()) cp.workerDrawsOnE.fetch_add(1, std::memory_order_relaxed);
                            }
                            graveyard().Drain();
                        }
                    }
                }
            } else if (Pm4::IndirectRegisterOpcode(opcode)) {
                // Read at submit (Driver::readRegisterLists), so applying them reads no guest memory.
                const auto found = submission.registerLists.find(cursor);
                if (found != submission.registerLists.end()) {
                    try {
                        Pm4::ExecuteIndirectRegisters(packet, found->second, scratch);
                    } catch (...) {
                    }
                }
            } else if (QueueStateOnly(opcode) && !Pm4::AccessesMemory(header)) {
                // Register and state packets only: anything that reads or writes guest memory or GDS, waits or signals
                // is left to the CP (a register value the worker misses only makes its keys differ from the CP's).
                try {
                    Pm4::Execute(packet, scratch);
                } catch (...) {
                }
            }
            cursor = next;
        }
    }

    // PAR-STEP2: the draw translated with the driver's own functions (DrawAhead::Translate) and published as a slot.
    // DA-FIX: the slot also carries its ready-made draw-cache entry, so the CP inserts a pointer and allocates nothing.
    bool aheadDraw(const Job& job, const QueueState& queue, std::span<const std::uint32_t> packet, std::size_t cursor) {
        try {
            auto translation = DrawAhead::Translate(*job.hooks, *job.submission, queue, packet, false, DrawAhead::PrepEnabled());
            DrawAhead::CountTranslateOutcome(translation.outcome);
            if (translation.outcome == DrawAhead::Translation::Outcome::Indirect || translation.outcome == DrawAhead::Translation::Outcome::Mesh) counters().skipped.fetch_add(1, std::memory_order_relaxed);
            if (translation.slot == nullptr) return false;
            DrawAhead::PrepareEntry(*job.hooks, *translation.slot);
            counters().warmed.fetch_add(1, std::memory_order_relaxed);
            slots.Publish(cursor, std::move(translation.slot));
            DrawAhead::CountPublished();
            return true;
        } catch (...) {
            counters().failed.fetch_add(1, std::memory_order_relaxed);
            DrawAhead::CountTranslateOutcome(DrawAhead::Translation::Outcome::Failed);
            return false;
        }
    }

    // Driver::draw's translation of one draw, up to and including each stage's Materialize. True when every
    // stage was materialized.
    static bool warmDraw(const Job& job, const QueueState& queue, std::span<const std::uint32_t> packet) {
        using Stage = ShaderRecompiler::ShaderStage;
        using Role = ShaderRecompiler::ProgramRole;
        auto& c = counters();
        try {
            const auto& submission = *job.submission;
            const auto drawParameters = Pm4::ResolveDraw(packet, queue);
            if (drawParameters.indirect) {
                c.skipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            // Driver::decodeDraw.
            DrawDecode decode;
            decode.state = Graphics::DecodeState(queue, VertexWorkgroupRequired(queue, *submission.shaders));
            // Mesh draws patch hidden user words with the index buffer (Driver::draw setMeshIndexBuffer): not warmed.
            if (decode.state.stages.mesh) {
                c.skipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            DecodeGraphicsPrograms(decode, queue, *submission.shaders, false, true);
            decode.pixel = Graphics::DecodePixelStageInfo(queue.context, Graphics::ExportMappings(decode.state), Graphics::PixelProgramSkipped(queue));
            decode.pixel.targetExportPacking = Graphics::ExportPackings(decode.state);
            decode.pixel.dualSourceBlend = decode.state.dualSourceBlend;
            decode.pixel.alphaToCoverage = decode.state.alphaToCoverage;
            if (decode.pixel.ancillary) decode.pixel.rasterPrimitive = Graphics::RasterPrimitiveOf(decode.state);
            if (decode.pixel.ancillary) decode.pixel.layerExported = decode.state.layerExports != 0;
            decode.pixel.ditheredAlphaToCoverage = decode.state.ditheredAlphaToCoverage;

            const auto& graphics = decode.state;
            const auto& programs = decode.programs;
            const auto& roles = decode.roles;
            if (const auto skippedShader = SkippedShader(); skippedShader != 0 && std::any_of(programs.begin(), programs.end(), [&](const DrawProgram& program) { return program.binary.codeAddress == skippedShader; })) {
                c.skipped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            auto pixel = decode.pixel;

            std::vector<ShaderRecompiler::MemoryRegion> memory;
            std::vector<ShaderRecompiler::LinkedProgram> linked;
            for (std::size_t i = 0; i < programs.size(); ++i) {
                const auto& program = programs[i];
                for (const auto& region : program.memory) {
                    if (!region.bytes.empty()) memory.push_back(region);
                }
                linked.push_back({roles[i], program.binary, program.userDataBase, program.firstUserSgpr, program.userData});
            }
            std::vector<std::optional<ShaderRecompiler::ShaderVertexStageInfo>> vertexInfos(programs.size());
            for (std::size_t i = 0; i < programs.size(); ++i) {
                const auto& program = programs[i];
                if (program.binary.stage == Stage::Fragment || roles[i] == Role::GeometryBack) continue;
                std::vector<Graphics::DecodeRead> reads;
                vertexInfos[i] = Graphics::DecodeVertexStageInfo(program.binary.header, program.binary.headerAddress, program.userData, &reads, false, 8u - program.firstUserSgpr);
                if (vertexInfos[i]) vertexInfos[i]->paClVsOutCntl = PositionExportLayout(program.snapshot.get(), program.codeOffset, program.binary.code, readRegister(queue.context, 0x207), program.tailContinuation.get()) | graphics.layerExports;
            }

            // No pending-write hook: the worker reads guest memory as it is now and never waits for GPU work. Where
            // the CP's hook would serve other bytes, the CP's capture hashes differently and misses this entry.
            ShaderMemory shaderMemory(memory);
            // Every regions vector a request has pointed at stays alive until this draw is done.
            std::deque<std::vector<ShaderRecompiler::MemoryRegion>> kept;
            std::vector<std::shared_ptr<const ShaderRecompiler::RecompileResult>> results(programs.size());
            std::uint32_t pushCursorBytes = 0;
            for (std::size_t i = 0; i < programs.size(); ++i) {
                if (roles[i] == Role::GeometryBack) continue;
                const auto& program = programs[i];
                pushCursorBytes = Graphics::StagePushOffset(pushCursorBytes, program.binary.stage, job.fixedSlots);
                const auto pushOffset = pushCursorBytes;
                if (program.binary.stage == Stage::Fragment) {
                    for (auto previous = i; previous-- > 0;) {
                        if (results[previous] == nullptr) continue;
                        pixel = Graphics::DefaultUnexportedInputs(decode.pixel, results[previous]->parameterExports);
                        break;
                    }
                }
                // Driver::materializeDrawStage's request.
                const auto waveSize = program.binary.stage == Stage::Fragment ? graphics.stages.fragmentWaveSize : graphics.stages.vertexWaveSize;
                ShaderRecompiler::RecompileRequest request{
                    program.binary,
                    {waveSize, program.firstUserSgpr, program.userData, std::nullopt, program.binary.stage == Stage::Fragment ? std::optional(pixel) : std::nullopt, vertexInfos[i], memory, RegisteredFloatMode(*program.snapshot)},
                    *job.target,
                    {0, 0, pushOffset, (graphics.stages.mesh ? ShaderRecompiler::MeshDrawPushOffsetBytes : graphics.stages.tessellation && pushOffset < Graphics::PipelinePushSlotBytes ? ShaderRecompiler::TessellationLevelPushOffsetBytes : Graphics::PipelinePushSlotBytes) - pushOffset % Graphics::PipelinePushSlotBytes},
                    ShaderRecompiler::GraphicsCompileContext{program.firstUserSgpr, linked, graphics.stages.mesh, graphics.stages.tessellation, {drawParameters.indexAddress, drawParameters.indexCount, drawParameters.indexSize, drawParameters.instanceCount}}
                };
                const auto invocation = InvocationFor(*program.snapshot, program.codeOffset, request);
                const auto capture = shaderMemory.Capture(invocation);
                static_cast<void>(shaderMemory.TakeRecentRegions());
                kept.push_back(std::move(memory));
                memory = shaderMemory.Regions();
                request.context.memory = memory;
                results[i] = invocation.Materialize(*capture);
                c.stages.fetch_add(1, std::memory_order_relaxed);
                pushCursorBytes += static_cast<std::uint32_t>(results[i]->pushConstants.size());
            }
            c.warmed.fetch_add(1, std::memory_order_relaxed);
            return true;
        } catch (...) {
            c.failed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    const std::size_t index;
    const std::size_t stride;
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable idle;
    std::shared_ptr<const Job> pending;
    bool busy = false;
    std::atomic<bool> stop{false};
    std::atomic<bool> waiting{false};
    std::atomic<std::size_t> wakeAt{0};
    DrawAhead::SlotRing<std::shared_ptr<DrawAhead::Slot>> slots;
    std::thread thread;
};

std::vector<Worker*>& workers() {
    // Never destroyed: the detached threads may still be waiting at process exit.
    static std::vector<Worker*>& instance = *[] {
        auto* list = new std::vector<Worker*>;
        const auto count = workerCount();
        for (std::size_t i = 0; i < count; ++i) list->push_back(new Worker(i, count));
        return list;
    }();
    return instance;
}

void beginJob(std::shared_ptr<const Job> job) {
    const auto started = CpTimeEnabled() ? wallNs() : 0;
    cpCursor.store(0, std::memory_order_seq_cst);
    cpStarted.store(false, std::memory_order_seq_cst);
    for (auto* w : workers()) w->Begin(job);
    if (started != 0) cpCounters().beginNs.fetch_add(wallNs() - started, std::memory_order_relaxed);
}

// CP thread: retired objects wait in a thread-local batch and go to the graveyard 32 at a time (one lock per batch).
std::vector<std::shared_ptr<const void>>& retireBatch() {
    thread_local std::vector<std::shared_ptr<const void>> batch = [] {
        std::vector<std::shared_ptr<const void>> v;
        v.reserve(64);
        return v;
    }();
    return batch;
}

void reportCpTime() {
    if (!CpTimeEnabled()) return;
    static std::atomic<std::int64_t> last{0};
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    auto previous = last.load(std::memory_order_relaxed);
    if (previous == 0) {
        last.compare_exchange_strong(previous, now, std::memory_order_relaxed);
        return;
    }
    if (now - previous < 10000 || !last.compare_exchange_strong(previous, now, std::memory_order_relaxed)) return;
    // Process CPU time and its share on the performance cores (rusage v6, mach ticks: only ratios and seconds).
    static rusage_info_v6 before{};
    rusage_info_v6 usage{};
    double processCpuS = 0, pShare = 0;
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&usage)) == 0) {
        mach_timebase_info_data_t timebase{};
        mach_timebase_info(&timebase);
        const auto total = (usage.ri_user_time + usage.ri_system_time) - (before.ri_user_time + before.ri_system_time);
        const auto performance = (usage.ri_user_ptime + usage.ri_system_ptime) - (before.ri_user_ptime + before.ri_system_ptime);
        if (before.ri_user_time != 0) {
            processCpuS = static_cast<double>(total) * timebase.numer / timebase.denom / 1e9;
            pShare = total != 0 ? 100.0 * static_cast<double>(performance) / static_cast<double>(total) : 0.0;
        }
        before = usage;
    }
    auto& c = cpCounters();
    const auto submissions = takeCount(c.submissions), busy = takeCount(c.busyNs), cpu = takeCount(c.cpuNs), draws = takeCount(c.draws), drawsOnE = takeCount(c.drawsOnE);
    const auto consume = takeCount(c.consumeNs), begin = takeCount(c.beginNs), end = takeCount(c.endNs);
    const auto wCpu = takeCount(c.workerCpuNs), wWall = takeCount(c.workerWallNs), wDraws = takeCount(c.workerDraws), wDrawsOnE = takeCount(c.workerDrawsOnE), wTranslate = takeCount(c.workerTranslateNs);
    const auto leadWaits = takeCount(c.leadWaits), wakes = takeCount(c.wakes), retired = takeCount(c.retired);
    const auto per = [](std::uint64_t ns, std::uint64_t n) { return n != 0 ? static_cast<double>(ns) / 1000.0 / static_cast<double>(n) : 0.0; };
    const auto pct = [](std::uint64_t a, std::uint64_t b) { return b != 0 ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    AgcDriver::ProfilePrint_nid_no_patch("[cp-time] (10 s) CP queue 0: %llu submissions, %llu draws, busy %.0f ms (%.1f us/draw), on-cpu %.0f ms (%.0f%% of busy), draws on E-cores %.1f%%; draw-ahead %s: consume %.2f us/draw, begin %.2f ms, end wait %.2f ms; workers %zu (qos %s): busy %.0f ms, on-cpu %.0f ms, %llu translated (%.1f us each, %.1f%% on E-cores), %llu lead waits, %llu CP wakes, %llu objects retired; process cpu %.2f s, %.0f%% on P-cores\n",
        static_cast<unsigned long long>(submissions), static_cast<unsigned long long>(draws), busy / 1e6, per(busy, draws), cpu / 1e6, pct(cpu, busy), pct(drawsOnE, draws),
        DrawAhead::Enabled() ? "on" : "off", per(consume, draws), begin / 1e6, end / 1e6,
        DrawAhead::Enabled() ? workerCount() : std::size_t{0}, qosName(aheadQos()), wWall / 1e6, wCpu / 1e6, static_cast<unsigned long long>(wDraws), per(wTranslate, wDraws), pct(wDrawsOnE, wDraws),
        static_cast<unsigned long long>(leadWaits), static_cast<unsigned long long>(wakes), static_cast<unsigned long long>(retired), processCpuS, pShare);
}

}

bool Enabled() {
    static const bool enabled = flag("APS5_DRAW_WARM");
    return enabled;
}

bool CpTimeEnabled() {
    static const bool enabled = flag("APS5_CP_TIME") || flag("APS5_DRAW_AHEAD_STATS") || flag("APS5_PROFILE_DRAW");
    return enabled;
}

void NoteConsumeNs(std::uint64_t nanoseconds) { cpCounters().consumeNs.fetch_add(nanoseconds, std::memory_order_relaxed); }

namespace {
thread_local int cpScopeDepth = 0;
}

CpScope::CpScope(bool queue0) {
    // Outermost Driver::execute of the queue-0 thread only (executeRewindTail may re-enter it).
    if (!queue0 || !CpTimeEnabled()) return;
    counted = true;
    if (cpScopeDepth++ != 0) return;
    active = true;
    wallStart = wallNs();
    cpuStart = threadCpuNs();
}

CpScope::~CpScope() {
    if (!counted) return;
    --cpScopeDepth;
    if (!active) return;
    auto& c = cpCounters();
    c.submissions.fetch_add(1, std::memory_order_relaxed);
    c.busyNs.fetch_add(wallNs() - wallStart, std::memory_order_relaxed);
    c.cpuNs.fetch_add(threadCpuNs() - cpuStart, std::memory_order_relaxed);
    reportCpTime();
}

void Begin(const Submission& submission, const QueueState& start, const ShaderRecompiler::SpirvTarget& target, bool fixedSlots) {
    auto job = std::make_shared<Job>();
    job->submission = &submission;
    job->state.emplace(start);
    job->target.emplace(target);
    job->fixedSlots = fixedSlots;
    beginJob(std::move(job));
}

void BeginAhead(const Submission& submission, const QueueState& start, const DrawAhead::Hooks& hooks) {
    auto job = std::make_shared<Job>();
    job->submission = &submission;
    job->state.emplace(start);
    job->target.emplace(hooks.device->Target());
    job->fixedSlots = hooks.device->GraphicsPipelineLibraries();
    job->hooks.emplace(hooks);
    beginJob(std::move(job));
}

void Progress(std::size_t cursor, bool active, bool queue0) {
    if (queue0 && CpTimeEnabled()) {
        auto& c = cpCounters();
        c.draws.fetch_add(1, std::memory_order_relaxed);
        if (onEfficiencyCore()) c.drawsOnE.fetch_add(1, std::memory_order_relaxed);
    }
    if (!active) return;
    cpStarted.store(true, std::memory_order_seq_cst);
    cpCursor.store(cursor, std::memory_order_seq_cst);
    for (auto* w : workers()) w->Progress(cursor);
}

std::shared_ptr<DrawAhead::Slot> Take(std::size_t cursor) {
    auto& list = workers();
    if (list.size() == 1) return list.front()->Take(cursor);
    std::shared_ptr<DrawAhead::Slot> found;
    for (auto* w : list) {
        auto slot = w->Take(cursor);
        if (slot != nullptr) found = std::move(slot);
    }
    return found;
}

void Retire(std::shared_ptr<const void> garbage) {
    if (garbage == nullptr) return;
    auto& batch = retireBatch();
    batch.push_back(std::move(garbage));
    if (batch.size() >= 32) graveyard().Add(batch);
}

void End() {
    const auto started = std::chrono::steady_clock::now();
    auto& list = workers();
    for (auto* w : list) w->RequestStop();
    for (auto* w : list) w->AwaitIdle();
    if (!retireBatch().empty()) graveyard().Add(retireBatch());
    const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
    counters().endWaitNs.fetch_add(ns, std::memory_order_relaxed);
    if (CpTimeEnabled()) cpCounters().endNs.fetch_add(ns, std::memory_order_relaxed);
}

}
