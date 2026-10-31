#include "prx/libSceAgc/DcbDraw/include/Stats.hpp"

#include "prx/libSceAgc/Command/include/Packet.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

std::uint32_t* APS5_VABI sceAgcDcbGetLodStats(CommandBuffer* buf, std::uint8_t cachePolicy, const volatile void* buffer, std::uint32_t bufferSizeInBytes, std::uint32_t resetCount, std::uint8_t forceReset, std::uint8_t reportAndReset, std::uint32_t reportingIntervalIn100kClocks) {
    Agc::Command::CheckBits(cachePolicy, 3, __func__);
    Agc::Command::CheckBits(resetCount, 0xffu, __func__);
    Agc::Command::CheckBits(forceReset, 1, __func__);
    Agc::Command::CheckBits(reportAndReset, 1, __func__);
    Agc::Command::CheckBits(reportingIntervalIn100kClocks, 0xffu, __func__);
    const auto address = reinterpret_cast<std::uintptr_t>(buffer);
    if (address != 0) Agc::Command::CheckAddress(address, 64, __func__);
    const auto control = (static_cast<std::uint32_t>(cachePolicy) << 28u) | (static_cast<std::uint32_t>(reportAndReset) << 19u) | (static_cast<std::uint32_t>(forceReset) << 18u) | (resetCount << 10u) | (reportingIntervalIn100kClocks << 2u);
    // IT_GET_LOD_STATS (0x8E; KytyPS5 parses the same 5 dwords, header 0xc0038e00): SIZE, ADDR_LO, ADDR_HI, CONTROL.
    // The gfx command processor writes the report from its mip statistics counters (gfx metal/core/MipStats,
    // cp/src/Pm4.cpp; item P-AGC-LODSTATS). Port change: was a same-sized NOP that never wrote the buffer.
    return Agc::Command::Emit(buf, 0x8eu, {bufferSizeInBytes, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), control}, __func__);
}

// Port (our reconstruction; AnyPS5 aborted with NotImplemented): the size of an occlusion query begin / end packet.
// Each is one EVENT_WRITE of the pixel-pipe counter dump (4 dwords: header, event control, 8-byte aligned address
// lo/hi), the only occlusion-counter packet AnyPS5's driver decodes (Pm4.cpp: EVENT_WRITE event 0x39, index 1,
// size 4) -> 16 bytes each. The title imports only these sizes (its SDK inlines the packet writers) and its
// wrappers for them (eboot 0x48f0fb0 / 0x48f0fc0) have no callers. Review: no SDK header, Kyty or AnyPS5 source
// confirms the real size (item P-2c keeps it as an unverified reconstruction; unreachable from this title).
std::uint32_t APS5_VABI sceAgcDcbBeginOcclusionQueryGetSize() {
    return 16;
}

std::uint32_t APS5_VABI sceAgcDcbEndOcclusionQueryGetSize() {
    return 16;
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("vuSXe69VILM", sceAgcDcbGetLodStats);
APS5_EXPORT("ms1xVoZ-Vwc", sceAgcDcbBeginOcclusionQueryGetSize);
APS5_EXPORT("P1CugZ99Uzc", sceAgcDcbEndOcclusionQueryGetSize);
