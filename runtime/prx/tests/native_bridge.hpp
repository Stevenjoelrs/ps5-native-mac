// Test-only guest-call bridge: "guest" functions are native test functions, so a guest address is a host
// function pointer. Valid only in unit tests (project rule: real guest code always goes through the recompiled
// GuestAddressTable bridge, R-5).
#pragma once
#include <cstdint>

namespace prxtest {
void EnsureNativeBridge();
// Number of ThreadEnter / ThreadLeave calls seen (to check pairing).
std::uint64_t ThreadEnters();
std::uint64_t ThreadLeaves();
}  // namespace prxtest
