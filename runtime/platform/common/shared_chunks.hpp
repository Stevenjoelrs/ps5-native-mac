// Per-host primitives behind SharedMemory: one backing chunk = one memfd (Linux) or one named Mach
// memory entry (macOS). Implemented in platform/<host>/memory_<host>.cpp.
#pragma once

#include <cstdint>

#include "platform/memory.hpp"

namespace rt::platform::detail {

// Default chunk size for SharedMemory::Create(chunk_size = 0); 0 means "one chunk".
std::uint64_t DefaultSharedChunkSize();

Status CreateSharedChunk(std::uint64_t size, std::intptr_t* handle);
void DestroySharedChunk(std::intptr_t handle);

// Map [offset, offset+size) of one chunk; arguments are already validated and page aligned.
Status MapSharedChunk(std::intptr_t handle, std::uint64_t offset, std::uint64_t size, std::uint64_t* address,
                      Placement placement, Prot prot);

}  // namespace rt::platform::detail
