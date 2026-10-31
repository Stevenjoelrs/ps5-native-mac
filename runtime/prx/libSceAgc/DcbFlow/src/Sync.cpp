#include "prx/libSceAgc/DcbFlow/include/Sync.hpp"

#include "prx/libSceAgc/Command/include/Control.hpp"
#include "prx/libSceAgc/Command/include/Memory.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

uint32_t* APS5_VABI sceAgcDcbCondExec(CommandBuffer* buf, const volatile uint32_t* address, uint32_t num_dwords) {
    const auto guestAddress = reinterpret_cast<std::uintptr_t>(address);
    Agc::Command::CheckAddress(guestAddress, 4, __func__);
    Agc::Command::Require(num_dwords <= 0x3fffu, __func__, "conditional execution range is too large");
    return Agc::Command::Emit(buf, 0x22u, {static_cast<std::uint32_t>(guestAddress) & ~3u, static_cast<std::uint32_t>(guestAddress >> 32u), 0, num_dwords & 0x3fffu}, __func__);
}

uint32_t APS5_VABI sceAgcDcbCondExecGetSize(void) {
    return 20;
}

std::uint32_t* APS5_VABI sceAgcDcbWaitRegMem(CommandBuffer* buf, std::uint8_t size, std::uint8_t compareFunction, std::uint8_t operation, std::uint8_t cachePolicy, const volatile void* address, std::uint64_t reference, std::uint64_t mask, std::uint32_t pollCycles) {
    return Agc::Command::WriteWait(buf, size, compareFunction, operation, cachePolicy, address, reference, mask, pollCycles, __func__);
}

uint32_t APS5_VABI sceAgcDcbWaitOnAddressGetSize(uint32_t size) {
    return size == 0 ? 56 : 64;
}

std::uint32_t APS5_VABI sceAgcDcbStallCommandBufferParserGetSize() {
    return 8;
}

std::uint32_t* APS5_VABI sceAgcDcbMemSemaphore(CommandBuffer* buf, std::uint8_t action, std::uint8_t clientCode, const volatile void* address) {
    const std::uint8_t operation = action != 0 ? 7u : 6u;
    const std::uint8_t signalType = clientCode & 1u;
    const std::uint8_t waitForMailbox = (clientCode >> 1u) & 1u;
    return Agc::Command::WriteMemSemaphore(buf, address, waitForMailbox, signalType, operation, __func__);
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("BIPexNBSGog", sceAgcDcbCondExec);
APS5_EXPORT("ou16V5hh5sg", sceAgcDcbCondExecGetSize);
APS5_EXPORT("VmW0Tdpy420", sceAgcDcbWaitRegMem);
APS5_EXPORT("43WJ08sSugE", sceAgcDcbWaitOnAddressGetSize);
APS5_EXPORT("+u6dKSLWM2o", sceAgcDcbStallCommandBufferParserGetSize);
APS5_EXPORT("G0jrLdvEqDw", sceAgcDcbMemSemaphore);
