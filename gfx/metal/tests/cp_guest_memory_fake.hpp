// Test-only guest memory for the gfx command processor tests (cp_guest_memory_fake.cpp).
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_TESTS_CP_GUEST_MEMORY_FAKE_HPP
#define ANYPS5_GFX_METAL_TESTS_CP_GUEST_MEMORY_FAKE_HPP

#include "prx/libc/include/General.hpp"
#include <atomic>
#include <cstdint>

namespace CpFake {
extern std::atomic<std::uint64_t> markedWrites;  // GuestMemory::MarkWritten calls
extern std::atomic<std::uint64_t> checkedReads;  // GuestMemory::Read calls
}

#endif
