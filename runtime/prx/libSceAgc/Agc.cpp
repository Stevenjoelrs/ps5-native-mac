#include "prx/libSceAgc/Command/include/RegisterDefaults.hpp"
#include "prx/libSceAgc/Agc.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

#include "rt/guest_call.hpp"

namespace {

using rt::agc::CommandBuffer;

constexpr std::uint32_t kPacketNop = 0x10;
constexpr std::uint32_t kPacketDispatchDirect = 0x15;
constexpr std::uint32_t kPacketDispatchIndirect = 0x16;
constexpr std::uint32_t kPacketIndexBufferSize = 0x13;
constexpr std::uint32_t kPacketIndexBase = 0x26;
constexpr std::uint32_t kPacketSetUconfigRegIndex = 0x7a;
constexpr std::uint32_t kPacketDrawIndexAuto = 0x2d;
constexpr std::uint32_t kPacketNumInstances = 0x2f;
constexpr std::uint32_t kPacketDrawIndex2 = 0x27;
constexpr std::uint32_t kPacketDrawIndexOffset2 = 0x35;
constexpr std::uint32_t kPacketSetBase = 0x11;
constexpr std::uint32_t kPacketPfpSyncMe = 0x42;
constexpr std::uint32_t kPacketEventWrite = 0x46;
constexpr std::uint32_t kPacketSetContextReg = 0x69;
constexpr std::uint32_t kPacketSetShReg = 0x76;
constexpr std::uint32_t kPacketSetUconfigReg = 0x79;
constexpr std::uint32_t kPacketSetContextRegIndirect = 0x9f;
constexpr std::uint32_t kPacketSetShRegIndirect = 0x63;
constexpr std::uint32_t kPacketSetUconfigRegIndirect = 0x64;

constexpr std::uint32_t kRegisterPushMarker = 0x0b;
constexpr std::uint32_t kRegisterPopMarker = 0x0c;
constexpr std::uint32_t kVgtIndexType = 0x243;
constexpr int kInvalidPacket = static_cast<int>(0x8a6c000cu);

constexpr std::uint32_t Header(std::uint32_t dwords, std::uint32_t packet,
                               std::uint32_t reg = 0) {
    // The one-word NOP encoding intentionally uses the 0x3fff length field;
    // this is the PM4 encoding used by Graphics5 for a packet of one DWORD.
    const auto encoded = static_cast<std::uint16_t>(dwords - 2u);
    return 0xc0000000u | ((static_cast<std::uint32_t>(encoded) & 0x3fffu) << 16u) |
           ((packet & 0xffu) << 8u) | ((reg & 0x3fu) << 2u);
}

std::uint32_t* Allocate(CommandBuffer* buffer, std::uint32_t dwords) {
    if (buffer == nullptr || dwords == 0) return nullptr;

    auto available = [&]() -> std::uint64_t {
        // A null cursor_down means the buffer has no down-allocated region: the up cursor may run to `top`
        // (AnyPS5 Command/src/Packet.cpp available(); the libSceAgc packet builders already do this, so the
        // packers here must not refuse such a buffer or call the out-of-space callback for every packet).
        const auto up = reinterpret_cast<std::uintptr_t>(buffer->cursor_up);
        const auto down = reinterpret_cast<std::uintptr_t>(buffer->cursor_down != nullptr ? buffer->cursor_down : buffer->top);
        if (down < up) return 0;
        const auto words = static_cast<std::uint64_t>((down - up) / sizeof(std::uint32_t));
        return words > buffer->reserved_dw ? words - buffer->reserved_dw : 0;
    };

    if (available() < dwords && buffer->callback != nullptr) {
        // Guest callback: through the guest-call bridge, never as a host function pointer (port rule).
        const auto grown = rt::guest::Call("libSceAgc command buffer callback", rt::guest::Fn(buffer->callback),
                                           {rt::guest::Arg(buffer), dwords + buffer->reserved_dw,
                                            rt::guest::Arg(buffer->user_data)});
        if ((grown & 0xffu) == 0) return nullptr;
    }
    if (available() < dwords) return nullptr;
    auto* result = buffer->cursor_up;
    buffer->cursor_up += dwords;
    return result;
}

std::uint32_t DrawInitiator(std::uint64_t modifier) {
    // Graphics5 encodes the indirect-indexing mode in bit 32 and one low
    // initiator bit.  This is the renderer-independent transform used by the
    // reference packer; it does not inspect host GPU state.
    if ((modifier & (1ull << 32u)) != 0) return 0;
    return (static_cast<std::uint32_t>(modifier) >> 3u) & 0x20u;
}

std::uint32_t* SetRegisters(CommandBuffer* buffer, std::uint32_t packet,
                            const volatile rt::agc::ShaderRegister* regs,
                            std::uint32_t count) {
    if (buffer == nullptr || regs == nullptr || count == 0) return nullptr;
    std::uint32_t* first = nullptr;
    std::uint32_t run_start = 0;
    std::uint32_t previous = regs[0].offset;
    for (std::uint32_t i = 1; i <= count; ++i) {
        const bool flush = i == count || regs[i].offset != previous + 1u;
        if (flush) {
            const auto run_count = i - run_start;
            auto* command = Allocate(buffer, run_count + 2u);
            if (command == nullptr) return first;
            if (first == nullptr) first = command;
            command[0] = Header(run_count + 2u, packet);
            command[1] = regs[run_start].offset & 0xffffu;
            for (std::uint32_t j = 0; j < run_count; ++j) {
                command[j + 2u] = regs[run_start + j].value;
            }
            if (i < count) run_start = i;
        }
        if (i < count) previous = regs[i].offset;
    }
    return first;
}

std::uint32_t* SetRegister(CommandBuffer* buffer, std::uint32_t packet,
                           rt::agc::ShaderRegister reg) {
    auto* command = Allocate(buffer, 3);
    if (command == nullptr) return nullptr;
    command[0] = Header(3, packet);
    command[1] = reg.offset & 0xffffu;
    command[2] = reg.value;
    return command;
}

std::uint32_t* SetRegistersIndirect(CommandBuffer* buffer,
                                    const volatile rt::agc::ShaderRegister* regs,
                                    std::uint32_t count, std::uint32_t packet) {
    if (buffer == nullptr || regs == nullptr) return nullptr;
    auto* command = Allocate(buffer, 5);
    if (command == nullptr) return nullptr;
    const auto value = reinterpret_cast<std::uintptr_t>(regs);
    command[0] = Header(5, packet);
    command[1] = static_cast<std::uint32_t>(value) & 0xfffffffcu;
    command[2] = static_cast<std::uint32_t>(value >> 32u);
    command[3] = 0x80000000u;
    command[4] = count & 0x3fffu;
    return command;
}

bool IsIndirectPacket(const std::uint32_t* command, std::uint32_t packet) {
    return command != nullptr && ((command[0] >> 8u) & 0xffu) == packet;
}

int PatchIndirectAddress(std::uint32_t* command,
                         const volatile rt::agc::ShaderRegister* regs,
                         std::uint32_t packet) {
    if (command == nullptr || regs == nullptr) return -1;
    if (!IsIndirectPacket(command, packet)) return kInvalidPacket;
    const auto value = reinterpret_cast<std::uintptr_t>(regs);
    command[1] = (command[1] & 0x3u) | (static_cast<std::uint32_t>(value) & 0xfffffffcu);
    command[2] = static_cast<std::uint32_t>(value >> 32u);
    return 0;
}

int PatchIndirectCount(std::uint32_t* command, std::uint32_t count,
                       std::uint32_t packet, bool add) {
    if (command == nullptr) return -1;
    if (!IsIndirectPacket(command, packet)) return kInvalidPacket;
    const auto old_count = command[4] & 0x3fffu;
    const auto new_count = add ? old_count + count : count;
    command[4] = (command[4] & ~0x3fffu) | (new_count & 0x3fffu);
    return 0;
}

std::uint32_t* PushMarker(CommandBuffer* buffer, const char* string) {
    if (string == nullptr) string = "";
    const auto bytes = std::strlen(string) + 1u;
    const auto payload = static_cast<std::uint32_t>((bytes + 3u) / 4u);
    const auto dwords = 1u + payload;
    auto* command = Allocate(buffer, dwords);
    if (command == nullptr) return nullptr;
    command[0] = Header(dwords, kPacketNop, kRegisterPushMarker);
    std::memset(command + 1, 0, static_cast<std::size_t>(dwords - 1u) * sizeof(*command));
    std::memcpy(command + 1, string, bytes);
    return command;
}

} // namespace

namespace rt::agc {

std::size_t UsedDwords(const CommandBuffer& buffer) {
    const auto begin = reinterpret_cast<std::uintptr_t>(buffer.bottom);
    const auto cursor = reinterpret_cast<std::uintptr_t>(buffer.cursor_up);
    if (cursor < begin) return 0;
    return static_cast<std::size_t>((cursor - begin) / sizeof(std::uint32_t));
}

std::uint32_t PacketSize(const std::uint32_t* packet) {
    if (packet == nullptr) return 0;
    const auto header = packet[0];
    if ((header & 0x3fffff00u) == 0x3fff1000u) return 1;
    return ((header >> 16u) & 0x3fffu) + 2u;
}

} // namespace rt::agc

extern "C" {

int APS5_VABI AgcInit_nid_postfix(std::uint32_t* state, std::uint32_t version) {
    (void)state;
    // Port: remembered for sceAgcGetDefaultCxStateFlat (the defaults table of the title's AGC version).
    Agc::Command::RecordInitVersion(version);
    return 0;
}

int APS5_VABI AgcSuspendPoint_nid_postfix() { return 0; }

std::uint32_t APS5_VABI AgcGetPacketSize_nid_postfix(std::uint32_t* packet) {
    return rt::agc::PacketSize(packet);
}

int APS5_VABI AgcSetPacketPredication_nid_postfix(std::uint32_t* packet,
                                                  std::uint32_t predication) {
    if (packet == nullptr) return -1;
    packet[0] = (packet[0] & ~1u) | (static_cast<std::uint8_t>(predication) == 1 ? 1u : 0u);
    return 0;
}

std::uint32_t* APS5_VABI AgcCbNop_nid_postfix(CommandBuffer* buffer, std::uint32_t size) {
    auto* command = Allocate(buffer, size);
    if (command == nullptr) return nullptr;
    command[0] = Header(size, kPacketNop);
    // Zero the payload (AnyPS5 WriteNop): a stale word 0x6875xxxx would read as a typed user-data marker.
    std::fill_n(command + 1, size - 1u, 0u);
    return command;
}

std::uint32_t APS5_VABI AgcCbNopGetSize_nid_postfix(std::uint32_t size) {
    return size > std::numeric_limits<std::uint32_t>::max() / 4u ? 0u : size * 4u;
}

std::uint32_t* APS5_VABI AgcCbDispatch_nid_postfix(CommandBuffer* buffer, std::uint32_t x,
                                                   std::uint32_t y, std::uint32_t z,
                                                   std::uint32_t modifier) {
    auto* command = Allocate(buffer, 5);
    if (command == nullptr) return nullptr;
    command[0] = Header(5, kPacketDispatchDirect);
    command[1] = x;
    command[2] = y;
    command[3] = z;
    command[4] = (modifier & 0xa038u) | 0x41u;
    return command;
}

std::uint32_t APS5_VABI AgcCbDispatchGetSize_nid_postfix() { return 20; }

std::uint32_t* APS5_VABI AgcCbSetShRegisterRangeDirect_nid_postfix(
    CommandBuffer* buffer, std::uint32_t offset, const std::uint32_t* values,
    std::uint32_t count) {
    auto* command = Allocate(buffer, count + 2u);
    if (command == nullptr) return nullptr;
    command[0] = Header(count + 2u, kPacketSetShReg);
    command[1] = offset & 0xffffu;
    if (values != nullptr) std::memcpy(command + 2, values, static_cast<std::size_t>(count) * 4u);
    else std::memset(command + 2, 0, static_cast<std::size_t>(count) * 4u);
    return command;
}

std::uint32_t APS5_VABI AgcCbSetShRegisterRangeDirectGetSize_nid_postfix(std::uint32_t count) {
    return count > (std::numeric_limits<std::uint32_t>::max() - 8u) / 4u
               ? 0u
               : count * 4u + 8u;
}

std::uint32_t* APS5_VABI AgcCbSetShRegistersDirect_nid_postfix(
    CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs, std::uint32_t count) {
    return SetRegisters(buffer, kPacketSetShReg, regs, count);
}

std::uint32_t* APS5_VABI AgcCbSetUcRegistersDirect_nid_postfix(
    CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs, std::uint32_t count) {
    return SetRegisters(buffer, kPacketSetUconfigReg, regs, count);
}

std::uint32_t* APS5_VABI AgcDcbSetShRegisterDirect_nid_postfix(CommandBuffer* buffer,
                                                               rt::agc::ShaderRegister reg) {
    return SetRegister(buffer, kPacketSetShReg, reg);
}

std::uint32_t* APS5_VABI AgcDcbSetCxRegisterDirect_nid_postfix(CommandBuffer* buffer,
                                                               rt::agc::ShaderRegister reg) {
    return SetRegister(buffer, kPacketSetContextReg, reg);
}

std::uint32_t APS5_VABI AgcDcbSetCxRegisterDirectGetSize_nid_postfix() { return 12; }

std::uint32_t* APS5_VABI AgcDcbSetUcRegisterDirect_nid_postfix(CommandBuffer* buffer,
                                                               rt::agc::ShaderRegister reg) {
    return SetRegister(buffer, kPacketSetUconfigReg, reg);
}

std::uint32_t* APS5_VABI AgcDcbSetCxRegistersIndirect_nid_postfix(
    CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs, std::uint32_t count) {
    return SetRegistersIndirect(buffer, regs, count, kPacketSetContextRegIndirect);
}

std::uint64_t APS5_VABI AgcDcbSetCxRegistersIndirectGetSize_nid_postfix() { return 20; }

std::uint32_t* APS5_VABI AgcDcbSetShRegistersIndirect_nid_postfix(
    CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs, std::uint32_t count) {
    return SetRegistersIndirect(buffer, regs, count, kPacketSetShRegIndirect);
}

std::uint64_t APS5_VABI AgcDcbSetShRegistersIndirectGetSize_nid_postfix() { return 20; }

std::uint32_t* APS5_VABI AgcDcbSetUcRegistersIndirect_nid_postfix(
    CommandBuffer* buffer, const volatile rt::agc::ShaderRegister* regs, std::uint32_t count) {
    return SetRegistersIndirect(buffer, regs, count, kPacketSetUconfigRegIndirect);
}

int APS5_VABI AgcSetCxRegIndirectPatchSetAddress_nid_postfix(
    std::uint32_t* command, const volatile rt::agc::ShaderRegister* regs) {
    return PatchIndirectAddress(command, regs, kPacketSetContextRegIndirect);
}

int APS5_VABI AgcSetShRegIndirectPatchSetAddress_nid_postfix(
    std::uint32_t* command, const volatile rt::agc::ShaderRegister* regs) {
    return PatchIndirectAddress(command, regs, kPacketSetShRegIndirect);
}

int APS5_VABI AgcSetUcRegIndirectPatchSetAddress_nid_postfix(
    std::uint32_t* command, const volatile rt::agc::ShaderRegister* regs) {
    return PatchIndirectAddress(command, regs, kPacketSetUconfigRegIndirect);
}

int APS5_VABI AgcSetCxRegIndirectPatchSetNumRegisters_nid_postfix(std::uint32_t* command,
                                                                  std::uint32_t count) {
    return PatchIndirectCount(command, count, kPacketSetContextRegIndirect, false);
}

int APS5_VABI AgcSetShRegIndirectPatchSetNumRegisters_nid_postfix(std::uint32_t* command,
                                                                  std::uint32_t count) {
    return PatchIndirectCount(command, count, kPacketSetShRegIndirect, false);
}

int APS5_VABI AgcSetUcRegIndirectPatchSetNumRegisters_nid_postfix(std::uint32_t* command,
                                                                  std::uint32_t count) {
    return PatchIndirectCount(command, count, kPacketSetUconfigRegIndirect, false);
}

int APS5_VABI AgcSetCxRegIndirectPatchAddRegisters_nid_postfix(std::uint32_t* command,
                                                               std::uint32_t count) {
    return PatchIndirectCount(command, count, kPacketSetContextRegIndirect, true);
}

int APS5_VABI AgcSetShRegIndirectPatchAddRegisters_nid_postfix(std::uint32_t* command,
                                                               std::uint32_t count) {
    return PatchIndirectCount(command, count, kPacketSetShRegIndirect, true);
}

int APS5_VABI AgcSetUcRegIndirectPatchAddRegisters_nid_postfix(std::uint32_t* command,
                                                               std::uint32_t count) {
    return PatchIndirectCount(command, count, kPacketSetUconfigRegIndirect, true);
}

std::uint32_t* APS5_VABI AgcDcbSetIndexSize_nid_postfix(CommandBuffer* buffer,
                                                        std::uint8_t index_size,
                                                        std::uint8_t cache_policy) {
    auto* command = Allocate(buffer, 3);
    if (command == nullptr) return nullptr;
    command[0] = Header(3, kPacketSetUconfigRegIndex);
    command[1] = 0x20000000u | kVgtIndexType;
    command[2] = 0x400u | (index_size & 0x3u) | ((cache_policy & 0x3u) << 6u);
    return command;
}

std::uint32_t* APS5_VABI AgcDcbSetIndexBuffer_nid_postfix(CommandBuffer* buffer,
                                                          std::uint64_t address) {
    if ((address & 1u) != 0) return nullptr;
    auto* command = Allocate(buffer, 3);
    if (command == nullptr) return nullptr;
    command[0] = Header(3, kPacketIndexBase);
    command[1] = static_cast<std::uint32_t>(address);
    command[2] = static_cast<std::uint32_t>(address >> 32u);
    return command;
}

std::uint32_t* APS5_VABI AgcDcbSetIndexCount_nid_postfix(CommandBuffer* buffer,
                                                         std::uint32_t count) {
    auto* command = Allocate(buffer, 2);
    if (command == nullptr) return nullptr;
    command[0] = Header(2, kPacketIndexBufferSize);
    command[1] = count;
    return command;
}

std::uint32_t* APS5_VABI AgcDcbSetNumInstances_nid_postfix(CommandBuffer* buffer,
                                                           std::uint32_t count) {
    auto* command = Allocate(buffer, 2);
    if (command == nullptr) return nullptr;
    command[0] = Header(2, kPacketNumInstances);
    command[1] = count;
    return command;
}

std::uint32_t APS5_VABI AgcDcbSetNumInstancesGetSize_nid_postfix() { return 8; }

std::uint32_t* APS5_VABI AgcDcbDrawIndexAuto_nid_postfix(CommandBuffer* buffer,
                                                         std::uint32_t count,
                                                         std::uint64_t modifier) {
    auto* command = Allocate(buffer, 3);
    if (command == nullptr) return nullptr;
    command[0] = Header(3, kPacketDrawIndexAuto);
    command[1] = count;
    command[2] = DrawInitiator(modifier) | 0x2u;
    return command;
}

std::uint32_t APS5_VABI AgcDcbDrawIndexAutoGetSize_nid_postfix() { return 12; }

std::uint32_t* APS5_VABI AgcDcbDrawIndex_nid_postfix(CommandBuffer* buffer, std::uint32_t count,
                                                     const volatile void* address,
                                                     std::uint64_t modifier) {
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    if (address == nullptr || (value & 1u) != 0) return nullptr;
    auto* command = Allocate(buffer, 6);
    if (command == nullptr) return nullptr;
    command[0] = Header(6, kPacketDrawIndex2);
    command[1] = count == 0 ? 1u : count;
    command[2] = static_cast<std::uint32_t>(value);
    command[3] = static_cast<std::uint32_t>(value >> 32u);
    command[4] = count;
    command[5] = DrawInitiator(modifier);
    return command;
}

std::uint32_t APS5_VABI AgcDcbDrawIndexGetSize_nid_postfix() { return 24; }

std::uint32_t* APS5_VABI AgcDcbDrawIndexOffset_nid_postfix(CommandBuffer* buffer,
                                                           std::uint32_t index_offset,
                                                           std::uint32_t count,
                                                           std::uint64_t modifier) {
    auto* command = Allocate(buffer, 5);
    if (command == nullptr) return nullptr;
    command[0] = Header(5, kPacketDrawIndexOffset2);
    command[1] = count == 0 ? 1u : count;
    command[2] = index_offset;
    command[3] = count;
    command[4] = DrawInitiator(modifier);
    return command;
}

std::uint32_t APS5_VABI AgcDcbDrawIndexOffsetGetSize_nid_postfix() { return 20; }

std::uint32_t* APS5_VABI AgcDcbSetBaseIndirectArgs_nid_postfix(CommandBuffer* buffer,
                                                               std::uint32_t shader_type,
                                                               const volatile void* address) {
    auto* command = Allocate(buffer, 4);
    if (command == nullptr) return nullptr;
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    command[0] = Header(4, kPacketSetBase) | (shader_type << 1u);
    command[1] = 1;
    command[2] = static_cast<std::uint32_t>(value) & ~0x7u;
    command[3] = static_cast<std::uint32_t>(value >> 32u);
    return command;
}

std::uint32_t* APS5_VABI AgcDcbDispatchIndirect_nid_postfix(CommandBuffer* buffer,
                                                            std::uint32_t offset,
                                                            std::uint32_t flags) {
    auto* command = Allocate(buffer, 3);
    if (command == nullptr) return nullptr;
    command[0] = Header(3, kPacketDispatchIndirect);
    command[1] = offset;
    command[2] = (flags & 0xa038u) | 0x41u;
    return command;
}

std::uint32_t APS5_VABI AgcDcbDispatchIndirectGetSize_nid_postfix() { return 12; }

std::uint32_t* APS5_VABI AgcDcbEventWrite_nid_postfix(CommandBuffer* buffer,
                                                      std::uint8_t event_type,
                                                      const volatile void* address) {
    if (event_type > 0x3fu) return nullptr;
    const bool addressed = (event_type & 0xfeu) == 0x38u;
    auto* command = Allocate(buffer, addressed ? 4u : 2u);
    if (command == nullptr) return nullptr;
    const auto size = addressed ? 4u : 2u;
    command[0] = Header(size, kPacketEventWrite);
    if (event_type == 7u || event_type == 15u || event_type == 16u) {
        command[1] = 0x400u | event_type;
    } else if (addressed) {
        const auto value = reinterpret_cast<std::uintptr_t>(address);
        command[1] = 0x100u | event_type;
        command[2] = static_cast<std::uint32_t>(value) & 0xfffffff8u;
        command[3] = static_cast<std::uint32_t>(value >> 32u);
    } else {
        command[1] = event_type & 0x3fu;
    }
    return command;
}

std::uint64_t APS5_VABI AgcDcbEventWriteGetSize_nid_postfix(std::uint8_t event_type) {
    return (event_type & 0xfeu) == 0x38u ? 16u : 8u;
}

std::uint32_t* APS5_VABI AgcDcbStallCommandBufferParser_nid_postfix(CommandBuffer* buffer) {
    auto* command = Allocate(buffer, 2);
    if (command == nullptr) return nullptr;
    command[0] = Header(2, kPacketPfpSyncMe);
    command[1] = 0;
    return command;
}

std::uint32_t* APS5_VABI AgcDcbPushMarker_nid_postfix(CommandBuffer* buffer, const char* string,
                                                      std::uint32_t color) {
    (void)color;
    return PushMarker(buffer, string);
}

std::uint32_t* APS5_VABI AgcDcbSetMarker_nid_postfix(CommandBuffer* buffer, const char* string,
                                                     std::uint32_t color) {
    // A set marker is a push immediately followed by a pop (AnyPS5 DcbState/Marker.cpp), so the marker
    // stack the driver keeps stays balanced.
    auto* command = AgcDcbPushMarker_nid_postfix(buffer, string, color);
    if (command == nullptr) return nullptr;
    if (AgcDcbPopMarker_nid_postfix(buffer) == nullptr) {
        buffer->cursor_up = command;  // keep the buffer unchanged when the pop does not fit
        return nullptr;
    }
    return command;
}

std::uint32_t* APS5_VABI AgcDcbPopMarker_nid_postfix(CommandBuffer* buffer) {
    auto* command = Allocate(buffer, 2);
    if (command == nullptr) return nullptr;
    command[0] = Header(2, kPacketNop, kRegisterPopMarker);
    command[1] = 0;
    return command;
}

std::uint32_t* APS5_VABI AgcAcbPushMarker_nid_postfix(CommandBuffer* buffer, const char* string,
                                                      std::uint32_t color) {
    return AgcDcbPushMarker_nid_postfix(buffer, string, color);
}

std::uint32_t* APS5_VABI AgcAcbSetMarker_nid_postfix(CommandBuffer* buffer, const char* string,
                                                     std::uint32_t color) {
    return AgcDcbSetMarker_nid_postfix(buffer, string, color);
}

std::uint32_t* APS5_VABI AgcAcbPopMarker_nid_postfix(CommandBuffer* buffer) {
    return AgcDcbPopMarker_nid_postfix(buffer);
}

} // extern "C"

APS5_EXPORT("23LRUSvYu1M", AgcInit_nid_postfix);
APS5_EXPORT("h9z6+0hEydk", AgcSuspendPoint_nid_postfix);
APS5_EXPORT("Lkf86B98qPc", AgcGetPacketSize_nid_postfix);
APS5_EXPORT("w6Dj1VJt5qY", AgcSetPacketPredication_nid_postfix);
APS5_EXPORT("LtTouSCZjHM", AgcCbNop_nid_postfix);
APS5_EXPORT("t7PlZ9nt5Lc", AgcCbNopGetSize_nid_postfix);
APS5_EXPORT("k3GhuSNmBLU", AgcCbDispatch_nid_postfix);
APS5_EXPORT("Abendgtz+3o", AgcCbDispatchGetSize_nid_postfix);
APS5_EXPORT("n2fD4A+pb+g", AgcCbSetShRegisterRangeDirect_nid_postfix);
APS5_EXPORT("bxGoVxpdSPQ", AgcCbSetShRegisterRangeDirectGetSize_nid_postfix);
APS5_EXPORT("UZbQjYAwwXM", AgcCbSetShRegistersDirect_nid_postfix);
APS5_EXPORT("03RZmELWWzw", AgcCbSetUcRegistersDirect_nid_postfix);
APS5_EXPORT("pFLArOT53+w", AgcDcbSetShRegisterDirect_nid_postfix);
APS5_EXPORT("LHFXRrlTPD8", AgcDcbSetCxRegisterDirect_nid_postfix);
APS5_EXPORT("1DeUNpRIDDA", AgcDcbSetCxRegisterDirectGetSize_nid_postfix);
APS5_EXPORT("w4-d0n60hdo", AgcDcbSetUcRegisterDirect_nid_postfix);
APS5_EXPORT("ZvwO9euwYzc", AgcDcbSetCxRegistersIndirect_nid_postfix);
APS5_EXPORT("GBCh3zCihoU", AgcDcbSetCxRegistersIndirectGetSize_nid_postfix);
APS5_EXPORT("-HOOCn0JY48", AgcDcbSetShRegistersIndirect_nid_postfix);
APS5_EXPORT("nNlUtdDDvZ0", AgcDcbSetShRegistersIndirectGetSize_nid_postfix);
APS5_EXPORT("hvUfkUIQcOE", AgcDcbSetUcRegistersIndirect_nid_postfix);
APS5_EXPORT("vcmNN+AAXnY", AgcSetCxRegIndirectPatchSetAddress_nid_postfix);
APS5_EXPORT("Qrj4c+61z4A", AgcSetShRegIndirectPatchSetAddress_nid_postfix);
APS5_EXPORT("6lNcCp+fxi4", AgcSetUcRegIndirectPatchSetAddress_nid_postfix);
APS5_EXPORT("whb1RL7K4Ss", AgcSetCxRegIndirectPatchSetNumRegisters_nid_postfix);
APS5_EXPORT("nCUgItdN2ms", AgcSetShRegIndirectPatchSetNumRegisters_nid_postfix);
APS5_EXPORT("fRG-JOH5+sI", AgcSetUcRegIndirectPatchSetNumRegisters_nid_postfix);
APS5_EXPORT("d-6uF9sZDIU", AgcSetCxRegIndirectPatchAddRegisters_nid_postfix);
APS5_EXPORT("z2duB-hHQSM", AgcSetShRegIndirectPatchAddRegisters_nid_postfix);
APS5_EXPORT("vRoArM9zaIk", AgcSetUcRegIndirectPatchAddRegisters_nid_postfix);
APS5_EXPORT("GIIW2J37e70", AgcDcbSetIndexSize_nid_postfix);
APS5_EXPORT("l4fM9K-Lyks", AgcDcbSetIndexBuffer_nid_postfix);
APS5_EXPORT("8N2tmT3jmC8", AgcDcbSetIndexCount_nid_postfix);
APS5_EXPORT("tSBxhAPyytQ", AgcDcbSetNumInstances_nid_postfix);
APS5_EXPORT("6DFuRKT4C9w", AgcDcbSetNumInstancesGetSize_nid_postfix);
APS5_EXPORT("Yw0jKSqop+E", AgcDcbDrawIndexAuto_nid_postfix);
APS5_EXPORT("WrdP9Zxx3lQ", AgcDcbDrawIndexAutoGetSize_nid_postfix);
APS5_EXPORT("q88lQ+GP5Yk", AgcDcbDrawIndex_nid_postfix);
APS5_EXPORT("6ee9Hd3EWXQ", AgcDcbDrawIndexGetSize_nid_postfix);
APS5_EXPORT("B+aG9DUnTKA", AgcDcbDrawIndexOffset_nid_postfix);
APS5_EXPORT("qMlfB1ZhMDc", AgcDcbDrawIndexOffsetGetSize_nid_postfix);
APS5_EXPORT("RmaJwLtc8rY", AgcDcbSetBaseIndirectArgs_nid_postfix);
APS5_EXPORT("CtB+A9-VxO0", AgcDcbDispatchIndirect_nid_postfix);
APS5_EXPORT("w8HVkEeXPv8", AgcDcbDispatchIndirectGetSize_nid_postfix);
APS5_EXPORT("aJf+j5yntiU", AgcDcbEventWrite_nid_postfix);
APS5_EXPORT("C4l9fB17t8w", AgcDcbEventWriteGetSize_nid_postfix);
APS5_EXPORT("u2T2DiA5hRI", AgcDcbStallCommandBufferParser_nid_postfix);
APS5_EXPORT("+kSrjIVxKFE", AgcDcbPushMarker_nid_postfix);
APS5_EXPORT("QhCbS4X9Rl8", AgcDcbSetMarker_nid_postfix);
APS5_EXPORT("H7uZqCoNuWk", AgcDcbPopMarker_nid_postfix);
APS5_EXPORT("cpCILPya5Zk", AgcAcbPushMarker_nid_postfix);
APS5_EXPORT("xAeBOa0A3kk", AgcAcbSetMarker_nid_postfix);
APS5_EXPORT("6mFxkVqdmbQ", AgcAcbPopMarker_nid_postfix);
