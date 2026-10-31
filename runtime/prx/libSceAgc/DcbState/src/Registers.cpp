#include "prx/libSceAgc/DcbState/include/Registers.hpp"

#include "prx/libSceAgc/Command/include/Packet.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

std::uint32_t* APS5_VABI sceAgcDcbSetCfRegisterDirect(CommandBuffer* buf, ShaderRegister reg) {
    return Agc::Command::WriteRegisterRange(buf, 0x68u, reg.offset, &reg.value, 1u, __func__);
}

std::uint32_t* APS5_VABI sceAgcDcbSetCfRegisterRangeDirect(CommandBuffer* buf, std::uint32_t offset, const std::uint32_t* values, std::uint32_t numValues) {
    return Agc::Command::WriteRegisterRange(buf, 0x68u, offset, values, numValues, __func__);
}

std::uint32_t APS5_VABI sceAgcDcbSetShRegisterDirectGetSize() {
    return 12;
}

std::uint32_t APS5_VABI sceAgcDcbSetUcRegisterDirectGetSize() {
    return 12;
}

std::uint32_t APS5_VABI sceAgcDcbSetUcRegistersIndirectGetSize(std::uint32_t numRegs) {
    static_cast<void>(numRegs);
    return 20;
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("73ZZdojLIgs", sceAgcDcbSetCfRegisterDirect);
APS5_EXPORT("BVFg3CWU6Eo", sceAgcDcbSetCfRegisterRangeDirect);
APS5_EXPORT("QhPDD513V0w", sceAgcDcbSetShRegisterDirectGetSize);
APS5_EXPORT("aP1Ki9G3++4", sceAgcDcbSetUcRegisterDirectGetSize);
APS5_EXPORT("UQGTw4xRlcM", sceAgcDcbSetUcRegistersIndirectGetSize);
