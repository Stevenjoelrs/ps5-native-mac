// See MipStats.hpp (item P-AGC-LODSTATS).
// SPDX-License-Identifier: GPL-2.0-only
#include "MipStats.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace AgcDriver::Metal {

LodStatsRequest DecodeLodStatsPacket(std::span<const std::uint32_t> packet) {
    if (packet.size() != 5 || ((packet[0] >> 8u) & 0xffu) != 0x8eu) throw std::runtime_error("expected a 5-dword GET_LOD_STATS packet");
    LodStatsRequest r;
    r.bytes = packet[1];
    r.address = (packet[2] & ~0x3fu) | (static_cast<std::uint64_t>(packet[3]) << 32u);
    const auto control = packet[4];
    if ((control & ~((3u << 28u) | (1u << 19u) | (1u << 18u) | (0xffu << 10u) | (0xffu << 2u))) != 0) throw std::runtime_error("GET_LOD_STATS control has reserved bits set");
    r.cachePolicy = (control >> 28u) & 3u;
    r.reportAndReset = ((control >> 19u) & 1u) != 0;
    r.forceReset = ((control >> 18u) & 1u) != 0;
    r.resetCount = (control >> 10u) & 0xffu;
    r.interval = (control >> 2u) & 0xffu;
    if ((packet[2] & 0x3fu) != 0) throw std::runtime_error("GET_LOD_STATS address is not 64-byte aligned");
    if (r.address == 0 && r.bytes != 0) throw std::runtime_error("GET_LOD_STATS has a size but no buffer");
    if (r.address >> 48u) throw std::runtime_error("GET_LOD_STATS address exceeds 48 bits");
    if (r.interval != 0) throw std::runtime_error("GET_LOD_STATS periodic reporting (INTERVAL " + std::to_string(r.interval) + ") is not implemented");
    if (r.resetCount != 0) throw std::runtime_error("GET_LOD_STATS counted resets (RESET_COUNT " + std::to_string(r.resetCount) + ") are not implemented");
    return r;
}

void MipStatsCounters::NoteSampled(std::span<const std::uint32_t> tsharp) {
    if (MipStatsCounted(tsharp)) Mark(MipStatsCounterId(tsharp));
}

void MipStatsCounters::Mark(std::uint32_t counter) {
    if (counter >= MipStatsCounterCount) throw std::out_of_range("mip statistics counter " + std::to_string(counter) + " out of range");
    std::lock_guard lock(mutex);
    if (counts[counter] < MipStatsMaxCount) ++counts[counter];
}

std::vector<std::byte> MipStatsCounters::Report(std::uint32_t bytes, bool reset) {
    std::vector<std::byte> report(bytes);
    if (bytes == 0) {
        if (reset) Reset();
        return report;
    }
    std::lock_guard lock(mutex);
    if (bytes >= sizeof(std::uint32_t)) {
        const std::uint32_t complete = 1;
        std::memcpy(report.data(), &complete, sizeof complete);
    }
    const std::size_t counters = bytes > MipStatsHeaderBytes ? std::min<std::size_t>((bytes - MipStatsHeaderBytes) / 8u, MipStatsCounterCount) : 0;
    for (std::size_t id = 0; id < counters; ++id) {
        const std::uint64_t value = counts[id] != 0 ? counts[id] : MipStatsNotSampled;  // mip 0 + count, or not sampled
        std::memcpy(report.data() + MipStatsHeaderBytes + id * 8u, &value, sizeof value);
    }
    if (reset) counts.fill(0);
    return report;
}

void MipStatsCounters::Reset() {
    std::lock_guard lock(mutex);
    counts.fill(0);
}

MipStatsCounters& MipStats() {
    static MipStatsCounters counters;
    return counters;
}

}  // namespace AgcDriver::Metal
