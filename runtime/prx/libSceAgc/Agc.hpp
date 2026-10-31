#ifndef E4C_RUNTIME_LIBSCEAGC_AGC_HPP
#define E4C_RUNTIME_LIBSCEAGC_AGC_HPP

#include <cstddef>
#include <cstdint>

#include "prx/libc/include/General.hpp"

// The first seven words are the command-buffer ABI used by the PS5 Graphics5
// library.  Keeping this layout explicit lets a translated title pass its
// guest command buffers through the portable packers without depending on the
// host renderer (or on Kyty's renderer internals).
namespace rt::agc {

struct CommandBuffer {
    using Callback = bool (*)(CommandBuffer*, std::uint32_t, void*);

    std::uint32_t* bottom;
    std::uint32_t* top;
    std::uint32_t* cursor_up;
    std::uint32_t* cursor_down;
    Callback callback;
    void* user_data;
    std::uint32_t reserved_dw;
};

struct ShaderRegister {
    std::uint32_t offset;
    std::uint32_t value;
};

static_assert(sizeof(CommandBuffer) == 7 * sizeof(void*));
static_assert(sizeof(ShaderRegister) == 8);

std::size_t UsedDwords(const CommandBuffer& buffer);
std::uint32_t PacketSize(const std::uint32_t* packet);

} // namespace rt::agc

extern "C" {

int APS5_VABI AgcInit_nid_postfix(std::uint32_t* state, std::uint32_t version);
int APS5_VABI AgcSuspendPoint_nid_postfix();
std::uint32_t APS5_VABI AgcGetPacketSize_nid_postfix(std::uint32_t* packet);
int APS5_VABI AgcSetPacketPredication_nid_postfix(std::uint32_t* packet, std::uint32_t predication);

std::uint32_t* APS5_VABI AgcCbNop_nid_postfix(rt::agc::CommandBuffer* buffer,
                                              std::uint32_t size_in_dwords);
std::uint32_t APS5_VABI AgcCbNopGetSize_nid_postfix(std::uint32_t size_in_dwords);
std::uint32_t* APS5_VABI AgcCbDispatch_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                   std::uint32_t x, std::uint32_t y,
                                                   std::uint32_t z, std::uint32_t modifier);
std::uint32_t APS5_VABI AgcCbDispatchGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcCbSetShRegisterRangeDirect_nid_postfix(
    rt::agc::CommandBuffer* buffer, std::uint32_t offset, const std::uint32_t* values,
    std::uint32_t count);
std::uint32_t APS5_VABI AgcCbSetShRegisterRangeDirectGetSize_nid_postfix(std::uint32_t count);
std::uint32_t* APS5_VABI AgcCbSetShRegistersDirect_nid_postfix(
    rt::agc::CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs,
    std::uint32_t count);
std::uint32_t* APS5_VABI AgcCbSetUcRegistersDirect_nid_postfix(
    rt::agc::CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs,
    std::uint32_t count);

std::uint32_t* APS5_VABI AgcDcbSetShRegisterDirect_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                               rt::agc::ShaderRegister reg);
std::uint32_t* APS5_VABI AgcDcbSetCxRegisterDirect_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                               rt::agc::ShaderRegister reg);
std::uint32_t APS5_VABI AgcDcbSetCxRegisterDirectGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbSetUcRegisterDirect_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                               rt::agc::ShaderRegister reg);
std::uint32_t* APS5_VABI AgcDcbSetCxRegistersIndirect_nid_postfix(
    rt::agc::CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs,
    std::uint32_t count);
std::uint64_t APS5_VABI AgcDcbSetCxRegistersIndirectGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbSetShRegistersIndirect_nid_postfix(
    rt::agc::CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs,
    std::uint32_t count);
std::uint64_t APS5_VABI AgcDcbSetShRegistersIndirectGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbSetUcRegistersIndirect_nid_postfix(
    rt::agc::CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs,
    std::uint32_t count);

int APS5_VABI AgcSetCxRegIndirectPatchSetAddress_nid_postfix(
    std::uint32_t* command, const volatile rt::agc::ShaderRegister* regs);
int APS5_VABI AgcSetShRegIndirectPatchSetAddress_nid_postfix(
    std::uint32_t* command, const volatile rt::agc::ShaderRegister* regs);
int APS5_VABI AgcSetUcRegIndirectPatchSetAddress_nid_postfix(
    std::uint32_t* command, const volatile rt::agc::ShaderRegister* regs);
int APS5_VABI AgcSetCxRegIndirectPatchSetNumRegisters_nid_postfix(std::uint32_t* command,
                                                                  std::uint32_t count);
int APS5_VABI AgcSetShRegIndirectPatchSetNumRegisters_nid_postfix(std::uint32_t* command,
                                                                  std::uint32_t count);
int APS5_VABI AgcSetUcRegIndirectPatchSetNumRegisters_nid_postfix(std::uint32_t* command,
                                                                  std::uint32_t count);
int APS5_VABI AgcSetCxRegIndirectPatchAddRegisters_nid_postfix(std::uint32_t* command,
                                                               std::uint32_t count);
int APS5_VABI AgcSetShRegIndirectPatchAddRegisters_nid_postfix(std::uint32_t* command,
                                                               std::uint32_t count);
int APS5_VABI AgcSetUcRegIndirectPatchAddRegisters_nid_postfix(std::uint32_t* command,
                                                               std::uint32_t count);

std::uint32_t* APS5_VABI AgcDcbSetIndexSize_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                       std::uint8_t index_size,
                                                       std::uint8_t cache_policy);
std::uint32_t* APS5_VABI AgcDcbSetIndexBuffer_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                          std::uint64_t address);
std::uint32_t* APS5_VABI AgcDcbSetIndexCount_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                         std::uint32_t count);
std::uint32_t* APS5_VABI AgcDcbSetNumInstances_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                           std::uint32_t count);
std::uint32_t APS5_VABI AgcDcbSetNumInstancesGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbDrawIndexAuto_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                         std::uint32_t count,
                                                         std::uint64_t modifier);
std::uint32_t APS5_VABI AgcDcbDrawIndexAutoGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbDrawIndex_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                     std::uint32_t count,
                                                     const volatile void* address,
                                                     std::uint64_t modifier);
std::uint32_t APS5_VABI AgcDcbDrawIndexGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbDrawIndexOffset_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                           std::uint32_t index_offset,
                                                           std::uint32_t count,
                                                           std::uint64_t modifier);
std::uint32_t APS5_VABI AgcDcbDrawIndexOffsetGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbSetBaseIndirectArgs_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                               std::uint32_t shader_type,
                                                               const volatile void* address);
std::uint32_t* APS5_VABI AgcDcbDispatchIndirect_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                            std::uint32_t offset,
                                                            std::uint32_t flags);
std::uint32_t APS5_VABI AgcDcbDispatchIndirectGetSize_nid_postfix();
std::uint32_t* APS5_VABI AgcDcbEventWrite_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                      std::uint8_t event_type,
                                                      const volatile void* address);
std::uint64_t APS5_VABI AgcDcbEventWriteGetSize_nid_postfix(std::uint8_t event_type);
std::uint32_t* APS5_VABI AgcDcbStallCommandBufferParser_nid_postfix(
    rt::agc::CommandBuffer* buffer);

std::uint32_t* APS5_VABI AgcDcbPushMarker_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                      const char* string, std::uint32_t color);
std::uint32_t* APS5_VABI AgcDcbSetMarker_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                     const char* string, std::uint32_t color);
std::uint32_t* APS5_VABI AgcDcbPopMarker_nid_postfix(rt::agc::CommandBuffer* buffer);
std::uint32_t* APS5_VABI AgcAcbPushMarker_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                      const char* string, std::uint32_t color);
std::uint32_t* APS5_VABI AgcAcbSetMarker_nid_postfix(rt::agc::CommandBuffer* buffer,
                                                     const char* string, std::uint32_t color);
std::uint32_t* APS5_VABI AgcAcbPopMarker_nid_postfix(rt::agc::CommandBuffer* buffer);

} // extern "C"

#endif
