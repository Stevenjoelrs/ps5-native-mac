#pragma once

#include <cstdint>

#include "prx/libkernel/Apr/include/AprCommandBuffer.hpp"

namespace rt::ampr {

// The guest-facing command-buffer ABI is deliberately exposed for focused
// tests and for the libkernel APR executor.  All fields retain PS5's 64-bit
// pointer layout; the recorder itself is implemented in Ampr.cpp.
using CommandBuffer = Apr::CommandBufferObject;

}  // namespace rt::ampr
