// Virtual memory: fixed placement at guest addresses, protection, and aliased views of one shared
// backing object (PS5 direct memory). ABI_BRIDGE.md §2 and §9 describe how libkernel uses this.
//
// Rules:
//  * every address and size must be a multiple of PageSize(); otherwise Err::Unaligned;
//  * guest memory is never made host-executable (no Prot::Exec here; libkernel records guest
//    PROT_EXEC in its own region table);
//  * Placement::FixedReplace is only for ranges the caller owns (inside its own Reserve()).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "platform/status.hpp"

namespace rt::platform {

enum Prot : std::uint32_t {
    ProtNone = 0,
    ProtRead = 1,
    ProtWrite = 2,
    ProtReadWrite = ProtRead | ProtWrite,
};

enum class Placement : std::uint8_t {
    Anywhere,        // OS chooses; *address is ignored on input
    FixedNoReplace,  // exactly at *address, fail with Err::NoSpace if anything is mapped there
    FixedReplace,    // exactly at *address, replacing whatever the caller had there
};

// Host page size (16 KiB on macOS arm64, usually 4 KiB on Linux).
std::size_t PageSize();

// Reserve address space with no access and no backing. alignment: 0 = page size, else a power of two
// >= PageSize() (only honoured for Placement::Anywhere; fixed addresses must already be aligned to it).
Status Reserve(std::uint64_t* address, std::uint64_t size, Placement placement, std::uint64_t alignment = 0);

// Back [address, address+size) with fresh zero-filled private memory and the given protection.
// The range must lie in memory the caller reserved or committed before (it is replaced).
Status Commit(std::uint64_t address, std::uint64_t size, Prot prot);

// Drop the backing (contents are lost) and return the range to the reserved, no-access state.
Status Decommit(std::uint64_t address, std::uint64_t size);

// Unmap the range entirely; the address space becomes free for anyone.
Status Release(std::uint64_t address, std::uint64_t size);

// Change protection of committed memory or of a shared view.
Status Protect(std::uint64_t address, std::uint64_t size, Prot prot);

struct RegionInfo {
    std::uint64_t base = 0;   // start of the region containing (or following) the queried address
    std::uint64_t size = 0;
    Prot prot = ProtNone;
    bool mapped = false;      // false: the address is not mapped; base/size describe the next region
};

// Describe the host mapping at address. Err::NotFound when nothing is mapped at or above it.
Status Query(std::uint64_t address, RegionInfo* info);

// One shared backing object whose pages can be mapped at several addresses at once.
// Linux: memfd. macOS: named Mach memory entries (mach_make_memory_entry_64 + MAP_MEM_NAMED_CREATE).
//
// The object is made of one or more backing chunks. macOS uses 1 GiB chunks so that a 13.5 GiB PS5
// direct-memory object never depends on the kernel's maximum size for one named entry; a view that
// crosses chunk boundaries is mapped piecewise into one contiguous range, which callers cannot tell
// apart from a single mapping.
class SharedMemory {
public:
    SharedMemory() = default;
    ~SharedMemory();
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;
    SharedMemory(SharedMemory&& other) noexcept;
    SharedMemory& operator=(SharedMemory&& other) noexcept;

    // size must be a multiple of PageSize() and at most 2^47 (128 TiB), and the object at most 65,536
    // chunks; larger requests fail with Err::NoMemory. Pages are committed lazily on first touch.
    // chunk_size: 0 = host default (Linux: one chunk; macOS: 1 GiB); otherwise a multiple of PageSize().
    static Status Create(std::uint64_t size, SharedMemory* out, std::uint64_t chunk_size = 0);

    // Map [offset, offset+size) of the object at *address. All views of the same offset alias.
    Status Map(std::uint64_t offset, std::uint64_t size, std::uint64_t* address, Placement placement,
               Prot prot) const;

    // Remove a view created by Map (the backing object stays alive).
    static Status Unmap(std::uint64_t address, std::uint64_t size);

    std::uint64_t size() const { return size_; }
    std::uint64_t chunk_size() const { return chunk_size_; }
    std::size_t chunk_count() const { return chunks_.size(); }
    bool valid() const { return !chunks_.empty(); }

private:
    void Reset();
    std::vector<std::intptr_t> chunks_;  // memfd (Linux) or mach_port_t (macOS) per chunk
    std::uint64_t chunk_size_ = 0;
    std::uint64_t size_ = 0;
};

}  // namespace rt::platform
