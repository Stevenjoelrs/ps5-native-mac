#include "Ampr.hpp"

#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr int kInvalidArgument = -22;
constexpr int kBusy = -16;
constexpr int kPermission = -1;
constexpr std::uint64_t kMaxCommandBufferSize = 64u * 1024u * 1024u;
constexpr std::uint64_t kPageSize = 0x4000;
constexpr std::uint64_t kMaxReadLength = 0x100000000ull;
constexpr std::uint64_t kMaxFileOffset = 0x10000000000ull;

struct State {
    bool gatherValid = false;
    std::uint32_t fileId = 0;
    std::uint64_t nextDestination = 0;
    std::uint64_t nextOffset = 0;
    bool mapActive = false;
};

std::mutex g_mutex;
std::unordered_map<std::uintptr_t, State> g_states;

std::uintptr_t address(void* p) { return reinterpret_cast<std::uintptr_t>(p); }

std::uintptr_t address(const volatile void* p) {
    return reinterpret_cast<std::uintptr_t>(p);
}

State& stateLocked(void* p) { return g_states[address(p)]; }

bool validObject(void* p) { return p != nullptr; }

bool validBacking(const Apr::CommandBufferObject& b) {
    return b.base != nullptr && b.size != 0 && b.size <= kMaxCommandBufferSize &&
           b.offset <= b.size;
}

bool append(void* object, const void* record, std::uint32_t bytes, bool count = true) {
    if (!validObject(object) || record == nullptr || bytes < sizeof(Apr::CommandHeader) ||
        (bytes & 3u) != 0) {
        return false;
    }
    auto& b = *static_cast<Apr::CommandBufferObject*>(object);
    if (!validBacking(b) || b.offset > b.size - bytes) return false;
    std::memcpy(b.base + b.offset, record, bytes);
    b.offset += bytes;
    if (count) ++b.numCommands;
    return true;
}

template <typename T>
bool appendCommand(void* object, T command) {
    static_assert(sizeof(T) % 4 == 0);
    return append(object, &command, static_cast<std::uint32_t>(sizeof(T)));
}

bool appendNop(void* object, std::uint32_t bytes) {
    if (bytes < sizeof(Apr::CommandHeader)) bytes = sizeof(Apr::CommandHeader);
    bytes = (bytes + 3u) & ~3u;
    std::vector<std::uint8_t> record(bytes, 0);
    const Apr::CommandHeader header{Apr::Opcode::Nop, bytes};
    std::memcpy(record.data(), &header, sizeof(header));
    return append(object, record.data(), bytes);
}

bool appendHeader(void* object, Apr::Opcode opcode) {
    return appendCommand(object, Apr::CommandHeader{opcode, sizeof(Apr::CommandHeader)});
}

bool validRead(std::uint64_t destination, std::uint64_t size, std::uint64_t fileOffset) {
    return destination != 0 && size != 0 && size <= kMaxReadLength &&
           destination <= 0x0000f00000000000ull &&
           0x0000f00000000000ull - destination >= size && fileOffset < kMaxFileOffset;
}

std::uint32_t readRecordSize(std::uint64_t fileOffset) {
    return static_cast<std::uint32_t>(sizeof(Apr::ReadFileCommand));
}

std::uint32_t gatherRecordSize(std::uint64_t) {
    return static_cast<std::uint32_t>(sizeof(Apr::ReadFileCommand));
}

bool appendRead(void* object, Apr::Opcode opcode, std::uint32_t fileId,
                std::uint64_t destination, std::uint64_t size, std::uint64_t fileOffset) {
    if (!validRead(destination, size, fileOffset)) return false;
    Apr::ReadFileCommand command{{opcode, readRecordSize(fileOffset)}, fileId, 0, destination,
                                  size, fileOffset};
    if (!appendCommand(object, command)) return false;
    auto& state = stateLocked(object);
    state.gatherValid = true;
    state.fileId = fileId;
    state.nextDestination = destination + size;
    state.nextOffset = fileOffset + size;
    return true;
}

bool appendWriteAddress(void* object, Apr::Opcode opcode, volatile std::uint64_t* addressPtr,
                        std::uint64_t value, std::uint32_t flags = 0) {
    if (!addressPtr || (address(addressPtr) & 7u) != 0) return false;
    if (opcode == Apr::Opcode::WriteAddress) {
        return appendCommand(object, Apr::WriteAddressCommand{{opcode, sizeof(Apr::WriteAddressCommand)},
                                                                address(addressPtr), value, flags, 0});
    }
    return appendCommand(object, Apr::WriteAddressFromCounterCommand{
        {opcode, sizeof(Apr::WriteAddressFromCounterCommand)}, address(addressPtr),
        static_cast<std::uint32_t>(value), 0});
}

bool appendWait(void* object, std::uint64_t addressValue, std::uint64_t reference,
                std::uint32_t compare, std::uint32_t counter, std::uint8_t access) {
    Apr::WaitCommand command{{counter == UINT32_MAX ? Apr::Opcode::WaitOnAddress : Apr::Opcode::WaitOnCounter,
                               sizeof(Apr::WaitCommand)},
                              addressValue, reference, ~std::uint64_t{0}, counter,
                              static_cast<std::uint8_t>(compare),
                              static_cast<Apr::CounterAccess>(access), 0};
    return appendCommand(object, command);
}

bool validMap(std::uint64_t va, std::uint64_t size) {
    return va != 0 && size != 0 && (va & (kPageSize - 1)) == 0 &&
           (size & (kPageSize - 1)) == 0 && va + size >= va;
}

std::uint64_t align4(std::uint64_t value) { return (value + 3u) & ~std::uint64_t{3}; }

std::uint64_t markerSize(const char* message, bool color) {
    const auto messageBytes = message == nullptr ? 0u : static_cast<std::uint32_t>(std::strlen(message) + 1);
    return align4((color ? 8u : 4u) + messageBytes);
}

std::uint64_t readSize(std::uint64_t destination, std::uint64_t size, std::uint64_t offset) {
    return validRead(destination, size, offset) ? sizeof(Apr::ReadFileCommand)
                                                : static_cast<std::uint64_t>(kInvalidArgument);
}

std::uint64_t fixed32() { return 0x20; }

}  // namespace

extern "C" {

int APS5_VABI AmprCommandBufferConstructor_nid_postfix(void* object) {
    if (!object) return 0;
    std::memset(object, 0, sizeof(Apr::CommandBufferObject));
    std::lock_guard lock(g_mutex);
    g_states[address(object)] = {};
    return 0;
}

int APS5_VABI AmprAprCommandBufferConstructor_nid_postfix(void* object, void* state0, void* state1) {
    const int result = AmprCommandBufferConstructor_nid_postfix(object);
    if (result != 0) return result;
    if (state0) std::memset(state0, 0, sizeof(std::uint64_t));
    if (state1 && state1 != state0) std::memset(state1, 0, sizeof(std::uint64_t));
    return 0;
}

int APS5_VABI AmprAprCommandBufferDestructor_nid_postfix(void* object) {
    (void)object;
    return 0;
}

int APS5_VABI AmprCommandBufferDestructor_nid_postfix(void* object) {
    if (!object) return 0;
    std::lock_guard lock(g_mutex);
    g_states.erase(address(object));
    return 0;
}

int APS5_VABI AmprCommandBufferSetBuffer_nid_postfix(void* object, void* buffer, std::uint32_t size) {
    if (!object || !buffer || size == 0 || size > kMaxCommandBufferSize || (size & 3u) != 0 ||
        (address(buffer) & 3u) != 0) return kInvalidArgument;
    auto& b = *static_cast<Apr::CommandBufferObject*>(object);
    if (b.base != nullptr) return kBusy;
    b.base = static_cast<std::uint8_t*>(buffer);
    b.size = size;
    b.offset = 0;
    b.numCommands = 0;
    return 0;
}

int APS5_VABI AmprCommandBufferReset_nid_postfix(void* object) {
    if (!object) return kPermission;
    auto& b = *static_cast<Apr::CommandBufferObject*>(object);
    if (!b.base || b.size == 0) return kPermission;
    b.offset = 0;
    b.numCommands = 0;
    std::lock_guard lock(g_mutex);
    g_states[address(object)] = {};
    return 0;
}

void* APS5_VABI AmprCommandBufferClearBuffer_nid_postfix(void* object) {
    if (!object) return nullptr;
    auto& b = *static_cast<Apr::CommandBufferObject*>(object);
    auto* old = b.base;
    b.base = nullptr;
    b.size = 0;
    b.offset = 0;
    b.numCommands = 0;
    std::lock_guard lock(g_mutex);
    g_states.erase(address(object));
    return old;
}

int APS5_VABI AmprCommandBufferGetType_nid_postfix(void* object) {
    return object ? static_cast<int>(static_cast<Apr::CommandBufferObject*>(object)->type) : 0;
}

void* APS5_VABI AmprCommandBufferGetBufferBaseAddress_nid_postfix(void* object) {
    return object ? static_cast<Apr::CommandBufferObject*>(object)->base : nullptr;
}

std::uint32_t APS5_VABI AmprCommandBufferGetNumCommands_nid_postfix(void* object) {
    return object ? static_cast<Apr::CommandBufferObject*>(object)->numCommands : 0;
}

std::uint64_t APS5_VABI AmprCommandBufferGetSize_nid_postfix(void* object) {
    return object ? static_cast<Apr::CommandBufferObject*>(object)->size : 0;
}

std::uint64_t APS5_VABI AmprCommandBufferGetCurrentOffset_nid_postfix(void* object) {
    return object ? static_cast<Apr::CommandBufferObject*>(object)->offset : 0;
}

int APS5_VABI AmprCommandBufferConstructNop_nid_postfix(void* object, std::uint32_t, const void*,
                                                        std::uint32_t bytes, const std::uint32_t*) {
    return appendNop(object, static_cast<std::uint32_t>(sizeof(Apr::CommandHeader) + bytes)) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferNop_nid_postfix(void* object, std::uint32_t words) {
    if (words == 0 || words > 16) return kInvalidArgument;
    return appendNop(object, words * 4u) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferNopWithData_nid_postfix(void* object, std::uint32_t words,
                                                       const std::uint32_t*) {
    if (words > 15) return kInvalidArgument;
    return appendNop(object, (words + 2u) * 4u) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferConstructMarker_nid_postfix(void* object, std::uint32_t,
                                                            const char* message, const std::uint32_t* color) {
    return appendNop(object, static_cast<std::uint32_t>(markerSize(message, color != nullptr))) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferSetMarkerWithColor_nid_postfix(void* object, const char* message,
                                                              std::uint32_t) {
    return appendNop(object, static_cast<std::uint32_t>(markerSize(message, true))) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferSetMarker_nid_postfix(void* object, const char* message) {
    return appendNop(object, static_cast<std::uint32_t>(markerSize(message, false))) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferPushMarkerWithColor_nid_postfix(void* object, const char* message,
                                                               std::uint32_t) {
    return appendNop(object, static_cast<std::uint32_t>(markerSize(message, true))) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferPushMarker_nid_postfix(void* object, const char* message) {
    return appendNop(object, static_cast<std::uint32_t>(markerSize(message, false))) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferPopMarker_nid_postfix(void* object) {
    return appendNop(object, sizeof(Apr::CommandHeader)) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWaitOnAddress_nid_postfix(void* object, volatile std::uint64_t* ptr,
                                                         std::uint64_t value, std::uint8_t compare,
                                                         std::uint8_t) {
    if (!ptr || (address(const_cast<std::uint64_t*>(ptr)) & 7u) != 0 || compare > 6) return kInvalidArgument;
    return appendWait(object, address(const_cast<std::uint64_t*>(ptr)), value, compare, UINT32_MAX, 0) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWaitOnCounter_nid_postfix(void* object, std::uint8_t index,
                                                         std::uint8_t accessValue, std::uint64_t value,
                                                         std::uint8_t compare, std::uint8_t, std::uint64_t,
                                                         std::uint8_t) {
    if (index >= 128 || accessValue > 7 || compare > 6) return kInvalidArgument;
    return appendWait(object, 0, value, compare, index, accessValue) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWriteAddress_nid_postfix(void* object, volatile std::uint64_t* ptr,
                                                        std::uint64_t value, std::uint32_t flags) {
    return appendWriteAddress(object, Apr::Opcode::WriteAddress, ptr, value, flags) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWriteCounter_nid_postfix(void* object, std::uint8_t index,
                                                        std::uint8_t accessValue, std::uint64_t value,
                                                        std::uint8_t operation, std::uint32_t) {
    if (index >= 128 || accessValue > 7 || operation > 4) return kInvalidArgument;
    Apr::WriteCounterCommand command{{Apr::Opcode::WriteCounter, sizeof(Apr::WriteCounterCommand)}, index,
                                      static_cast<Apr::CounterAccess>(accessValue),
                                      static_cast<Apr::CounterOperation>(operation), 0, value};
    return appendCommand(object, command) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWriteAddressFromTimeCounter_nid_postfix(void* object,
                                                                       volatile std::uint64_t* ptr,
                                                                       std::uint32_t) {
    return appendWriteAddress(object, Apr::Opcode::WriteAddressFromTimeCounter, ptr, 0) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWriteAddressFromCounter_nid_postfix(void* object,
                                                                   volatile std::uint64_t* ptr,
                                                                   std::uint8_t counter, std::uint32_t) {
    if (!ptr || (address(const_cast<std::uint64_t*>(ptr)) & 7u) != 0) return kInvalidArgument;
    Apr::WriteAddressFromCounterCommand command{{Apr::Opcode::WriteAddressFromCounter,
                                                  sizeof(Apr::WriteAddressFromCounterCommand)},
                                                 address(const_cast<std::uint64_t*>(ptr)), counter, 0};
    return appendCommand(object, command) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprCommandBufferWriteAddressFromCounterPair_nid_postfix(void* object,
                                                                       volatile std::uint64_t* ptr,
                                                                       std::uint8_t counter,
                                                                       std::uint32_t counterHigh) {
    if (!ptr || (address(const_cast<std::uint64_t*>(ptr)) & 7u) != 0) return kInvalidArgument;
    Apr::WriteAddressFromCounterCommand command{{Apr::Opcode::WriteAddressFromCounterPair,
                                                  sizeof(Apr::WriteAddressFromCounterCommand)},
                                                 address(const_cast<std::uint64_t*>(ptr)), counter,
                                                 counterHigh};
    return appendCommand(object, command) ? 0 : kInvalidArgument;
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeReadFile_nid_postfix(std::uint64_t, std::uint64_t destination,
                                                                   std::uint64_t size, std::uint64_t offset) {
    return readSize(destination, size, offset);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeWriteKernelEventQueue_nid_postfix(std::uint64_t,
                                                                                 std::uint64_t,
                                                                                 std::uint64_t,
                                                                                 std::uint64_t,
                                                                                 std::uint64_t,
                                                                                 std::uint64_t) {
    return sizeof(Apr::WriteKernelEventQueueCommand);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeFixed32_nid_postfix(std::uint64_t, std::uint64_t,
                                                                  std::uint64_t, std::uint64_t,
                                                                  std::uint64_t, std::uint64_t) {
    return fixed32();
}

std::int64_t APS5_VABI AmprMeasureAprCommandSizeMapBegin_nid_postfix(std::uint64_t va,
                                                                      std::uint64_t size,
                                                                      std::int32_t,
                                                                      std::int32_t) {
    return validMap(va, size) ? static_cast<std::int64_t>(sizeof(Apr::AmmMapCommand))
                              : static_cast<std::int64_t>(kInvalidArgument);
}

std::int64_t APS5_VABI AmprMeasureAprCommandSizeMapDirectBegin_nid_postfix(std::uint64_t va,
                                                                            std::uint64_t dmemOffset,
                                                                            std::uint64_t size,
                                                                            std::int32_t,
                                                                            std::int32_t) {
    return validMap(va, size) && (dmemOffset & (kPageSize - 1)) == 0
               ? static_cast<std::int64_t>(sizeof(Apr::AmmMapCommand))
               : static_cast<std::int64_t>(kInvalidArgument);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeNop_nid_postfix(std::uint32_t words) {
    return words == 0 ? sizeof(Apr::CommandHeader) : align4(static_cast<std::uint64_t>(words) * 4u);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeNopWithData_nid_postfix(std::uint32_t words,
                                                                       const std::uint32_t*) {
    return align4((static_cast<std::uint64_t>(words) + 2u) * 4u);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeReadFileGather_nid_postfix(std::uint64_t size,
                                                                          std::uint64_t offset) {
    return (size != 0 && size <= kMaxReadLength && offset < kMaxFileOffset)
               ? gatherRecordSize(offset) : static_cast<std::uint64_t>(kInvalidArgument);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeReadFileScatter_nid_postfix(std::uint64_t destination,
                                                                          std::uint64_t size) {
    return (destination != 0 && size != 0 && size <= kMaxReadLength) ? sizeof(Apr::ReadFileCommand)
                                                                      : static_cast<std::uint64_t>(kInvalidArgument);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizeReadFileGatherScatter_nid_postfix(std::uint64_t destination,
                                                                                 std::uint64_t size,
                                                                                 std::uint64_t offset) {
    return validRead(destination, size, offset) ? sizeof(Apr::ReadFileCommand)
                                                : static_cast<std::uint64_t>(kInvalidArgument);
}

std::uint64_t APS5_VABI AmprMeasureCommandSizePopMarker_nid_postfix() { return sizeof(Apr::CommandHeader); }
std::uint64_t APS5_VABI AmprMeasureCommandSizeMarkerWithColor_nid_postfix(const char* message, std::uint32_t) {
    return markerSize(message, true);
}
std::uint64_t APS5_VABI AmprMeasureCommandSizeMarker_nid_postfix(const char* message) {
    return markerSize(message, false);
}

int APS5_VABI AmprCommandBufferWriteKernelEventQueue_nid_postfix(void* object, std::uint64_t eq,
                                                                 std::uint64_t id, std::uint64_t data,
                                                                 std::uint64_t userData, std::uint64_t) {
    Apr::WriteKernelEventQueueCommand command{{Apr::Opcode::WriteKernelEventQueue,
                                                sizeof(Apr::WriteKernelEventQueueCommand)},
                                               eq, id, data, userData};
    return appendCommand(object, command) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprAprCommandBufferReadFile_nid_postfix(void* object, std::uint64_t, std::uint64_t,
                                                       std::uint32_t fileId, void* destination,
                                                       std::uint64_t size, std::uint64_t offset) {
    // g_states is shared by every command-buffer thread: appendRead updates it, so take the lock as the
    // Gather/Scatter variants do (unlocked, a concurrent rehash left operator[] looping forever: early-boot hang).
    std::lock_guard lock(g_mutex);
    return appendRead(object, Apr::Opcode::ReadFile, fileId, address(destination), size, offset) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprAprCommandBufferReadFileGather_nid_postfix(void* object, std::uint64_t, std::uint64_t,
                                                            std::uint64_t size, std::uint64_t offset) {
    if (!object || size == 0 || size > kMaxReadLength || offset >= kMaxFileOffset) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    const auto it = g_states.find(address(object));
    if (it == g_states.end() || !it->second.gatherValid) return kInvalidArgument;
    auto& s = it->second;
    return appendRead(object, Apr::Opcode::ReadFileGather, s.fileId, s.nextDestination, size, offset) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprAprCommandBufferReadFileScatter_nid_postfix(void* object, std::uint64_t, std::uint64_t,
                                                             void* destination, std::uint64_t size) {
    if (!object) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    const auto it = g_states.find(address(object));
    if (it == g_states.end() || !it->second.gatherValid) return kInvalidArgument;
    auto& s = it->second;
    return appendRead(object, Apr::Opcode::ReadFileScatter, s.fileId, address(destination), size, s.nextOffset) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprAprCommandBufferReadFileGatherScatter_nid_postfix(void* object, std::uint64_t,
                                                                    std::uint64_t, void* destination,
                                                                    std::uint64_t size, std::uint64_t offset) {
    if (!object) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    const auto it = g_states.find(address(object));
    if (it == g_states.end() || !it->second.gatherValid) return kInvalidArgument;
    return appendRead(object, Apr::Opcode::ReadFileGatherScatter, it->second.fileId,
                      address(destination), size, offset) ? 0 : kInvalidArgument;
}

int APS5_VABI AmprAprCommandBufferResetGatherScatterState_nid_postfix(void* object, std::uint64_t,
                                                                       std::uint64_t) {
    if (!object || !appendHeader(object, Apr::Opcode::ResetGatherScatterState)) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    auto& s = stateLocked(object);
    s.gatherValid = false;
    return 0;
}

int APS5_VABI AmprAprCommandBufferMapBegin_nid_postfix(void* object, std::uint64_t va,
                                                       std::uint64_t size, std::int32_t type,
                                                       std::int32_t protection) {
    if (!validMap(va, size)) return kInvalidArgument;
    Apr::AmmMapCommand command{{Apr::Opcode::AmmMap, sizeof(Apr::AmmMapCommand)}, va, 0, size, type, protection};
    if (!appendCommand(object, command)) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    stateLocked(object).mapActive = true;
    return 0;
}

int APS5_VABI AmprAprCommandBufferMapDirectBegin_nid_postfix(void* object, std::uint64_t va,
                                                             std::uint64_t dmemOffset, std::uint64_t size,
                                                             std::int32_t type, std::int32_t protection) {
    if (!validMap(va, size) || (dmemOffset & (kPageSize - 1)) != 0) return kInvalidArgument;
    Apr::AmmMapCommand command{{Apr::Opcode::AmmMapDirect, sizeof(Apr::AmmMapCommand)}, va,
                                dmemOffset, size, type, protection};
    if (!appendCommand(object, command)) return kInvalidArgument;
    std::lock_guard lock(g_mutex);
    stateLocked(object).mapActive = true;
    return 0;
}

int APS5_VABI AmprAprCommandBufferMapEnd_nid_postfix(void* object) {
    if (!object) return kPermission;
    std::lock_guard lock(g_mutex);
    auto& s = stateLocked(object);
    if (!s.mapActive) return kPermission;
    if (!appendHeader(object, Apr::Opcode::MapEnd)) return kInvalidArgument;
    s.mapActive = false;
    return 0;
}

}  // extern "C"

// These aliases are the exact 60 libSceAmpr NIDs imported by PPSA10112's
// eboot.  They are sourced from AnyPS5/Kyty's libAmpr table, not guessed.
APS5_EXPORT("8aI7R7WaOlc", AmprCommandBufferConstructor_nid_postfix);
APS5_EXPORT("a8uLzYY--tM", AmprAprCommandBufferConstructor_nid_postfix);
APS5_EXPORT("Qs1xtplKo0U", AmprAprCommandBufferDestructor_nid_postfix);
APS5_EXPORT("GuchCTefuZw", AmprCommandBufferDestructor_nid_postfix);
APS5_EXPORT("N-FSPA4S3nI", AmprCommandBufferSetBuffer_nid_postfix);
APS5_EXPORT("baQO9ez2gL4", AmprCommandBufferReset_nid_postfix);
APS5_EXPORT("ULvXMDz56po", AmprCommandBufferClearBuffer_nid_postfix);
APS5_EXPORT("VEDMaQmJZng", AmprCommandBufferGetType_nid_postfix);
APS5_EXPORT("RPCAhx-aabE", AmprCommandBufferGetBufferBaseAddress_nid_postfix);
APS5_EXPORT("gzndltBEzWc", AmprCommandBufferGetNumCommands_nid_postfix);
APS5_EXPORT("GmOguNIsuKk", AmprCommandBufferConstructNop_nid_postfix);
APS5_EXPORT("tNn5WBkta60", AmprCommandBufferNop_nid_postfix);
APS5_EXPORT("pFQ9UHpO52s", AmprCommandBufferNopWithData_nid_postfix);
APS5_EXPORT("4UkZbYKVF7c", AmprCommandBufferConstructMarker_nid_postfix);
APS5_EXPORT("sWbST0oQKsc", AmprCommandBufferSetMarkerWithColor_nid_postfix);
APS5_EXPORT("4quckD2y7Pg", AmprCommandBufferSetMarker_nid_postfix);
APS5_EXPORT("f12ObAMEi9A", AmprCommandBufferPushMarkerWithColor_nid_postfix);
APS5_EXPORT("dXPaz65HNmk", AmprCommandBufferPushMarker_nid_postfix);
APS5_EXPORT("mv0O8Zg0woU", AmprCommandBufferPopMarker_nid_postfix);
APS5_EXPORT("DLfoNxTFNVk", AmprCommandBufferWaitOnAddress_nid_postfix);
APS5_EXPORT("cQb8Zr8Q0Y0", AmprCommandBufferWaitOnCounter_nid_postfix);
APS5_EXPORT("j0+3uJMxYJY", AmprCommandBufferWriteAddress_nid_postfix);
APS5_EXPORT("jK+yuYCI7MA", AmprCommandBufferWriteCounter_nid_postfix);
APS5_EXPORT("bt3LHR9xjK4", AmprCommandBufferWriteAddressFromTimeCounter_nid_postfix);
APS5_EXPORT("t4ExS+SwLjs", AmprCommandBufferWriteAddressFromCounter_nid_postfix);
APS5_EXPORT("enZm-6GjWqw", AmprCommandBufferWriteAddressFromCounterPair_nid_postfix);
APS5_EXPORT("vWU-odnS+fU", AmprMeasureCommandSizeReadFile_nid_postfix);
APS5_EXPORT("sSAUCCU1dv4", AmprMeasureCommandSizeWriteKernelEventQueue_nid_postfix);
APS5_EXPORT("0BMj1hgG+kE", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("ClnsFLLLcss", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("4fgtGfXDrFc", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("gAtc79UTt5E", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("JYd9g9L+TmE", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("2Hw8gjMdwSY", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("I-Qm+MEso5c", AmprMeasureCommandSizeFixed32_nid_postfix);
APS5_EXPORT("NNIZ-FMyz3M", AmprMeasureCommandSizeNop_nid_postfix);
APS5_EXPORT("Xp85BP3+BBI", AmprMeasureCommandSizeNopWithData_nid_postfix);
APS5_EXPORT("qesF88X4DRg", AmprMeasureCommandSizeReadFileGather_nid_postfix);
APS5_EXPORT("7nXGDGMXSqo", AmprMeasureCommandSizeReadFileScatter_nid_postfix);
APS5_EXPORT("DXmgc5op8Yw", AmprMeasureCommandSizeReadFileGatherScatter_nid_postfix);
APS5_EXPORT("rddQYXM0CjM", AmprMeasureCommandSizePopMarker_nid_postfix);
APS5_EXPORT("kdFImtTD0hc", AmprMeasureAprCommandSizeMapBegin_nid_postfix);
APS5_EXPORT("qvbdJc7bG+s", AmprMeasureAprCommandSizeMapDirectBegin_nid_postfix);
APS5_EXPORT("iwTNhyaemnw", AmprMeasureCommandSizePopMarker_nid_postfix);
APS5_EXPORT("tmfr97+ED5I", AmprMeasureCommandSizeMarkerWithColor_nid_postfix);
APS5_EXPORT("VGkEj4d6-Kg", AmprMeasureCommandSizeMarker_nid_postfix);
APS5_EXPORT("3OfeY4pzDV0", AmprMeasureCommandSizeMarkerWithColor_nid_postfix);
APS5_EXPORT("0RdLmAh7WVo", AmprMeasureCommandSizeMarker_nid_postfix);
APS5_EXPORT("pbnNnahE8vk", AmprMeasureCommandSizePopMarker_nid_postfix);
APS5_EXPORT("tZDDEo2tE5k", AmprCommandBufferGetSize_nid_postfix);
APS5_EXPORT("GnxKOHEawhk", AmprCommandBufferGetCurrentOffset_nid_postfix);
APS5_EXPORT("H896Pt-yB4I", AmprCommandBufferWriteKernelEventQueue_nid_postfix);
APS5_EXPORT("mQ16-QdKv7k", AmprAprCommandBufferReadFile_nid_postfix);
APS5_EXPORT("mZSbNJVJpV8", AmprAprCommandBufferReadFileGather_nid_postfix);
APS5_EXPORT("Jg-AgkdJHkk", AmprAprCommandBufferReadFileScatter_nid_postfix);
APS5_EXPORT("BVmR1H8l+XI", AmprAprCommandBufferReadFileGatherScatter_nid_postfix);
APS5_EXPORT("YPxkUDhgoNI", AmprAprCommandBufferResetGatherScatterState_nid_postfix);
APS5_EXPORT("Eul7AGEpjLo", AmprAprCommandBufferMapBegin_nid_postfix);
APS5_EXPORT("bFEs0Gs6D2A", AmprAprCommandBufferMapDirectBegin_nid_postfix);
APS5_EXPORT("X169CE6G3Y4", AmprAprCommandBufferMapEnd_nid_postfix);

