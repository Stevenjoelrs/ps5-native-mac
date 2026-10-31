#include "prx/libSceAgc/Acb/include/Control.hpp"

#include "prx/libSceAgc/Command/include/Control.hpp"
#include "prx/libSceAgc/Command/include/Memory.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"
#include "prx/libSceAgc/DcbState/include/Workload.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

std::uint32_t* APS5_VABI sceAgcAcbAtomicGds_0900(CommandBuffer* buf, std::uint32_t control, std::uint32_t mode, std::uint32_t gdsOp, std::uint32_t src, std::uint16_t offset, std::uint16_t index, std::uint32_t mask, std::uint32_t data, std::uint64_t compareData, std::uint64_t extraData) {
    const auto operation = (control & 0xffu) | ((control & 0x200u) << 7u) |
        ((control & 0x20u) << 13u) | ((control & 0x40u) << 14u) |
        ((control & 0x20u) == 0 && mode == 1 ? 0x20000u : 0u);
    return Agc::Command::Emit(buf, 0x1du, {
        operation, ((gdsOp & 1u) << 8u) | (src & 0x3fu), offset, index,
        mask & 0x00ff00ffu, data, static_cast<std::uint32_t>(compareData),
        static_cast<std::uint32_t>(compareData >> 32u), static_cast<std::uint32_t>(extraData),
        static_cast<std::uint32_t>(extraData >> 32u)}, __func__);
}

std::uint32_t* APS5_VABI sceAgcAcbJump(CommandBuffer* buf, std::uint8_t cachePolicy, const std::uint32_t* target, std::uint32_t sizeInDwords) {
    return Agc::Command::WriteJump(buf, 1, cachePolicy, target, sizeInDwords, __func__);
}

uint32_t APS5_VABI sceAgcAcbJumpGetSize(void) {
    return 16;
}

// Port (our reconstruction; AnyPS5 aborted with NotImplemented): the flip packet sceAgcDcbSetFlip emits (the
// driver's 6-dword custom packet, header FlipPacketHeader: handle, buffer index, flip mode, flip arg lo/hi), on the
// compute queue. The driver must accept it on a compute ring (item GX-ACB-FLIP for gfx).
std::uint32_t* APS5_VABI sceAgcAcbSetFlip(CommandBuffer* buf, std::uint32_t videoOutHandle, std::int32_t displayBufferIndex, std::uint32_t flipMode, std::int64_t flipArg) {
    auto* packet = Agc::Command::Allocate(buf, AgcDriver::FlipPacketWords, __func__);
    packet[0] = AgcDriver::FlipPacketHeader;
    packet[1] = videoOutHandle;
    packet[2] = static_cast<std::uint32_t>(displayBufferIndex);
    packet[3] = flipMode;
    packet[4] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(flipArg));
    packet[5] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(flipArg) >> 32u);
    return packet;
}

// Port: the Dcb workload markers on the compute queue (DcbState/src/Workload.cpp; AnyPS5 aborted in all three).
std::uint32_t* APS5_VABI sceAgcAcbSetWorkloadsActive(CommandBuffer* buf, std::uint32_t streamId, const std::uint32_t* workloadIds, std::uint32_t workloadCount) {
    return Agc::Workload::Active(buf, streamId, workloadIds, workloadCount, __func__);
}

std::uint32_t* APS5_VABI sceAgcAcbSetWorkloadComplete(CommandBuffer* buf, std::uint32_t streamId, std::uint32_t workloadId) {
    return Agc::Workload::Complete(buf, streamId, workloadId, __func__);
}

std::uint32_t* APS5_VABI sceAgcAcbSetWorkloadStreamInactive(CommandBuffer* buf, std::uint32_t streamId) {
    return Agc::Workload::Inactive(buf, streamId, __func__);
}

// Encoded as the custom DISPATCH_RESET NOP packet the driver consumes on compute queues.
uint32_t* APS5_VABI sceAgcAcbResetQueue(CommandBuffer* buf, uint32_t op, uint32_t value) {
    (void)value;
    Agc::Command::Require(buf != nullptr, __func__, "null command buffer");
    constexpr std::uint32_t OpcodeNop = 0x10;
    constexpr std::uint32_t CustomDispatchReset = 0x09;
    auto* packet = Agc::Command::Allocate(buf, 2, __func__);
    packet[0] = Agc::Command::Header(OpcodeNop, 2, CustomDispatchReset << 2);
    packet[1] = op;
    return packet;
}

std::uint32_t* APS5_VABI sceAgcAcbRewind(CommandBuffer* buf, std::uint32_t initialState) {
    return Agc::Command::WriteRewind(buf, initialState, __func__);
}

std::uint32_t APS5_VABI sceAgcAcbRewindGetSize() {
    return 8;
}

std::uint32_t* APS5_VABI sceAgcAcbWaitUntilSafeForRendering(CommandBuffer* buf, std::uint32_t videoOutHandle, std::uint32_t displayBufferIndex) {
    auto* packet = Agc::Command::Allocate(buf, AgcDriver::RenderingWaitPacketWords, __func__);
    packet[0] = AgcDriver::RenderingWaitPacketHeader;
    packet[1] = videoOutHandle;
    packet[2] = displayBufferIndex;
    packet[3] = 0;
    return packet;
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("gQkqkLttcpw", sceAgcAcbAtomicGds_0900);
APS5_EXPORT("e1DFTg+Sd8U", sceAgcAcbJump);
APS5_EXPORT("b-oySn+G2tE", sceAgcAcbJumpGetSize);
APS5_EXPORT("JrtiDtKeS38", sceAgcAcbResetQueue);
APS5_EXPORT("DwICrVxerkY", sceAgcAcbRewind);
APS5_EXPORT("0ZOG0jc9nRg", sceAgcAcbRewindGetSize);
APS5_EXPORT("GPbUp9jXQa8", sceAgcAcbWaitUntilSafeForRendering);
APS5_EXPORT("ebixW91gpPw", sceAgcAcbSetFlip);
APS5_EXPORT("rVOmPz2RBlg", sceAgcAcbSetWorkloadsActive);
APS5_EXPORT("opR1JeJZCBU", sceAgcAcbSetWorkloadComplete);
APS5_EXPORT("FcgdDM3MB+k", sceAgcAcbSetWorkloadStreamInactive);
