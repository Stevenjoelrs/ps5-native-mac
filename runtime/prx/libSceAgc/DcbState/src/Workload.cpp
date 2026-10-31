// Workload-stream marker packets. Base: AnyPS5 libSceAgc/DcbState/src/Workload.cpp (GPL-2.0, @5507642).
// Workload streams only annotate command buffers for GPU profiling tools: every marker is a type-3 NOP the driver
// skips (AnyPS5 Pm4 Execute: NOP sub-op 0 is a no-op), so only its size and payload layout matter.
// Layouts (dwords after the NOP header):
//  * Active   (18 dwords, AnyPS5): [1] stream id, [2..3] 64-bit mask of the active workload ids, rest 0;
//  * Complete (12 dwords, AnyPS5): [1] stream id, [2] workload id, [3..4] 64-bit mask with that id cleared, rest 0;
//  * Inactive (12 dwords, our reconstruction; AnyPS5 aborted with NotImplemented): the Complete layout with
//    workload id 0xFFFFFFFF ("no workload") and an all-clear mask (every workload of the stream inactive).
// AnyPS5 rules kept: a null buffer, an unregistered stream (libSceAgcDriver sceAgcDriverRegisterWorkloadStream),
// a workload id > 63, a duplicate or an empty/over-long (> 63) active list return nullptr and emit nothing.
// Port changes: the builders are shared with the Acb variants (AnyPS5 aborted in all three Acb builders) and every
// function is exported under its NID.
#include "prx/libSceAgc/DcbState/include/Workload.hpp"

#include "prx/libSceAgc/Command/include/Packet.hpp"
#include "prx/libSceAgcDriver/Resource/include/Registration.hpp"
#include <cstdint>
#include <cstddef>
#include <cstring>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

namespace {

constexpr std::uint32_t OpcodeNop = 0x10;
constexpr std::uint32_t MaxWorkloadId = 63;
constexpr std::uint32_t MaxActiveCount = 63;

uint32_t* NewPacket(CommandBuffer* buf, std::uint32_t words, const char* function) {
    auto* packet = Agc::Command::Allocate(buf, words, function);
    std::memset(packet, 0, words * sizeof(std::uint32_t));
    packet[0] = Agc::Command::Header(OpcodeNop, words, 0);
    return packet;
}

}  // namespace

namespace Agc::Workload {

std::uint32_t* Complete(CommandBuffer* buf, std::uint32_t streamId, std::uint32_t workloadId, const char* function) {
    if (buf == nullptr || workloadId > MaxWorkloadId || !AgcDriverWorkloadStreamRegistered_nid_postfix(streamId)) return nullptr;
    const std::uint64_t clearMask = ~(std::uint64_t{1} << workloadId);
    auto* packet = NewPacket(buf, CompletePacketWords, function);
    packet[1] = streamId;
    packet[2] = workloadId;
    packet[3] = static_cast<std::uint32_t>(clearMask);
    packet[4] = static_cast<std::uint32_t>(clearMask >> 32);
    return packet;
}

std::uint32_t* Active(CommandBuffer* buf, std::uint32_t streamId, const std::uint32_t* workloadIds, std::uint32_t workloadCount, const char* function) {
    if (buf == nullptr || workloadIds == nullptr || workloadCount == 0 || workloadCount > MaxActiveCount || !AgcDriverWorkloadStreamRegistered_nid_postfix(streamId)) return nullptr;
    std::uint64_t mask = 0;
    for (std::uint32_t index = 0; index < workloadCount; ++index) {
        const auto id = workloadIds[index];
        if (id > MaxWorkloadId) return nullptr;
        const std::uint64_t bit = std::uint64_t{1} << id;
        if ((mask & bit) != 0) return nullptr;
        mask |= bit;
    }
    auto* packet = NewPacket(buf, ActivePacketWords, function);
    packet[1] = streamId;
    packet[2] = static_cast<std::uint32_t>(mask);
    packet[3] = static_cast<std::uint32_t>(mask >> 32);
    return packet;
}

std::uint32_t* Inactive(CommandBuffer* buf, std::uint32_t streamId, const char* function) {
    if (buf == nullptr || !AgcDriverWorkloadStreamRegistered_nid_postfix(streamId)) return nullptr;
    auto* packet = NewPacket(buf, InactivePacketWords, function);
    packet[1] = streamId;
    packet[2] = 0xFFFFFFFFu;
    return packet;  // [3..4] stay 0: no workload of the stream remains active
}

}  // namespace Agc::Workload

extern "C" {

uint32_t* APS5_VABI sceAgcDcbSetWorkloadComplete(CommandBuffer* buf, uint32_t stream_id, uint32_t workload_id) {
    return Agc::Workload::Complete(buf, stream_id, workload_id, __func__);
}

uint32_t* APS5_VABI sceAgcDcbSetWorkloadsActive(CommandBuffer* buf, uint32_t stream_id, const uint32_t* workload_ids, uint32_t workload_count) {
    return Agc::Workload::Active(buf, stream_id, workload_ids, workload_count, __func__);
}

uint32_t* APS5_VABI sceAgcDcbSetWorkloadStreamInactive(CommandBuffer* buf, uint32_t streamId) {
    return Agc::Workload::Inactive(buf, streamId, __func__);
}

}

APS5_EXPORT("hEK26Wdny6s", sceAgcDcbSetWorkloadComplete);
APS5_EXPORT("LFSPFmGc9Hg", sceAgcDcbSetWorkloadsActive);
APS5_EXPORT("FneFypEDRgY", sceAgcDcbSetWorkloadStreamInactive);
