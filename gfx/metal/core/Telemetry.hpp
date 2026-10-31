// SPDX-License-Identifier: GPL-2.0-only
// Windowed telemetry: lock-free counters bumped from the draw / flip / dispatch paths and, at most every 10 s of
// steady-clock time, ONE JSON object per line appended to APS5_TELEMETRY_FILE (default /tmp/aps5-telemetry.jsonl),
// followed by a reset of the window. Never throws.
// GX-TELEMETRY-FREE: telemetry is on only when a run asks for it, APS5_TELEMETRY_FILE set (build/run/boot.sh) or
// APS5_TELEMETRY=1 (the old always-on default, to /tmp/aps5-telemetry.jsonl); APS5_NO_TELEMETRY=1 wins over both. Off,
// every Add/Scope/PhaseScope (and the device's per-draw DrawLap) is a branch on a cached bool: no clock read on the
// play path (play-fast.sh sets neither). On, the timers read NowNs (mach_absolute_time, no syscall) instead of
// steady_clock (clock_gettime -> mach_continuous_time: 4.1% of the CP thread in the gameplay profile).
// Keyed counts (drops by reason, mip-tail drops by target, ...) are rare events kept in small mutex-guarded maps;
// the hot counters are plain atomics.
#ifndef ANYPS5_GFX_METAL_CORE_TELEMETRY_HPP
#define ANYPS5_GFX_METAL_CORE_TELEMETRY_HPP

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#ifdef __APPLE__
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

namespace AgcDriver::Metal::Telemetry {

enum class Counter : std::size_t {
    Flips,
    Draws,
    DrawsDirect,
    DrawsIndirect,
    DrawsIndexed,
    DrawsMesh,
    MeshChunks,
    DrawCpuUsSum,
    IndirectWaitUsSum,
    ValidateCalls,
    ValidateMemoHits,
    BdaScanCalls,
    BdaScanDwords,
    BdaScanUsSum,
    BdaLearnedAdds,
    BdaFaults,
    RectNoopRetired,
    ComputeFatalDrops,
    StagingBreachCount,
    PipelineCacheMiss,
    PipelineCreateUsSum,
    DrawCallsEncoded,
    DrawsSkippedBeforeEncode,
    GpuWaitUsSum,         // CP thread parked in MetalRuntime::Wait (per window)
    GpuWaitCount,         // waits that found the GPU not yet done
    TransientWaitUsSum,   // subset of GpuWaitUsSum: transient-budget back-pressure
    TransientWaitCount,
    GpuBusyUsSum,         // sum of GPUEndTime-GPUStartTime of the batches completed in the window
    GpuBatches,
    Count
};

// Phases of VulkanDevice::Draw in code order (same order as the device's DrawPart enum; the names are the JSON keys).
// Time is accumulated in ns (sub-microsecond phases would otherwise truncate to 0) and printed in us.
enum class PhaseId : std::size_t {
    Reap, VariantCheck, Validate, Plan, IndexWait, IndexScan, VertexLayout, Pipelines, TargetWait, TargetMeta, Provision,
    BindVs, BindFs, BindWait, TexPrepare, Feedback, BufferWait, Buffers, BindTargets, Encode, Notes,
    Count
};
constexpr std::size_t kPhaseCount = static_cast<std::size_t>(PhaseId::Count);
const char* PhaseName(PhaseId phase);

// One window's worth of data (what FormatWindow prints).
struct WindowSnapshot {
    std::int64_t startMs = 0, endMs = 0;  // wall clock, ms since the epoch
    double windowSeconds = 0;             // actual elapsed steady-clock time
    std::array<std::uint64_t, static_cast<std::size_t>(Counter::Count)> counters{};
    std::uint64_t drawCpuUsMax = 0;
    std::array<std::uint64_t, kPhaseCount> phaseNs{};     // draw_phase_us (printed as us)
    std::array<std::uint64_t, kPhaseCount> phaseCount{};  // draw_phase_n
    std::map<std::string, std::uint64_t> drops;            // reason -> count
    std::map<std::string, std::uint64_t> mipTailByTarget;  // guest hex address -> count
    std::map<std::string, std::uint64_t> layerMismatchByTuple;
    std::map<std::string, std::uint64_t> rectNoopByTarget;
};

// The JSON line (no trailing newline). Keyed objects are capped at 16 entries, the largest counts kept.
std::string FormatWindow(const WindowSnapshot& snapshot);
// The {"event":"start",...} line (no trailing newline).
std::string FormatStart(std::int64_t wallMs, long pid, std::int64_t binaryMtimeSeconds, const std::map<std::string, std::string>& env, const std::string& gitCommit);

bool Enabled();  // EnabledFrom(the three variables), read once
// The rule of Enabled, given getenv("APS5_NO_TELEMETRY"), getenv("APS5_TELEMETRY_FILE"), getenv("APS5_TELEMETRY").
bool EnabledFrom(const char* noTelemetry, const char* file, const char* force);

// Monotonic nanoseconds for the telemetry timers: mach_absolute_time scaled by the timebase (Apple), CLOCK_MONOTONIC
// elsewhere. Does not advance while the machine sleeps (unlike steady_clock on macOS); only differences are used.
inline std::uint64_t NowNs() {
#ifdef __APPLE__
    static const mach_timebase_info_data_t base = [] {
        mach_timebase_info_data_t b{};
        mach_timebase_info(&b);
        if (b.denom == 0) b.numer = b.denom = 1;
        return b;
    }();
    const std::uint64_t t = mach_absolute_time();
    return base.numer == base.denom ? t : t / base.denom * base.numer + t % base.denom * base.numer / base.denom;
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(ts.tv_nsec);
#endif
}
void Init();     // writes the start event once (idempotent); Tick calls it lazily too

void Add(Counter counter, std::uint64_t n = 1);
void AddPhase(PhaseId phase, std::uint64_t ns);  // one timed span of `phase`
void NoteDrop(const char* reason);
void NoteMipTailTarget(std::uint64_t guestAddress);
void NoteLayerMismatchTuple(const std::string& tuple);
void NoteRectNoopTarget(const std::string& target);
// Appends the window line when >= 10 s of steady time passed since the last one (cheap check otherwise).
void Tick();
// Forces a window line now (tests, shutdown). Returns the line written (empty when disabled or the file is unusable).
std::string FlushWindowNow();

// RAII microsecond timer: adds the elapsed time to `counter`; DrawCpuUsSum also feeds draw_cpu_us_max.
// Zero work (no clock reads) when telemetry is disabled.
class Scope {
public:
    explicit Scope(Counter counter) : counter_(counter), on_(Enabled()) {
        if (on_) start_ = NowNs();
    }
    ~Scope() {
        if (on_) Finish();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    void Finish() noexcept;
    Counter counter_;
    bool on_;
    std::uint64_t start_ = 0;
};

// RAII timer for one phase of the draw (adds a span to `phase`). Zero work when telemetry is disabled.
class PhaseScope {
public:
    explicit PhaseScope(PhaseId phase) : phase_(phase), on_(Enabled()) {
        if (on_) start_ = NowNs();
    }
    ~PhaseScope() {
        if (on_) AddPhase(phase_, NowNs() - start_);
    }
    PhaseScope(const PhaseScope&) = delete;
    PhaseScope& operator=(const PhaseScope&) = delete;

private:
    PhaseId phase_;
    bool on_;
    std::uint64_t start_ = 0;
};

}  // namespace AgcDriver::Metal::Telemetry

#endif
