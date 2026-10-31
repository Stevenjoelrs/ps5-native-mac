// Argument checks shared by both host implementations.
#pragma once

#include <cstdint>

#include "platform/memory.hpp"

namespace rt::platform::detail {

inline bool IsPowerOfTwo(std::uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

inline bool PageAligned(std::uint64_t v) { return (v & (PageSize() - 1)) == 0; }

// Non-empty, page aligned, no wrap-around past the top of the address space.
inline Status CheckRange(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return Status::Fail(Err::Invalid);
    if (!PageAligned(address) || !PageAligned(size)) return Status::Fail(Err::Unaligned);
    if (address + size < address) return Status::Fail(Err::Invalid);
    return Status::Ok();
}

// A view [offset, offset+size) of a shared object of object_size bytes.
inline Status CheckView(std::uint64_t offset, std::uint64_t size, std::uint64_t object_size) {
    if (size == 0) return Status::Fail(Err::Invalid);
    if (!PageAligned(offset) || !PageAligned(size)) return Status::Fail(Err::Unaligned);
    if (offset > object_size || size > object_size - offset) return Status::Fail(Err::Invalid);
    return Status::Ok();
}

inline bool ValidProt(Prot prot) { return (static_cast<std::uint32_t>(prot) & ~static_cast<std::uint32_t>(ProtReadWrite)) == 0; }

// Effective alignment for Reserve: 0 -> page size; must be a power of two >= page size.
inline Status CheckAlignment(std::uint64_t alignment, std::uint64_t* out) {
    if (alignment == 0) alignment = PageSize();
    if (!IsPowerOfTwo(alignment) || alignment < PageSize()) return Status::Fail(Err::Unaligned);
    *out = alignment;
    return Status::Ok();
}

}  // namespace rt::platform::detail
