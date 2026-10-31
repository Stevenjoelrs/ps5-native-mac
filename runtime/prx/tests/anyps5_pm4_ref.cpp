// Test-only: AnyPS5's reference PM4 decoder (core/libs/prx/libSceAgcDriver/Execution/src/Pm4.cpp @5507642,
// compiled unchanged from runtime/anyps5-ref) so the libSceAgc packet tests can round-trip every packet the
// builders emit through the decoder the gfx side consumes them with (Validate, Execute into a QueueState,
// ResolveDraw, DecodeWait, DecodeLabelWrite, DecodeMemoryCopy, ...). The AGC driver itself is not ported yet
// (libSceAgcDriver is a later workstream); only its guest-memory entry points are faked below.
//
// Fake guest memory: in these tests a "guest address" is a host address of test-owned memory, so Read/Write
// are memcpy after the same null/alignment checks the driver's CheckRange makes. Valid only in unit tests.
#include "prx/libSceAgcDriver/Execution/src/Pm4.cpp"

#include <cstring>

namespace AgcDriver::GuestMemory {

namespace {
thread_local ReadSite currentSite = ReadSite::Unknown;
}

void CheckRange(const void* pointer, std::size_t bytes, std::size_t alignment, bool writable) {
    (void)writable;
    const auto address = reinterpret_cast<std::uintptr_t>(pointer);
    if (bytes == 0) return;
    if (address == 0) throw std::runtime_error("test guest memory: null range");
    if (alignment > 1 && address % alignment != 0) throw std::runtime_error("test guest memory: misaligned range");
}

void Read(std::uint64_t address, std::span<std::byte> destination, std::size_t alignment) {
    CheckRange(reinterpret_cast<const void*>(address), destination.size(), alignment, false);
    if (!destination.empty()) std::memcpy(destination.data(), reinterpret_cast<const void*>(address), destination.size());
}

void Write(std::uint64_t address, std::span<const std::byte> source, std::size_t alignment) {
    CheckRange(reinterpret_cast<const void*>(address), source.size(), alignment, true);
    if (!source.empty()) std::memcpy(reinterpret_cast<void*>(address), source.data(), source.size());
}

ReadSite SetReadSite(ReadSite site) {
    const auto previous = currentSite;
    currentSite = site;
    return previous;
}

}  // namespace AgcDriver::GuestMemory
