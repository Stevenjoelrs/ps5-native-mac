// SPDX-License-Identifier: GPL-2.0-only
// Windowed telemetry (core/Telemetry): the JSON line of one window and the start event.
#include "Json.hpp"
#include "Telemetry.hpp"
#include "TestMain.hpp"
#include <cmath>
#include <cstdio>
#include <string>

using namespace AgcDriver::Metal;

namespace {

bool Balanced(const std::string& s) {
    int depth = 0;
    bool inString = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inString) {
            if (c == '\\') ++i;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') {
            if (--depth < 0) return false;
        }
    }
    return depth == 0 && !inString;
}

const char* const kRequired[] = {"t_start_ms", "t_end_ms", "window_s", "flips", "draws", "draws_direct", "draws_indirect", "draws_indexed", "draws_mesh", "mesh_chunks", "draw_cpu_us_sum", "draw_cpu_us_max", "indirect_wait_us_sum", "validate_calls", "validate_memo_hits", "bda_scan_calls", "bda_scan_dwords", "bda_scan_us_sum", "bda_learned_adds", "bda_faults", "drops", "drops_mip_tail_by_target", "layer_mismatch_by_tuple", "rect_noop_retired", "rect_noop_by_target", "compute_fatal_drops", "staging_breach_count", "pipeline_cache_miss", "pipeline_create_us_sum", "draw_calls_encoded", "draws_skipped_before_encode", "gpu_wait_us_sum", "gpu_wait_count", "transient_wait_us_sum", "transient_wait_count", "gpu_busy_us_sum", "gpu_batches", "draw_phase_us", "draw_phase_n"};

}  // namespace

TEST(telemetry_window_json_has_all_keys_and_parses) {
    Telemetry::WindowSnapshot w;
    w.startMs = 1792289124000;
    w.endMs = 1792289134321;
    w.windowSeconds = 10.321;
    w.counters[static_cast<std::size_t>(Telemetry::Counter::Draws)] = 1683;
    w.counters[static_cast<std::size_t>(Telemetry::Counter::ValidateCalls)] = 1683;
    w.drawCpuUsMax = 2037900;
    w.phaseNs[static_cast<std::size_t>(Telemetry::PhaseId::BindVs)] = 2500999;
    w.phaseCount[static_cast<std::size_t>(Telemetry::PhaseId::BindVs)] = 7;
    w.drops["rect/tessellation"] = 3;
    w.mipTailByTarget["0x80cfcb0000"] = 8;
    w.layerMismatchByTuple["rt0=fmt81 3840x2160 d1 L1 rt1=fmt81 64x64 d1 L64"] = 1;
    w.rectNoopByTarget["vs:0d562e10c7b2e53f ps:294a04b4ddb16ecc"] = 5;
    const auto line = Telemetry::FormatWindow(w);
    CHECK(Balanced(line));
    CHECK(line.find('\n') == std::string::npos);
    CHECK(line.find("nan") == std::string::npos && line.find("NaN") == std::string::npos && line.find("inf") == std::string::npos);
    const auto doc = Json::Parse(line);  // strict RFC 8259: throws on anything malformed
    for (const char* key : kRequired) CHECK(doc.Find(key) != nullptr);
    CHECK_EQ(doc["draws"].AsU64(), std::uint64_t{1683});
    CHECK_EQ(doc["draw_cpu_us_max"].AsU64(), std::uint64_t{2037900});
    CHECK_EQ(doc["t_start_ms"].AsU64(), std::uint64_t{1792289124000});
    CHECK_EQ(doc["drops"]["rect/tessellation"].AsU64(), std::uint64_t{3});
    CHECK_EQ(doc["drops_mip_tail_by_target"]["0x80cfcb0000"].AsU64(), std::uint64_t{8});
    CHECK_EQ(doc["draw_phase_us"]["bind_vs"].AsU64(), std::uint64_t{2500});  // 2,500,999 ns -> 2500 us
    CHECK_EQ(doc["draw_phase_n"]["bind_vs"].AsU64(), std::uint64_t{7});
    CHECK_EQ(doc["draw_phase_us"]["pipelines"].AsU64(), std::uint64_t{0});
    for (std::size_t i = 0; i < Telemetry::kPhaseCount; ++i) {
        const char* name = Telemetry::PhaseName(static_cast<Telemetry::PhaseId>(i));
        CHECK(doc["draw_phase_us"].Find(name) != nullptr);
        CHECK(doc["draw_phase_n"].Find(name) != nullptr);
    }
    CHECK(doc["window_s"].number > 10.3 && doc["window_s"].number < 10.4);
}

TEST(telemetry_window_json_nan_window_is_zero) {
    Telemetry::WindowSnapshot w;
    w.windowSeconds = std::nan("");
    const auto line = Telemetry::FormatWindow(w);
    CHECK(line.find("nan") == std::string::npos);
    CHECK_EQ(Json::Parse(line)["window_s"].number, 0.0);
    w.windowSeconds = INFINITY;
    CHECK_EQ(Json::Parse(Telemetry::FormatWindow(w))["window_s"].number, 0.0);
}

TEST(telemetry_keyed_objects_cap_at_16_keeping_largest) {
    Telemetry::WindowSnapshot w;
    for (int i = 0; i < 40; ++i) {
        char key[16];
        std::snprintf(key, sizeof(key), "0x%04x", i);
        w.mipTailByTarget[key] = static_cast<std::uint64_t>(i + 1);
    }
    const auto doc = Json::Parse(Telemetry::FormatWindow(w));
    const auto& m = doc["drops_mip_tail_by_target"].object;
    CHECK_EQ(m.size(), std::size_t{16});
    CHECK(m.count("0x0027") == 1);   // count 40: kept
    CHECK(m.count("0x0018") == 1);   // count 25: the 16th largest, kept
    CHECK(m.count("0x0017") == 0);   // count 24: dropped
    CHECK(m.count("0x0000") == 0);
}

TEST(telemetry_start_event_escapes_and_parses) {
    const auto line = Telemetry::FormatStart(1792289124000, 4242, 1792280000, {{"APS5_A", "x\"y\\z"}, {"APS5_B", "1"}}, "unknown");
    CHECK(Balanced(line));
    const auto doc = Json::Parse(line);
    CHECK_EQ(doc["event"].AsString(), std::string("start"));
    CHECK_EQ(doc["pid"].AsU64(), std::uint64_t{4242});
    CHECK_EQ(doc["git_commit"].AsString(), std::string("unknown"));
    CHECK_EQ(doc["env"]["APS5_A"].AsString(), std::string("x\"y\\z"));
}

TEST(telemetry_is_on_only_when_a_run_asks_for_it) {
    // GX-TELEMETRY-FREE: the play path (no APS5_TELEMETRY_FILE) pays no per-draw timer.
    CHECK(!Telemetry::EnabledFrom(nullptr, nullptr, nullptr));
    CHECK(!Telemetry::EnabledFrom(nullptr, "", nullptr));
    CHECK(Telemetry::EnabledFrom(nullptr, "/tmp/t.jsonl", nullptr));  // build/run/boot.sh
    CHECK(Telemetry::EnabledFrom(nullptr, nullptr, "1"));              // APS5_TELEMETRY=1: the old default file
    CHECK(!Telemetry::EnabledFrom(nullptr, nullptr, "0"));
    CHECK(!Telemetry::EnabledFrom("1", "/tmp/t.jsonl", "1"));          // APS5_NO_TELEMETRY=1 wins
    CHECK(Telemetry::EnabledFrom("0", "/tmp/t.jsonl", nullptr));
    const auto a = Telemetry::NowNs();
    const auto b = Telemetry::NowNs();
    CHECK(b >= a);
}
