// SPDX-License-Identifier: GPL-2.0-only
// P-AGC-LODSTATS: GET_LOD_STATS (0x8E) through the gfx command processor and the mip statistics counters
// (core/MipStats). Packets laid out as libSceAgc sceAgcDcbGetLodStats emits them (runtime DcbDraw/src/Stats.cpp).
#include "TestMain.hpp"
#include "cp_guest_memory_fake.hpp"
#include "MipStats.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include <array>
#include <cstring>
#include <vector>

using namespace AgcDriver;

namespace {

// sceAgcDcbGetLodStats(buf, cachePolicy, buffer, size, resetCount, forceReset, reportAndReset, interval).
std::vector<std::uint32_t> GetLodStats(const void* buffer, std::uint32_t bytes, bool reportAndReset, bool forceReset = false, std::uint32_t cachePolicy = 0, std::uint32_t resetCount = 0, std::uint32_t interval = 0) {
    const auto address = reinterpret_cast<std::uintptr_t>(buffer);
    const auto control = (cachePolicy << 28u) | (static_cast<std::uint32_t>(reportAndReset) << 19u) | (static_cast<std::uint32_t>(forceReset) << 18u) | (resetCount << 10u) | (interval << 2u);
    return {0xc0038e00u, bytes, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), control};
}

// An 8-dword T# with MIP_STATS_CNT_EN (dword 5 bit 25) and MIP_STATS_CNT_ID (dword 6 bits 7:0).
std::array<std::uint32_t, 8> Tsharp(bool counted, std::uint32_t id) {
    std::array<std::uint32_t, 8> t{0x1000u, 0x100u, 0, 0, 0, counted ? 1u << 25u : 0u, id | 0xabcd0000u, 0};
    return t;
}

std::uint64_t Counter(const std::uint8_t* report, std::size_t id) {
    std::uint64_t v;
    std::memcpy(&v, report + Metal::MipStatsHeaderBytes + id * 8, sizeof v);
    return v;
}

template <typename F>
bool Throws(F&& f) {
    try {
        f();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

}  // namespace

TEST(mip_stats_get_lod_stats_report) {
    auto& stats = Metal::MipStats();
    stats.Reset();
    QueueState q;
    // Two draws bind counted textures (counter 3 twice, counter 200 once); one binds an uncounted texture with id 7.
    stats.NoteSampled(Tsharp(true, 3));
    stats.NoteSampled(Tsharp(true, 3));
    stats.NoteSampled(Tsharp(true, 200));
    stats.NoteSampled(Tsharp(false, 7));
    alignas(64) static std::uint8_t report[0x840];
    std::memset(report, 0xee, sizeof report);
    // The title's SDK wrapper (eboot 0x48f0a00): an enabling packet without a buffer, then a 0x840-byte report with
    // REPORT_AND_RESET.
    const auto enable = GetLodStats(nullptr, 0, false);
    const auto lod = GetLodStats(report, sizeof report, true);
    CHECK(Pm4::UnsupportedReason(lod[0]).empty());
    Pm4::Validate(enable, 0);
    Pm4::Validate(lod, 0);
    CHECK(Pm4::AccessesMemory(lod[0]));
    const auto stores = Pm4::DecodeStores(lod);
    CHECK(stores.size() == 1 && stores[0].address == reinterpret_cast<std::uintptr_t>(report) && stores[0].bytes == sizeof report && stores[0].value == Pm4::PacketStore::Value::RunTime);
    CHECK(Pm4::DecodeStores(enable).empty());
    Pm4::Execute(enable, q);
    Pm4::Execute(lod, q);
    std::uint32_t complete;
    std::memcpy(&complete, report, sizeof complete);
    CHECK_EQ(complete, 1u);
    for (std::size_t i = 4; i < Metal::MipStatsHeaderBytes; ++i) CHECK_EQ(report[i], 0u);  // rest of the header zero
    CHECK_EQ(Counter(report, 3), 2u);    // sampled: finest mip 0 (bits 59:56), two bindings
    CHECK_EQ(Counter(report, 200), 1u);
    CHECK_EQ(Counter(report, 7), Metal::MipStatsNotSampled);  // uncounted texture: its id was not counted
    CHECK_EQ(Counter(report, 0), Metal::MipStatsNotSampled);
    CHECK_EQ(Counter(report, 255), Metal::MipStatsNotSampled);
    // REPORT_AND_RESET cleared the counters: the next report says nothing was sampled.
    Pm4::Execute(lod, q);
    CHECK_EQ(Counter(report, 3), Metal::MipStatsNotSampled);
    // Without a reset the counts accumulate across reports.
    stats.NoteSampled(Tsharp(true, 9));
    const auto keep = GetLodStats(report, sizeof report, false);
    Pm4::Execute(keep, q);
    stats.NoteSampled(Tsharp(true, 9));
    Pm4::Execute(keep, q);
    CHECK_EQ(Counter(report, 9), 2u);
    // FORCE_RESET without a buffer only resets.
    Pm4::Execute(GetLodStats(nullptr, 0, false, true), q);
    Pm4::Execute(keep, q);
    CHECK_EQ(Counter(report, 9), Metal::MipStatsNotSampled);
    // A small buffer: header plus the whole counters that fit; the tail beyond them is zero.
    alignas(64) static std::uint8_t small[64 + 2 * 8 + 4];
    std::memset(small, 0xee, sizeof small);
    stats.NoteSampled(Tsharp(true, 1));
    Pm4::Execute(GetLodStats(small, sizeof small, true), q);
    CHECK_EQ(Counter(small, 0), Metal::MipStatsNotSampled);
    CHECK_EQ(Counter(small, 1), 1u);
    for (std::size_t i = 64 + 16; i < sizeof small; ++i) CHECK_EQ(small[i], 0u);
    // Counts saturate at 24 bits.
    stats.Reset();
    for (std::uint32_t i = 0; i < 5; ++i) stats.Mark(4);
    CHECK(Throws([&] { stats.Mark(256); }));
    // Refused loudly: periodic reporting, counted resets, misaligned buffers, reserved control bits, a compute ring.
    CHECK(Throws([&] { Pm4::Validate(GetLodStats(report, sizeof report, false, false, 0, 0, 5), 0); }));
    CHECK(Throws([&] { Pm4::Validate(GetLodStats(report, sizeof report, false, false, 0, 3, 0), 0); }));
    CHECK(Throws([&] { Pm4::Validate(GetLodStats(report + 4, 64, false), 0); }));
    auto reserved = lod;
    reserved[4] |= 1u << 31u;
    CHECK(Throws([&] { Pm4::Validate(reserved, 0); }));
    CHECK(Throws([&] { Pm4::Validate(lod, 0x20); }));
    stats.Reset();
}
