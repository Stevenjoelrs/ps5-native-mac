// Declarations the macOS implementation needs that are not in every SDK header set.
//  * <mach/mach_vm.h> is a MIG-generated header shipped with the macOS SDK. Cross toolchains (the zig
//    sandbox build) lack it, so the prototypes below are copied from it (stable since 10.5).
//  * __ulock_wait2/__ulock_wake are libsystem_kernel exports (macOS 11+ for __ulock_wait2) without a
//    public header; libc++ uses them for std::atomic::wait. The public equivalent is
//    os_sync_wait_on_address (macOS 14.4+); see sync_macos.cpp for why __ulock is used.
#pragma once

#include <mach/mach.h>
#include <stdint.h>

#if __has_include(<mach/mach_vm.h>)
#include <mach/mach_vm.h>
#else
extern "C" {
kern_return_t mach_vm_allocate(vm_map_t target, mach_vm_address_t* address, mach_vm_size_t size, int flags);
kern_return_t mach_vm_deallocate(vm_map_t target, mach_vm_address_t address, mach_vm_size_t size);
kern_return_t mach_vm_protect(vm_map_t target_task, mach_vm_address_t address, mach_vm_size_t size,
                              boolean_t set_maximum, vm_prot_t new_protection);
kern_return_t mach_vm_map(vm_map_t target_task, mach_vm_address_t* address, mach_vm_size_t size,
                          mach_vm_offset_t mask, int flags, mem_entry_name_port_t object,
                          memory_object_offset_t offset, boolean_t copy, vm_prot_t cur_protection,
                          vm_prot_t max_protection, vm_inherit_t inheritance);
kern_return_t mach_vm_region(vm_map_read_t target_task, mach_vm_address_t* address, mach_vm_size_t* size,
                             vm_region_flavor_t flavor, vm_region_info_t info,
                             mach_msg_type_number_t* infoCnt, mach_port_t* object_name);
}
#endif

extern "C" {
int __ulock_wait2(uint32_t operation, void* addr, uint64_t value, uint64_t timeout_ns, uint64_t value2);
int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
}

namespace rt::platform::mac {

// From xnu bsd/sys/ulock.h.
inline constexpr uint32_t kUlCompareAndWait = 1;    // 32-bit compare, process-private
inline constexpr uint32_t kUlCompareAndWait64 = 5;  // 64-bit compare, process-private (macOS 11+)
inline constexpr uint32_t kUlfWakeAll = 0x00000100;
inline constexpr uint32_t kUlfNoErrno = 0x01000000;  // return -errno instead of setting errno

}  // namespace rt::platform::mac
