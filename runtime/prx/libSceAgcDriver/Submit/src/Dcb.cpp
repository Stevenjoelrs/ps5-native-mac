// Port of AnyPS5 libSceAgcDriver/Submit/src/Dcb.cpp (GPL-2.0, @5507642).
// Graphics (DCB) and compute (ACB) submission into the driver: every accepted command buffer is handed to
// AgcDriver::Submit(packet, queue), the driver's packet processor (gfx/metal backend; AnyPS5 Driver::Submit
// semantics: queue 0 = graphics ring, 0x20..0x57 = compute rings, the call returns once the buffer is queued).
// Port changes:
//  * arguments are validated here and rejected with SCE codes (AgcDriverErrors.hpp) instead of std::runtime_error:
//    null packet / null address with a non-zero size / null multi-submit arrays -> 0x8A6C0009, a size the
//    command field cannot carry (> 0xFFFFF dwords, the bound the title's SDK wrapper 0x48efa40 enforces) ->
//    0x8A6C0020. Multi submits validate every entry before the first one is queued, so a bad entry submits nothing.
//  * an empty buffer (0 dwords) is accepted and not queued: the title's SDK wrappers return 0 for size 0 without
//    calling the driver (eboot 0x48ef994, 0x48efa37), so this is the console contract.
//  * sceAgcDriverGetWaitRenderingPacketSizeInDwords / WaitUntilSafeForRendering are not built: the eboot does not
//    import them (the libSceAgc Dcb/Acb WaitUntilSafeForRendering builders emit the same packet).
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/include/AgcDriverErrors.hpp"

#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

namespace {

constexpr std::uint32_t MaxCommandBufferDwords = 0xFFFFFu;

int ValidatePacket(const Packet* packet) {
    if (packet == nullptr) return AgcDriver::Errors::InvalidArgument;
    if (packet->dw_num > MaxCommandBufferDwords) return AgcDriver::Errors::InvalidSize;
    if (packet->dw_num != 0 && packet->addr == nullptr) return AgcDriver::Errors::InvalidArgument;
    return 0;
}

}  // namespace

namespace AgcDriver {

bool ComputeQueue(std::uint32_t queue) { return queue >= 0x20 && queue < 0x58; }

int SubmitOne(const Packet* packet, std::uint32_t queue) {
    if (const int error = ValidatePacket(packet)) return error;
    if (packet->dw_num == 0) return 0;
    AgcDriver::Submit(packet, queue);
    return 0;
}

int SubmitMany(std::uint32_t* const* addresses, const std::uint32_t* sizes, std::uint32_t count, std::uint32_t queue) {
    if (count == 0) return 0;
    if (addresses == nullptr || sizes == nullptr) return Errors::InvalidArgument;
    for (std::uint32_t i = 0; i < count; ++i) {
        const Packet packet{addresses[i], sizes[i], 0, {}};
        if (const int error = ValidatePacket(&packet)) return error;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        if (sizes[i] == 0) continue;
        const Packet packet{addresses[i], sizes[i], 0, {}};
        AgcDriver::Submit(&packet, queue);
    }
    return 0;
}

}  // namespace AgcDriver

extern "C" {

int APS5_VABI sceAgcDriverSubmitDcb(const Packet* packet) {
    return AgcDriver::SubmitOne(packet, 0);
}

int APS5_VABI sceAgcDriverSubmitMultiDcbs(std::uint32_t* const* dcbGpuAddrs, const std::uint32_t* dcbSizesInDwords, std::uint32_t count) {
    return AgcDriver::SubmitMany(dcbGpuAddrs, dcbSizesInDwords, count, 0);
}

// "Agr" submits go to the same graphics ring (AnyPS5); the title's wrapper selects them with mode 1.
int APS5_VABI sceAgcDriverAgrSubmitDcb(const Packet* packet) {
    return AgcDriver::SubmitOne(packet, 0);
}

int APS5_VABI sceAgcDriverAgrSubmitMultiDcbs(std::uint32_t* const* dcbGpuAddrs, const std::uint32_t* dcbSizesInDwords, std::uint32_t count) {
    return AgcDriver::SubmitMany(dcbGpuAddrs, dcbSizesInDwords, count, 0);
}

}

APS5_EXPORT("UglJIZjGssM", sceAgcDriverSubmitDcb);
APS5_EXPORT("6UzEidRZwkg", sceAgcDriverSubmitMultiDcbs);
APS5_EXPORT("AhGvpITrf4M", sceAgcDriverAgrSubmitDcb);
APS5_EXPORT("+T8Xo6LtFJI", sceAgcDriverAgrSubmitMultiDcbs);
