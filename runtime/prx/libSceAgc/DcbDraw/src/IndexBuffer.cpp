#include "prx/libSceAgc/DcbDraw/include/IndexBuffer.hpp"

#include "prx/libSceAgc/Command/include/Packet.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

std::uint32_t APS5_VABI sceAgcDcbSetIndexBufferGetSize() {
    return 12;
}

std::uint32_t APS5_VABI sceAgcDcbSetIndexCountGetSize() {
    return 8;
}

std::uint32_t APS5_VABI sceAgcDcbSetIndexSizeGetSize() {
    return 12;
}

// Port (our reconstruction; AnyPS5 aborted with NotImplemented): INDEX_ATTRIBUTES_INDIRECT (PM4 0x91, 4 dwords) in
// its offset mode: the index buffer base, size and type are read from the 16-byte record at dataOffsetInBytes past
// the draw indirect-args base (SET_BASE index 1, sceAgcDcbSetBaseIndirectArgs). Ordinal 2 = offset | 1
// (indirect_mode 1; the low 4 bits are mode + reserved, so the offset must be 16-byte aligned), ordinal 3 = 0
// (base hi, unused in offset mode), ordinal 4 = attribute index 0. AnyPS5's decoder names the field: "indirect mode
// (addr_offset)". The third argument is 0 in every call the title can make (its SDK wrapper at eboot 0x48f0b40
// clears edx before the call); its meaning is unknown, so a non-zero value is rejected (Require).
std::uint32_t* APS5_VABI sceAgcDcbSetIndexIndirectArgs(CommandBuffer* buf, std::uint32_t dataOffsetInBytes, std::uint32_t reserved) {
    Agc::Command::Require((dataOffsetInBytes & 0xfu) == 0, __func__, "index attributes record offset is not 16-byte aligned");
    Agc::Command::Require(reserved == 0, __func__, "unknown non-zero third argument");
    return Agc::Command::Emit(buf, 0x91u, {dataOffsetInBytes | 1u, 0u, 0u}, __func__);
}

std::uint32_t APS5_VABI sceAgcDcbSetIndexIndirectArgsGetSize() {
    return 16;
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("j4emHHndCPY", sceAgcDcbSetIndexBufferGetSize);
APS5_EXPORT("mljzuGDZRQ4", sceAgcDcbSetIndexCountGetSize);
APS5_EXPORT("ca4KPvp0qLQ", sceAgcDcbSetIndexSizeGetSize);
APS5_EXPORT("0o3VDdtA6nM", sceAgcDcbSetIndexIndirectArgs);
APS5_EXPORT("AFIh8SQkYlQ", sceAgcDcbSetIndexIndirectArgsGetSize);
