// Test stand-in for the runtime libc entry points the driver's GuestMemory.cpp calls (GX-DRIVER-GUESTMEMORY):
// no guest arena is reserved (range 0+0, so page states are queried from rt::platform each time) and guest write
// watching is unavailable, which is what runtime prx/libc/src/GuestWriteWatch.cpp answers on every build. The
// allocation generation and invalidator are real enough for ForgetPages: a test bumps and invalidates. Tests only.
// SPDX-License-Identifier: GPL-2.0-only
#include "driver_runtime_libc_fake.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include <atomic>
#include <cstdlib>

namespace DriverLibcFake {
namespace {
std::atomic<std::uint64_t> generation{1};
std::atomic<void (*)(std::uintptr_t, std::size_t)> invalidator{nullptr};
std::atomic<std::uintptr_t> arenaBase{0};
std::atomic<std::size_t> arenaBytes{0};
}
void Invalidate(std::uintptr_t address, std::size_t bytes) {
    generation.fetch_add(1);
    if (const auto callback = invalidator.load()) callback(address, bytes);
}
bool InvalidatorSet() { return invalidator.load() != nullptr; }
void SetGuestArena(std::uintptr_t base, std::size_t bytes) {
    arenaBase.store(base, std::memory_order_release);
    arenaBytes.store(bytes, std::memory_order_release);
}
}

namespace GuestAllocations {
std::uint64_t GuestAllocationsGeneration_nid_postfix() { return DriverLibcFake::generation.load(); }
void GuestAllocationsSetInvalidator_nid_postfix(void (*callback)(std::uintptr_t address, std::size_t bytes)) { DriverLibcFake::invalidator.store(callback); }
}

namespace GuestArena {
void GuestArenaRange_nid_postfix(std::uintptr_t* base, std::size_t* bytes) {
    *base = DriverLibcFake::arenaBase.load(std::memory_order_acquire);
    *bytes = DriverLibcFake::arenaBytes.load(std::memory_order_acquire);
}
bool GuestArenaWriteSharedBacking_nid_no_patch(std::uintptr_t, const void*, std::size_t) { return false; }
bool GuestArenaBeginHostWrite_nid_postfix(void*, std::size_t) { return false; }
void GuestArenaEndHostWrite_nid_postfix(void*, std::size_t) {}
}

namespace GuestWriteWatch {
bool GuestWriteWatchAvailable_nid_postfix() { return false; }
bool GuestWriteWatchUnregister_nid_postfix(const void*, std::size_t) { return false; }
bool GuestWriteWatchCovers_nid_postfix(std::uintptr_t, std::size_t) { return false; }
bool GuestWriteWatchCollect_nid_postfix(std::uintptr_t, std::size_t, void (*)(void*, std::uintptr_t, std::uintptr_t), void*) { return false; }
bool GuestWriteWatchCollectArmed_nid_postfix(std::uintptr_t, std::size_t, void (*)(void*, std::uintptr_t, std::uintptr_t), void*) { return false; }
bool GuestWriteWatchCollectFresh_nid_postfix(std::uintptr_t, std::size_t, void (*)(void*, std::uintptr_t, std::uintptr_t), void*) { return false; }
}
