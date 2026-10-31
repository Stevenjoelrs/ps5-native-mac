// Darwin backend for ModuleInfo.cpp. macOS does not expose glibc's
// dl_iterate_phdr; guest images are owned by PX-LOADER instead of dyld, so
// use the loader's descriptor table directly. This keeps module queries tied
// to the same mapped ranges used for relocations and TLS.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "SceTypes.hpp"
#include "ldr/loader.h"
#include "prx/libkernel/KernelErrors.hpp"

extern "C" {
// Standalone PRX tests do not link libldr_rt. These weak null providers are
// replaced by the loader's strong implementations in shtsm-native.
__attribute__((weak)) std::size_t ldr_module_list(int*, std::size_t) { return 0; }
__attribute__((weak)) int ldr_module_info_get(int, ldr_module_info*) { return LDR_ESRCH; }
__attribute__((weak)) int ldr_module_for_address(std::uint64_t) { return LDR_ENOENT; }
}

namespace {

constexpr std::int32_t ProtRead = 1;
constexpr std::int32_t ProtWrite = 2;
constexpr std::int32_t ProtExecute = 4;
constexpr std::uint64_t PageSize = 0x4000;

std::uint32_t ToU32(std::uint64_t value, const char* field) {
    if (value > std::numeric_limits<std::uint32_t>::max())
        throw std::runtime_error(std::string("module info: ") + field + " exceeds 32 bits");
    return static_cast<std::uint32_t>(value);
}

std::string ModuleName(const char* value) {
    std::string name = value != nullptr ? value : "";
    constexpr std::string_view suffix = ".guest.prx";
    if (name.size() > suffix.size() && name.ends_with(suffix)) name.resize(name.size() - suffix.size());
    return name;
}

template<typename TInfo>
bool Fill(const ldr_module_info& module, TInfo& result) {
    if (module.desc == nullptr) return false;
    const std::string name = ModuleName(module.name ? module.name : module.file_name);
    if (name.size() >= sizeof(result.name)) throw std::runtime_error("module info: module name too long: " + name);
    std::memcpy(result.name, name.c_str(), name.size() + 1);
    if constexpr (std::is_same_v<TInfo, ModuleInfoEx>) {
        result.id = module.handle;
        result.tls_index = module.tls_index;
        result.tls_init_addr = module.desc->tls.present ? module.base + module.desc->tls.vaddr : 0;
        result.tls_init_size = ToU32(module.desc->tls.filesz, "TLS image size");
        result.tls_size = ToU32(module.desc->tls.memsz, "TLS size");
        result.tls_align = ToU32(module.desc->tls.align, "TLS alignment");
        result.eh_frame_hdr_addr = module.eh_frame_hdr;
        result.ref_count = 1;
    }
    for (std::uint32_t i = 0; i < module.desc->segment_count && result.segment_count < std::size(result.segments); ++i) {
        const ldr_segment& source = module.desc->segments[i];
        auto& segment = result.segments[result.segment_count++];
        segment.address = module.base + source.vaddr;
        segment.size = ToU32(source.memsz, "segment size");
        segment.prot = ((source.flags & LDR_SEG_R) ? ProtRead : 0) | ((source.flags & LDR_SEG_W) ? ProtWrite : 0) |
                       ((source.flags & LDR_SEG_X) ? ProtExecute : 0);
    }
    return true;
}

std::vector<ldr_module_info> Modules() {
    std::vector<ldr_module_info> result;
    const std::size_t count = ldr_module_list(nullptr, 0);
    std::vector<int> handles(count);
    const std::size_t actual = ldr_module_list(handles.data(), handles.size());
    result.reserve(actual);
    for (std::size_t i = 0; i < actual; ++i) {
        ldr_module_info info{};
        if (ldr_module_info_get(handles[i], &info) == 0) result.push_back(info);
    }
    return result;
}

std::uint64_t PageSpan(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return 0;
    const std::uint64_t begin = address & ~(PageSize - 1);
    const std::uint64_t end = (address + size + PageSize - 1) & ~(PageSize - 1);
    return end - begin;
}

}  // namespace

extern "C" {

int APS5_VABI sceKernelGetModuleInfoFromAddr(std::uint64_t address, int flags, ModuleInfoEx* info) {
    if (info == nullptr) return SCE_KERNEL_ERROR_EFAULT;
    if (flags != 2) throw std::invalid_argument("sceKernelGetModuleInfoFromAddr: unsupported flags " + std::to_string(flags));
    const int handle = ldr_module_for_address(address);
    if (handle < 0) return SCE_KERNEL_ERROR_ESRCH;
    ldr_module_info module{};
    if (ldr_module_info_get(handle, &module) != 0) return SCE_KERNEL_ERROR_ESRCH;
    ModuleInfoEx result{};
    result.st_size = sizeof(result);
    if (!Fill(module, result)) return SCE_KERNEL_ERROR_ESRCH;
    *info = result;
    return 0;
}

int APS5_VABI sceKernelGetModuleList(KernelModule* handles, std::size_t count, std::size_t* actual) {
    if (handles == nullptr || actual == nullptr) return SCE_KERNEL_ERROR_EFAULT;
    const std::size_t needed = ldr_module_list(nullptr, 0);
    if (needed > count) return SCE_KERNEL_ERROR_ENOMEM;
    *actual = ldr_module_list(reinterpret_cast<int*>(handles), count);
    return 0;
}

int APS5_VABI sceKernelGetModuleList2(KernelModule* handles, std::size_t count, std::size_t* actual) {
    return sceKernelGetModuleList(handles, count, actual);
}

int APS5_VABI sceKernelGetModuleInfo(KernelModule handle, ModuleInfo* info) {
    if (info == nullptr) return SCE_KERNEL_ERROR_EFAULT;
    ldr_module_info module{};
    if (ldr_module_info_get(handle, &module) != 0) return SCE_KERNEL_ERROR_ESRCH;
    ModuleInfo result{};
    result.st_size = sizeof(result);
    if (!Fill(module, result)) return SCE_KERNEL_ERROR_ESRCH;
    *info = result;
    return 0;
}

int APS5_VABI sceKernelGetModuleInfo2(KernelModule handle, ModuleInfo* info) {
    return sceKernelGetModuleInfo(handle, info);
}

std::int32_t APS5_VABI sceKernelGetLibkernelTextLocation_nid_postfix(void** address, std::size_t* size) {
    if (address == nullptr || size == nullptr) throw std::invalid_argument("sceKernelGetLibkernelTextLocation: null argument");
    for (const auto& module : Modules()) {
        if (module.desc == nullptr || !module.desc->is_executable || module.desc->segment_count == 0) continue;
        const auto& segment = module.desc->segments[0];
        *address = reinterpret_cast<void*>(module.base + segment.vaddr);
        *size = static_cast<std::size_t>(segment.memsz);
        return 0;
    }
    throw std::runtime_error("sceKernelGetLibkernelTextLocation: the main program is not loaded");
}

std::int32_t APS5_VABI sceKernelInternalMemoryGetModuleSegmentInfo_nid_postfix(InternalSegmentInfo* result) {
    if (result == nullptr) throw std::invalid_argument("sceKernelInternalMemoryGetModuleSegmentInfo: result is null");
    void* address = nullptr;
    std::size_t size = 0;
    const auto status = sceKernelGetLibkernelTextLocation_nid_postfix(&address, &size);
    if (status != 0) return status;
    *result = {reinterpret_cast<std::uintptr_t>(address), size};
    return 0;
}

std::uint64_t GuestImageSegmentBytes_nid_no_patch() {
    std::uint64_t bytes = 0;
    for (const auto& module : Modules()) {
        if (module.desc == nullptr) continue;
        for (std::uint32_t i = 0; i < module.desc->segment_count; ++i)
            bytes += PageSpan(module.base + module.desc->segments[i].vaddr, module.desc->segments[i].memsz);
    }
    return bytes;
}

}  // extern "C"

