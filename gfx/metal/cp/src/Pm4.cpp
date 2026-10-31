// gfx command processor (item GX-CP-PM4): AnyPS5 Execution/src/Pm4.cpp rev 7181fe9, extended (see Pm4.hpp).
// The Mac driver build compiles this file in place of AnyPS5's Execution/src/Pm4.cpp.
// SPDX-License-Identifier: GPL-2.0-only
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "MipStats.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/PreciseWait.hpp"
#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

extern "C" void* APS5_VABI mmap_nid_postfix(void* address, std::size_t length, int protection, int flags, int descriptor, std::int64_t offset) noexcept;

namespace AgcDriver::Pm4 {

std::uint64_t GdsAddress() {
    static const std::uint64_t address = [] {
        constexpr int ReadWrite = 0x3;
        constexpr int PrivateAnonymous = 0x1002;
        void* mapped = mmap_nid_postfix(nullptr, GdsBytes, ReadWrite, PrivateAnonymous, -1, 0);
        if (mapped == nullptr || mapped == reinterpret_cast<void*>(static_cast<std::uintptr_t>(-1))) throw std::runtime_error("cannot allocate the global data share");
        return reinterpret_cast<std::uint64_t>(mapped);
    }();
    return address;
}

namespace {

std::string ToHex(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%x", value);
    return buffer;
}

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

std::uint64_t address(std::uint32_t low, std::uint32_t high) {
    return low | (static_cast<std::uint64_t>(high) << 32u);
}

std::uint32_t registerOffset(std::uint32_t value) {
    require(value != 0xffffffffu, "indirect register sentinel semantics are not implemented");
    const auto offset = value & ~0x70000000u;
    if (offset > 0xffffu) {
        char what[80];
        std::snprintf(what, sizeof(what), "extended register semantics are not implemented (offset dword 0x%08x)", value);
        throw std::runtime_error(what);
    }
    return offset;
}

// Debug aid: APS5_TRACE_CONTEXT_STATE logs context-state operations and the context registers
// written while a context is pushed. Read once: getenv scans the environment under a lock.
bool TraceContextState() {
    static const bool value = std::getenv("APS5_TRACE_CONTEXT_STATE") != nullptr;
    return value;
}

// Kill switch: APS5_NO_INDIRECT_DRAW=1 rejects the indirect draw packets at submission validation as
// before they were implemented (the driver then dumps the submission as it did).
bool IndirectDrawsDisabled() {
    static const bool value = std::getenv("APS5_NO_INDIRECT_DRAW") != nullptr;
    return value;
}

// An SH register an indirect draw packet may name for the CP's patch: the sentinel 0x280 (write
// nowhere) or a user-data register of the vertex-side stage banks (0x8c.. for the vertex / geometry
// programs, 0x10c.. for the local / hull programs).
bool drawLocation(std::uint32_t value) {
    return value == 0 || value == 0x280u || value - 0x8cu < 32u || value - 0x10cu < 32u;
}

Registers& registersFor(QueueState& queue, std::uint32_t opcode) {
    if (opcode == 0x69 || opcode == 0x9f) return queue.context;
    if (opcode == 0x68) return queue.config;
    if (opcode == 0x76 || opcode == 0x63) return queue.shader;
    return queue.userConfig;
}

void writeRegister(QueueState& queue, std::uint32_t opcode, std::uint32_t offset, std::uint32_t value) {
    if ((opcode == 0x69 || opcode == 0x9f) && (offset == 0x8e || offset == 0x8f || offset == 0x318 || offset == 0x31b || offset == 0x31c || offset == 0x31d || offset == 0x390 || offset == 0x3b0 || offset == 0x3b8))
        APS5_LOG_OUT_DEBUG("CONTEXT WRITE opcode=0x%x offset=0x%x value=0x%x", opcode, offset, value);
    registersFor(queue, opcode).insert_or_assign(offset, value);
    if (TraceContextState() && (opcode == 0x69 || opcode == 0x9f) && ((offset >= 0x318 && offset < 0x318 + 8 * 0xf && (offset - 0x318) % 0xf == 0) || offset == 0x8e)) std::fprintf(stderr, "[context]   write %x = %08x (0x%x)\n", offset, value, opcode);
    if ((opcode == 0x64 || opcode == 0x79 || opcode == 0x7a) && offset == 0x243) queue.indexType = value & 3u;
}

bool memorySelector(std::uint32_t selector) {
    return selector == 0 || selector == 3;
}

std::uint32_t dmaSource(std::span<const std::uint32_t> packet) {
    return ((packet[1] >> 29u) & 3u) | ((packet[6] >> 24u) & 4u) | ((packet[6] >> 25u) & 8u);
}

std::uint32_t dmaDestination(std::span<const std::uint32_t> packet) {
    return ((packet[1] >> 20u) & 3u) | ((packet[6] >> 25u) & 4u) | ((packet[6] >> 26u) & 8u);
}

// The bytes a COPY_DATA or DMA_DATA stores: an immediate is a repeating 32-bit pattern, a memory
// source is read through the checked path (it waits for recorded GPU work that writes it).
std::vector<std::byte> copySource(std::uint64_t source, std::size_t bytes, bool immediate) {
    std::vector<std::byte> data(bytes);
    if (immediate) {
        const auto value = static_cast<std::uint32_t>(source);
        for (std::size_t i = 0; i < bytes; ++i) data[i] = static_cast<std::byte>(value >> ((i % 4) * 8));
    } else {
        GuestMemory::Read(source, data);
    }
    return data;
}


bool gdsRange(std::uint64_t offset, std::size_t bytes) {
    return offset <= GdsBytes && bytes <= GdsBytes - offset;
}

std::vector<std::byte> dmaSourceBytes(std::span<const std::uint32_t> packet) {
    const std::size_t bytes = DmaBytes(packet);
    if (dmaSource(packet) != DmaSelectGds) return copySource(address(packet[2], packet[3]), bytes, dmaSource(packet) == DmaSourceData);
    return copySource(GdsAddress() + packet[2], bytes, false);
}


constexpr std::uint32_t CopyDataCachePolicy = (3u << 13u) | (3u << 25u);
constexpr std::uint32_t ContextRegisterBase = 0xa000;

std::uint32_t copyDataCount(std::span<const std::uint32_t> packet) {
    return (packet[1] & 0x10000u) != 0 ? 2u : 1u;
}

std::uint64_t gpuClockCount() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 10);
}

std::vector<std::byte> copyDataSource(std::span<const std::uint32_t> packet, std::size_t bytes) {
    const auto source = CopyDataSource(packet);
    if (source != CopyDataGpuClockSource) return copySource(address(packet[2], packet[3]), bytes, CopyDataImmediate(source));
    const auto value = gpuClockCount();
    std::vector<std::byte> data(bytes);
    for (std::size_t i = 0; i < bytes; ++i) data[i] = static_cast<std::byte>(value >> (i * 8));
    return data;
}

}

std::string Name(std::uint32_t header) {
    if (FillerPacket(header)) return "PM4_FILLER";
    const auto opcode = (header >> 8u) & 0xffu;
    if (opcode == 0x10 && (header & 0xfcu) != 0) {
        switch ((header >> 2u) & 0x3fu) {
            case 0x05: return "DRAW_RESET";
            case 0x06: return "WAIT_FLIP_DONE";
            case 0x09: return "DISPATCH_RESET";
            case 0x0b: return "PUSH_MARKER";
            case 0x0c: return "POP_MARKER";
            case 0x14: return "ACQUIRE_MEM_CUSTOM";
            case 0x15: return "WRITE_DATA_CUSTOM";
            case 0x17: return "FLIP";
            case 0x18: return "RELEASE_MEM_CUSTOM";
            case 0x19: return "DMA_DATA_CUSTOM";
            case 0x1a: return "CONTEXT_STATE";
            default: return "UNKNOWN_CUSTOM";
        }
    }
    for (const auto& entry : Opcodes) if (entry.value == opcode) return std::string(entry.name);
    char text[24]{};
    std::snprintf(text, sizeof(text), "UNKNOWN_0x%02x", opcode);
    return text;
}

std::string_view UnsupportedReason(std::uint32_t header) {
    const auto opcode = (header >> 8u) & 0xffu;
    if (opcode == 0x10) {
        switch ((header >> 2u) & 0x3fu) {
            case 0: case 0x06: case 0x09: case 0x0b: case 0x0c: case 0x17: case 0x1a: return {};
            case 0x14: case 0x18: return "guest cache actions and GPU release events are not implemented";
            default: return "custom packet has no implemented contract in the reference dispatch table";
        }
    }
    switch (opcode) {
        case 0x11: case 0x12: case 0x13: case 0x15: case 0x16: case 0x20: case 0x22: case 0x26: case 0x27:
        case 0x2a: case 0x2d: case 0x2f: case 0x35: case 0x37: case 0x40: case 0x42: case 0x45: case 0x46: case 0x50:
        case 0x58: case 0x63: case 0x64: case 0x69: case 0x76: case 0x79: case 0x7a:
        case 0x81: case 0x83: case 0x91: case 0x9f: case 0x28: return {};
        // GX-CP-PM4: ATOMIC_GDS, ATOMIC_MEM, MEM_SEMAPHORE, SET_CONFIG_REG; INDIRECT_BUFFER and
        // COND_INDIRECT_BUFFER are validated here and resolved by CommandStream (Execute refuses an unflattened one).
        case 0x1d: case 0x1e: case 0x39: case 0x68: case 0x3f: return {};
        case 0x24: case 0x25: case 0x2c: case 0x38:
            if (IndirectDrawsDisabled()) return "graphics draw, shader stages and guest render-target materialization are not implemented";
            return {};
        case 0x3a: case 0x8d:
            return "graphics draw, shader stages and guest render-target materialization are not implemented";
        case 0x33: return "constant-engine indirect buffers (INDIRECT_BUFFER_CNST) are not implemented";
        case 0x3c: case 0x93: return {};
        case 0x59: return {};
        case 0x84: case 0x85: case 0x86: case 0x88:
            return "separate CE/DE execution and counter synchronization are not implemented";
        case 0x49: return {};
        case 0x43: case 0x47: case 0x48:
            return "guest cache actions, GPU events and interrupt delivery are not implemented";
        case 0x8e: return {};  // GET_LOD_STATS: core/MipStats (P-AGC-LODSTATS)
        case 0x41: case 0x78:
            return "opcode is named but has no handler in the reference dispatch table";
        default: return "opcode is not known in the reference";
    }
}

constexpr std::uint32_t ConditionCachePolicy = 3u << 25u;
constexpr std::uint32_t ConditionalWordsMask = 0x3fffu;
constexpr std::uint32_t DmaSourceCachePolicy = 3u << 13u;
constexpr std::uint32_t DmaDestinationCachePolicy = 3u << 25u;
constexpr std::uint32_t WriteDataCachePolicy = 3u << 25u;

void Validate(std::span<const std::uint32_t> packet, std::uint32_t queue) {
    require(!packet.empty(), "truncated PM4 header");
    const auto header = packet[0];
    if (FillerPacket(header)) {
        require(packet.size() == 1, "invalid PM4 filler size");
        return;
    }
    require(packet.size() >= 2, "truncated PM4 header or payload");
    require((header & 0xc0000000u) == 0xc0000000u, "unsupported PM4 packet type");
    require(packet.size() == ((header >> 16u) & 0x3fffu) + 2u, "invalid PM4 packet size");
    const auto opcode = (header >> 8u) & 0xffu;
    const auto size = [&](std::size_t count) { require(packet.size() == count, "invalid packet size"); };
    const auto graphics = [&] { require(queue == 0, "graphics packet in compute queue"); };
    const auto reason = UnsupportedReason(header);
    if (!reason.empty()) throw std::runtime_error(std::string(reason));
    if (opcode == 0x10) {
        require((header & 3u) == 0, "unsupported NOP header flags");
        switch ((header >> 2u) & 0x3fu) {
            case 0:
                require((packet[1] & 0xffff0000u) != 0x68750000u, "typed user-data and legacy flip markers are not implemented");
                break;
            case 0x09: size(2); break;
            case 0x06: size(4); require(packet[3] == 0, "unsupported rendering wait mode"); break;
            case 0x0b: {
                const auto data = std::as_bytes(packet.subspan(1));
                require(std::find(data.begin(), data.end(), std::byte{}) != data.end(), "unterminated marker text");
                break;
            }
            case 0x0c: break;
            case 0x17: graphics(); size(6); break;
            case 0x1a:
                graphics();
                require(packet.size() == 3 || packet.size() == 5, "invalid context-state packet size");
                require(packet[1] <= 3, "unknown context-state operation");
                require(std::all_of(packet.begin() + 2, packet.end(), [](auto value) { return value == 0; }), "context-state trailing fields are not implemented");
                break;
        }
        return;
    }
    // Header bit 1 selects the compute shader type and bit 2 (register writes) resets the filter CAM;
    // neither changes what the packet writes.
    const auto flags = header & 0xffu;
    const bool registerWrite = opcode == 0x68 || opcode == 0x69 || opcode == 0x76 || opcode == 0x79 || opcode == 0x7a;
    auto allowedFlags = opcode == 0x11 || opcode == 0x15 || opcode == 0x16 ? 2u : registerWrite ? 6u : opcode == 0x3c || opcode == 0x93 ? 2u : 0u;
    if (opcode != 0x20 && opcode != 0x22) allowedFlags |= 1u;
    if ((flags & ~allowedFlags) != 0) throw std::runtime_error("PM4 header flags 0x" + ToHex(flags) + " are not implemented");
    switch (opcode) {
        case 0x11:
            size(4);
            require(packet[1] == 1 && (packet[2] & 3u) == 0 && packet[3] <= 0xffffu, "unsupported indirect base index, alignment or address bits");
            if ((header & 2u) == 0) graphics();
            break;
        case 0x12: graphics(); size(2); require((packet[1] & ~0xfu) == 0, "unsupported CLEAR_STATE payload bits"); break;
        case 0x20: {
            graphics();
            size(4);
            const auto operation = (packet[1] >> 16u) & 7u;
            require(operation != 1 && operation != 2, "GPU query predication is not implemented");
            require(operation == 0 || operation == 3 || operation == 4, "invalid predication operation");
            require((packet[1] & ~0x71100u) == 0, "unsupported SET_PREDICATION bits");
            if (operation != 0) require(address(packet[2], packet[3]) != 0 && (packet[2] & 0xfu) == 0, "unaligned predication address");
            break;
        }
        case 0x3f:
            if (packet.size() == 4) {
                // INDIRECT_BUFFER: IB_BASE [47:2], IB_SIZE [19:0], CHAIN [20], PRE_ENA [21], VMID [27:24],
                // CACHE_POLICY [29:28], PRE_RESUME [30].
                require((packet[1] & 3u) == 0 && packet[2] <= 0xffffu, "INDIRECT_BUFFER reserved base bits are set");
                require((packet[3] & ((3u << 22u) | (1u << 31u))) == 0, "INDIRECT_BUFFER reserved control bits are set");
                require((packet[3] & (1u << 30u)) == 0, "INDIRECT_BUFFER preemption resume (PRE_RESUME) is not implemented");
                require(!Predicated(header) || (packet[3] & (1u << 20u)) == 0, "predicated command buffer chains are not implemented");
                break;
            }
            size(14);
            require(!Predicated(header), "a predicated COND_INDIRECT_BUFFER is not implemented");
            require((packet[1] & 3u) == 1u || (packet[1] & 3u) == 2u, "invalid COND_INDIRECT_BUFFER mode (1 if-then, 2 if-then-else)");
            require((packet[1] & ~0x703u) == 0 && ((packet[1] >> 8u) & 7u) <= 6u, "COND_INDIRECT_BUFFER reserved fields or compare function are invalid");
            require(((packet[1] >> 8u) & 7u) == 0 || (address(packet[2], packet[3]) != 0 && (packet[2] & 7u) == 0), "null or misaligned COND_INDIRECT_BUFFER compare address");
            require((packet[8] & 3u) == 0 && (packet[11] & 3u) == 0 && packet[9] <= 0xffffu && packet[12] <= 0xffffu, "COND_INDIRECT_BUFFER reserved base bits are set");
            require((packet[10] & 0xcff00000u) == 0 && (packet[13] & 0xcff00000u) == 0, "COND_INDIRECT_BUFFER reserved size bits are set");
            break;
        case 0x1e: {
            size(9);
            require((packet[1] & ~(0x7fu | (0xfu << 8u) | (3u << 25u))) == 0, "ATOMIC_MEM reserved fields or a non-ME engine are not implemented");
            const auto fields = DecodeAtomicMem(packet);
            ApplyTcAtomic(fields.atomic, 0, 0, 0);  // throws for codes that are not integer atomics
            require(fields.command <= 3, "invalid ATOMIC_MEM command");
            require(fields.command != 1 || (fields.atomic & 0x1fu) == 0x08u, "ATOMIC_MEM loop-until-compare is only defined for compare-swap");
            require(fields.address != 0 && fields.address % (fields.wide ? 8u : 4u) == 0, "null or misaligned ATOMIC_MEM address");
            require((packet[8] & ~0x1fffu) == 0, "ATOMIC_MEM reserved loop-interval bits are set");
            break;
        }
        case 0x1d: {
            size(11);
            require((packet[1] & ~(0xffu | (0x1fu << 16u))) == 0, "ATOMIC_GDS reserved fields or a non-ME engine are not implemented");
            require((packet[2] & 0x3fu) == 0, "ATOMIC_GDS auto-increment (AUTO_INC_BYTES) is not implemented");
            require((packet[2] & ~0x3fu) == 0, "ATOMIC_GDS DMODE or reserved fields are not implemented");
            require((packet[3] >> 16u) == 0 && (packet[4] >> 16u) == 0 && (packet[5] & 0xff00ff00u) == 0, "ATOMIC_GDS reserved base, size or offset bits are set");
            const auto fields = DecodeAtomicGds(packet);
            ApplyDsAtomic(fields.op, 0, 0, 0);  // throws for opcodes that are not single-address atomics
            const std::uint64_t bytes = DsAtomicWide(fields.op) ? 8 : 4;
            require(static_cast<std::uint64_t>(fields.base) + fields.size <= GdsBytes, "ATOMIC_GDS window exceeds the GDS");
            require(static_cast<std::uint64_t>(fields.destination) + fields.offset + bytes <= fields.size, "ATOMIC_GDS address outside its GDS window (the hardware drops it; refused rather than guessed)");
            require((static_cast<std::uint64_t>(fields.base) + fields.destination + fields.offset) % bytes == 0, "misaligned ATOMIC_GDS address");
            require(!fields.repeatUntilPass || (fields.op & 0x1fu) == 16u, "ATOMIC_GDS repeat-until-pass is only defined for compare-store");
            require(fields.readControl == 0 || fields.readControl == 2, "ATOMIC_GDS two-value reads (2-returnval read controls) are not implemented");
            break;
        }
        case 0x39: {
            size(4);
            require(address(packet[1], packet[2]) != 0 && (packet[1] & 7u) == 0, "null or misaligned MEM_SEMAPHORE address");
            require((packet[3] & ~((7u << 29u) | (1u << 20u) | (1u << 16u))) == 0, "MEM_SEMAPHORE reserved fields are set");
            require((packet[3] >> 29u) == 6u || (packet[3] >> 29u) == 7u, "invalid MEM_SEMAPHORE select (6 signal, 7 wait)");
            require((packet[3] & (1u << 16u)) == 0, "MEM_SEMAPHORE mailbox waits (USE_MAILBOX) are not implemented");
            require((packet[3] >> 29u) == 6u || (packet[3] & (1u << 20u)) == 0, "MEM_SEMAPHORE signal type on a wait");
            break;
        }
        case 0x13: case 0x2f: graphics(); size(2); break;
        case 0x26: graphics(); size(3); break;
        case 0x27:
            graphics();
            size(6);
            require(packet[3] <= 0xffffu, "unsupported index address bits");
            require(packet[4] <= packet[1], "index count exceeds maximum index size");
            require((packet[5] & ~0x20u) == 0, "unsupported indexed draw flags");
            break;
        case 0x2a: graphics(); size(2); require(packet[1] <= 3, "unsupported index-type modifiers"); break;
        case 0x91:
            graphics();
            size(4);
            require((packet[1] & 1u) == 0, "INDEX_ATTRIBUTES_INDIRECT indirect mode (addr_offset) is not implemented");
            require((packet[1] & 0xeu) == 0, "INDEX_ATTRIBUTES_INDIRECT attribute base is not 16-byte aligned");
            require((packet[3] >> 16u) == 0, "INDEX_ATTRIBUTES_INDIRECT reserved attribute index bits are set");
            break;
        case 0x2d:
            graphics();
            size(3);
            require((packet[2] & ~0x20u) == 2u, "unsupported auto draw flags");
            break;
        case 0x35:
            graphics();
            size(5);
            require(packet[3] <= packet[1], "index count exceeds maximum index size");
            require((packet[4] & ~0x20u) == 0, "unsupported indexed draw flags");
            break;
        case 0x24: case 0x25:
            graphics();
            size(5);
            require((packet[1] & 3u) == 0, "misaligned indirect draw offset");
            require((packet[2] >> 16u) == 0 && (packet[3] >> 16u) == 0, "start-index location semantics are not implemented");
            require(drawLocation(packet[2]) && drawLocation(packet[3]), "invalid indirect draw register location");
            require((packet[4] & ~0x20u) == (opcode == 0x24 ? 2u : 0u), "unsupported indirect draw initiator");
            break;
        case 0x2c: case 0x38:
            graphics();
            size(10);
            require((packet[1] & 3u) == 0, "misaligned indirect draw offset");
            require((packet[2] >> 16u) == 0 && (packet[3] >> 16u) == 0, "start-index location semantics are not implemented");
            require(drawLocation(packet[2]) && drawLocation(packet[3]) && drawLocation(packet[4] & 0xffffu), "invalid indirect draw register location");
            require((packet[4] & ~(0xffffu | (1u << 30u) | (1u << 31u))) == 0, "indirect multi-draw control bits are not implemented");
            if ((packet[4] & (1u << 30u)) != 0) require((packet[6] & 3u) == 0 && address(packet[6], packet[7]) != 0, "invalid indirect draw count address");
            else require(address(packet[6], packet[7]) == 0, "count address without an indirect draw count");
            require((packet[8] & 3u) == 0 && packet[8] >= (opcode == 0x2c ? 16u : 20u), "invalid indirect draw stride");
            require((packet[9] & ~0x20u) == (opcode == 0x2c ? 2u : 0u), "unsupported indirect draw initiator");
            break;
        // GX-CP-PM4: bit 3 is ORDERED_APPEND_ENBL (ordered GDS append for ds_ordered_count; no effect on a shader
        // without it, and the shader recompiler handles or refuses that instruction itself).
        case 0x15: size(5); if ((packet[4] & ~0xa06eu) != 0x1u || (packet[4] & 0x22u) == 0x22u) throw std::runtime_error("dispatch modifiers 0x" + ToHex(packet[4]) + " are not implemented"); break;
        case 0x16:
            require(packet.size() == 3 || packet.size() == 4, "invalid indirect dispatch size");
            require((packet.back() & ~0xa06cu) == 0x1u, "indirect dispatch modifiers are not implemented");
            break;
        case 0x22:
            size(5);
            require((packet[1] & 3u) == 0, "COND_EXEC reserved address bits are not implemented");
            require(packet[2] <= 0xffffu, "COND_EXEC address bits above 48 are not implemented");
            require((packet[3] & ~(queue == 0 ? 0u : ConditionCachePolicy)) == 0, "COND_EXEC reserved control fields are not implemented");
            require((packet[4] & ~ConditionalWordsMask) == 0, "COND_EXEC reserved count bits are not implemented");
            break;
        case 0x42: size(2); require(packet[1] == 0, "unsupported PFP_SYNC_ME payload"); break;
        case 0x28:
            graphics();
            size(3);
            require((packet[1] & 0x7fffffffu) == 0 && (packet[2] & 0x7fffffffu) == 0, "CONTEXT_CONTROL register loading and shadowing are not implemented");
            break;
        case 0x46: {
            require((packet[1] & ~0x73fu) == 0, "unsupported EVENT_WRITE flags or reserved bits");
            const auto eventType = packet[1] & 0x3fu;
            const auto eventIndex = (packet[1] >> 8u) & 7u;
            switch (eventType) {
                case 0x07: case 0x0f: case 0x10:
                    size(2);
                    require(eventIndex == 4, "invalid partial-flush event index");
                    if (eventType != 0x07) graphics();
                    break;
                case 0x16: case 0x31: case 0x2a: case 0x2c: case 0x2e:
                    graphics();
                    size(2);
                    require(eventIndex == 0 || eventIndex == 7, "invalid cache-flush event index");
                    break;
                case 0x19: case 0x1a: case 0x26:
                    size(2);
                    require(eventIndex == 0, "invalid pipeline statistics or SQ event index");
                    break;
                case 0x24:
                    graphics();
                    size(2);
                    require(eventIndex == 0, "invalid VGT_FLUSH event index");
                    break;
                case 0x39:
                    graphics();
                    size(4);
                    require(eventIndex == 1, "invalid occlusion counter dump event index");
                    require(address(packet[2], packet[3]) != 0 && (packet[2] & 7u) == 0, "null or misaligned occlusion counter dump address");
                    break;
                default: throw std::runtime_error("EVENT_WRITE event type " + std::to_string(eventType) + " is not implemented");
            }
            break;
        }
        case 0x58: {
            require(packet.size() == 7 || packet.size() == 8, "invalid ACQUIRE_MEM packet size");
            const auto controlMask = packet.size() == 8 ? 0x86287fc3u : 0xfeecfffbu;
            require((packet[1] & ~controlMask) == 0, "unsupported ACQUIRE_MEM control flags");
            require(queue == 0 || (packet[1] & 0x06287fc3u) == 0, "graphics cache operation in compute queue");
            require(packet[3] <= 0xffu && packet[5] <= 0xffu, "invalid ACQUIRE_MEM range high bits");
            require(packet[6] <= 0xffffu, "invalid ACQUIRE_MEM poll interval");
            const auto base = ((static_cast<std::uint64_t>(packet[5]) << 32u) | packet[4]) << 8u;
            const auto bytes = ((static_cast<std::uint64_t>(packet[3]) << 32u) | packet[2]) << 8u;
            require(bytes <= (1ull << 48u) - base, "ACQUIRE_MEM range exceeds 48-bit address space");
            if (packet.size() == 8) {
                require((packet[7] & ~0x3ffffu) == 0, "unsupported ACQUIRE_MEM GCR flags");
                require((packet[7] & 0x2000u) == 0, "ACQUIRE_MEM cache discard is not implemented");
            }
            break;
        }
        case 0x8e:
            // GET_LOD_STATS (P-AGC-LODSTATS): the DCB builder is the only producer (graphics ring).
            graphics();
            size(5);
            Metal::DecodeLodStatsPacket(packet);
            break;
        case 0x63: case 0x64: case 0x9f:
            if (opcode != 0x63) graphics();
            size(5);
            require((packet[1] & 3u) == 0 && packet[4] <= 0x3fffu && (packet[3] == 0x80000000u || ((packet[3] & ~0xffffu) == 0 && packet[4] <= 0x10000u - packet[3])), "unsupported indirect-register address or control fields");
            break;
        case 0x68: case 0x69: case 0x76: case 0x79: case 0x7a: {
            if (IsTagMarker(packet)) break;
            if (opcode != 0x76) graphics();
            require(packet.size() >= 3, "register packet has no values");
            if (opcode == 0x7a) require((packet[1] & 0xf0000000u) == 0 || (packet.size() == 3 && (packet[1] == 0x20000243u || packet[1] == 0x10000242u)), "indexed register bank selection is not implemented");
            const auto offset = registerOffset(packet[1]);
            require(packet.size() - 2 <= 0x10000u - offset, "register range overflow");
            break;
        }
        case 0x59:
            size(2);
            require((packet[1] & 0x7fffffffu) == 0, "unsupported REWIND payload bits");
            break;
        case 0x3c: case 0x93: {
            size(opcode == 0x3c ? 7 : 9);
            require((packet[1] & 0x10u) != 0, "register-space WAIT_REG_MEM is not implemented");
            require((packet[1] & 7u) <= 6u, "invalid WAIT_REG_MEM compare function");
            require((packet[2] & (opcode == 0x3c ? 3u : 7u)) == 0, "misaligned WAIT_REG_MEM address");
            break;
        }
        case 0x45: {
            size(9);
            require((packet[1] & ~0x317u) == 0, "COND_WRITE reserved fields are not implemented");
            require((packet[1] & 0x10u) != 0, "register-space COND_WRITE poll is not implemented");
            require((packet[1] & 7u) <= 6u, "invalid COND_WRITE compare function");
            require(((packet[1] >> 8u) & 3u) == 1u, "register or scratch COND_WRITE destination is not implemented");
            require((packet[2] & 3u) == 0 && (packet[6] & 3u) == 0, "misaligned COND_WRITE address");
            break;
        }
        case 0x49: {
            size(8);
            const auto dataSelect = packet[2] >> 29u;
            require(dataSelect <= 3, "GDS RELEASE_MEM data is not implemented");
            require(dataSelect == 0 || address(packet[3], packet[4]) == 0 || (packet[3] & (dataSelect == 1 ? 3u : 7u)) == 0, "misaligned RELEASE_MEM destination");
            break;
        }
        case 0x81:
            graphics();
            require(packet[1] <= 0xbffcu && (packet[1] & 3u) == 0 && packet.size() - 2 <= 0x3000u - packet[1] / 4u, "constant RAM write range overflow or misalignment");
            break;
        case 0x83:
            graphics(); size(5);
            require(packet[1] <= 0xbffcu && (packet[1] & 3u) == 0 && packet[2] <= 0x3000u - packet[1] / 4u, "constant RAM dump range overflow or misalignment");
            break;
        case 0x37: {
            require(packet.size() >= 5, "WRITE_DATA has no data");
            require((packet[1] & ~(0x40110f00u | WriteDataCachePolicy)) == 0, "WRITE_DATA engine or reserved fields are not implemented");
            const auto destination = (packet[1] >> 8u) & 0xfu;
            require(destination == 1 || destination == 2 || destination == 3 || destination == 5, "WRITE_DATA register destination is not implemented");
            require((packet[2] & 3u) == 0, "misaligned WRITE_DATA destination");
            break;
        }
        case 0x40: {
            size(6);
            require((packet[1] & ~(0x40110f0fu | CopyDataCachePolicy)) == 0, "COPY_DATA engine or reserved fields are not implemented");
            const auto source = CopyDataSource(packet);
            const auto destination = ((packet[1] >> 8u) & 0xfu) << 1u;
            if (CopyDataToRegister(packet)) {
                require(source == 2 || source == 4, "COPY_DATA to a register from a register, GDS, immediate or clock source is not implemented");
                require((packet[2] & 3u) == 0, "misaligned COPY_DATA source");
                require(packet[5] == 0 && packet[4] >= ContextRegisterBase && packet[4] - ContextRegisterBase <= 0x400u - copyDataCount(packet), "COPY_DATA to a register outside the context registers is not implemented");
                break;
            }
            require(destination == 2 || destination == 4 || destination == 10, "COPY_DATA GDS or performance-counter destination is not implemented");
            require(source == 2 || source == 4 || source == 5 || source == 10 || source == 11 || source == CopyDataGpuClockSource, "COPY_DATA register, GDS or reference-clock source is not implemented");
            require(source < 10 || source == CopyDataGpuClockSource || ((packet[1] & 0x10000u) == 0 && packet[3] == 0), "64-bit immediate COPY_DATA is not implemented");
            break;
        }
        case 0x50:
            size(7);
            require((packet[1] & ~(0xe0300001u | DmaSourceCachePolicy | DmaDestinationCachePolicy)) == 0, "DMA_DATA reserved fields are not implemented");
            require(memorySelector(dmaDestination(packet)) || dmaDestination(packet) == DmaSelectGds || dmaDestination(packet) == DmaDestinationNowhere, "DMA_DATA register destination is not implemented");
            require(dmaDestination(packet) != DmaDestinationNowhere || memorySelector(dmaSource(packet)), "DMA_DATA prefetch of a register, GDS or immediate source is not implemented");
            require(memorySelector(dmaSource(packet)) || dmaSource(packet) == DmaSourceData || dmaSource(packet) == DmaSelectGds, "DMA_DATA register source is not implemented");
            require(dmaSource(packet) != DmaSelectGds || (packet[3] == 0 && gdsRange(packet[2], DmaBytes(packet))), "DMA_DATA GDS source range exceeds the GDS");
            require(dmaDestination(packet) != DmaSelectGds || (packet[5] == 0 && gdsRange(packet[4], DmaBytes(packet))), "DMA_DATA GDS destination range exceeds the GDS");
            require(dmaSource(packet) != DmaSourceData || packet[3] == 0, "DMA_DATA immediate exceeds 32 bits");
            break;
        default: throw std::runtime_error("known packet has no validator");
    }
}

bool IsTagMarker(std::span<const std::uint32_t> packet) {
    // libSceAgc brackets waits and draws with predicated SET_UCONFIG_REG writes of a tag value to
    // 0x342; they carry no register state.
    return packet.size() >= 3 && ((packet[0] >> 8u) & 0xffu) == 0x79u && (packet[0] & 1u) != 0 && packet[1] == 0x342u;
}

namespace {

bool waitCompares(std::span<const std::uint32_t> packet, bool wide, std::uint64_t value) {
    const std::uint64_t reference = wide ? address(packet[4], packet[5]) : packet[4];
    const std::uint64_t mask = wide ? address(packet[6], packet[7]) : packet[5];
    const auto masked = value & mask;
    switch (packet[1] & 7u) {
        case 0: return true;
        case 1: return masked < reference;
        case 2: return masked <= reference;
        case 3: return masked == reference;
        case 4: return masked != reference;
        case 5: return masked >= reference;
        case 6: return masked > reference;
        default: return false;
    }
}

}

bool WaitSatisfied(std::span<const std::uint32_t> packet) {
    const bool wide = ((packet[0] >> 8u) & 0xffu) == 0x93u;
    const auto source = address(packet[2], packet[3]);
    std::uint64_t value = 0;
    // Named for the [hooksync] attribution (the read goes through the flush hook).
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Wait);
    GuestMemory::Read(source, std::as_writable_bytes(std::span(&value, 1)).first(wide ? 8 : 4), wide ? 8 : 4);
    return waitCompares(packet, wide, value);
}

bool WaitSatisfiedUnchecked(std::span<const std::uint32_t> packet) {
    const bool wide = ((packet[0] >> 8u) & 0xffu) == 0x93u;
    const auto source = address(packet[2], packet[3]);
    const std::uint64_t value = wide ? *reinterpret_cast<const volatile std::uint64_t*>(source) : *reinterpret_cast<const volatile std::uint32_t*>(source);
    return waitCompares(packet, wide, value);
}

bool WaitComparesValue(std::span<const std::uint32_t> packet, std::uint64_t value) {
    const bool wide = ((packet[0] >> 8u) & 0xffu) == 0x93u;
    return waitCompares(packet, wide, value);
}

std::size_t WaitAwaitedBytes(std::span<const std::uint32_t> packet) {
    const bool wide = ((packet[0] >> 8u) & 0xffu) == 0x93u;
    return wide && (packet.size() < 8 || packet[7] != 0) ? 8 : 4;
}

std::size_t ConditionalWords(std::span<const std::uint32_t> packet) {
    require(packet.size() == 5 && ((packet[0] >> 8u) & 0xffu) == 0x22u, "expected COND_EXEC packet");
    return packet[4] & ConditionalWordsMask;
}

bool PredicationPasses(const QueueState& queue) {
    const auto& predication = queue.predication;
    if (predication.operation == 0) return true;
    const std::size_t bytes = predication.operation == 3 ? 8 : 4;
    std::uint64_t value = 0;
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Wait);
    GuestMemory::Read(predication.address, std::as_writable_bytes(std::span(&value, 1)).first(bytes), bytes);
    return (value != 0) == predication.executeWhenSet;
}

std::uint32_t ReadCondition(std::span<const std::uint32_t> packet) {
    require(packet.size() == 5 && ((packet[0] >> 8u) & 0xffu) == 0x22u, "expected COND_EXEC packet");
    std::uint32_t value = 0;
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Wait);
    GuestMemory::Read(address(packet[1], packet[2]), std::as_writable_bytes(std::span(&value, 1)), 4);
    return value;
}

std::optional<LabelWrite> DecodeLabelWrite(std::span<const std::uint32_t> packet) {
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    if (opcode == 0x49 && packet.size() >= 7) {
        const auto dataSelect = packet[2] >> 29u;
        const auto destination = address(packet[3], packet[4]);
        if (dataSelect == 0 || dataSelect > 3) return std::nullopt;
        if (destination == 0) return std::nullopt;
        std::uint64_t value = address(packet[5], packet[6]);
        if (dataSelect == 3) value = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 10);
        LabelWrite label{destination, {}};
        label.inlineSize = dataSelect == 1 ? 4 : 8;
        std::memcpy(label.inlineBytes.data(), &value, label.inlineSize);
        return label;
    }
    if (opcode == 0x37 && packet.size() > 4) {
        const auto destination = address(packet[2], packet[3]);
        if (destination == 0) return std::nullopt;
        // WR_ONE_ADDR stores every value at the same address: the last one remains.
        const auto words = (packet[1] & 0x10000u) != 0 ? packet.last(1) : packet.subspan(4);
        return LabelWrite{destination, std::as_bytes(words)};
    }
    return std::nullopt;
}

std::optional<StoreWrite> ResolveStore(std::span<const std::uint32_t> packet, const QueueState& queue, std::size_t limit) {
    // The same decode as Execute's cases below (a packet Validate accepted): a store that is not
    // resolved here still runs there. The size and alignment tests precede any memory read: a store
    // the GPU path would reject anyway must not read (and sync for) its source here and again there.
    const auto fits = [limit](std::uint64_t destination, std::size_t bytes) { return bytes <= limit && destination % 4 == 0 && bytes % 4 == 0; };
    switch ((packet[0] >> 8u) & 0xffu) {
        case 0x40: {
            if (packet.size() < 6 || CopyDataToRegister(packet)) return std::nullopt;
            const std::size_t bytes = CopyDataBytes(packet);
            const auto destination = address(packet[4], packet[5]);
            if (!fits(destination, bytes)) return std::nullopt;
            return StoreWrite{destination, {}, copyDataSource(packet, bytes)};
        }
        case 0x50: {
            if (packet.size() < 7 || dmaDestination(packet) == DmaSelectGds) return std::nullopt;
            if (dmaDestination(packet) == DmaDestinationNowhere) return StoreWrite{address(packet[2], packet[3]), {}, {}};
            const std::size_t bytes = DmaBytes(packet);
            const auto destination = address(packet[4], packet[5]);
            if (!fits(destination, bytes)) return std::nullopt;
            return StoreWrite{destination, {}, dmaSourceBytes(packet)};
        }
        case 0x83: {
            if (packet.size() != 5) return std::nullopt;
            const auto dump = DecodeConstantRamDump(packet);
            if (dump.offset / 4 > QueueState::ConstantRamWords || dump.words > QueueState::ConstantRamWords - dump.offset / 4) return std::nullopt;
            const auto words = queue.ConstantRam().subspan(dump.offset / 4, dump.words);
            if (words.size_bytes() > limit) return std::nullopt;
            // A view of the queue's constant RAM: valid until the next CONST_RAM write on this queue,
            // which is a later packet of the same worker.
            return StoreWrite{dump.destination, std::as_bytes(words), {}};
        }
        default: return std::nullopt;
    }
}

std::uint32_t DmaSource(std::span<const std::uint32_t> packet) {
    return dmaSource(packet);
}

std::uint32_t DmaDestination(std::span<const std::uint32_t> packet) {
    return dmaDestination(packet);
}

WaitFields DecodeWait(std::span<const std::uint32_t> packet) {
    const auto opcode = packet.empty() ? 0u : (packet[0] >> 8u) & 0xffu;
    require((opcode == 0x3cu && packet.size() == 7) || (opcode == 0x93u && packet.size() == 9), "expected WAIT_REG_MEM or WAIT_REG_MEM_64 packet");
    const bool wide = opcode == 0x93u;
    return {packet[1] & 7u, address(packet[2], packet[3]), wide ? address(packet[4], packet[5]) : packet[4], wide ? address(packet[6], packet[7]) : packet[5], wide ? packet[8] : packet[6], WaitAwaitedBytes(packet)};
}

ConditionalWrite DecodeConditionalWrite(std::span<const std::uint32_t> packet) {
    require(packet.size() == 9 && ((packet[0] >> 8u) & 0xffu) == 0x45u, "expected COND_WRITE packet");
    return {address(packet[2], packet[3]), address(packet[6], packet[7]), packet[8]};
}

ConstantRamDump DecodeConstantRamDump(std::span<const std::uint32_t> packet) {
    require(packet.size() == 5 && ((packet[0] >> 8u) & 0xffu) == 0x83u, "expected DUMP_CONST_RAM packet");
    return {packet[1], packet[2], address(packet[3], packet[4])};
}

std::vector<PacketStore> DecodeStores(std::span<const std::uint32_t> packet) {
    require(!packet.empty(), "truncated PM4 header");
    const auto known = [](std::uint64_t destination, std::span<const std::byte> bytes) {
        return PacketStore{destination, bytes.size(), PacketStore::Value::Bytes, {bytes.begin(), bytes.end()}, false};
    };
    const auto pattern = [](std::uint64_t destination, std::uint64_t bytes, std::uint32_t value) {
        const auto repeated = std::as_bytes(std::span(&value, 1));
        return PacketStore{destination, bytes, PacketStore::Value::Pattern, {repeated.begin(), repeated.end()}, false};
    };
    const auto runTime = [](std::uint64_t destination, std::uint64_t bytes) { return PacketStore{destination, bytes, PacketStore::Value::RunTime, {}, false}; };
    if (FillerPacket(packet[0])) return {};
    switch ((packet[0] >> 8u) & 0xffu) {
        case 0x49: {
            const auto label = DecodeLabelWrite(packet);
            if (!label.has_value()) return {};
            if ((packet[2] >> 29u) == 3) return {runTime(label->address, label->Bytes().size())};
            return {known(label->address, label->Bytes())};
        }
        case 0x37: {
            const auto label = DecodeLabelWrite(packet);
            if (!label.has_value()) return {};
            return {known(label->address, label->Bytes())};
        }
        case 0x40: {
            require(packet.size() == 6, "invalid COPY_DATA size");
            if (CopyDataToRegister(packet)) return {};
            const auto destination = address(packet[4], packet[5]);
            if (CopyDataImmediate(CopyDataSource(packet))) return {pattern(destination, CopyDataBytes(packet), packet[2])};
            return {runTime(destination, CopyDataBytes(packet))};
        }
        case 0x50: {
            require(packet.size() == 7, "invalid DMA_DATA size");
            const auto bytes = DmaBytes(packet);
            if (bytes == 0 || dmaDestination(packet) == DmaDestinationNowhere || dmaDestination(packet) == DmaSelectGds) return {};
            const auto destination = address(packet[4], packet[5]);
            if (dmaSource(packet) == DmaSourceData) return {pattern(destination, bytes, packet[2])};
            return {runTime(destination, bytes)};
        }
        case 0x1e: {
            const auto fields = DecodeAtomicMem(packet);
            return {runTime(fields.address, fields.wide ? 8 : 4)};
        }
        case 0x39: {
            const auto fields = DecodeMemSemaphore(packet);
            return {runTime(fields.address, 8)};
        }
        case 0x45: {
            const auto write = DecodeConditionalWrite(packet);
            auto store = known(write.destination, std::as_bytes(std::span(&write.value, 1)));
            store.conditional = true;
            return {store};
        }
        case 0x8e: {
            const auto request = Metal::DecodeLodStatsPacket(packet);
            if (request.bytes == 0) return {};
            return {runTime(request.address, request.bytes)};
        }
        case 0x83: {
            const auto dump = DecodeConstantRamDump(packet);
            if (dump.words == 0) return {};
            return {runTime(dump.destination, static_cast<std::uint64_t>(dump.words) * 4)};
        }
        case 0x46: {
            if (!SampleDump(packet)) return {};
            require(packet.size() == 4, "invalid EVENT_WRITE sample dump size");
            std::vector<PacketStore> stores;
            for (std::uint64_t block = 0; block < SampleDumpBlocks; ++block) stores.push_back(runTime(SampleDumpAddress(packet) + block * SampleDumpStride, SampleDumpBlockBytes));
            return stores;
        }
        default: return {};
    }
}

std::optional<MemoryCopy> DecodeMemoryCopy(std::span<const std::uint32_t> packet) {
    if (packet.size() != 7 || ((packet[0] >> 8u) & 0xffu) != 0x50) return std::nullopt;
    if (!memorySelector(dmaSource(packet)) || !memorySelector(dmaDestination(packet))) return std::nullopt;
    const std::size_t bytes = DmaBytes(packet);
    const auto source = address(packet[2], packet[3]);
    const auto destination = address(packet[4], packet[5]);
    if (bytes == 0 || (source < destination + bytes && destination < source + bytes)) return std::nullopt;
    return MemoryCopy{source, destination, bytes};
}

bool UsesGpuCacheBarrier(std::span<const std::uint32_t> packet) {
    require(!packet.empty() && ((packet[0] >> 8u) & 0xffu) == 0x58, "cache barrier requires ACQUIRE_MEM");
    Validate(packet, 0);
    return packet.size() == 8 && (packet[7] & 0xfc00u) == 0;
}

bool AccessesMemory(std::uint32_t header) {
    switch ((header >> 8u) & 0xffu) {
        case 0x1e: case 0x39: case 0x22: case 0x27: case 0x3c: case 0x93: case 0x49: case 0x16: case 0x2d: case 0x35: case 0x24: case 0x25: case 0x2c: case 0x38: case 0x37: case 0x40: case 0x45: case 0x50: case 0x63: case 0x64: case 0x83: case 0x8e: case 0x91: case 0x9f: return true;
        default: return false;
    }
}

std::uint64_t DispatchArgumentAddress(std::span<const std::uint32_t> packet, const QueueState& queue) {
    if (packet.size() == 4) return address(packet[1], packet[2]);
    require(queue.dispatchIndirectBase != 0, "indirect dispatch base has not been set");
    require(packet[1] <= std::numeric_limits<std::uint64_t>::max() - queue.dispatchIndirectBase, "indirect dispatch address overflow");
    return queue.dispatchIndirectBase + packet[1];
}

std::array<std::uint32_t, 3> PartialGroupThreads(const std::array<std::uint32_t, 3>& groups, const std::array<std::uint32_t, 3>& numThreads) {
    std::array<std::uint32_t, 3> threads{};
    bool partial = false;
    bool empty = false;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto full = numThreads[axis] & 0xffffu;
        const auto last = numThreads[axis] >> 16u;
        require(last != 0 && last <= full, "COMPUTE_NUM_THREAD partial group size is zero or exceeds the full group");
        partial |= last != full;
        if (groups[axis] == 0) {
            empty = true;
            continue;
        }
        const auto total = static_cast<std::uint64_t>(groups[axis] - 1) * full + last;
        require(total <= std::numeric_limits<std::uint32_t>::max(), "partial thread group dispatch size exceeds 32 bits");
        threads[axis] = static_cast<std::uint32_t>(total);
    }
    return partial && !empty ? threads : std::array<std::uint32_t, 3>{};
}

std::array<std::uint32_t, 5> ReadDispatchArguments(std::uint64_t arguments, std::uint32_t initiator) {
    std::array<std::uint32_t, 5> result{0xc0031500u, 0, 0, 0, initiator};
    // Named for the [hooksync] attribution (the read goes through the flush hook).
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::IndirectArguments);
    GuestMemory::Read(arguments, std::as_writable_bytes(std::span(result).subspan(1, 3)), 4);
    return result;
}

std::array<std::uint32_t, 5> ResolveDispatch(std::span<const std::uint32_t> packet, const QueueState& queue) {
    return ReadDispatchArguments(DispatchArgumentAddress(packet, queue), packet.back());
}

namespace {

// The index buffer state an indexed draw binds: the index size for the journaled INDEX_TYPE and the
// checks every indexed draw makes on INDEX_BASE.
std::uint32_t indexSizeOf(const QueueState& queue) {
    require(queue.indexType <= 2, "unsupported index type");
    const std::uint32_t indexSize = queue.indexType == 0 ? 2 : queue.indexType == 1 ? 4 : 1;
    require(queue.indexBase != 0 && queue.indexBase % indexSize == 0, "null or misaligned index base");
    return indexSize;
}

DrawParameters resolveIndirectDraw(std::span<const std::uint32_t> packet, const QueueState& queue) {
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    const bool indexed = opcode == 0x25 || opcode == 0x38;
    const bool multi = opcode == 0x2c || opcode == 0x38;
    require(queue.drawIndirectBase != 0, "indirect draw base has not been set");
    require(packet[1] <= std::numeric_limits<std::uint64_t>::max() - queue.drawIndirectBase, "indirect draw address overflow");
    DrawParameters::IndirectDraw indirect{};
    indirect.arguments = queue.drawIndirectBase + packet[1];
    indirect.opcode = opcode;
    indirect.recordBytes = indexed ? 20 : 16;
    indirect.stride = multi ? packet[8] : indirect.recordBytes;
    indirect.count = multi ? packet[5] : 1;
    indirect.countIndirect = multi && (packet[4] & (1u << 30u)) != 0;
    indirect.countAddress = multi ? address(packet[6], packet[7]) : 0;
    const auto location = [](std::uint32_t value) { return value == 0 ? 0x280u : value; };
    indirect.baseVertexLocation = location(packet[2]);
    indirect.startInstanceLocation = location(packet[3]);
    indirect.drawIndexLocation = multi ? location(packet[4] & 0xffffu) : 0x280u;
    indirect.drawIndexEnabled = multi && (packet[4] >> 31u) != 0;
    indirect.indxOffset = 0;
    require(indirect.count <= (std::numeric_limits<std::uint64_t>::max() - indirect.arguments - indirect.recordBytes) / indirect.stride, "indirect draw record range overflow");
    // The counts are unknown here (the CP takes them from the record; NUM_INSTANCES is ignored).
    DrawParameters draw{0, 0, 0, 0, packet.back() & 0x20u, indexed, 0, 0, std::nullopt};
    if (!indexed) {
        const auto offset = queue.userConfig.find(0x24a);
        require(offset != queue.userConfig.end(), "missing GE_INDX_OFFSET register");
        draw.firstVertex = offset->second;
        indirect.indxOffset = offset->second;
    } else {
        // The CP clamps firstIndex + indexCount to INDEX_BUFFER_SIZE: the declared range is the
        // hardware's view of the index buffer, so that is what gets bound.
        const auto indexSize = indexSizeOf(queue);
        require(queue.indexBufferSize != 0, "INDEX_BUFFER_SIZE has not been set");
        const auto bytes = static_cast<std::uint64_t>(queue.indexBufferSize) * indexSize;
        require(bytes <= std::numeric_limits<std::size_t>::max() && bytes <= std::numeric_limits<std::uint64_t>::max() - queue.indexBase, "index range size overflow");
        GuestMemory::CheckRange(reinterpret_cast<const void*>(queue.indexBase), static_cast<std::size_t>(bytes), indexSize);
        draw.indexAddress = queue.indexBase;
        draw.indexCount = queue.indexBufferSize;
        draw.indexSize = indexSize;
    }
    draw.indirect = indirect;
    return draw;
}

}

DrawArguments ReadDrawArguments(const DrawParameters::IndirectDraw& indirect, std::uint32_t record) {
    require(record < indirect.count, "indirect draw record index exceeds the packet's count");
    std::array<std::uint32_t, 5> words{};
    // Named for the [hooksync] attribution (the read goes through the flush hook).
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::IndirectArguments);
    GuestMemory::Read(indirect.arguments + static_cast<std::uint64_t>(record) * indirect.stride, std::as_writable_bytes(std::span(words)).first(indirect.recordBytes), 4);
    if (indirect.recordBytes == 20) return {words[0], words[1], words[2], words[3], words[4]};
    return {words[0], words[1], words[2], 0, words[3]};
}

std::uint32_t ReadDrawCount(const DrawParameters::IndirectDraw& indirect) {
    require(indirect.countIndirect && indirect.countAddress != 0, "indirect draw has no count address");
    std::uint32_t count = 0;
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::IndirectArguments);
    GuestMemory::Read(indirect.countAddress, std::as_writable_bytes(std::span(&count, 1)), 4);
    return count;
}

DrawParameters ResolveDraw(std::span<const std::uint32_t> packet, const QueueState& queue) {
    Validate(packet, 0);
    if (IndirectDrawOpcode((packet[0] >> 8u) & 0xffu)) return resolveIndirectDraw(packet, queue);
    if (((packet[0] >> 8u) & 0xffu) == 0x2d) {
        const auto offset = queue.userConfig.find(0x24a);
        require(offset != queue.userConfig.end(), "missing GE_INDX_OFFSET register");
        const auto firstVertex = offset->second;
        require(packet[1] == 0 || firstVertex <= std::numeric_limits<std::uint32_t>::max() - (packet[1] - 1u), "auto draw vertex range overflow");
        return {0, packet[1], 0, queue.instanceCount, packet[2] & 0x20u, false, firstVertex, 0, std::nullopt};
    }
    const bool explicitAddress = ((packet[0] >> 8u) & 0xffu) == 0x27;
    require(explicitAddress || ((packet[0] >> 8u) & 0xffu) == 0x35, "expected indexed draw packet");
    require(queue.indexType <= 2, "unsupported index type");
    const std::uint32_t indexSize = queue.indexType == 0 ? 2 : queue.indexType == 1 ? 4 : 1;
    const auto base = explicitAddress ? address(packet[2], packet[3]) : queue.indexBase;
    const auto count = explicitAddress ? packet[4] : packet[3];
    require(base != 0 && base % indexSize == 0, "null or misaligned index base");
    const auto offset = explicitAddress ? 0 : static_cast<std::uint64_t>(packet[2]) * indexSize;
    require(offset <= std::numeric_limits<std::uint64_t>::max() - base, "index address overflow");
    const auto address = base + offset;
    const auto bytes = static_cast<std::uint64_t>(count) * indexSize;
    require(bytes <= std::numeric_limits<std::size_t>::max(), "index range size overflow");
    GuestMemory::CheckRange(reinterpret_cast<const void*>(address), static_cast<std::size_t>(bytes), indexSize);
    APS5_LOG_OUT_DEBUG("ResolveDraw context targetMask=0x%x shaderMask=0x%x indexCount=%u indexType=%u instances=%u", queue.context.contains(0x8e) ? queue.context.at(0x8e) : 0u, queue.context.contains(0x8f) ? queue.context.at(0x8f) : 0u, count, queue.indexType, queue.instanceCount);
    const auto indexOffset = queue.userConfig.find(0x24a);
    require(indexOffset != queue.userConfig.end(), "missing GE_INDX_OFFSET register");
    return {address, count, indexSize, queue.instanceCount, packet.back(), true, indexOffset->second, 0, std::nullopt};
}

std::vector<std::uint32_t> ReadIndirectRegisters(std::span<const std::uint32_t> packet) {
    require(packet.size() == 5 && IndirectRegisterOpcode((packet[0] >> 8u) & 0xffu), "expected indirect register packet");
    // Named for the [hooksync] attribution (the read goes through the flush hook).
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Registers);
    if (packet[3] != 0x80000000u) {
        std::vector<std::uint32_t> values(packet[4]);
        GuestMemory::Read(address(packet[1], packet[2]), std::as_writable_bytes(std::span(values)), 4);
        std::vector<std::uint32_t> pairs;
        pairs.reserve(values.size() * 2);
        for (std::size_t i = 0; i < values.size(); ++i) {
            pairs.push_back(packet[3] + static_cast<std::uint32_t>(i));
            pairs.push_back(values[i]);
        }
        return pairs;
    }
    std::vector<std::uint32_t> pairs(static_cast<std::size_t>(packet[4]) * 2);
    GuestMemory::Read(address(packet[1], packet[2]), std::as_writable_bytes(std::span(pairs)), 4);
    return pairs;
}

void ExecuteIndirectRegisters(std::span<const std::uint32_t> packet, std::span<const std::uint32_t> pairs, QueueState& queue) {
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    require(packet.size() == 5 && IndirectRegisterOpcode(opcode), "expected indirect register packet");
    require(pairs.size() == static_cast<std::size_t>(packet[4]) * 2, "indirect register list does not match its packet");
    for (std::size_t i = 0; i < pairs.size(); i += 2) registerOffset(pairs[i]);
    for (std::size_t i = 0; i < pairs.size(); i += 2) writeRegister(queue, opcode, registerOffset(pairs[i]), pairs[i + 1]);
    if (queue.savedContext.has_value() && TraceContextState()) {
        std::fprintf(stderr, "[context]   indirect 0x%x:", opcode);
        for (std::size_t i = 0; i < pairs.size(); i += 2) std::fprintf(stderr, " %x", registerOffset(pairs[i]));
        std::fprintf(stderr, "\n");
    }
}

namespace {

constexpr std::uint64_t IndexAttributesBytes = 16;

struct IndexAttributes {
    std::uint64_t address;
    std::array<std::uint32_t, 4> words;
};

IndexAttributes readIndexAttributes(std::span<const std::uint32_t> packet) {
    require(packet.size() == 4 && ((packet[0] >> 8u) & 0xffu) == 0x91, "expected INDEX_ATTRIBUTES_INDIRECT packet");
    require((packet[1] & 0xfu) == 0, "INDEX_ATTRIBUTES_INDIRECT indirect mode or reserved base bits are not implemented");
    const auto base = address(packet[1], packet[2]);
    const auto offset = static_cast<std::uint64_t>(packet[3] & 0xffffu) * IndexAttributesBytes;
    require(offset <= std::numeric_limits<std::uint64_t>::max() - base, "INDEX_ATTRIBUTES_INDIRECT record address overflow");
    IndexAttributes attributes{base + offset, {}};
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::IndirectArguments);
    GuestMemory::Read(attributes.address, std::as_writable_bytes(std::span(attributes.words)), IndexAttributesBytes);
    return attributes;
}

void executeIndexAttributes(const IndexAttributes& attributes, QueueState& queue) {
    if (attributes.words[3] > 3) {
        char what[160];
        std::snprintf(what, sizeof(what), "INDEX_ATTRIBUTES_INDIRECT record at 0x%llx has index type 0x%x (index-type modifiers are not implemented)", static_cast<unsigned long long>(attributes.address), attributes.words[3]);
        throw std::runtime_error(what);
    }
    queue.indexBase = address(attributes.words[0], attributes.words[1]);
    queue.indexBufferSize = attributes.words[2];
    queue.indexType = attributes.words[3];
}

}

// --- GX-CP-PM4 additions (see Pm4.hpp) ------------------------------------------------------------------

namespace {

bool compare64(std::uint32_t function, std::uint64_t value, std::uint64_t mask, std::uint64_t reference) {
    const auto masked = value & mask;
    switch (function) {
        case 0: return true;
        case 1: return masked < reference;
        case 2: return masked <= reference;
        case 3: return masked == reference;
        case 4: return masked != reference;
        case 5: return masked >= reference;
        case 6: return masked > reference;
        default: throw std::runtime_error("invalid compare function");
    }
}

// A read-modify-write of `bytes` (4 or 8) at host address `pointer` that other agents (guest CPU threads, other
// queue workers) may update concurrently: compare-exchange until `update(old)` lands. Returns the old value.
template <typename TUpdate>
std::uint64_t atomicUpdate(std::uint64_t pointer, std::size_t bytes, TUpdate&& update) {
    if (bytes == 8) {
        auto* word = reinterpret_cast<std::uint64_t*>(pointer);
        auto old = __atomic_load_n(word, __ATOMIC_SEQ_CST);
        while (!__atomic_compare_exchange_n(word, &old, update(old), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
        return old;
    }
    auto* word = reinterpret_cast<std::uint32_t*>(pointer);
    auto old = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    while (!__atomic_compare_exchange_n(word, &old, static_cast<std::uint32_t>(update(old)), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    return old;
}

// Guest memory a CP atomic updates: checked writable, synchronized with the recorded GPU work that writes it
// (the checked read waits for it), then updated in place and reported to the write tracker.
void syncForAtomic(std::uint64_t target, std::size_t bytes) {
    GuestMemory::CheckRange(reinterpret_cast<void*>(target), bytes, bytes, true);
    std::uint64_t scratch = 0;
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Wait);
    GuestMemory::Read(target, std::as_writable_bytes(std::span(&scratch, 1)).first(bytes), bytes);
}

template <typename T>
T signedMin(T a, T b) {
    using S = std::make_signed_t<T>;
    return static_cast<S>(a) < static_cast<S>(b) ? a : b;
}

template <typename T>
T signedMax(T a, T b) {
    using S = std::make_signed_t<T>;
    return static_cast<S>(a) > static_cast<S>(b) ? a : b;
}

template <typename T>
T tcAtomic(std::uint32_t operation, T init, T source, T compare) {
    switch (operation) {
        case 0x07: return source;                                    // SWAP
        case 0x08: return init == compare ? source : init;           // CMPSWAP (src = new value, cmp = compare)
        case 0x0f: return static_cast<T>(init + source);             // ADD
        case 0x10: return static_cast<T>(init - source);             // SUB
        case 0x11: return signedMin(init, source);                   // SMIN
        case 0x12: return init < source ? init : source;             // UMIN
        case 0x13: return signedMax(init, source);                   // SMAX
        case 0x14: return init > source ? init : source;             // UMAX
        case 0x15: return init & source;                             // AND
        case 0x16: return init | source;                             // OR
        case 0x17: return init ^ source;                             // XOR
        case 0x18: return init >= source ? T{0} : static_cast<T>(init + 1);                    // INC (wrap at src)
        case 0x19: return (init == 0 || init > source) ? source : static_cast<T>(init - 1);  // DEC
        default: break;
    }
    char what[120];
    std::snprintf(what, sizeof(what), "ATOMIC_MEM TC_OP 0x%02x is not an integer atomic (float, read/write or cache operation): not implemented", operation);
    throw std::runtime_error(what);
}

template <typename T>
T dsAtomic(std::uint32_t operation, T init, T data0, T data1) {
    switch (operation) {
        case 0: return static_cast<T>(init + data0);                                              // DS_ADD
        case 1: return static_cast<T>(init - data0);                                              // DS_SUB
        case 2: return static_cast<T>(data0 - init);                                              // DS_RSUB
        case 3: return init >= data0 ? T{0} : static_cast<T>(init + 1);                           // DS_INC
        case 4: return (init == 0 || init > data0) ? data0 : static_cast<T>(init - 1);            // DS_DEC
        case 5: return signedMin(init, data0);                                                    // DS_MIN_I
        case 6: return signedMax(init, data0);                                                    // DS_MAX_I
        case 7: return init < data0 ? init : data0;                                               // DS_MIN_U
        case 8: return init > data0 ? init : data0;                                               // DS_MAX_U
        case 9: return init & data0;                                                              // DS_AND
        case 10: return init | data0;                                                             // DS_OR
        case 11: return init ^ data0;                                                             // DS_XOR
        case 12: return (init & ~data0) | data1;                                                  // DS_MSKOR
        case 13: return data0;                                                                    // DS_WRITE (non-RTN) / DS_WRXCHG (RTN)
        case 16: return init == data0 ? data1 : init;                                             // DS_CMPST (DATA0 = compare, DATA1 = source)
        default: break;
    }
    char what[120];
    std::snprintf(what, sizeof(what), "ATOMIC_GDS operation 0x%02x is not a single-address integer GDS atomic: not implemented", operation);
    throw std::runtime_error(what);
}

void executeAtomicMem(std::span<const std::uint32_t> packet, QueueState& queue) {
    const auto f = DecodeAtomicMem(packet);
    const std::size_t bytes = f.wide ? 8 : 4;
    syncForAtomic(f.address, bytes);
    const auto start = std::chrono::steady_clock::now();
    bool warned = false;
    std::uint64_t old = 0;
    for (;;) {
        old = atomicUpdate(f.address, bytes, [&](std::uint64_t init) { return ApplyTcAtomic(f.atomic, init, f.source, f.compare); });
        // LOOP_UNTIL_COMPARE_SATISFIED: the compare-swap is retried until it stored (old value == compare).
        const auto mask = f.wide ? ~0ull : 0xffffffffull;
        if (f.command != 1 || (old & mask) == (f.compare & mask)) break;
        PreciseSleepUs(std::max<std::uint32_t>(f.loopInterval / 16u, 1u));
        if (!warned && std::chrono::steady_clock::now() - start > std::chrono::seconds(5)) {
            warned = true;
            std::fprintf(stderr, "[gpu] ATOMIC_MEM compare-swap loop at 0x%llx still waiting after 5s\n", static_cast<unsigned long long>(f.address));
        }
    }
    GuestMemory::MarkWritten(f.address, bytes);
    if (f.returns) {
        queue.atomicReturn = {old, 0};
        queue.atomicReturnValid = true;
    }
}

void executeAtomicGds(std::span<const std::uint32_t> packet, QueueState& queue) {
    const auto f = DecodeAtomicGds(packet);
    const std::size_t bytes = DsAtomicWide(f.op) ? 8 : 4;
    const auto target = GdsAddress() + f.base + f.destination + f.offset;
    const bool compareStore = (f.op & 0x1fu) == 16u;
    std::uint64_t old = 0;
    for (;;) {
        old = atomicUpdate(target, bytes, [&](std::uint64_t init) { return ApplyDsAtomic(f.op, init, f.source0, f.source1); });
        const auto mask = bytes == 8 ? ~0ull : 0xffffffffull;
        if (!f.repeatUntilPass || !compareStore || (old & mask) == (f.source0 & mask)) break;
        PreciseSleepUs(1);
    }
    if (f.read) {
        queue.atomicReturn = {old, 0};
        queue.atomicReturnValid = true;
    }
}

void executeMemSemaphore(std::span<const std::uint32_t> packet) {
    const auto f = DecodeMemSemaphore(packet);
    if (!f.wait) {
        syncForAtomic(f.address, 8);
        atomicUpdate(f.address, 8, [&](std::uint64_t value) { return f.writeOne ? 1ull : value + 1u; });
        GuestMemory::MarkWritten(f.address, 8);
        return;
    }
    // Signalled by the CPU or another queue: poll it like the CP would (as WAIT_REG_MEM).
    const auto start = std::chrono::steady_clock::now();
    bool warned = false;
    while (!TryMemSemaphoreWait(packet)) {
        PreciseSleepUs(50);
        if (!warned && std::chrono::steady_clock::now() - start > std::chrono::seconds(5)) {
            warned = true;
            std::fprintf(stderr, "[gpu] MEM_SEMAPHORE wait at 0x%llx still waiting after 5s\n", static_cast<unsigned long long>(f.address));
        }
    }
}

}

AtomicMemFields DecodeAtomicMem(std::span<const std::uint32_t> packet) {
    require(packet.size() == 9 && ((packet[0] >> 8u) & 0xffu) == 0x1eu, "expected ATOMIC_MEM packet");
    const auto atomic = packet[1] & 0x7fu;
    return {atomic, (packet[1] >> 8u) & 0xfu, address(packet[2], packet[3]), address(packet[4], packet[5]), address(packet[6], packet[7]), packet[8] & 0x1fffu, (atomic & 0x20u) != 0, (atomic & 0x40u) == 0};
}

std::uint64_t ApplyTcAtomic(std::uint32_t atomic, std::uint64_t init, std::uint64_t source, std::uint64_t compare) {
    require(atomic <= 0x7fu, "TC_OP code exceeds 7 bits");
    const auto operation = atomic & 0x1fu;
    if ((atomic & 0x20u) != 0) return tcAtomic<std::uint64_t>(operation, init, source, compare);
    return tcAtomic<std::uint32_t>(operation, static_cast<std::uint32_t>(init), static_cast<std::uint32_t>(source), static_cast<std::uint32_t>(compare));
}

AtomicGdsFields DecodeAtomicGds(std::span<const std::uint32_t> packet) {
    require(packet.size() == 11 && ((packet[0] >> 8u) & 0xffu) == 0x1du, "expected ATOMIC_GDS packet");
    AtomicGdsFields f{};
    f.op = packet[1] & 0xffu;
    f.repeatUntilPass = ((packet[1] >> 16u) & 1u) != 0;
    f.read = ((packet[1] >> 18u) & 1u) != 0;
    f.readControl = (packet[1] >> 19u) & 3u;
    f.base = packet[3] & 0xffffu;
    f.size = packet[4] & 0xffffu;
    f.offset = (packet[5] & 0xffu) | (((packet[5] >> 16u) & 0xffu) << 8u);
    f.destination = packet[6];
    f.source0 = address(packet[7], packet[8]);
    f.source1 = address(packet[9], packet[10]);
    return f;
}

bool DsAtomicWide(std::uint32_t op) {
    return op >= 64u && op < 128u;
}

std::uint64_t ApplyDsAtomic(std::uint32_t op, std::uint64_t init, std::uint64_t data0, std::uint64_t data1) {
    require(op < 128u, "GDS operation outside the DS atomic range");
    // 0..31 DS_*_32, 32..63 DS_*_RTN_32, 64..95 DS_*_64, 96..127 DS_*_RTN_64 (same operation in the low five bits).
    const auto operation = op & 0x1fu;
    if (DsAtomicWide(op)) return dsAtomic<std::uint64_t>(operation, init, data0, data1);
    return dsAtomic<std::uint32_t>(operation, static_cast<std::uint32_t>(init), static_cast<std::uint32_t>(data0), static_cast<std::uint32_t>(data1));
}

MemSemaphoreFields DecodeMemSemaphore(std::span<const std::uint32_t> packet) {
    require(packet.size() == 4 && ((packet[0] >> 8u) & 0xffu) == 0x39u, "expected MEM_SEMAPHORE packet");
    return {address(packet[1], packet[2]), (packet[3] >> 29u) == 7u, ((packet[3] >> 20u) & 1u) != 0};
}

bool TryMemSemaphoreWait(std::span<const std::uint32_t> packet) {
    const auto f = DecodeMemSemaphore(packet);
    require(f.wait, "MEM_SEMAPHORE is a signal, not a wait");
    syncForAtomic(f.address, 8);
    auto* word = reinterpret_cast<std::uint64_t*>(f.address);
    auto value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    while (value != 0) {
        if (__atomic_compare_exchange_n(word, &value, value - 1u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            GuestMemory::MarkWritten(f.address, 8);
            return true;
        }
    }
    return false;
}

bool BranchTaken(std::span<const std::uint32_t> packet) {
    require(packet.size() == 14 && ((packet[0] >> 8u) & 0xffu) == 0x3fu, "expected COND_INDIRECT_BUFFER packet");
    const auto function = (packet[1] >> 8u) & 7u;
    if (function == 0) return true;
    std::uint64_t value = 0;
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Wait);
    GuestMemory::Read(address(packet[2], packet[3]), std::as_writable_bytes(std::span(&value, 1)), 8);
    return compare64(function, value, address(packet[4], packet[5]), address(packet[6], packet[7]));
}


void Execute(std::span<const std::uint32_t> packet, QueueState& queue) {
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    switch (opcode) {
        case 0x10:
            switch ((packet[0] >> 2u) & 0x3fu) {
                case 0: return;
                case 0x09: queue = std::move(*std::make_unique<QueueState>()); return;
                case 0x0b: queue.markers.emplace_back(reinterpret_cast<const char*>(packet.data() + 1)); return;
                case 0x0c:
                    if (!queue.markers.empty()) queue.markers.pop_back();
                    return;
                case 0x1a:
                    if (TraceContextState()) std::fprintf(stderr, "[context] op %u: %zu registers, saved %d, cb0 %x info %x mask %x\n", packet[1], queue.context.size(), queue.savedContext.has_value() ? 1 : 0, queue.context.contains(0x318) ? queue.context.at(0x318) : 0u, queue.context.contains(0x31c) ? queue.context.at(0x31c) : 0u, queue.context.contains(0x8e) ? queue.context.at(0x8e) : 0u);
                    APS5_LOG_OUT_DEBUG("CONTEXT_STATE operation=%u targetMaskBefore=0x%x shaderMaskBefore=0x%x", packet[1], queue.context.contains(0x8e) ? queue.context.at(0x8e) : 0u, queue.context.contains(0x8f) ? queue.context.at(0x8f) : 0u);
                    switch (packet[1]) {
                        case 0: queue.ClearContext(); break;
                        case 1: case 3:
                            require(!queue.savedContext.has_value(), "context state is already pushed");
                            queue.savedContext = queue.context;
                            if (packet[1] == 3) queue.ClearContext();
                            break;
                        case 2:
                            require(queue.savedContext.has_value(), "context state has not been pushed");
                            queue.context = std::move(*queue.savedContext);
                            queue.savedContext.reset();
                            break;
                    }
                    APS5_LOG_OUT_DEBUG("CONTEXT_STATE done operation=%u targetMaskAfter=0x%x shaderMaskAfter=0x%x", packet[1], queue.context.contains(0x8e) ? queue.context.at(0x8e) : 0u, queue.context.contains(0x8f) ? queue.context.at(0x8f) : 0u);
                    return;
                default: throw std::runtime_error("custom packet requires driver execution");
            }
        case 0x11:
            ((packet[0] & 2u) == 0 ? queue.drawIndirectBase : queue.dispatchIndirectBase) = address(packet[2], packet[3]);
            return;
        case 0x12:
            APS5_LOG_OUT_DEBUG("CLEAR_STATE targetMaskBefore=0x%x shaderMaskBefore=0x%x", queue.context.contains(0x8e) ? queue.context.at(0x8e) : 0u, queue.context.contains(0x8f) ? queue.context.at(0x8f) : 0u);
            queue.ClearContext(); return;
        case 0x13: queue.indexBufferSize = packet[1]; return;
        case 0x20: {
            const auto operation = (packet[1] >> 16u) & 7u;
            queue.predication = {operation == 0 ? 0 : address(packet[2], packet[3]), operation, (packet[1] & 0x100u) != 0};
            return;
        }
        case 0x3f: throw std::runtime_error("INDIRECT_BUFFER / COND_INDIRECT_BUFFER reached Execute: command buffers are flattened by CommandStream before execution");
        case 0x1e: executeAtomicMem(packet, queue); return;
        case 0x1d: executeAtomicGds(packet, queue); return;
        case 0x39: executeMemSemaphore(packet); return;
        case 0x26: queue.indexBase = address(packet[1], packet[2]); return;
        case 0x2a: queue.indexType = packet[1]; return;
        case 0x91: executeIndexAttributes(readIndexAttributes(packet), queue); return;
        case 0x2f: queue.instanceCount = packet[1]; return;
        case 0x63: case 0x64: case 0x9f:
            ExecuteIndirectRegisters(packet, ReadIndirectRegisters(packet), queue);
            return;
        case 0x59: break;
        case 0x3c: case 0x93: {
            // The waited-on value is written by the CPU or another queue; poll it like the CP would.
            const auto start = std::chrono::steady_clock::now();
            bool warned = false;
            while (!WaitSatisfied(packet)) {
                PreciseSleepUs(50);
                if (!warned && std::chrono::steady_clock::now() - start > std::chrono::seconds(5)) {
                    warned = true;
                    std::fprintf(stderr, "[gpu] WAIT_REG_MEM at 0x%llx still waiting after 5s (function %u ref 0x%x mask 0x%x)\n",
                                 static_cast<unsigned long long>(address(packet[2], packet[3])), packet[1] & 7u, packet[4], packet[5]);
                }
            }
            return;
        }
        case 0x49: {
            // Earlier work has drained by the time the driver reaches this packet, so the end-of-pipe
            // write can happen immediately.
            const auto dataSelect = packet[2] >> 29u;
            const auto destination = address(packet[3], packet[4]);
            if (dataSelect == 0 || destination == 0) return;
            std::uint64_t value = address(packet[5], packet[6]);
            if (dataSelect == 3) {
                value = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 10);
            }
            GuestMemory::Write(destination, std::as_bytes(std::span(&value, 1)).first(dataSelect == 1 ? 4 : 8), dataSelect == 1 ? 4 : 8);
            return;
        }
        case 0x68: case 0x69: case 0x76: case 0x79: case 0x7a: {
            if (IsTagMarker(packet)) return;
            const auto offset = registerOffset(packet[1]);
            for (std::size_t i = 2; i < packet.size(); ++i) writeRegister(queue, opcode, offset + static_cast<std::uint32_t>(i - 2), packet[i]);
            return;
        }
        case 0x81:
            std::copy(packet.begin() + 2, packet.end(), queue.WritableConstantRam().begin() + packet[1] / 4);
            return;
        case 0x83: {
            const auto dump = DecodeConstantRamDump(packet);
            GuestMemory::Write(dump.destination, std::as_bytes(queue.ConstantRam().subspan(dump.offset / 4, dump.words)), 4);
            return;
        }
        case 0x8e: {
            // GET_LOD_STATS (P-AGC-LODSTATS): the report of the device-wide mip statistics counters (core/MipStats:
            // counters bound by draws/dispatches since their last reset report mip 0 + their count, the rest "not
            // sampled"), stored where the packet asks; REPORT_AND_RESET / FORCE_RESET clear the counters after it.
            // Earlier draws marked their counters when they were recorded (MetalDevice BindShaderResources), so the
            // report covers every draw before the packet. A packet without a buffer only resets (when asked).
            const auto request = Metal::DecodeLodStatsPacket(packet);
            const bool reset = request.reportAndReset || request.forceReset;
            if (request.bytes == 0) {
                if (reset) Metal::MipStats().Reset();
                return;
            }
            const auto report = Metal::MipStats().Report(request.bytes, reset);
            GuestMemory::Write(request.address, report, 4);
            return;
        }
        case 0x45: {
            const auto write = DecodeConditionalWrite(packet);
            std::uint32_t value = 0;
            {
                const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Wait);
                GuestMemory::Read(write.compared, std::as_writable_bytes(std::span(&value, 1)), 4);
            }
            if (waitCompares(packet, false, value)) GuestMemory::Write(write.destination, std::as_bytes(std::span(&write.value, 1)), 4);
            return;
        }
        case 0x37: {
            const auto destination = address(packet[2], packet[3]);
            if ((packet[1] & 0x10000u) != 0) {
                for (const auto& value : packet.subspan(4)) GuestMemory::Write(destination, std::as_bytes(std::span(&value, 1)), 4);
            } else GuestMemory::Write(destination, std::as_bytes(packet.subspan(4)), 4);
            return;
        }
        case 0x40: {
            if (CopyDataToRegister(packet)) {
                std::array<std::uint32_t, 2> values{};
                const auto count = copyDataCount(packet);
                const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Registers);
                GuestMemory::Read(address(packet[2], packet[3]), std::as_writable_bytes(std::span(values).first(count)), 4);
                for (std::uint32_t i = 0; i < count; ++i) writeRegister(queue, 0x69, packet[4] - ContextRegisterBase + i, values[i]);
                return;
            }
            const auto destination = address(packet[4], packet[5]);
            const auto data = copyDataSource(packet, CopyDataBytes(packet));
            GuestMemory::CheckRange(reinterpret_cast<void*>(destination), data.size(), 1, true);
            GuestMemory::Write(destination, data);
            return;
        }
        case 0x28: return;
        case 0x50: {
            const std::size_t bytes = DmaBytes(packet);
            if (bytes == 0 || dmaDestination(packet) == DmaDestinationNowhere) return;
            auto data = dmaSourceBytes(packet);
            const auto destination = dmaDestination(packet) == DmaSelectGds ? GdsAddress() + packet[4] : address(packet[4], packet[5]);
            GuestMemory::CheckRange(reinterpret_cast<void*>(destination), bytes, 1, true);
            GuestMemory::Write(destination, data);
            return;
        }
        default: throw std::runtime_error("packet requires driver execution");
    }
}

}
