// Test-only guest memory for the gfx command processor (cp/src/Pm4.cpp, cp/src/CommandStream.cpp): a "guest
// address" is a host address of test-owned memory, so Read/Write are memcpy after the null/alignment checks the
// driver's CheckRange makes (as runtime prx/tests/anyps5_pm4_ref.cpp). MarkWritten counts the reported stores;
// the GDS comes from host mmap. Valid only in unit tests.
// SPDX-License-Identifier: GPL-2.0-only
#include "cp_guest_memory_fake.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include <sys/mman.h>
#include <cstring>
#include <stdexcept>

namespace CpFake {
std::atomic<std::uint64_t> markedWrites{0};
std::atomic<std::uint64_t> checkedReads{0};
}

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
    ++CpFake::checkedReads;
    if (!destination.empty()) std::memcpy(destination.data(), reinterpret_cast<const void*>(address), destination.size());
}

void Write(std::uint64_t address, std::span<const std::byte> source, std::size_t alignment) {
    CheckRange(reinterpret_cast<const void*>(address), source.size(), alignment, true);
    if (!source.empty()) std::memcpy(reinterpret_cast<void*>(address), source.data(), source.size());
}

std::uint64_t MarkWritten(std::uint64_t, std::size_t) {
    return ++CpFake::markedWrites;
}

ReadSite SetReadSite(ReadSite site) {
    const auto previous = currentSite;
    currentSite = site;
    return previous;
}

}

extern "C" void* APS5_VABI mmap_nid_postfix(void* address, std::size_t length, int, int, int, std::int64_t) noexcept {
    void* mapped = mmap(address, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return mapped == MAP_FAILED ? nullptr : mapped;
}
