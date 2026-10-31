// macOS arm64 implementation of platform/memory.hpp on Mach VM.
//
// Every guest range is a Mach VM entry with max protection READ|WRITE (never EXECUTE: hardened
// runtime forbids W+X outside MAP_JIT and we have no JIT). Entries are tagged
// VM_MEMORY_APPLICATION_SPECIFIC_1 so `vmmap` shows guest memory separately.
//
// Placement:   Anywhere        -> VM_FLAGS_ANYWHERE (+ alignment mask)
//              FixedNoReplace  -> VM_FLAGS_FIXED            (KERN_NO_SPACE if occupied)
//              FixedReplace    -> VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE
// Aliasing:    one named memory entry (mach_make_memory_entry_64 + MAP_MEM_NAMED_CREATE), mapped
//              with copy=FALSE at each view address -> all views share pages.
#include <cstdint>

#include <mach/mach.h>
#include <mach/vm_statistics.h>
#include <unistd.h>

#include "platform/memory.hpp"
#include "../common/shared_chunks.hpp"
#include "../common/validate.hpp"
#include "mach_decls.hpp"

namespace rt::platform {

using detail::CheckAlignment;
using detail::CheckRange;
using detail::ValidProt;

namespace {

constexpr vm_prot_t kMaxProt = VM_PROT_READ | VM_PROT_WRITE;
const int kTag = VM_MAKE_TAG(VM_MEMORY_APPLICATION_SPECIFIC_1);

vm_prot_t HostProt(Prot p) {
    vm_prot_t r = VM_PROT_NONE;
    if (p & ProtRead) r |= VM_PROT_READ;
    if (p & ProtWrite) r |= VM_PROT_WRITE;
    return r;
}

Status FromKern(kern_return_t kr) {
    switch (kr) {
        case KERN_SUCCESS: return Status::Ok();
        case KERN_NO_SPACE: return Status::Fail(Err::NoSpace, kr);
        case KERN_RESOURCE_SHORTAGE: return Status::Fail(Err::NoMemory, kr);
        case KERN_INVALID_ADDRESS: return Status::Fail(Err::NotFound, kr);
        case KERN_INVALID_ARGUMENT: return Status::Fail(Err::Invalid, kr);
        case KERN_PROTECTION_FAILURE: return Status::Fail(Err::Invalid, kr);
        default: return Status::Fail(Err::Os, kr);
    }
}

int PlacementFlags(Placement p) {
    switch (p) {
        case Placement::Anywhere: return VM_FLAGS_ANYWHERE;
        case Placement::FixedNoReplace: return VM_FLAGS_FIXED;
        case Placement::FixedReplace: return VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE;
    }
    return VM_FLAGS_FIXED;
}

// Anonymous (zero-fill) mapping, the building block for Reserve/Commit/Decommit.
Status MapAnonymous(mach_vm_address_t* address, std::uint64_t size, std::uint64_t mask, int flags, vm_prot_t cur) {
    const kern_return_t kr = mach_vm_map(mach_task_self(), address, size, mask, flags | kTag, MEMORY_OBJECT_NULL, 0,
                                         FALSE, cur, kMaxProt, VM_INHERIT_DEFAULT);
    return FromKern(kr);
}

}  // namespace

std::size_t PageSize() {
    static const std::size_t page = static_cast<std::size_t>(vm_page_size);
    return page;
}

Status Reserve(std::uint64_t* address, std::uint64_t size, Placement placement, std::uint64_t alignment) {
    if (address == nullptr) return Status::Fail(Err::Invalid);
    std::uint64_t align = 0;
    if (Status s = CheckAlignment(alignment, &align); !s) return s;
    mach_vm_address_t a = 0;
    if (placement == Placement::Anywhere) {
        if (Status s = CheckRange(0, size); !s) return s;
    } else {
        if (Status s = CheckRange(*address, size); !s) return s;
        if ((*address & (align - 1)) != 0) return Status::Fail(Err::Unaligned);
        a = *address;
    }
    const std::uint64_t mask = placement == Placement::Anywhere ? align - 1 : 0;
    Status s = MapAnonymous(&a, size, mask, PlacementFlags(placement), VM_PROT_NONE);
    if (s) *address = a;
    return s;
}

Status Commit(std::uint64_t address, std::uint64_t size, Prot prot) {
    if (Status s = CheckRange(address, size); !s) return s;
    if (!ValidProt(prot)) return Status::Fail(Err::Invalid);
    mach_vm_address_t a = address;
    return MapAnonymous(&a, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, HostProt(prot));
}

Status Decommit(std::uint64_t address, std::uint64_t size) {
    if (Status s = CheckRange(address, size); !s) return s;
    // Overwriting with a fresh no-access entry frees the old pages immediately (unlike madvise).
    mach_vm_address_t a = address;
    return MapAnonymous(&a, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, VM_PROT_NONE);
}

Status Release(std::uint64_t address, std::uint64_t size) {
    if (Status s = CheckRange(address, size); !s) return s;
    return FromKern(mach_vm_deallocate(mach_task_self(), address, size));
}

Status Protect(std::uint64_t address, std::uint64_t size, Prot prot) {
    if (Status s = CheckRange(address, size); !s) return s;
    if (!ValidProt(prot)) return Status::Fail(Err::Invalid);
    return FromKern(mach_vm_protect(mach_task_self(), address, size, FALSE, HostProt(prot)));
}

Status Query(std::uint64_t address, RegionInfo* info) {
    if (info == nullptr) return Status::Fail(Err::Invalid);
    mach_vm_address_t base = address;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t basic{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    const kern_return_t kr = mach_vm_region(mach_task_self(), &base, &size, VM_REGION_BASIC_INFO_64,
                                            reinterpret_cast<vm_region_info_t>(&basic), &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    if (kr == KERN_INVALID_ADDRESS) return Status::Fail(Err::NotFound, kr);
    if (kr != KERN_SUCCESS) return FromKern(kr);
    info->base = base;
    info->size = size;
    info->mapped = base <= address;
    std::uint32_t p = ProtNone;
    if (basic.protection & VM_PROT_READ) p |= ProtRead;
    if (basic.protection & VM_PROT_WRITE) p |= ProtWrite;
    info->prot = static_cast<Prot>(p);
    return Status::Ok();
}

// ---- SharedMemory chunks (named Mach memory entries) ---------------------------------------------------

namespace detail {

// 1 GiB per named entry: well inside any per-entry limit, and few enough ports for 13.5 GiB (14).
std::uint64_t DefaultSharedChunkSize() { return 1ull << 30; }

Status CreateSharedChunk(std::uint64_t size, std::intptr_t* handle) {
    memory_object_size_t entry_size = size;
    mach_port_t port = MACH_PORT_NULL;
    const kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &entry_size, 0,
                                                       MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE, &port,
                                                       MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) return FromKern(kr);
    if (entry_size < size) {
        mach_port_deallocate(mach_task_self(), port);
        return Status::Fail(Err::NoMemory, KERN_RESOURCE_SHORTAGE);
    }
    *handle = static_cast<std::intptr_t>(port);
    return Status::Ok();
}

void DestroySharedChunk(std::intptr_t handle) {
    mach_port_deallocate(mach_task_self(), static_cast<mach_port_t>(handle));
}

Status MapSharedChunk(std::intptr_t handle, std::uint64_t offset, std::uint64_t size, std::uint64_t* address,
                      Placement placement, Prot prot) {
    mach_vm_address_t a = placement == Placement::Anywhere ? 0 : *address;
    const kern_return_t kr =
        mach_vm_map(mach_task_self(), &a, size, 0, PlacementFlags(placement) | kTag,
                    static_cast<mem_entry_name_port_t>(handle), offset, FALSE /* share, do not copy */,
                    HostProt(prot), kMaxProt, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) return FromKern(kr);
    *address = a;
    return Status::Ok();
}

}  // namespace detail

}  // namespace rt::platform
