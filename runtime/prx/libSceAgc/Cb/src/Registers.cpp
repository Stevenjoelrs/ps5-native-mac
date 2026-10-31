#include "prx/libSceAgc/Cb/include/Registers.hpp"

#include "prx/libSceAgc/Command/include/Packet.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

namespace {

std::uint32_t RegisterListSize(std::uint32_t numRegs, const char* function) {
    constexpr std::uint32_t bytesPerRegister = 3u * sizeof(std::uint32_t);
    Agc::Command::Require(numRegs <= 0xffffffffu / bytesPerRegister, function, "register list size overflow");
    return numRegs * bytesPerRegister;
}

}

extern "C" {

std::uint32_t* APS5_VABI sceAgcCbSetUcRegisterRangeDirect(CommandBuffer* buf, std::uint32_t offset, const std::uint32_t* values, std::uint32_t numValues) {
    return Agc::Command::WriteRegisterRange(buf, 0x79u, offset, values, numValues, __func__);
}

std::uint32_t APS5_VABI sceAgcCbSetUcRegisterRangeDirectGetSize(std::uint32_t numValues) {
    return (numValues + 2u) * 4u;
}

std::uint32_t APS5_VABI sceAgcCbSetShRegistersDirectGetSize(std::uint32_t numRegs) {
    return RegisterListSize(numRegs, __func__);
}

std::uint32_t APS5_VABI sceAgcCbSetUcRegistersDirectGetSize(std::uint32_t numRegs) {
    return RegisterListSize(numRegs, __func__);
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("MDLD5Ly94Xk", sceAgcCbSetUcRegisterRangeDirect);
APS5_EXPORT("JOWmDrl+j20", sceAgcCbSetUcRegisterRangeDirectGetSize);
APS5_EXPORT("yUBESvCCJ4I", sceAgcCbSetShRegistersDirectGetSize);
APS5_EXPORT("TGEZzUWLbrc", sceAgcCbSetUcRegistersDirectGetSize);
