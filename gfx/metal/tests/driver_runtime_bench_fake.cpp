// Test stand-in for the rest of the runtime entry points the linked driver references (driver/LINK_CLOSURE.txt
// "runtime" group beyond tests/driver_runtime_libc_fake.cpp): no shutdown hooks, no allocation registry, no EOP
// interrupts, no shared arena backing, no GDS mapping. For bench_validate_variant.cpp only; never loads the game.
// SPDX-License-Identifier: GPL-2.0-only
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include <cstdint>
#include <cstdlib>
#include <stop_token>
#include <sys/mman.h>

void AgcDriverDeliverEopInterrupt(std::uint32_t) {}

namespace GuestAllocations {
Lease GuestAllocationsAcquire_nid_postfix() { return {}; }
std::shared_ptr<const Range> GuestAllocationsLookup_nid_postfix(std::uintptr_t, bool) { return nullptr; }
void GuestAllocationsSetPinWaiter_nid_postfix(bool (*)(std::uintptr_t, std::size_t)) {}
void GuestAllocationsSetGpuMapObserver_nid_postfix(void (*)(const Mapped&, std::uint64_t)) {}
void GuestAllocationsSetUnmapObserver_nid_postfix(void (*)(std::uintptr_t, std::size_t)) {}
}

namespace GuestArena {
bool GuestArenaSharedBacking_nid_postfix(std::uintptr_t, std::size_t, int*, std::uint64_t*) { return false; }
}

namespace GuestWriteWatch {
void GuestWriteWatchRegister_nid_postfix(const void*, std::size_t) {}
}

extern "C" void LibcRegisterShutdown_nid_postfix(void (*)()) {}
extern "C" std::stop_token LibcShutdownToken_nid_postfix() { return {}; }
extern "C" void LibcRequestShutdown_nid_postfix() {}
extern "C" [[noreturn]] void LibcAwaitExit_nid_postfix() { std::_Exit(0); }
extern "C" void* mmap_nid_postfix(void* address, std::size_t length, int protection, int flags, int descriptor, std::int64_t offset) noexcept {
    return ::mmap(address, length, protection, flags, descriptor, offset);
}
