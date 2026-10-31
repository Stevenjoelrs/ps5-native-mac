#include "prx/libSceAgc/Acb/include/Memory.hpp"
#include "prx/libSceAgc/DcbFlow/include/Memory.hpp"

#include "prx/libSceAgc/Command/include/Memory.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

std::uint32_t* APS5_VABI sceAgcAcbAcquireMem(CommandBuffer* buf, std::uint32_t gcrControl, const volatile void* base, std::uint64_t sizeBytes, std::uint32_t pollCycles) {
    return sceAgcDcbAcquireMem(buf, 1, 0, gcrControl, base, sizeBytes, pollCycles);
}

uint32_t APS5_VABI sceAgcAcbAcquireMemGetSize(void) {
    return 32;
}

uint32_t* APS5_VABI sceAgcAcbCopyData(CommandBuffer* buf, uint8_t dst, uint8_t dst_cache_policy, uint64_t dst_address, uint8_t src, uint8_t src_cache_policy, uint64_t src_address_or_immediate, uint8_t item_size, uint8_t write_confirm) {
    return Agc::Command::WriteCopyData(buf, true, dst, dst_cache_policy, dst_address, src, src_cache_policy, src_address_or_immediate, item_size, write_confirm, __func__);
}

std::uint64_t APS5_VABI sceAgcAcbCopyDataGetSize() {
    return 24;
}

std::uint32_t* APS5_VABI sceAgcAcbDmaData(CommandBuffer* buf, std::uint8_t dst, std::uint8_t dstCachePolicy, std::uint64_t dstAddress, std::uint8_t src, std::uint8_t srcCachePolicy, std::uint64_t srcAddress, std::uint32_t numBytes, std::uint8_t waitForPrevious, std::uint8_t writeConfirm) {
    return Agc::Command::WriteDma(buf, true, 0, dst, dstCachePolicy, dstAddress, src, srcCachePolicy, srcAddress, numBytes, waitForPrevious, writeConfirm, 0, __func__);
}

std::uint32_t APS5_VABI sceAgcAcbDmaDataGetSize() {
    return 28;
}

std::uint32_t* APS5_VABI sceAgcAcbAtomicMem(CommandBuffer* buf, std::uint8_t atomicOp, std::uint8_t command, std::uint8_t cachePolicy, const volatile void* address, std::uint64_t srcData, std::uint64_t compareData, std::uint16_t loopInterval) {
    return Agc::Command::WriteAtomicMem(buf, atomicOp, command, cachePolicy, address, srcData, compareData, loopInterval, __func__);
}

std::uint32_t APS5_VABI sceAgcAcbAtomicMemGetSize() {
    return 36;
}

// ATOMIC_GDS (PM4 0x1d) is 11 dwords: header + atom op/control, auto-inc/dmode, base, size, offset0/1, dst,
// src0 lo/hi, src1 lo/hi (PAL PM4CMDATOMICGDS). sceAgcAcbAtomicGds_0900 writes exactly that (header count
// field 9). AnyPS5 returned 36 (9 dwords, the ATOMIC_MEM size): a guest reserving GetSize bytes would
// be overrun by 8 bytes (REVIEW_AGC_NET F1).
std::uint32_t APS5_VABI sceAgcAcbAtomicGdsGetSize() {
    return 44;
}

std::uint32_t* APS5_VABI sceAgcAcbPrimeUtcl2(CommandBuffer* buf, const volatile void* address, std::uint32_t sizeInBytes) {
    return Agc::Command::WritePrimeUtcl2(buf, address, sizeInBytes, __func__);
}

std::uint32_t APS5_VABI sceAgcAcbPrimeUtcl2GetSize() {
    return 20;
}

std::uint32_t* APS5_VABI sceAgcAcbWriteData(CommandBuffer* buf, std::uint8_t dst, std::uint8_t cachePolicy, std::uint64_t address, const void* data, std::uint32_t numDwords, std::uint8_t increment, std::uint8_t writeConfirm) {
    return Agc::Command::WriteData(buf, true, dst, cachePolicy, address, data, numDwords, increment, writeConfirm, __func__);
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("KT-hTp-Ch14", sceAgcAcbAcquireMem);
APS5_EXPORT("ewobAQeMo5k", sceAgcAcbAcquireMemGetSize);
APS5_EXPORT("qzMN2XKGA4k", sceAgcAcbCopyData);
APS5_EXPORT("CbQh3DKMSno", sceAgcAcbCopyDataGetSize);
APS5_EXPORT("-RnpfpxIhec", sceAgcAcbDmaData);
APS5_EXPORT("M0ttm8h7SKA", sceAgcAcbDmaDataGetSize);
APS5_EXPORT("XKKuA6VkSRc", sceAgcAcbAtomicMem);
APS5_EXPORT("da1Sm8-QDoU", sceAgcAcbAtomicMemGetSize);
APS5_EXPORT("hcIxS8pmXF4", sceAgcAcbAtomicGdsGetSize);
APS5_EXPORT("szG7hz2yEhA", sceAgcAcbPrimeUtcl2);
APS5_EXPORT("eCjKaqeeQ5s", sceAgcAcbPrimeUtcl2GetSize);
APS5_EXPORT("eZ4+17OQz4Q", sceAgcAcbWriteData);
