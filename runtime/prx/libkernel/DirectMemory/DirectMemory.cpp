// Direct / flexible / anonymous guest memory — ported from AnyPS5
// core/libs/prx/libkernel/DirectMemory/DirectMemory.cpp (GPL-2.0, commit 5507642).
//
// Port changes (native Mac, PRX-PORT, item P-22 / PX-VM):
//  * Every guest mapping lives in libc's guest arena (GuestArena.cpp, PS5 application area
//    0x2'0000'0000..0xFC'0000'0000, reserved PROT_NONE at start-up). The arena does the address-space
//    bookkeeping; the host side is runtime/platform: Commit (fresh zero-filled private pages, replacing),
//    Decommit (back to reserved/no-access, contents dropped), Protect, and SharedMemory views. There is no
//    fallback outside the arena (AnyPS5's /proc/self/maps + MAP_FIXED_NOREPLACE and aligned-mmap paths
//    are gone): a guest mapping outside the PS5 area would break guest code that assumes it.
//  * Physical (direct) memory is one platform::SharedMemory object of DIRECT_MEMORY_SIZE (13.5 GiB; Linux
//    memfd, macOS 1 GiB named Mach memory entries), created on the first allocation and committed lazily
//    by the host. Guest views are SharedMemory::Map(FixedReplace) inside the arena, so every alias of a
//    physical page shares it (sceKernelMapDirectMemory aliasing). One host-only read/write view of the
//    whole object (outside the arena) zeroes re-used physical pages and serves host writes into
//    read-only guest views (GuestArenaWriteSharedBacking). Unmapping a view = Decommit (the arena keeps the
//    range reserved, no window where a host allocation could land in it).
//  * Page size: PS5_PAGE_SIZE is 16 KiB, which equals the macOS arm64 host page and is a multiple of the
//    Linux 4 KiB test-host page, so every guest map/protect unit is a whole number of host pages; a host
//    with larger pages is refused at start-up. Guest calls with 4 KiB-granular (x86 page) arguments are
//    rounded/validated to 16 KiB exactly as AnyPS5 and the PS5 kernel do (mprotect rounds out; map/unmap
//    require 16 KiB multiples -> EINVAL). Guest stack protections use the host page size.
//  * Protection: guest PROT_EXEC is recorded (VirtualQuery, g_protections) but never given to the host:
//    guest code is recompiled AOT (the no-run-time-translation rule), so exec maps to read. GPU read/write bits map to CPU
//    read/write as in AnyPS5 (unified memory). The direct-memory type (WB/WC/UC/GPU) is recorded per
//    mapping and per physical block; Apple unified memory has one cache mode, so it does not change the
//    host mapping.
//  * File-backed guest mmap uses POSIX mmap(MAP_FIXED) on the host descriptor over the arena reservation
//    (both hosts); unmapping it re-reserves via Decommit.
//  * Write watching is AnyPS5's optional Linux/Windows feature; this build runs it in the "unavailable"
//    configuration (PX-WWATCH), so the Register calls are made only when GuestWriteWatchAvailable().
//  * AnyPS5's Linux-only SharedBacking resolver (dup of the memfd for Vulkan external-memory import) is not
//    registered: the Metal backend wraps guest virtual memory directly (GX-MEM), and macOS backing chunks
//    are Mach ports, not descriptors. GuestArenaSharedBacking therefore answers "no descriptor backing",
//    AnyPS5's answer on Windows.
//  * Guest image segments are registered by the loader (GuestAllocationsRegisterImage, PX-LOADER) instead
//    of AnyPS5's lazy RegisterMainImage inside mprotect.
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "rt/guest_call.hpp"
#include <atomic>
#include <pthread.h>
#include <algorithm>
#include <cerrno>
#include <iterator>
#include <map>
#include <mutex>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <memory>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/memory.hpp"

namespace {

constexpr int GuestMapFixedFlag = 0x10;
constexpr int GuestProtGpuReadWrite = 0x30;


void ValidateLength(size_t len) {
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0) {
        // return SCE_KERNEL_ERROR_EINVAL;
        throw std::invalid_argument("Memory length must be a positive multiple of the guest page size");
    }
}

size_t ValidateAlignment(size_t alignment) {
    if (alignment == 0) return PS5_PAGE_SIZE;
    if (alignment < PS5_PAGE_SIZE || (alignment & (alignment - 1)) != 0) {
        // return SCE_KERNEL_ERROR_EINVAL;
        throw std::invalid_argument("Memory alignment must be a power of two no smaller than the guest page size");
    }
    return alignment;
}

void ValidateRange(const void* addr, size_t len, size_t alignment) {
    ValidateLength(len);
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    if (!addr || (start & (alignment - 1)) != 0 || len > std::numeric_limits<std::uintptr_t>::max() - start) {
        // return SCE_KERNEL_ERROR_EINVAL;
        throw std::invalid_argument("Invalid memory address, alignment or range");
    }
}

namespace pf = rt::platform;

// Guest SCE protection -> host protection. CPU read 0x1, write 0x2, exec 0x4 (recorded only, never host
// exec), GPU read 0x10/0x100, GPU write 0x20/0x200 (CPU-visible on unified memory, as in AnyPS5).
pf::Prot HostProtFromSce(int prot) {
    if ((prot & ~0x3F7) != 0) {
        // return SCE_KERNEL_ERROR_EINVAL;
        throw std::invalid_argument("Unsupported memory protection bits: " + std::to_string(prot));
    }
    std::uint32_t result = pf::ProtNone;
    if (prot & 0x113) result |= pf::ProtRead;
    if (prot & 0x222) result |= pf::ProtReadWrite;
    if (prot & 4) result |= pf::ProtRead;
    return static_cast<pf::Prot>(result);
}

int PosixProt(pf::Prot prot) {
    return ((prot & pf::ProtRead) ? PROT_READ : 0) | ((prot & pf::ProtWrite) ? PROT_WRITE : 0);
}

void Check(pf::Status status, const char* what) {
    if (status.ok()) return;
    if (status.err == pf::Err::NoMemory) throw std::system_error(std::make_error_code(std::errc::not_enough_memory), what);
    char message[128];
    std::snprintf(message, sizeof(message), "%s failed (platform %s, os code %d)", what, pf::ErrName(status.err), status.os_code);
    throw std::runtime_error(message);
}

// Guest units are 16 KiB; every host this build supports has a page size that divides it.
const bool g_pageSizeChecked = [] {
    if (PS5_PAGE_SIZE % pf::PageSize() != 0) throw std::runtime_error("host page size does not divide the 16 KiB PS5 page");
    return true;
}();

void RequireArena(const void* addr, size_t len) {
    if (!GuestArena::GuestArenaContains_nid_postfix(addr, len)) {
        char message[128];
        std::snprintf(message, sizeof(message), "guest mapping %p+0x%zx is outside the guest address space arena", addr, len);
        throw std::invalid_argument(message);
    }
}

// Fresh zero-filled private pages over [addr, addr+len) (replacing whatever view was there).
void HostCommit(void* addr, size_t len, pf::Prot prot) {
    RequireArena(addr, len);
    Check(pf::Commit(reinterpret_cast<std::uintptr_t>(addr), len, prot), "guest memory commit");
}

// Back to the arena's reserved, no-access state (drops private pages and shared views alike).
void HostDecommit(void* addr, size_t len) {
    RequireArena(addr, len);
    Check(pf::Decommit(reinterpret_cast<std::uintptr_t>(addr), len), "guest memory decommit");
}

void HostProtect(const void* addr, size_t len, pf::Prot prot) {
    Check(pf::Protect(reinterpret_cast<std::uintptr_t>(addr), len, prot), "guest memory protection");
}

void WriteWatchRegister(const void* addr, size_t len) {
    if (GuestWriteWatch::GuestWriteWatchAvailable_nid_postfix()) GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(addr, len);
}

bool TraceEnabled() {
    static const bool enabled = std::getenv("APS5_TRACE_MEMORY") != nullptr;
    return enabled;
}

void Trace(const char* format, ...) {
    if (!TraceEnabled()) return;
    va_list args;
    va_start(args, format);
    std::fprintf(stderr, "[memory] ");
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    va_end(args);
}

// The 13.5 GiB physical pool: one shared object, created on the first allocation, plus a host-only
// read/write view of all of it (outside the guest arena).
class DirectMemoryObject {
public:
    static DirectMemoryObject& Get() {
        static DirectMemoryObject object;
        return object;
    }

    const pf::SharedMemory& Memory() const { return memory; }
    std::byte* HostView() const { return hostView; }

    // Zero the pages of [start, start+bytes) that an earlier allocation used (fresh ones are zero).
    void ZeroReused(std::uint64_t start, std::size_t bytes) {
        const auto first = start / PS5_PAGE_SIZE;
        const auto count = bytes / PS5_PAGE_SIZE;
        for (std::size_t page = 0; page < count;) {
            if (!used[first + page]) {
                used[first + page] = true;
                ++page;
                continue;
            }
            std::size_t run = 0;
            while (page + run < count && used[first + page + run]) ++run;
            std::memset(hostView + (first + page) * PS5_PAGE_SIZE, 0, run * PS5_PAGE_SIZE);
            page += run;
        }
    }

private:
    DirectMemoryObject() : used(DIRECT_MEMORY_SIZE / PS5_PAGE_SIZE) {
        Check(pf::SharedMemory::Create(DIRECT_MEMORY_SIZE, &memory), "create direct memory backing");
        std::uint64_t address = 0;
        Check(memory.Map(0, DIRECT_MEMORY_SIZE, &address, pf::Placement::Anywhere, pf::ProtReadWrite), "map the host view of direct memory");
        hostView = reinterpret_cast<std::byte*>(address);
    }

    pf::SharedMemory memory;
    std::byte* hostView = nullptr;
    std::vector<bool> used;  // guarded by g_directLock (every caller holds it)
};

class PhysicalBacking {
public:
    PhysicalBacking(std::size_t bytes, int memoryType, std::uint64_t start) : memoryType(memoryType), bytes(bytes), fileOffset(start) {
        DirectMemoryObject::Get().ZeroReused(start, bytes);
    }

    int MemoryType() const { return memoryType; }

    void* HostWriteData(std::uint64_t offset, std::size_t length) {
        if (offset > bytes || length > bytes - offset) return nullptr;
        return DirectMemoryObject::Get().HostView() + fileOffset + offset;
    }
    std::uint64_t FileOffset() const { return fileOffset; }

    PhysicalBacking(const PhysicalBacking&) = delete;
    PhysicalBacking& operator=(const PhysicalBacking&) = delete;

    void Map(std::uintptr_t address, std::size_t length, std::uint64_t offset, pf::Prot protection) const {
        RequireArena(reinterpret_cast<void*>(address), length);
        std::uint64_t placed = address;
        Check(DirectMemoryObject::Get().Memory().Map(fileOffset + offset, length, &placed, pf::Placement::FixedReplace, protection), "map direct memory backing");
    }

private:
    int memoryType;
    std::size_t bytes;
    std::uint64_t fileOffset;
};

struct PhysicalPage {
    std::shared_ptr<PhysicalBacking> backing;
    std::uint64_t offset;
    int memoryType;  // current type of this physical page (allocation type, changed by mtypeprotect)
};

std::mutex g_directLock;
std::map<std::uint64_t, PhysicalPage> g_physPages;

struct DirectMapping {
    std::uintptr_t end;
    std::uint64_t phys;
    int memoryType;
    std::shared_ptr<PhysicalBacking> backing;
};

std::map<std::uintptr_t, DirectMapping> g_directMappings;
struct PhysicalSpan {
    std::uint64_t end;
    std::vector<std::uintptr_t> bases;
};

std::map<std::uint64_t, PhysicalSpan> g_physicalSpans;

void SplitPhysicalSpan(std::uint64_t at) {
    auto span = g_physicalSpans.upper_bound(at);
    if (span == g_physicalSpans.begin()) return;
    --span;
    if (span->first == at || span->second.end <= at) return;
    g_physicalSpans.emplace_hint(std::next(span), at, PhysicalSpan{span->second.end, span->second.bases});
    span->second.end = at;
}

std::map<std::uintptr_t, DirectMapping>::iterator InsertMapping(std::uintptr_t base, DirectMapping mapping) {
    const auto [inserted, added] = g_directMappings.emplace(base, std::move(mapping));
    if (!added) throw std::runtime_error("direct mapping inserted over a live one");
    const auto first = inserted->second.phys;
    const auto last = first + (inserted->second.end - base);
    SplitPhysicalSpan(first);
    SplitPhysicalSpan(last);
    auto span = g_physicalSpans.lower_bound(first);
    for (auto cursor = first; cursor < last; ++span) {
        if (span == g_physicalSpans.end() || span->first > cursor) span = g_physicalSpans.emplace_hint(span, cursor, PhysicalSpan{span == g_physicalSpans.end() ? last : std::min(last, span->first), {}});
        auto& bases = span->second.bases;
        bases.insert(std::upper_bound(bases.begin(), bases.end(), base), base);
        cursor = span->second.end;
    }
    return inserted;
}

std::map<std::uintptr_t, DirectMapping>::iterator RemoveMapping(std::map<std::uintptr_t, DirectMapping>::iterator mapping) {
    const auto base = mapping->first;
    const auto first = mapping->second.phys;
    const auto last = first + (mapping->second.end - base);
    for (auto span = g_physicalSpans.lower_bound(first); span != g_physicalSpans.end() && span->first < last;) {
        auto& bases = span->second.bases;
        bases.erase(std::lower_bound(bases.begin(), bases.end(), base));
        span = bases.empty() ? g_physicalSpans.erase(span) : std::next(span);
    }
    for (auto span = g_physicalSpans.lower_bound(first); span != g_physicalSpans.end() && span->first <= last;) {
        if (span != g_physicalSpans.begin()) {
            const auto before = std::prev(span);
            if (before->second.end == span->first && before->second.bases == span->second.bases) {
                before->second.end = span->second.end;
                span = g_physicalSpans.erase(span);
                continue;
            }
        }
        ++span;
    }
    return g_directMappings.erase(mapping);
}

std::vector<std::uintptr_t> MappingsSharingPhys(std::uint64_t first, std::uint64_t last) {
    std::vector<std::uintptr_t> bases;
    for (auto span = g_physicalSpans.lower_bound(first); span != g_physicalSpans.end() && span->first < last; ++span) bases.insert(bases.end(), span->second.bases.begin(), span->second.bases.end());
    if (auto span = g_physicalSpans.lower_bound(first); span != g_physicalSpans.begin() && (--span)->second.end > first) bases.insert(bases.end(), span->second.bases.begin(), span->second.bases.end());
    std::sort(bases.begin(), bases.end());
    bases.erase(std::unique(bases.begin(), bases.end()), bases.end());
    return bases;
}

void EraseMappings(std::uintptr_t start, std::uintptr_t end) {
    auto it = g_directMappings.lower_bound(start);
    if (it != g_directMappings.begin() && std::prev(it)->second.end > start) --it;
    while (it != g_directMappings.end() && it->first < end) {
        const auto base = it->first;
        const auto mapping = it->second;
        it = RemoveMapping(it);
        if (base < start) InsertMapping(base, DirectMapping{start, mapping.phys, mapping.memoryType, mapping.backing});
        if (mapping.end > end) it = InsertMapping(end, DirectMapping{mapping.end, mapping.phys + end - base, mapping.memoryType, mapping.backing});
    }
}

void ErasePhysMappings(std::uint64_t first, std::uint64_t last) {
    for (const auto base : MappingsSharingPhys(first, last)) {
        const auto it = g_directMappings.find(base);
        if (it == g_directMappings.end()) continue;
        const auto mapping = it->second;
        const auto mappingLast = mapping.phys + (mapping.end - base);
        if (mapping.phys >= last || mappingLast <= first) continue;
        RemoveMapping(it);
        if (mapping.phys < first) {
            const auto keep = first - mapping.phys;
            InsertMapping(base, DirectMapping{base + keep, mapping.phys, mapping.memoryType, mapping.backing});
        }
        if (mappingLast > last) {
            const auto skip = last - mapping.phys;
            InsertMapping(base + skip, DirectMapping{mapping.end, last, mapping.memoryType, mapping.backing});
        }
    }
}


void ValidatePhysicalRange(std::uint64_t phys, std::size_t len) {
    for (std::size_t offset = 0; offset < len; offset += PS5_PAGE_SIZE) {
        if (!g_physPages.contains(phys + offset)) {
            char message[160];
            std::snprintf(message, sizeof(message), "direct memory range 0x%llx+0x%zx references unallocated physical page 0x%llx", static_cast<unsigned long long>(phys), len, static_cast<unsigned long long>(phys + offset));
            throw std::invalid_argument(message);
        }
    }
}

void WatchMapping(std::uintptr_t address, std::size_t len) {
    if (!GuestWriteWatch::GuestWriteWatchAvailable_nid_postfix()) return;
    GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(reinterpret_cast<const void*>(address), len);
    const auto end = address + len;
    for (auto added = g_directMappings.lower_bound(address); added != g_directMappings.end() && added->first < end; ++added) {
        const auto addedPhys = added->second.phys;
        const auto addedPhysEnd = addedPhys + (added->second.end - added->first);
        for (const auto base : MappingsSharingPhys(addedPhys, addedPhysEnd)) {
            const auto& other = g_directMappings.at(base);
            if ((base >= address && base < end) || other.backing != added->second.backing) continue;
            const auto first = std::max(addedPhys, other.phys);
            const auto last = std::min(addedPhysEnd, other.phys + (other.end - base));
            if (first >= last) continue;
            GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(reinterpret_cast<const void*>(added->first + (first - addedPhys)), last - first);
            GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(reinterpret_cast<const void*>(base + (first - other.phys)), last - first);
        }
    }
}

bool WriteSharedBacking(std::uintptr_t address, const void* source, std::size_t bytes) {
    if (bytes == 0 || bytes > std::numeric_limits<std::uintptr_t>::max() - address) return false;
    std::lock_guard lock(g_directLock);
    const auto next = g_directMappings.upper_bound(address);
    if (next == g_directMappings.begin()) return false;
    struct WriteSpan {
        void* destination;
        std::size_t bytes;
    };
    std::vector<WriteSpan> spans;
    const auto end = address + bytes;
    auto it = std::prev(next);
    for (auto cursor = address; cursor < end; ++it) {
        if (it == g_directMappings.end() || it->first > cursor || cursor >= it->second.end) return false;
        const auto physical = it->second.phys + (cursor - it->first);
        const auto page = g_physPages.find(physical - physical % PS5_PAGE_SIZE);
        if (page == g_physPages.end() || page->second.backing != it->second.backing) return false;
        const auto offset = page->second.offset + physical % PS5_PAGE_SIZE;
        const auto length = std::min(end, it->second.end) - cursor;
        auto* destination = it->second.backing->HostWriteData(offset, length);
        if (destination == nullptr) return false;
        spans.push_back({destination, length});
        cursor += length;
    }
    auto* input = static_cast<const std::byte*>(source);
    for (const auto& span : spans) {
        std::memcpy(span.destination, input, span.bytes);
        input += span.bytes;
    }
    return true;
}

void AddMapping(std::uintptr_t address, std::size_t len, std::uint64_t phys, pf::Prot nativeProt) {
    ValidatePhysicalRange(phys, len);
    EraseMappings(address, address + len);
    for (std::size_t offset = 0; offset < len;) {
        const auto& page = g_physPages.at(phys + offset);
        std::size_t bytes = PS5_PAGE_SIZE;
        while (offset + bytes < len) {
            const auto& next = g_physPages.at(phys + offset + bytes);
            if (next.backing != page.backing || next.offset != page.offset + bytes || next.memoryType != page.memoryType) break;
            bytes += PS5_PAGE_SIZE;
        }
        page.backing->Map(address + offset, bytes, page.offset, nativeProt);
        // A new view takes the physical pages' current type (review P-1: it took the allocation-time type).
        InsertMapping(address + offset, DirectMapping{address + offset + bytes, phys + offset, page.memoryType, page.backing});
        offset += bytes;
    }
    WatchMapping(address, len);
}

// AnyPS5 Windows checks pins on the committed span around a range here (VirtualAlloc granularity); on
// POSIX hosts the registry's own RequireUnpinned in Protect/Unmap covers the exact range (AnyPS5 Linux).
void RequireResidentUnpinned(GuestAllocations::Mutation& mutation, std::uintptr_t address, std::size_t len) {
    static_cast<void>(mutation);
    static_cast<void>(address);
    static_cast<void>(len);
}

void RequireAliasesUnpinned(GuestAllocations::Mutation& mutation, std::uint64_t phys, std::size_t len) {
    static_cast<void>(mutation);
    static_cast<void>(phys);
    static_cast<void>(len);
}

// Diagnostic (perf2 OOM hunt): APS5_TRACE_REMAP_STACK=<N> prints the guest call chain (rip of the crossing,
// [rsp], then the rbp frame chain) of every Nth fixed remap, so a runaway guest allocator can be attributed to a
// guest function/thread. Off by default; costs one getenv when off.
void TraceRemapStack(std::size_t len, int prot) {
    static const long every = [] {
        const char* v = std::getenv("APS5_TRACE_REMAP_STACK");
        return v ? std::strtol(v, nullptr, 0) : 0L;
    }();
    if (every <= 0) return;
    static std::atomic<unsigned long> count{0};
    const auto n = count.fetch_add(1, std::memory_order_relaxed);
    if (n % static_cast<unsigned long>(every) != 0) return;
    if (!rt::guest::HaveBridge()) return;
    const rt::guest::State* s = rt::guest::CurrentState("remap stack");
    if (s == nullptr) return;
    std::uint64_t low = 0, high = 0;
    if (!rt::guest::CurrentGuestStack("remap stack", &low, &high)) { low = 0; high = 0; }
    char host[64] = {};
    pthread_getname_np(pthread_self(), host, sizeof host);
    std::uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    char line[1024];
    int at = std::snprintf(line, sizeof line, "[remap-stack] #%lu tid=%llu host='%s' len=0x%zx prot=0x%x rip=0x%llx", n,
                           static_cast<unsigned long long>(tid), host, len, prot, static_cast<unsigned long long>(s->rip));
    const std::uint64_t rsp = s->r[RT_GS_RSP];
    if (rsp >= low && rsp + 8 <= high) at += std::snprintf(line + at, sizeof line - at, " [rsp]=0x%llx", static_cast<unsigned long long>(*reinterpret_cast<const std::uint64_t*>(rsp)));
    std::uint64_t rbp = s->r[RT_GS_RBP];
    at += std::snprintf(line + at, sizeof line - at, " fp:");
    for (int i = 0; i < 24 && rbp >= low && rbp + 16 <= high && at < static_cast<int>(sizeof line) - 24; ++i) {
        const auto* frame = reinterpret_cast<const std::uint64_t*>(rbp);
        at += std::snprintf(line + at, sizeof line - at, " 0x%llx", static_cast<unsigned long long>(frame[1]));
        if (frame[0] <= rbp) break;
        rbp = frame[0];
    }
    std::fprintf(stderr, "%s\n", line);
    // Raw scan: every qword in the first 8 KiB above rsp that points into the eboot text segment (frame pointers
    // are not reliable in this build); filter offline for values that follow a call instruction.
    static const std::uint64_t textLo = [] { const char* v = std::getenv("APS5_TRACE_REMAP_TEXT_LO"); return v ? std::strtoull(v, nullptr, 0) : 0x10000000000ull; }();
    static const std::uint64_t textHi = [] { const char* v = std::getenv("APS5_TRACE_REMAP_TEXT_HI"); return v ? std::strtoull(v, nullptr, 0) : 0x10005760000ull; }();
    if (rsp < low || rsp >= high) return;
    char scan[4096];
    int sat = std::snprintf(scan, sizeof scan, "[remap-scan] #%lu tid=%llu:", n, static_cast<unsigned long long>(tid));
    const std::uint64_t end = std::min<std::uint64_t>(high, rsp + 0x2000);
    for (std::uint64_t p = rsp & ~7ull; p + 8 <= end && sat < static_cast<int>(sizeof scan) - 24; p += 8) {
        const std::uint64_t v = *reinterpret_cast<const std::uint64_t*>(p);
        if (v >= textLo && v < textHi) sat += std::snprintf(scan + sat, sizeof scan - sat, " %llx@%llx", static_cast<unsigned long long>(v - textLo), static_cast<unsigned long long>(p - rsp));
    }
    std::fprintf(stderr, "%s\n", scan);
}

bool RemapFixedIntoRegistered(GuestAllocations::Mutation& mutation, void* addr, size_t len, int prot, int flags, int64_t physStart = -1) {
    constexpr int GuestMapFixed = 0x10;
    constexpr int GuestMapNoOverwrite = 0x80;
    if (addr == nullptr || (flags & GuestMapFixed) == 0 || (flags & GuestMapNoOverwrite) != 0 || !mutation.Covers(addr, len)) return false;
    ValidateRange(addr, len, PS5_PAGE_SIZE);
    RequireResidentUnpinned(mutation, reinterpret_cast<std::uintptr_t>(addr), len);
    if (physStart >= 0) RequireAliasesUnpinned(mutation, static_cast<std::uint64_t>(physStart), len);
    Trace("remap fixed %p+0x%zx prot=0x%x phys=0x%llx", addr, len, prot, static_cast<long long>(physStart));
    TraceRemapStack(len, prot);
    const auto nativeProtection = HostProtFromSce(prot);
    mutation.Protect(addr, len, (prot & 3) != 0, (prot & 2) != 0, (prot & GuestProtGpuReadWrite) != 0, [&] {
        const auto address = reinterpret_cast<std::uintptr_t>(addr);
        std::lock_guard lock(g_directLock);
        if (physStart >= 0) {
            AddMapping(address, len, static_cast<std::uint64_t>(physStart), nativeProtection);
        } else {
            EraseMappings(address, address + len);
            HostCommit(addr, len, nativeProtection);
            WriteWatchRegister(addr, len);
        }
    });
    if ((prot & GuestProtGpuReadWrite) != 0) mutation.NoteGpuMapping(addr, len);
    return true;
}

void Unmap(void* addr, size_t len) {
    HostDecommit(addr, len);
    GuestArena::GuestArenaRelease_nid_postfix(addr, len);
    GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(addr, len);
}

// Place [addr, addr+len) in the guest arena and give it host protection `prot` (ProtNone = reserved only).
void* MapPlaced(void* addr, size_t len, pf::Prot prot, int flags, size_t alignment) {
    ValidateLength(len);
    alignment = ValidateAlignment(alignment);
    constexpr int GuestMapFixed = 0x10;
    constexpr int GuestMapNoOverwrite = 0x80;
    constexpr int GuestMapNoCoalesce = 0x400000;
    constexpr int SupportedFlags = GuestMapFixed | GuestMapNoOverwrite | GuestMapNoCoalesce;
    if ((flags & ~SupportedFlags) != 0) {
        char message[64];
        std::snprintf(message, sizeof(message), "Unsupported memory mapping flags 0x%x", flags);
        throw std::invalid_argument(message);
    }
    void* placed = nullptr;
    if ((flags & GuestMapFixed) != 0) {
        ValidateRange(addr, len, alignment);
        RequireArena(addr, len);
        GuestArena::GuestArenaMarkUsed_nid_postfix(addr, len);
        placed = addr;
    } else if (addr) {
        placed = GuestArena::GuestArenaAllocateAtOrAbove_nid_postfix(reinterpret_cast<std::uintptr_t>(addr), len, alignment);
    } else {
        placed = GuestArena::GuestArenaAllocate_nid_postfix(len, alignment);
    }
    try {
        // ProtNone: make sure the range is reserved/no-access even if an earlier owner left pages there.
        if (prot != pf::ProtNone) HostCommit(placed, len, prot);
        else HostDecommit(placed, len);
    } catch (...) {
        GuestArena::GuestArenaRelease_nid_postfix(placed, len);
        throw;
    }
    return placed;
}

struct ProtectedRange {
    std::uintptr_t end;
    int prot;
};
std::mutex g_protectionLock;
std::map<std::uintptr_t, ProtectedRange> g_protections;

void EraseProtections(std::uintptr_t start, std::uintptr_t end) {
    auto it = g_protections.lower_bound(start);
    if (it != g_protections.begin() && std::prev(it)->second.end > start) --it;
    while (it != g_protections.end() && it->first < end) {
        const auto rangeStart = it->first;
        const auto range = it->second;
        it = g_protections.erase(it);
        if (rangeStart < start) g_protections.emplace(rangeStart, ProtectedRange{start, range.prot});
        if (range.end > end) it = g_protections.emplace(end, ProtectedRange{range.end, range.prot}).first;
    }
}

std::mutex g_reservationLock;
std::map<std::uintptr_t, std::uintptr_t> g_reservations;

void EraseReservations(const void* addr, size_t len) {
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    const auto end = start + len;
    std::lock_guard lock(g_reservationLock);
    auto it = g_reservations.lower_bound(start);
    if (it != g_reservations.begin() && std::prev(it)->second > start) --it;
    while (it != g_reservations.end() && it->first < end) {
        const auto rangeStart = it->first;
        const auto rangeEnd = it->second;
        it = g_reservations.erase(it);
        if (rangeStart < start) g_reservations.emplace(rangeStart, start);
        if (rangeEnd > end) it = g_reservations.emplace(end, rangeEnd).first;
    }
}

void RecordReservation(const void* addr, size_t len) {
    EraseReservations(addr, len);
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    std::lock_guard lock(g_reservationLock);
    g_reservations.emplace(start, start + len);
}

void RecordProtection(const void* addr, size_t len, int prot) {
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    std::lock_guard lock(g_protectionLock);
    EraseProtections(start, start + len);
    if (prot >= 0) g_protections.emplace(start, ProtectedRange{start + len, prot});
}

void* MapAligned(void* addr, size_t len, pf::Prot prot, int flags, size_t alignment) {
    void* mapped = MapPlaced(addr, len, prot, flags, alignment);
    WriteWatchRegister(mapped, len);
    return mapped;
}

void ValidateOutput(void** addr) {
    if (!addr) {
        // return SCE_KERNEL_ERROR_EINVAL;
        throw std::invalid_argument("Null memory mapping output");
    }
}

}

bool Reserved(const void* addr, size_t len) {
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    const auto end = start + len;
    std::lock_guard lock(g_reservationLock);
    auto it = g_reservations.upper_bound(start);
    if (it == g_reservations.begin()) return false;
    auto cursor = start;
    for (--it; it != g_reservations.end() && it->first <= cursor; ++it) {
        cursor = std::max(cursor, it->second);
        if (cursor >= end) return true;
    }
    return false;
}

void UnmapRegistered(GuestAllocations::Mutation& mutation, void* addr, size_t len) {
    RequireResidentUnpinned(mutation, reinterpret_cast<std::uintptr_t>(addr), len);
    mutation.Unmap(addr, len, [&](const void* piece, std::size_t pieceBytes, const void* allocation, bool last) {
        auto* pieceAddress = const_cast<void*>(piece);
        static_cast<void>(allocation);
        static_cast<void>(last);
        std::lock_guard lock(g_directLock);
        EraseMappings(reinterpret_cast<std::uintptr_t>(piece), reinterpret_cast<std::uintptr_t>(piece) + pieceBytes);
        Unmap(pieceAddress, pieceBytes);
    });
    EraseReservations(addr, len);
    RecordProtection(addr, len, -1);
    ForgetVirtualRangeNames(reinterpret_cast<std::uintptr_t>(addr), len);
}

void ReplaceFixedOverlap(GuestAllocations::Mutation& mutation, void* addr, size_t len, int flags) {
    constexpr int GuestMapNoOverwrite = 0x80;
    if (addr == nullptr || (flags & GuestMapFixedFlag) == 0) return;
    if ((flags & GuestMapNoOverwrite) == 0 && mutation.Overlaps(addr, len)) UnmapRegistered(mutation, addr, len);
    mutation.RequireAvailable(addr, len);
}

bool FixedNoOverwriteConflict(const GuestAllocations::Mutation& mutation, void* addr, size_t len, int flags) {
    constexpr int GuestMapNoOverwrite = 0x80;
    if (addr == nullptr || (flags & GuestMapFixedFlag) == 0 || (flags & GuestMapNoOverwrite) == 0) return false;
    return mutation.Overlaps(addr, len) && !Reserved(addr, len);
}

int PlaceHintInReservation(void* addr, size_t len, int flags) {
    if (addr == nullptr || (flags & GuestMapFixedFlag) != 0 || !Reserved(addr, len)) return flags;
    return flags | GuestMapFixedFlag;
}

int DoMapDirect(void** addr, size_t len, int prot, int flags, int64_t physStart, size_t alignment) {
    ValidateOutput(addr);
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0) return SCE_KERNEL_ERROR_EINVAL;
    if (physStart < 0 || (static_cast<std::uint64_t>(physStart) & (PS5_PAGE_SIZE - 1)) != 0 || static_cast<std::uint64_t>(physStart) >= DIRECT_MEMORY_SIZE || len > DIRECT_MEMORY_SIZE - static_cast<std::uint64_t>(physStart)) {
        return SCE_KERNEL_ERROR_EINVAL;
    }
    GuestAllocations::Mutation mutation;
    flags = PlaceHintInReservation(*addr, len, flags);
    if (FixedNoOverwriteConflict(mutation, *addr, len, flags)) return SCE_KERNEL_ERROR_ENOMEM;
    if (RemapFixedIntoRegistered(mutation, *addr, len, prot, flags, physStart)) {
        EraseReservations(*addr, len);
        RecordProtection(*addr, len, prot);
        return 0;
    }
    ReplaceFixedOverlap(mutation, *addr, len, flags);
    RequireAliasesUnpinned(mutation, static_cast<std::uint64_t>(physStart), len);
    std::lock_guard lock(g_directLock);
    ValidatePhysicalRange(static_cast<std::uint64_t>(physStart), len);
    void* mapped = MapAligned(*addr, len, pf::ProtNone, flags, alignment);
    try {
        AddMapping(reinterpret_cast<std::uintptr_t>(mapped), len, static_cast<std::uint64_t>(physStart), HostProtFromSce(prot));
        mutation.Add(mapped, len, (prot & 3) != 0, (prot & 2) != 0, (prot & GuestProtGpuReadWrite) != 0);
        if ((prot & GuestProtGpuReadWrite) != 0) mutation.NoteGpuMapping(mapped, len);
    } catch (...) {
        EraseMappings(reinterpret_cast<std::uintptr_t>(mapped), reinterpret_cast<std::uintptr_t>(mapped) + len);
        Unmap(mapped, len);
        throw;
    }
    *addr = mapped;
    EraseReservations(mapped, len);
    RecordProtection(mapped, len, prot);
    Trace("map direct %p+0x%zx phys=0x%llx prot=0x%x flags=0x%x align=0x%zx", mapped, len, static_cast<unsigned long long>(physStart), prot, flags, alignment);
    return 0;
}

int DoMapAnon(void** addr, size_t len, int prot, int flags, size_t alignment, bool exclusive) {
    ValidateOutput(addr);
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0) return SCE_KERNEL_ERROR_EINVAL;
    GuestAllocations::Mutation mutation;
    if (exclusive && mutation.Overlaps(*addr, len)) return SCE_KERNEL_ERROR_ENOMEM;
    flags = PlaceHintInReservation(*addr, len, flags);
    if (FixedNoOverwriteConflict(mutation, *addr, len, flags)) return SCE_KERNEL_ERROR_ENOMEM;
    if (RemapFixedIntoRegistered(mutation, *addr, len, prot, flags)) {
        EraseReservations(*addr, len);
        RecordProtection(*addr, len, prot);
        return 0;
    }
    ReplaceFixedOverlap(mutation, *addr, len, flags);
    void* mapped = MapAligned(*addr, len, HostProtFromSce(prot), flags, alignment);
    try {
        mutation.Add(mapped, len, (prot & 3) != 0, (prot & 2) != 0, (prot & GuestProtGpuReadWrite) != 0);
        if ((prot & GuestProtGpuReadWrite) != 0) mutation.NoteGpuMapping(mapped, len);
    } catch (...) {
        Unmap(mapped, len);
        throw;
    }
    *addr = mapped;
    EraseReservations(mapped, len);
    RecordProtection(mapped, len, prot);
    Trace("map anon %p+0x%zx prot=0x%x flags=0x%x", mapped, len, prot, flags);
    return 0;
}

int DoMapFileBacked_nid_no_patch(void** addr, size_t len, int prot, int flags, int descriptor, std::uint64_t offset, size_t alignment) {
    ValidateOutput(addr);
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0 || (offset & (PS5_PAGE_SIZE - 1)) != 0 || len > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()) || offset > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - len) return SCE_KERNEL_ERROR_EINVAL;
    const bool shared = (flags & 3) == 1;
    GuestAllocations::Mutation mutation;
    const int placementFlags = flags & (GuestMapFixedFlag | 0x80 | 0x400000);
    flags = PlaceHintInReservation(*addr, len, placementFlags);
    if (FixedNoOverwriteConflict(mutation, *addr, len, flags)) return SCE_KERNEL_ERROR_ENOMEM;
    ReplaceFixedOverlap(mutation, *addr, len, flags);
    void* mapped = MapPlaced(*addr, len, pf::ProtNone, flags, alignment);
    GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(mapped, len);
    // POSIX mmap of the host descriptor over our own arena reservation (replaces it); munmap goes back to
    // the reservation through Unmap -> Decommit.
    const int nativeProtection = PosixProt(HostProtFromSce(prot));
    const int nativeFlags = (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED;
    if (::mmap(mapped, len, nativeProtection, nativeFlags, descriptor, static_cast<off_t>(offset)) == MAP_FAILED) {
        const int error = errno;
        Unmap(mapped, len);
        throw std::system_error(error, std::generic_category(), "map guest shared memory");
    }
    try {
        mutation.Add(mapped, len, (prot & 3) != 0, (prot & 2) != 0, false);
    } catch (...) {
        Unmap(mapped, len);
        throw;
    }
    *addr = mapped;
    EraseReservations(mapped, len);
    RecordProtection(mapped, len, prot);
    Trace("map file %p+0x%zx offset=0x%llx prot=0x%x flags=0x%x", mapped, len, static_cast<unsigned long long>(offset), prot, flags);
    return 0;
}

int DoMapShared(void** addr, size_t len, int prot, HostSharedMemory object) {
    ValidateOutput(addr);
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0) return SCE_KERNEL_ERROR_EINVAL;
    const auto nativeProtection = PosixProt(HostProtFromSce(prot));
    GuestAllocations::Mutation mutation;
    void* mapped = MapPlaced(*addr, len, pf::ProtNone, 0, PS5_PAGE_SIZE);
    try {
        if (::mmap(mapped, len, nativeProtection, MAP_SHARED | MAP_FIXED, object, 0) == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "map shared memory");
        mutation.Add(mapped, len, (prot & 3) != 0, (prot & 2) != 0, false);
    } catch (...) {
        Unmap(mapped, len);
        throw;
    }
    *addr = mapped;
    RecordProtection(mapped, len, prot);
    Trace("map shared %p+0x%zx prot=0x%x", mapped, len, prot);
    return 0;
}


int DoMprotect(const void* addr, size_t len, int prot) {
    Trace("protect %p+0x%zx prot=0x%x", addr, len, prot);
    const auto address = reinterpret_cast<std::uintptr_t>(addr);
    constexpr auto pageMask = static_cast<std::uintptr_t>(PS5_PAGE_SIZE - 1);
    const auto limit = std::numeric_limits<std::uintptr_t>::max();
    if (address == 0 || len == 0 || len > limit - address || address + len > limit - pageMask) throw std::invalid_argument("Invalid guest memory protection range");
    const auto first = address & ~pageMask;
    const auto end = (address + len + pageMask) & ~pageMask;
    const auto bytes = static_cast<std::size_t>(end - first);
    const auto* pointer = reinterpret_cast<const void*>(first);
    const auto nativeProtection = HostProtFromSce(prot);
    if (GuestThreadStackHostRangeOverlaps(address, address + len))
        throw std::system_error(EACCES, std::generic_category(), "mprotect overlaps host-only guest thread stack pages");
    std::uintptr_t stackStart = 0;
    std::uintptr_t stackEnd = 0;
    if ((prot & GuestProtGpuReadWrite) == 0 && GuestThreadStack(address, &stackStart, &stackEnd) && address >= stackStart && address + len <= stackEnd) {
        const std::uintptr_t hostPageMask = pf::PageSize() - 1;
        const auto inside = std::max(first, (stackStart + hostPageMask) & ~hostPageMask);
        const auto insideEnd = std::min(end, stackEnd & ~hostPageMask);
        if (inside >= insideEnd) return 0;
        auto* insidePointer = reinterpret_cast<void*>(inside);
        const auto insideBytes = static_cast<std::size_t>(insideEnd - inside);
        HostProtect(insidePointer, insideBytes, nativeProtection);
        NoteGuestStackProtection(inside, insideBytes, (prot & 3) == 3);
        RecordProtection(insidePointer, insideBytes, prot);
        return 0;
    }
    GuestAllocations::Mutation mutation;
    mutation.Protect(pointer, bytes, (prot & 3) != 0, (prot & 2) != 0, (prot & GuestProtGpuReadWrite) != 0, [&] {
        HostProtect(pointer, bytes, nativeProtection);
    });
    RecordProtection(pointer, bytes, prot);
    return 0;
}

int DoMtypeprotect(const void* addr, size_t len, int type, int prot) {
    const int result = DoMprotect(addr, len, prot);
    const auto address = reinterpret_cast<std::uintptr_t>(addr);
    constexpr auto pageMask = static_cast<std::uintptr_t>(PS5_PAGE_SIZE - 1);
    const auto first = address & ~pageMask;
    const auto end = (address + len + pageMask) & ~pageMask;
    std::vector<std::pair<std::uint64_t, std::size_t>> physical;
    {
        std::lock_guard lock(g_directLock);
        auto it = g_directMappings.lower_bound(first);
        if (it != g_directMappings.begin() && std::prev(it)->second.end > first) --it;
        while (it != g_directMappings.end() && it->first < end) {
            const auto base = it->first;
            const auto mapping = it->second;
            it = RemoveMapping(it);
            if (base < first) InsertMapping(base, DirectMapping{first, mapping.phys, mapping.memoryType, mapping.backing});
            const auto low = std::max(base, first);
            const auto high = std::min(mapping.end, end);
            InsertMapping(low, DirectMapping{high, mapping.phys + low - base, type, mapping.backing});
            physical.emplace_back(mapping.phys + low - base, high - low);
            for (auto page = g_physPages.lower_bound(mapping.phys + low - base); page != g_physPages.end() && page->first < mapping.phys + high - base; ++page)
                page->second.memoryType = type;
            if (mapping.end > end) it = InsertMapping(end, DirectMapping{mapping.end, mapping.phys + end - base, mapping.memoryType, mapping.backing});
        }
    }
    for (const auto& [phys, bytes] : physical) DirectMemoryRetype(static_cast<int64_t>(phys), bytes, type);
    return result;
}

int DoMunmap(void* addr, size_t len) {
    Trace("unmap %p+0x%zx", addr, len);
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0 || !addr) return SCE_KERNEL_ERROR_EINVAL;
    GuestAllocations::Mutation mutation;
    if (!mutation.Overlaps(addr, len)) return 0;
    UnmapRegistered(mutation, addr, len);
    return 0;
}

int DoReserveVirtual(void** addr, size_t len, int flags, size_t alignment) {
    ValidateOutput(addr);
    if (len == 0 || (len & (PS5_PAGE_SIZE - 1)) != 0) return SCE_KERNEL_ERROR_EINVAL;
    GuestAllocations::Mutation mutation;
    const bool fixed = *addr != nullptr && (flags & GuestMapFixedFlag) != 0;
    if (fixed && mutation.Covers(*addr, len)) {
        constexpr int GuestMapNoOverwrite = 0x80;
        if ((flags & GuestMapNoOverwrite) == 0 && RemapFixedIntoRegistered(mutation, *addr, len, 0, GuestMapFixedFlag)) {
            RecordProtection(*addr, len, -1);
            RecordReservation(*addr, len);
            return 0;
        }
        mutation.RequireAvailable(*addr, len);
    }
    if (fixed) mutation.RequireAvailable(*addr, len);
    constexpr int GuestMapNoCoalesce = 0x400000;
    void* mapped = MapAligned(*addr, len, pf::ProtNone, fixed ? GuestMapFixedFlag | (flags & GuestMapNoCoalesce) : 0, alignment);
    try {
        mutation.Add(mapped, len, false, false, false);
    } catch (...) {
        Unmap(mapped, len);
        throw;
    }
    *addr = mapped;
    RecordReservation(mapped, len);
    Trace("reserve %p+0x%zx flags=0x%x align=0x%zx", mapped, len, flags, alignment);
    return 0;
}

void CreateDirectMemoryBacking(int64_t start, size_t len, int memoryType) {
    std::lock_guard lock(g_directLock);
    const auto first = static_cast<std::uint64_t>(start);
    for (std::size_t offset = 0; offset < len; offset += PS5_PAGE_SIZE) {
        if (g_physPages.contains(first + offset)) throw std::runtime_error("physical allocation overlaps live direct memory");
    }
    static std::once_flag registered;
    std::call_once(registered, [] { GuestArena::GuestArenaSetSharedBackingWriter_nid_no_patch(&WriteSharedBacking); });
    const auto backing = std::make_shared<PhysicalBacking>(len, memoryType, first);
    std::map<std::uint64_t, PhysicalPage> pages;
    for (std::size_t offset = 0; offset < len; offset += PS5_PAGE_SIZE) pages.emplace(first + offset, PhysicalPage{backing, offset, memoryType});
    g_physPages.merge(pages);
    Trace("allocate physical 0x%llx+0x%zx", static_cast<unsigned long long>(first), len);
}

void ForgetDirectMemory(int64_t start, size_t len) {
    const auto first = static_cast<std::uint64_t>(start);
    std::lock_guard lock(g_directLock);
    ValidatePhysicalRange(first, len);
    g_physPages.erase(g_physPages.lower_bound(first), g_physPages.lower_bound(first + len));
    ErasePhysMappings(first, first + len);
    Trace("release physical 0x%llx+0x%zx", static_cast<unsigned long long>(first), len);
}

bool GuestReservation(std::uintptr_t addr, std::uintptr_t* start, std::uintptr_t* end) {
    std::lock_guard lock(g_reservationLock);
    const auto next = g_reservations.upper_bound(addr);
    if (next == g_reservations.begin()) return false;
    const auto containing = std::prev(next);
    if (addr >= containing->second) return false;
    *start = containing->first;
    *end = containing->second;
    return true;
}

bool GuestProtection(uintptr_t addr, int* prot) {
    std::lock_guard lock(g_protectionLock);
    auto next = g_protections.upper_bound(addr);
    if (next == g_protections.begin()) return false;
    const auto containing = std::prev(next);
    if (addr >= containing->second.end) return false;
    *prot = containing->second.prot;
    return true;
}

void GuestPageTableUsage(std::uint64_t granularity, std::uint64_t* cpuEntries, std::uint64_t* gpuEntries) {
    std::uint64_t cpu = 0;
    std::uint64_t gpu = 0;
    std::lock_guard lock(g_protectionLock);
    for (const auto& [start, range] : g_protections) {
        if (range.end <= start) continue;
        const auto entries = (range.end - 1) / granularity - start / granularity + 1;
        if (range.prot & 0x7) cpu += entries;
        if (range.prot & GuestProtGpuReadWrite) gpu += entries;
    }
    *cpuEntries = cpu;
    *gpuEntries = gpu;
}

bool QueryDirectMapping(std::uintptr_t address, std::uintptr_t* start, std::uintptr_t* end, std::uint64_t* offset, int* memoryType) {
    std::lock_guard lock(g_directLock);
    const auto next = g_directMappings.upper_bound(address);
    if (next == g_directMappings.begin()) return false;
    const auto it = std::prev(next);
    if (address >= it->second.end) return false;
    *start = it->first;
    *end = it->second.end;
    *offset = it->second.phys;
    *memoryType = it->second.memoryType;
    return true;
}

std::vector<DirectMemoryView> DirectMemoryViews(int64_t start, size_t len) {
    const auto first = static_cast<std::uint64_t>(start);
    const auto last = first + len;
    std::vector<DirectMemoryView> views;
    std::lock_guard lock(g_directLock);
    for (const auto base : MappingsSharingPhys(first, last)) {
        const auto& mapping = g_directMappings.at(base);
        const auto mappingLast = mapping.phys + (mapping.end - base);
        if (mapping.phys >= last || mappingLast <= first) continue;
        const auto viewStart = base + (std::max(first, mapping.phys) - mapping.phys);
        const auto viewEnd = base + (std::min(last, mappingLast) - mapping.phys);
        if (!views.empty() && views.back().address + views.back().bytes == viewStart) views.back().bytes += viewEnd - viewStart;
        else views.push_back({viewStart, viewEnd - viewStart});
    }
    return views;
}

void UnmapDirectMemoryViews(const std::vector<DirectMemoryView>& views) {
    if (views.empty()) return;
    GuestAllocations::Mutation mutation;
    for (const auto& view : views) {
        Trace("unmap released view %p+0x%zx", reinterpret_cast<void*>(view.address), view.bytes);
        UnmapRegistered(mutation, reinterpret_cast<void*>(view.address), view.bytes);
    }
}
