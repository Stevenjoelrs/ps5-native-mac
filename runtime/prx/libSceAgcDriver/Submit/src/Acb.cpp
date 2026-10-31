// Port of AnyPS5 libSceAgcDriver/Submit/src/Acb.cpp (GPL-2.0, @5507642).
// Compute (ACB) submission. Queue ids are 0x20 + pipe * 8 + queue (the title's SDK wrapper at eboot 0x48efa48
// builds them exactly so from its (pipe, queue) pair); AnyPS5 accepts 0x20..0x57.
// Port change: an unsupported queue returns 0x8A6C0009 (AgcDriverErrors.hpp) instead of throwing; packets are
// validated as for DCBs (Dcb.cpp).
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/include/AgcDriverErrors.hpp"

#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

int APS5_VABI sceAgcDriverSubmitAcb(uint32_t queue, const Packet* packet) {
    if (!AgcDriver::ComputeQueue(queue)) return AgcDriver::Errors::InvalidArgument;
    return AgcDriver::SubmitOne(packet, queue);
}

int APS5_VABI sceAgcDriverSubmitMultiAcbs(uint32_t queue, uint32_t* const* acbs, const uint32_t* sizes_in_dwords, uint32_t count) {
    if (!AgcDriver::ComputeQueue(queue)) return AgcDriver::Errors::InvalidArgument;
    return AgcDriver::SubmitMany(acbs, sizes_in_dwords, count, queue);
}

}

APS5_EXPORT("gSRnr79F8tQ", sceAgcDriverSubmitAcb);
APS5_EXPORT("HF3YllT3mXU", sceAgcDriverSubmitMultiAcbs);
