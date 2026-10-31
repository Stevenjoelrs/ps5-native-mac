// Linux implementation of platform/memory.hpp. It exists so the unit tests run on the Linux build
// host; the shipping implementation is platform/macos/memory_macos.cpp.
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

#include "platform/memory.hpp"
#include "../common/shared_chunks.hpp"
#include "../common/validate.hpp"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif

namespace rt::platform {

using detail::CheckAlignment;
using detail::CheckRange;
using detail::ValidProt;

namespace {

int HostProt(Prot p) {
    int r = PROT_NONE;
    if (p & ProtRead) r |= PROT_READ;
    if (p & ProtWrite) r |= PROT_WRITE;
    return r;
}

Status FromErrno(int e) {
    switch (e) {
        case ENOMEM: return Status::Fail(Err::NoMemory, e);
        case EEXIST: return Status::Fail(Err::NoSpace, e);
        case EINVAL: return Status::Fail(Err::Invalid, e);
        case EACCES: return Status::Fail(Err::Invalid, e);
        default: return Status::Fail(Err::Os, e);
    }
}

void* AsPtr(std::uint64_t a) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(a)); }
std::uint64_t AsAddr(const void* p) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p)); }

// mmap at a fixed address with or without replacing. Kernels before 4.17 treat MAP_FIXED_NOREPLACE as
// a hint, so a different result address is also "occupied".
Status MapFixed(std::uint64_t address, std::uint64_t size, int prot, int flags, int fd, std::uint64_t offset,
                Placement placement) {
    const int fixed = placement == Placement::FixedReplace ? MAP_FIXED : MAP_FIXED_NOREPLACE;
    void* r = ::mmap(AsPtr(address), size, prot, flags | fixed, fd, static_cast<off_t>(offset));
    if (r == MAP_FAILED) return FromErrno(errno);
    if (AsAddr(r) != address) {
        ::munmap(r, size);
        return Status::Fail(Err::NoSpace, EEXIST);
    }
    return Status::Ok();
}

}  // namespace

std::size_t PageSize() {
    static const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    return page;
}

Status Reserve(std::uint64_t* address, std::uint64_t size, Placement placement, std::uint64_t alignment) {
    if (address == nullptr) return Status::Fail(Err::Invalid);
    std::uint64_t align = 0;
    if (Status s = CheckAlignment(alignment, &align); !s) return s;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    if (placement != Placement::Anywhere) {
        if (Status s = CheckRange(*address, size); !s) return s;
        if ((*address & (align - 1)) != 0) return Status::Fail(Err::Unaligned);
        return MapFixed(*address, size, PROT_NONE, flags, -1, 0, placement);
    }
    if (Status s = CheckRange(0, size); !s) return s;
    const std::uint64_t span = size + align - PageSize();
    if (span < size) return Status::Fail(Err::Invalid);
    void* r = ::mmap(nullptr, span, PROT_NONE, flags, -1, 0);
    if (r == MAP_FAILED) return FromErrno(errno);
    const std::uint64_t raw = AsAddr(r);
    const std::uint64_t start = (raw + align - 1) & ~(align - 1);
    if (start > raw) ::munmap(r, start - raw);
    const std::uint64_t tail = raw + span - (start + size);
    if (tail != 0) ::munmap(AsPtr(start + size), tail);
    *address = start;
    return Status::Ok();
}

Status Commit(std::uint64_t address, std::uint64_t size, Prot prot) {
    if (Status s = CheckRange(address, size); !s) return s;
    if (!ValidProt(prot)) return Status::Fail(Err::Invalid);
    return MapFixed(address, size, HostProt(prot), MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, Placement::FixedReplace);
}

Status Decommit(std::uint64_t address, std::uint64_t size) {
    if (Status s = CheckRange(address, size); !s) return s;
    return MapFixed(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0,
                    Placement::FixedReplace);
}

Status Release(std::uint64_t address, std::uint64_t size) {
    if (Status s = CheckRange(address, size); !s) return s;
    if (::munmap(AsPtr(address), size) != 0) return FromErrno(errno);
    return Status::Ok();
}

Status Protect(std::uint64_t address, std::uint64_t size, Prot prot) {
    if (Status s = CheckRange(address, size); !s) return s;
    if (!ValidProt(prot)) return Status::Fail(Err::Invalid);
    if (::mprotect(AsPtr(address), size, HostProt(prot)) != 0) {
        return errno == ENOMEM ? Status::Fail(Err::NotFound, errno) : FromErrno(errno);
    }
    return Status::Ok();
}

Status Query(std::uint64_t address, RegionInfo* info) {
    if (info == nullptr) return Status::Fail(Err::Invalid);
    std::FILE* maps = std::fopen("/proc/self/maps", "re");
    if (maps == nullptr) return Status::Fail(Err::Os, errno);
    // getline, not a fixed fgets buffer: the tail of a long line (a file mapping with a long path)
    // must never be parsed as a region line of its own.
    char* line = nullptr;
    std::size_t capacity = 0;
    Status result = Status::Fail(Err::NotFound);
    while (::getline(&line, &capacity, maps) > 0) {
        std::uint64_t start = 0, end = 0;
        char perms[5] = {};
        if (std::sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s", &start, &end, perms) != 3) continue;
        if (end <= address) continue;
        info->base = start;
        info->size = end - start;
        info->mapped = start <= address;
        std::uint32_t p = ProtNone;
        if (perms[0] == 'r') p |= ProtRead;
        if (perms[1] == 'w') p |= ProtWrite;
        info->prot = static_cast<Prot>(p);
        result = Status::Ok();
        break;
    }
    std::free(line);
    std::fclose(maps);
    return result;
}

// ---- SharedMemory chunks (memfd) ---------------------------------------------------------------------

namespace detail {

std::uint64_t DefaultSharedChunkSize() { return 0; }  // memfd has no practical size limit: one chunk

Status CreateSharedChunk(std::uint64_t size, std::intptr_t* handle) {
    const int fd = ::memfd_create("rt-shared-memory", MFD_CLOEXEC);
    if (fd < 0) return FromErrno(errno);
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        const int e = errno;
        ::close(fd);
        return FromErrno(e);
    }
    *handle = fd;
    return Status::Ok();
}

void DestroySharedChunk(std::intptr_t handle) { ::close(static_cast<int>(handle)); }

Status MapSharedChunk(std::intptr_t handle, std::uint64_t offset, std::uint64_t size, std::uint64_t* address,
                      Placement placement, Prot prot) {
    const int fd = static_cast<int>(handle);
    if (placement == Placement::Anywhere) {
        void* r = ::mmap(nullptr, size, HostProt(prot), MAP_SHARED, fd, static_cast<off_t>(offset));
        if (r == MAP_FAILED) return FromErrno(errno);
        *address = AsAddr(r);
        return Status::Ok();
    }
    return MapFixed(*address, size, HostProt(prot), MAP_SHARED, fd, offset, placement);
}

}  // namespace detail

}  // namespace rt::platform
