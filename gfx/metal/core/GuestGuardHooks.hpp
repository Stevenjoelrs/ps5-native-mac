// GX-RT-RESIDENT: the hooks GuestMemory (driver/src/GuestMemory.cpp) offers the page guard of resident render targets
// (device/MetalReadGuard). Declared here rather than in the vendored GuestMemory.hpp.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_GUESTGUARDHOOKS_HPP
#define ANYPS5_GFX_METAL_CORE_GUESTGUARDHOOKS_HPP

#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace AgcDriver::GuestMemory {

// Page-state queries (Accessible, CheckRange, CommittedRanges, ...) of a page the OS reports inaccessible: when the
// hook returns true the page reads as `readable`/`writable` up to `runEnd` (a guarded page has its protection from
// before the guard). Null removes it.
using GuardQueryHook = bool (*)(std::uintptr_t address, std::uintptr_t limit, bool* readable, bool* writable, std::uintptr_t* runEnd);
void SetGuardQueryHook(GuardQueryHook hook);
// Called after every forget of the page-state cache, i.e. for every range the runtime reports changed (mapping or
// protection: the GuestAllocations invalidator, under the registry lock: the hook must not take GpuMutex).
using ForgetHook = void (*)(std::uintptr_t address, std::size_t bytes);
void SetForgetHook(ForgetHook hook);
// The Mach thread port name of GpuMutex's holder (0: free). A page-fault resolver must not wait for the device lock
// when the faulting thread holds it.
std::uint32_t GpuMutexOwnerPort();

// PAR-STEP1/2 (driver/src/Driver/Draw/DrawWarm.cpp): the calling thread reads guest memory speculatively (a run-ahead
// translator whose bytes the CP validates later). Inside the scope GuestMemory's reads skip the GPU-write flush hook
// and, instead of resolving a guarded resident target (a write-back recorded under GpuMutex), throw
// SpeculativeReadRefused for a range the guard holds.
class SpeculativeReadScope {
public:
    SpeculativeReadScope();
    ~SpeculativeReadScope();
    SpeculativeReadScope(const SpeculativeReadScope&) = delete;
    SpeculativeReadScope& operator=(const SpeculativeReadScope&) = delete;

private:
    bool previous;
};
struct SpeculativeReadRefused : std::runtime_error {
    explicit SpeculativeReadRefused(std::uint64_t address);
};

}

#endif
