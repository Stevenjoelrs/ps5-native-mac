// Host-independent part of SharedMemory: chunk bookkeeping and piecewise mapping of views that cross
// chunk boundaries.
#include <algorithm>
#include <cstdint>
#include <exception>
#include <new>
#include <utility>

#include "platform/memory.hpp"
#include "shared_chunks.hpp"
#include "validate.hpp"

namespace rt::platform {

namespace {
constexpr std::uint64_t kMaxSharedSize = 1ull << 47;
constexpr std::uint64_t kMaxSharedChunks = 1ull << 16;
}  // namespace

SharedMemory::~SharedMemory() { Reset(); }

SharedMemory::SharedMemory(SharedMemory&& other) noexcept
    : chunks_(std::move(other.chunks_)), chunk_size_(other.chunk_size_), size_(other.size_) {
    other.chunks_.clear();
    other.chunk_size_ = 0;
    other.size_ = 0;
}

SharedMemory& SharedMemory::operator=(SharedMemory&& other) noexcept {
    if (this != &other) {
        Reset();
        chunks_ = std::move(other.chunks_);
        chunk_size_ = other.chunk_size_;
        size_ = other.size_;
        other.chunks_.clear();
        other.chunk_size_ = 0;
        other.size_ = 0;
    }
    return *this;
}

void SharedMemory::Reset() {
    for (std::intptr_t h : chunks_) detail::DestroySharedChunk(h);
    chunks_.clear();
    chunk_size_ = 0;
    size_ = 0;
}

Status SharedMemory::Create(std::uint64_t size, SharedMemory* out, std::uint64_t chunk_size) {
    if (out == nullptr) return Status::Fail(Err::Invalid);
    if (Status s = detail::CheckRange(0, size); !s) return s;
    if (chunk_size == 0) chunk_size = detail::DefaultSharedChunkSize();
    if (chunk_size != 0 && !detail::PageAligned(chunk_size)) return Status::Fail(Err::Unaligned);
    if (chunk_size == 0 || chunk_size > size) chunk_size = size;

    SharedMemory created;
    // Not (size + chunk_size - 1) / chunk_size: that wraps for sizes near 2^64 and yields 0 chunks.
    const std::uint64_t count = size / chunk_size + (size % chunk_size != 0 ? 1 : 0);
    // No host maps more than 2^47 bytes of user address space, and each chunk is a kernel object (fd /
    // Mach port): refuse absurd requests up front instead of exhausting descriptors or the heap.
    if (size > kMaxSharedSize || count > kMaxSharedChunks) return Status::Fail(Err::NoMemory);
    try {
        created.chunks_.reserve(static_cast<std::size_t>(count));
    } catch (const std::exception&) {  // bad_alloc, or length_error beyond max_size()
        return Status::Fail(Err::NoMemory);
    }
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t this_size = std::min(chunk_size, size - i * chunk_size);
        std::intptr_t h = -1;
        if (Status s = detail::CreateSharedChunk(this_size, &h); !s) return s;  // `created` frees the rest
        created.chunks_.push_back(h);
    }
    created.chunk_size_ = chunk_size;
    created.size_ = size;
    *out = std::move(created);
    return Status::Ok();
}

Status SharedMemory::Map(std::uint64_t offset, std::uint64_t size, std::uint64_t* address, Placement placement,
                         Prot prot) const {
    if (!valid() || address == nullptr || !detail::ValidProt(prot)) return Status::Fail(Err::Invalid);
    if (Status s = detail::CheckView(offset, size, size_); !s) return s;
    if (placement != Placement::Anywhere) {
        if (Status s = detail::CheckRange(*address, size); !s) return s;
    }
    const std::uint64_t end = offset + size;
    const std::uint64_t first = offset / chunk_size_;
    const std::uint64_t last = (end - 1) / chunk_size_;
    if (first == last) {
        return detail::MapSharedChunk(chunks_[static_cast<std::size_t>(first)], offset - first * chunk_size_, size,
                                      address, placement, prot);
    }

    // Crosses chunks: claim one contiguous range first (atomically for Anywhere/FixedNoReplace), then
    // replace it piece by piece with chunk views.
    std::uint64_t base = placement == Placement::Anywhere ? 0 : *address;
    const bool claimed = placement != Placement::FixedReplace;
    if (claimed) {
        if (Status s = Reserve(&base, size, placement); !s) return s;
    }
    for (std::uint64_t pos = offset; pos < end;) {
        const std::uint64_t index = pos / chunk_size_;
        const std::uint64_t in_chunk = pos - index * chunk_size_;
        const std::uint64_t length = std::min(chunk_size_ - in_chunk, end - pos);
        std::uint64_t at = base + (pos - offset);
        Status s = detail::MapSharedChunk(chunks_[static_cast<std::size_t>(index)], in_chunk, length, &at,
                                          Placement::FixedReplace, prot);
        if (!s) {
            // Leave no half-built view behind: our own claim is released; a caller-owned range
            // (FixedReplace) is returned to the reserved, no-access state.
            if (claimed) (void)Release(base, size);
            else (void)Decommit(base, size);
            return s;
        }
        pos += length;
    }
    *address = base;
    return Status::Ok();
}

Status SharedMemory::Unmap(std::uint64_t address, std::uint64_t size) { return Release(address, size); }

}  // namespace rt::platform
