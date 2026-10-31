// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>
namespace DriverLibcFake {
// A guest mapping change: bumps the allocation generation and calls the driver's invalidator (ForgetPages).
void Invalidate(std::uintptr_t address, std::size_t bytes);
bool InvalidatorSet();
// Configure the non-empty mapped guest arena returned before GuestMemory's page cache initializes.
void SetGuestArena(std::uintptr_t base, std::size_t bytes);
}
