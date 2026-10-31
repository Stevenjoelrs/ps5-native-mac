// Guest address-space arena — ported from AnyPS5 core/libs/prx/libc/src/GuestArena.cpp (GPL-2.0, commit 5507642).
//
// Port changes (native Mac, PRX-PORT step 3 foundation, item PX-VM):
//  * Built on runtime/platform (platform::Query / Reserve(FixedNoReplace) / Commit / Protect / Decommit)
//    instead of /proc/self/maps + mmap(MAP_FIXED_NOREPLACE) (Linux) or VirtualAlloc (Windows). Host mappings
//    that already sit in [ArenaStart, ApplicationAreaEnd) when the arena is created (dyld shared cache,
//    the executable, malloc zones) are discovered with platform::Query and kept as host holes, exactly as
//    AnyPS5 seeds its used set from /proc/self/maps; every other gap is reserved PROT_NONE in 1 GiB chunks,
//    and a chunk the kernel refuses (Err::NoSpace) is recorded as occupied.
//  * Protection values stay AnyPS5's Windows PAGE_* encoding at this interface (the callers pass them);
//    execute bits are dropped: guest code is recompiled AOT and guest memory is never host-executable
//    (the no-run-time-translation rule, platform/memory.hpp). PAGE_EXECUTE (execute-only) maps to read, as on x86 without PKU.
//  * Linux ASan builds shift the arena (AnyPS5's ANYPS5_ENABLE_ASAN offset 0x1000'0000'0000 is shadow on
//    aarch64; 0x3000'0000'0000 works on both hosts); detected from the compiler instead of a build flag.
//  * Addresses/sizes must be host-page multiples (16 KiB on macOS arm64); anything else throws (4 KiB
//    sub-page protection is open item R-15).
//  * Windows write-watch/section/alias APIs removed (no Windows host).
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "platform/memory.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__SANITIZE_ADDRESS__)
#define PRX_ARENA_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PRX_ARENA_ASAN 1
#endif
#endif

namespace GuestArena {
namespace {

#if defined(PRX_ARENA_ASAN) && defined(__linux__)
// Linux ASan: [8 GiB, 1 TiB) is shadow memory; 0x3000'0000'0000 is in ASan's HighMem on both x86-64
// (HighMem from 0x1000'7fff'8000) and aarch64 48-bit VA (HighMem from 0x2010'0000'0000). TSan's aarch64
// low application range already covers the unshifted arena.
constexpr std::uintptr_t GuestArenaOffset = 0x0000300000000000ull;
#else
constexpr std::uintptr_t GuestArenaOffset = 0;
#endif
constexpr std::uintptr_t ArenaStart = 0x0000000200000000ull + GuestArenaOffset;
constexpr std::uintptr_t SystemReservedStart = 0x00000007FFFFC000ull + GuestArenaOffset;
constexpr std::uintptr_t SystemReservedEnd = 0x0000001000000000ull + GuestArenaOffset;
constexpr std::uintptr_t ApplicationAreaEnd = 0x000000FC00000000ull + GuestArenaOffset;

std::uintptr_t alignUp(std::uintptr_t value, std::size_t alignment) {
    return (value + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
}

class Arena {
public:
    static Arena& Get() {
        static Arena arena;
        return arena;
    }

    bool Available() const {
        return _base != 0;
    }

    bool Contains(const void* pointer, std::size_t bytes) const {
        const auto address = reinterpret_cast<std::uintptr_t>(pointer);
        return _base != 0 && address >= _base && bytes <= _end - _base && address - _base <= (_end - _base) - bytes;
    }

    void* Allocate(std::size_t bytes, std::size_t alignment) {
        return AllocateAtOrAbove(0, bytes, alignment);
    }

    void* AllocateAtOrAbove(std::uintptr_t hint, std::size_t bytes, std::size_t alignment) {
        if (_base == 0) throw std::runtime_error("guest address space arena is unavailable");
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) throw std::invalid_argument("invalid guest arena alignment");
        std::lock_guard lock(_lock);
        if (hint >= _end) throw std::runtime_error("mapping address hint is above the guest address space arena");
        std::uintptr_t candidate = alignUp(std::max(_base, hint), alignment);
        auto it = _used.upper_bound(candidate);
        if (it != _used.begin() && std::prev(it)->second > candidate) --it;
        for (; it != _used.end(); ++it) {
            const auto& [start, end] = *it;
            if (candidate <= _end && bytes <= _end - candidate && candidate + bytes <= start) break;
            candidate = std::max(candidate, alignUp(end, alignment));
        }
        if (candidate > _end || bytes > _end - candidate) throw std::runtime_error("guest address space arena exhausted");
        _used.emplace(candidate, candidate + bytes);
        return reinterpret_cast<void*>(candidate);
    }

    std::uintptr_t HighestFree(std::size_t bytes, std::size_t alignment) {
        if (_base == 0) throw std::runtime_error("guest address space arena is unavailable");
        if (bytes == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) throw std::invalid_argument("invalid guest arena window");
        std::lock_guard lock(_lock);
        auto limit = _end;
        while (limit >= _base && bytes <= limit - _base) {
            const auto candidate = (limit - bytes) & ~(alignment - 1);
            if (candidate < _base) break;
            const auto next = _used.lower_bound(candidate + bytes);
            if (next == _used.begin() || std::prev(next)->second <= candidate) return candidate;
            limit = std::prev(next)->first;
        }
        return 0;
    }

    bool MarkUsedForCommit(const void* pointer, std::size_t bytes) {
        std::lock_guard lock(_lock);
        const auto start = reinterpret_cast<std::uintptr_t>(pointer);
        const auto end = start + bytes;
        const auto exact = _used.find(start);
        if (exact != _used.end() && exact->second >= end) return false;
        const auto next = _used.lower_bound(start);
        if ((next != _used.end() && next->first < end) || (next != _used.begin() && std::prev(next)->second > start)) {
            char message[160];
            std::snprintf(message, sizeof(message), "guest arena commit 0x%llx+0x%zx overlaps a used range", static_cast<unsigned long long>(start), bytes);
            throw std::runtime_error(message);
        }
        _used.emplace(start, end);
        return true;
    }

    void MarkUsed(const void* pointer, std::size_t bytes) {
        std::lock_guard lock(_lock);
        const auto start = reinterpret_cast<std::uintptr_t>(pointer);
        const auto next = _used.lower_bound(start);
        if ((next != _used.end() && next->first < start + bytes) || (next != _used.begin() && std::prev(next)->second > start)) {
            char message[160];
            std::snprintf(message, sizeof(message), "fixed guest mapping 0x%llx+0x%zx overlaps %s", static_cast<unsigned long long>(start), bytes, OverlapsHostRegion(start, bytes) ? "a host region in the guest arena" : "a guest arena range");
            throw std::runtime_error(message);
        }
        _used.emplace(start, start + bytes);
    }

    void Release(const void* pointer, std::size_t bytes) {
        std::lock_guard lock(_lock);
        const auto start = reinterpret_cast<std::uintptr_t>(pointer);
        const auto end = start + bytes;
        auto it = _used.upper_bound(start);
        if (it != _used.begin()) --it;
        while (it != _used.end() && it->first < end) {
            const auto rangeStart = it->first;
            const auto rangeEnd = it->second;
            if (rangeEnd <= start) {
                ++it;
                continue;
            }
            it = _used.erase(it);
            if (rangeStart < start) _used.emplace(rangeStart, start);
            if (rangeEnd > end) _used.emplace(end, rangeEnd);
        }
        for (const auto& [holeStart, holeEnd] : _holes) {
            if (holeStart < end && start < holeEnd) _used.emplace(holeStart, holeEnd);
        }
    }

private:
    Arena() { SeedHostRanges(); }

    // Port of SeedLinuxUsedRanges/ReserveFreeRanges over platform::Query and platform::Reserve.
    void SeedHostRanges() {
        namespace pf = rt::platform;
        const std::uintptr_t page = pf::PageSize();
        for (std::uintptr_t cursor = ArenaStart; cursor < ApplicationAreaEnd;) {
            pf::RegionInfo info;
            const auto status = pf::Query(cursor, &info);
            if (status.err == pf::Err::NotFound) break;
            if (!status.ok()) throw std::runtime_error("guest arena: platform::Query failed");
            if (info.base >= ApplicationAreaEnd) break;
            if (!info.mapped) {
                if (info.base <= cursor) throw std::runtime_error("guest arena: platform::Query made no progress");
                cursor = info.base;
                continue;
            }
            const auto first = std::max<std::uintptr_t>(info.base, ArenaStart) & ~(page - 1);
            const auto last = std::min<std::uintptr_t>(alignUp(info.base + info.size, page), ApplicationAreaEnd);
            if (last <= cursor) throw std::runtime_error("guest arena: platform::Query made no progress");
            if (first < last) {
                _used.emplace(first, last);
                _hostRegions.emplace_back(first, last);
            }
            cursor = last;
        }
        _used.emplace(SystemReservedStart, SystemReservedEnd);
        _hostRegions.emplace_back(SystemReservedStart, SystemReservedEnd);
        ReserveFreeRanges();
        _base = ArenaStart;
        _end = ApplicationAreaEnd;
    }

    static void TryReserve(std::vector<std::pair<std::uintptr_t, std::uintptr_t>>& occupied, std::uintptr_t from, std::uintptr_t to) {
        namespace pf = rt::platform;
        constexpr std::uintptr_t kChunk = 1ULL << 30;
        for (std::uintptr_t cursor = from; cursor < to;) {
            // Chunks end on 1 GiB boundaries so a refused chunk never swallows a neighbouring free one.
            const auto end = std::min((cursor & ~(kChunk - 1)) + kChunk, to);
            std::uint64_t address = cursor;
            const auto status = pf::Reserve(&address, end - cursor, pf::Placement::FixedNoReplace);
            if (!status.ok()) {
                if (status.err != pf::Err::NoSpace) {
                    char message[128];
                    std::snprintf(message, sizeof(message), "guest arena: cannot reserve 0x%llx+0x%llx",
                        static_cast<unsigned long long>(cursor), static_cast<unsigned long long>(end - cursor));
                    throw std::runtime_error(message);
                }
                occupied.emplace_back(cursor, end);
            }
            cursor = end;
        }
    }

    void ReserveFreeRanges() {
        std::vector<std::pair<std::uintptr_t, std::uintptr_t>> occupied;
        std::uintptr_t cursor = ArenaStart;
        for (const auto& [usedStart, usedEnd] : _used) {
            if (usedStart > ApplicationAreaEnd) break;
            if (usedStart > cursor) TryReserve(occupied, cursor, std::min(usedStart, ApplicationAreaEnd));
            if (usedEnd > cursor) cursor = usedEnd;
            if (cursor >= ApplicationAreaEnd) break;
        }
        if (cursor < ApplicationAreaEnd) TryReserve(occupied, cursor, ApplicationAreaEnd);
        for (const auto& [from, to] : occupied) {
            _used.emplace(from, to);
            _hostRegions.emplace_back(from, to);
        }
    }

    std::mutex _lock;
    std::map<std::uintptr_t, std::uintptr_t> _used;
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> _holes;
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> _hostRegions;
    std::uintptr_t _base = 0;
    std::uintptr_t _end = 0;
    bool _writeWatched = false;

public:
    std::uintptr_t Base() const { return _base; }
    std::size_t Size() const { return _end - _base; }
    bool WriteWatched() const { return _writeWatched; }
    bool OverlapsHostRegion(std::uintptr_t start, std::size_t bytes) const {
        for (const auto& [regionStart, regionEnd] : _hostRegions) {
            if (regionStart < start + bytes && start < regionEnd) return true;
        }
        return false;
    }
};

// Reserve at static-initialisation time, before host allocations can land inside the arena (AnyPS5).
const bool g_reserved = (Arena::Get(), true);

}

bool GuestArenaAvailable_nid_postfix() {
    return Arena::Get().Available();
}

bool GuestArenaContains_nid_postfix(const void* pointer, std::size_t bytes) {
    return Arena::Get().Contains(pointer, bytes);
}

void* GuestArenaAllocate_nid_postfix(std::size_t bytes, std::size_t alignment) {
    return Arena::Get().Allocate(bytes, alignment);
}

void* GuestArenaAllocateAtOrAbove_nid_postfix(std::uintptr_t hint, std::size_t bytes, std::size_t alignment) {
    return Arena::Get().AllocateAtOrAbove(hint, bytes, alignment);
}

std::uintptr_t GuestArenaHighestFree_nid_no_patch(std::size_t bytes, std::size_t alignment) {
    return Arena::Get().HighestFree(bytes, alignment);
}

void GuestArenaMarkUsed_nid_postfix(const void* pointer, std::size_t bytes) {
    Arena::Get().MarkUsed(pointer, bytes);
}

void GuestArenaRelease_nid_postfix(const void* pointer, std::size_t bytes) {
    Arena::Get().Release(pointer, bytes);
}

void GuestArenaRange_nid_postfix(std::uintptr_t* base, std::size_t* bytes) {
    *base = Arena::Get().Base();
    *bytes = Arena::Get().Size();
}

namespace {

std::invalid_argument OutsideArena(const char* operation, const void* pointer, std::size_t bytes) {
    char message[128];
    std::snprintf(message, sizeof(message), "%s 0x%llx+0x%zx outside the guest arena", operation, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(pointer)), bytes);
    return std::invalid_argument(message);
}

}

namespace {
rt::platform::Prot HostProtection(std::uint32_t windowsProtection) {
    namespace pf = rt::platform;
    switch (windowsProtection) {
    case 0x01: return pf::ProtNone;
    case 0x02: return pf::ProtRead;
    case 0x04: return pf::ProtReadWrite;
    case 0x08: return pf::ProtReadWrite;
    case 0x10: return pf::ProtRead;   // execute-only: readable (x86 without PKU); never host-executable
    case 0x20: return pf::ProtRead;
    case 0x40: return pf::ProtReadWrite;
    default: throw std::runtime_error("guest arena: unmapped protection value");
    }
}

void Check(rt::platform::Status status, const char* what) {
    // Lack of backing memory is the one failure callers recover from (the guest heap turns it into
    // std::bad_alloc, libkernel into ENOMEM), so it is a std::system_error(ENOMEM) like AnyPS5's mmap path.
    if (status.err == rt::platform::Err::NoMemory) throw std::system_error(std::make_error_code(std::errc::not_enough_memory), what);
    if (!status.ok()) {
        char message[96];
        std::snprintf(message, sizeof(message), "%s failed (platform error %d)", what, static_cast<int>(status.err));
        throw std::runtime_error(message);
    }
}
}

void GuestArenaSetProtection_nid_postfix(std::uintptr_t address, std::size_t bytes, std::uint32_t protection) {
    if (!Arena::Get().Contains(reinterpret_cast<void*>(address), bytes)) throw OutsideArena("set protection", reinterpret_cast<void*>(address), bytes);
    Check(rt::platform::Protect(address, bytes, HostProtection(protection)), "guest arena protection");
}

void GuestArenaCommit_nid_postfix(void* pointer, std::size_t bytes, std::uint32_t protection, std::size_t granule) {
    (void)granule;
    if (!Arena::Get().Contains(pointer, bytes)) throw OutsideArena("commit", pointer, bytes);
    const bool marked = Arena::Get().MarkUsedForCommit(pointer, bytes);
    try {
        Check(rt::platform::Commit(reinterpret_cast<std::uintptr_t>(pointer), bytes, HostProtection(protection)), "guest arena commit");
    } catch (...) {
        if (marked) Arena::Get().Release(pointer, bytes);
        throw;
    }
}

void GuestArenaReset_nid_postfix(void* pointer, std::size_t bytes) {
    if (!Arena::Get().Contains(pointer, bytes)) throw OutsideArena("reset", pointer, bytes);
    Check(rt::platform::Decommit(reinterpret_cast<std::uintptr_t>(pointer), bytes), "guest arena reset");
}

bool GuestArenaWriteWatched_nid_postfix() {
    return Arena::Get().WriteWatched();
}

namespace {
std::atomic<GuestArenaHostAccessHook> hostAccessHook{nullptr};
std::atomic<GuestArenaHostAccessHook> hostAccessEndHook{nullptr};
}

bool GuestArenaSetHostAccessHook_nid_postfix(GuestArenaHostAccessHook hook) {
    hostAccessHook.store(hook, std::memory_order_release);
    return true;
}

bool GuestArenaSetHostAccessEndHook_nid_postfix(GuestArenaHostAccessHook hook) {
    hostAccessEndHook.store(hook, std::memory_order_release);
    return true;
}

bool GuestArenaBeginHostWrite_nid_postfix(void* pointer, std::size_t bytes) {
    if (const auto hook = hostAccessHook.load(std::memory_order_acquire); hook != nullptr && pointer != nullptr && bytes != 0) hook(pointer, bytes);
    GuestWriteWatch::GuestWriteWatchBeginHostWrite_nid_postfix(pointer, bytes);
    return true;
}

void GuestArenaEndHostWrite_nid_postfix(void* pointer, std::size_t bytes) {
    GuestWriteWatch::GuestWriteWatchEndHostWrite_nid_postfix(pointer, bytes);
    if (const auto hook = hostAccessEndHook.load(std::memory_order_acquire); hook != nullptr && pointer != nullptr && bytes != 0) hook(pointer, bytes);
}

namespace {

std::atomic<SharedBackingResolver> sharedBackingResolver{nullptr};
std::atomic<SharedBackingWriter> sharedBackingWriter{nullptr};

}

void GuestArenaSetSharedBacking_nid_postfix(SharedBackingResolver resolver) {
    sharedBackingResolver.store(resolver, std::memory_order_release);
}

void GuestArenaSetSharedBackingWriter_nid_no_patch(SharedBackingWriter writer) {
    sharedBackingWriter.store(writer, std::memory_order_release);
}

bool GuestArenaWriteSharedBacking_nid_no_patch(std::uintptr_t address, const void* source, std::size_t bytes) {
    const auto writer = sharedBackingWriter.load(std::memory_order_acquire);
    return writer != nullptr && writer(address, source, bytes);
}

bool GuestArenaSharedBacking_nid_postfix(std::uintptr_t address, std::size_t bytes, int* file, std::uint64_t* offset) {
    const auto resolver = sharedBackingResolver.load(std::memory_order_acquire);
    return resolver != nullptr && resolver(address, bytes, file, offset);
}

}
