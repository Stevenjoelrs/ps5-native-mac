// GPU LOD (mip) statistics behind GET_LOD_STATS (IT_GET_LOD_STATS 0x8E, libSceAgc sceAgcDcbGetLodStats; tracker
// P-AGC-LODSTATS). On the console a sampled texture whose T# sets MIP_STATS_CNT_EN (dword 5 bit 25) counts into
// counter MIP_STATS_CNT_ID (dword 6 bits 7:0, 256 counters), and GET_LOD_STATS writes a report a texture streamer
// reads: a 64-byte header whose first dword marks the report complete, then one 64-bit value per counter - the
// finest mip sampled in bits 59:56 (15: not sampled) and a sample count in bits 23:0 (layout: KytyPS5 / BryKytyPS5
// 70fa382, reverse-engineered from Astro Bot's streamer; the title's own SDK wrapper eboot 0x48f0a00 asks for
// 0x840 bytes = 64 + 256 * 8).
//
// Semantics decided here (Metal has no texture-sampling feedback, so the LOD the GPU computed is not observable):
//  * a counter that a draw or dispatch bound a sampled image to since the counter's last reset reports mip 0 (the
//    finest level: the quality-safe answer when the real LOD is unknown) and the number of such bindings,
//    saturated at 2^24 - 1;
//  * every other counter reports "not sampled" (15, count 0), as the hardware does for a counter nothing sampled.
// KytyPS5's report was all zeros ("every counter sampled at mip 0"), which tells a streamer to keep every tracked
// texture at full detail - the memory lead the Bry review found. Here only textures that are really sampled claim
// detail. Risk carried (item P-AGC-LODSTATS-VERIFY): Bry saw Astro Bot reload textures forever when counters no
// draw marked reported "not sampled"; Silent Hill's wrapper has no caller in the eboot (static scan), so the title
// is not expected to issue the packet at all.
//
// Counters are device-wide (the GPU's), not per queue, and shared by every device instance in the process.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_MIPSTATS_HPP
#define ANYPS5_GFX_METAL_CORE_MIPSTATS_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace AgcDriver::Metal {

inline constexpr std::uint32_t MipStatsCounterCount = 256;
inline constexpr std::size_t MipStatsHeaderBytes = 64;
inline constexpr std::uint64_t MipStatsNotSampled = std::uint64_t{0xf} << 56u;
inline constexpr std::uint32_t MipStatsMaxCount = 0xffffffu;

// T# fields (8-dword image descriptor): MIP_STATS_CNT_EN dword 5 bit 25, MIP_STATS_CNT_ID dword 6 bits 7:0.
inline bool MipStatsCounted(std::span<const std::uint32_t> tsharp) { return tsharp.size() >= 7 && ((tsharp[5] >> 25u) & 1u) != 0; }
inline std::uint32_t MipStatsCounterId(std::span<const std::uint32_t> tsharp) { return tsharp[6] & 0xffu; }

// What a GET_LOD_STATS packet asks for (libSceAgc sceAgcDcbGetLodStats layout: SIZE, ADDR_LO, ADDR_HI, CONTROL with
// CACHE_POLICY [29:28], REPORT_AND_RESET [19], FORCE_RESET [18], RESET_COUNT [17:10], INTERVAL [9:2]).
struct LodStatsRequest {
    std::uint32_t bytes = 0;
    std::uint64_t address = 0;  // 64-byte aligned (low 6 bits of ADDR_LO are not address bits)
    std::uint32_t cachePolicy = 0;
    bool reportAndReset = false;
    bool forceReset = false;
    std::uint32_t resetCount = 0;
    std::uint32_t interval = 0;
};
// Decodes the 5-dword packet; throws for a malformed one and for what is not implemented: periodic reporting
// (INTERVAL != 0, the CP writing reports on its own every INTERVAL * 100k clocks) and counted automatic resets
// (RESET_COUNT != 0). The title's wrapper passes 0 for both.
LodStatsRequest DecodeLodStatsPacket(std::span<const std::uint32_t> packet);

class MipStatsCounters {
public:
    // A draw or dispatch binds a sampled image (the T#'s 8 dwords); counts it when the descriptor enables counting.
    void NoteSampled(std::span<const std::uint32_t> tsharp);
    void Mark(std::uint32_t counter);
    // The report GET_LOD_STATS writes: `bytes` bytes (header + as many whole counters as fit, at most 256; the rest
    // of a larger buffer is zero). Resets every counter afterwards when `reset`.
    std::vector<std::byte> Report(std::uint32_t bytes, bool reset);
    void Reset();

private:
    std::mutex mutex;
    std::array<std::uint32_t, MipStatsCounterCount> counts{};
};

// The process-wide counters (one GPU).
MipStatsCounters& MipStats();

}  // namespace AgcDriver::Metal

#endif
