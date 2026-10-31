// SPDX-License-Identifier: GPL-2.0-only
#include "Telemetry.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif

#ifndef __APPLE__
extern "C" char** environ;
#endif

#ifndef APS5_GIT_COMMIT
#define APS5_GIT_COMMIT "unknown"
#endif

namespace AgcDriver::Metal::Telemetry {
namespace {

constexpr std::size_t kCounters = static_cast<std::size_t>(Counter::Count);
constexpr std::size_t kMaxKeyed = 16;
constexpr std::int64_t kWindowNs = 10'000'000'000;

// Field names in Counter order; null = not printed from this table (printed specially).
constexpr const char* kNames[kCounters] = {
    "flips", "draws", "draws_direct", "draws_indirect", "draws_indexed", "draws_mesh", "mesh_chunks", "draw_cpu_us_sum",
    "indirect_wait_us_sum", "validate_calls", "validate_memo_hits", "bda_scan_calls", "bda_scan_dwords", "bda_scan_us_sum",
    "bda_learned_adds", "bda_faults", "rect_noop_retired", "compute_fatal_drops", "staging_breach_count",
    "pipeline_cache_miss", "pipeline_create_us_sum", "draw_calls_encoded", "draws_skipped_before_encode",
    "gpu_wait_us_sum", "gpu_wait_count", "transient_wait_us_sum", "transient_wait_count", "gpu_busy_us_sum", "gpu_batches"};
static_assert(sizeof(kNames) / sizeof(kNames[0]) == kCounters);

constexpr const char* kPhaseNames[kPhaseCount] = {"reap", "variant_check", "validate", "plan", "index_wait", "index_scan", "vertex_layout", "pipelines", "target_wait", "target_meta", "provision",
                                                  "bind_vs", "bind_fs", "bind_wait", "tex_prepare", "feedback", "buffer_wait", "buffers", "bind_targets", "encode", "notes"};

void AppendEscaped(std::string& out, const std::string& s) {
    out += '"';
    for (const unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof(b), "\\u%04x", c);
                    out += b;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

void AppendU64(std::string& out, std::uint64_t v) { out += std::to_string(v); }

void AppendKeyed(std::string& out, const std::map<std::string, std::uint64_t>& m) {
    std::vector<std::pair<std::string, std::uint64_t>> items(m.begin(), m.end());
    std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    if (items.size() > kMaxKeyed) items.resize(kMaxKeyed);
    out += '{';
    bool first = true;
    for (const auto& [k, v] : items) {
        if (!first) out += ',';
        first = false;
        AppendEscaped(out, k);
        out += ':';
        AppendU64(out, v);
    }
    out += '}';
}

struct State {
    std::atomic<std::uint64_t> counters[kCounters]{};
    std::atomic<std::uint64_t> drawMax{0};
    std::atomic<std::uint64_t> phaseNs[kPhaseCount]{};
    std::atomic<std::uint64_t> phaseCount[kPhaseCount]{};
    std::atomic<std::int64_t> nextDueNs{0};  // steady ns since its epoch; 0 = not initialised
    std::mutex mutex;                        // keyed maps, window bookkeeping and the file
    std::map<std::string, std::uint64_t> drops, mipTail, layer, rect;
    std::chrono::steady_clock::time_point windowStart{};
    std::int64_t windowStartMs = 0;
    std::FILE* file = nullptr;
    bool fileTried = false;
    bool started = false;
};
State& S() {
    static State s;
    return s;
}

std::int64_t WallMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
std::int64_t SteadyNs() { return static_cast<std::int64_t>(NowNs()); }  // the Tick due check (one per draw when on)

// Caller holds s.mutex.
std::FILE* OpenFile(State& s) {
    if (s.fileTried) return s.file;
    s.fileTried = true;
    const char* path = std::getenv("APS5_TELEMETRY_FILE");
    if (path == nullptr || *path == '\0') path = "/tmp/aps5-telemetry.jsonl";
    s.file = std::fopen(path, "a");
    return s.file;
}

void WriteLine(State& s, const std::string& line) {
    if (std::FILE* f = OpenFile(s)) {
        std::fwrite(line.data(), 1, line.size(), f);
        std::fputc('\n', f);
        std::fflush(f);
    }
}

std::int64_t BinaryMtime() {
    char buf[4096];
#ifdef __APPLE__
    std::uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0) return 0;
#else
    const auto n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return 0;
    buf[n] = '\0';
#endif
    struct stat st{};
    return stat(buf, &st) == 0 ? static_cast<std::int64_t>(st.st_mtime) : 0;
}

std::map<std::string, std::string> EnvSnapshot() {
    std::map<std::string, std::string> out;
#ifdef __APPLE__
    char** env = *_NSGetEnviron();
#else
    char** env = environ;
#endif
    for (; env != nullptr && *env != nullptr; ++env) {
        if (std::strncmp(*env, "APS5_", 5) != 0) continue;
        const char* eq = std::strchr(*env, '=');
        if (eq == nullptr) continue;
        out[std::string(*env, static_cast<std::size_t>(eq - *env))] = eq + 1;
    }
    return out;
}

void StartLocked(State& s) {
    if (s.started) return;
    s.started = true;
    s.windowStart = std::chrono::steady_clock::now();
    s.windowStartMs = WallMs();
    s.nextDueNs.store(SteadyNs() + kWindowNs, std::memory_order_relaxed);
    WriteLine(s, FormatStart(s.windowStartMs, static_cast<long>(getpid()), BinaryMtime(), EnvSnapshot(), APS5_GIT_COMMIT));
}

void NoteKeyed(std::map<std::string, std::uint64_t> State::*which, const std::string& key) {
    auto& s = S();
    const std::lock_guard lock(s.mutex);
    (s.*which)[key] += 1;
}

}  // namespace

std::string FormatWindow(const WindowSnapshot& w) {
    std::string out;
    out.reserve(1024);
    char b[64];
    out += "{\"t_start_ms\":" + std::to_string(w.startMs) + ",\"t_end_ms\":" + std::to_string(w.endMs);
    const double secs = std::isfinite(w.windowSeconds) ? w.windowSeconds : 0.0;
    std::snprintf(b, sizeof(b), "%.3f", secs);
    out += std::string(",\"window_s\":") + b;
    for (std::size_t i = 0; i < kCounters; ++i) {
        out += ",\"";
        out += kNames[i];
        out += "\":";
        AppendU64(out, w.counters[i]);
        if (static_cast<Counter>(i) == Counter::DrawCpuUsSum) {
            out += ",\"draw_cpu_us_max\":";
            AppendU64(out, w.drawCpuUsMax);
        }
    }
    out += ",\"draw_phase_us\":{";
    for (std::size_t i = 0; i < kPhaseCount; ++i) {
        if (i != 0) out += ',';
        out += '"';
        out += kPhaseNames[i];
        out += "\":";
        AppendU64(out, w.phaseNs[i] / 1000);
    }
    out += "},\"draw_phase_n\":{";
    for (std::size_t i = 0; i < kPhaseCount; ++i) {
        if (i != 0) out += ',';
        out += '"';
        out += kPhaseNames[i];
        out += "\":";
        AppendU64(out, w.phaseCount[i]);
    }
    out += '}';
    out += ",\"drops\":";
    AppendKeyed(out, w.drops);
    out += ",\"drops_mip_tail_by_target\":";
    AppendKeyed(out, w.mipTailByTarget);
    out += ",\"layer_mismatch_by_tuple\":";
    AppendKeyed(out, w.layerMismatchByTuple);
    out += ",\"rect_noop_by_target\":";
    AppendKeyed(out, w.rectNoopByTarget);
    out += '}';
    return out;
}

std::string FormatStart(std::int64_t wallMs, long pid, std::int64_t binaryMtimeSeconds, const std::map<std::string, std::string>& env, const std::string& gitCommit) {
    std::string out = "{\"event\":\"start\",\"t_ms\":" + std::to_string(wallMs) + ",\"pid\":" + std::to_string(pid) + ",\"binary_mtime_s\":" + std::to_string(binaryMtimeSeconds) + ",\"git_commit\":";
    AppendEscaped(out, gitCommit);
    out += ",\"env\":{";
    bool first = true;
    for (const auto& [k, v] : env) {
        if (!first) out += ',';
        first = false;
        AppendEscaped(out, k);
        out += ':';
        AppendEscaped(out, v);
    }
    out += "}}";
    return out;
}

bool EnabledFrom(const char* noTelemetry, const char* file, const char* force) {
    const auto set = [](const char* v) { return v != nullptr && v[0] != '\0' && v[0] != '0'; };
    if (set(noTelemetry)) return false;
    return (file != nullptr && file[0] != '\0') || set(force);
}

bool Enabled() {
    static const bool on = EnabledFrom(std::getenv("APS5_NO_TELEMETRY"), std::getenv("APS5_TELEMETRY_FILE"), std::getenv("APS5_TELEMETRY"));
    return on;
}

void Init() {
    if (!Enabled()) return;
    try {
        auto& s = S();
        const std::lock_guard lock(s.mutex);
        StartLocked(s);
    } catch (...) {
    }
}

void Add(Counter counter, std::uint64_t n) {
    if (!Enabled()) return;
    S().counters[static_cast<std::size_t>(counter)].fetch_add(n, std::memory_order_relaxed);
}

const char* PhaseName(PhaseId phase) { return kPhaseNames[static_cast<std::size_t>(phase)]; }

void AddPhase(PhaseId phase, std::uint64_t ns) {
    if (!Enabled()) return;
    auto& s = S();
    s.phaseNs[static_cast<std::size_t>(phase)].fetch_add(ns, std::memory_order_relaxed);
    s.phaseCount[static_cast<std::size_t>(phase)].fetch_add(1, std::memory_order_relaxed);
}

void NoteDrop(const char* reason) {
    if (!Enabled()) return;
    try { NoteKeyed(&State::drops, reason); } catch (...) {}
}
void NoteMipTailTarget(std::uint64_t guestAddress) {
    if (!Enabled()) return;
    try {
        char b[32];
        std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(guestAddress));
        NoteKeyed(&State::mipTail, b);
    } catch (...) {}
}
void NoteLayerMismatchTuple(const std::string& tuple) {
    if (!Enabled()) return;
    try { NoteKeyed(&State::layer, tuple); } catch (...) {}
}
void NoteRectNoopTarget(const std::string& target) {
    if (!Enabled()) return;
    try { NoteKeyed(&State::rect, target); } catch (...) {}
}

namespace {
std::string FlushLocked(State& s) {
    const auto now = std::chrono::steady_clock::now();
    WindowSnapshot w;
    w.startMs = s.windowStartMs;
    w.endMs = WallMs();
    w.windowSeconds = std::chrono::duration<double>(now - s.windowStart).count();
    for (std::size_t i = 0; i < kCounters; ++i) w.counters[i] = s.counters[i].exchange(0, std::memory_order_relaxed);
    w.drawCpuUsMax = s.drawMax.exchange(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kPhaseCount; ++i) {
        w.phaseNs[i] = s.phaseNs[i].exchange(0, std::memory_order_relaxed);
        w.phaseCount[i] = s.phaseCount[i].exchange(0, std::memory_order_relaxed);
    }
    w.drops.swap(s.drops);
    w.mipTailByTarget.swap(s.mipTail);
    w.layerMismatchByTuple.swap(s.layer);
    w.rectNoopByTarget.swap(s.rect);
    s.windowStart = now;
    s.windowStartMs = w.endMs;
    s.nextDueNs.store(SteadyNs() + kWindowNs, std::memory_order_relaxed);
    const auto line = FormatWindow(w);
    WriteLine(s, line);
    return line;
}
}  // namespace

void Tick() {
    if (!Enabled()) return;
    auto& s = S();
    const auto due = s.nextDueNs.load(std::memory_order_relaxed);
    if (due != 0 && SteadyNs() < due) return;
    try {
        std::unique_lock lock(s.mutex, std::try_to_lock);
        if (!lock.owns_lock()) return;  // another thread is flushing
        if (!s.started) {
            StartLocked(s);
            return;
        }
        if (SteadyNs() < s.nextDueNs.load(std::memory_order_relaxed)) return;
        FlushLocked(s);
    } catch (...) {
    }
}

std::string FlushWindowNow() {
    if (!Enabled()) return {};
    try {
        auto& s = S();
        const std::lock_guard lock(s.mutex);
        StartLocked(s);
        return FlushLocked(s);
    } catch (...) {
        return {};
    }
}

void Scope::Finish() noexcept {
    const auto us = (NowNs() - start_) / 1000u;
    auto& s = S();
    s.counters[static_cast<std::size_t>(counter_)].fetch_add(us, std::memory_order_relaxed);
    if (counter_ == Counter::DrawCpuUsSum) {
        auto prev = s.drawMax.load(std::memory_order_relaxed);
        while (prev < us && !s.drawMax.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
        }
    }
}

}  // namespace AgcDriver::Metal::Telemetry
