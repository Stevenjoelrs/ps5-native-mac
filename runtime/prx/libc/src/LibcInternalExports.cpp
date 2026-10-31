#include "prx/libc/include/general/ExportMacros.hpp"
#include <cstdarg>
#include <cstdio>
#include <cstdint>

extern "C" {
void cxa_finalize_nid_postfix(void*);
std::uint64_t strtoul_nid_postfix(const char*, char**, int);
}

// Internal libc NIDs used by the shipped libc.prx. They share the same native
// implementations as the public libc exports, but carry a different Sony NID
// and library id in the PRX import table.
APS5_EXPORT_EXTERN("H2e8t5ScQGc", cxa_finalize_nid_postfix);
APS5_EXPORT_EXTERN("zlfEH8FmyUA", strtoul_nid_postfix);

extern "C" int snprintf_nid_postfix(char* dst, std::size_t size, const char* format, ...) {
    std::va_list ap;
    va_start(ap, format);
    const int result = std::vsnprintf(dst, size, format, ap);
    va_end(ap);
    return result;
}
APS5_EXPORT_EXTERN("eLdDw6l0-bU", snprintf_nid_postfix);

extern "C" int libc_printf_nid_postfix(const char* format, ...) {
    std::va_list ap;
    va_start(ap, format);
    const int result = std::vfprintf(stderr, format, ap);
    va_end(ap);
    return result;
}
APS5_EXPORT_EXTERN("hcuQgD53UxM", libc_printf_nid_postfix);

extern "C" void LibcHeapErrorReportForGame_nid_postfix(void*) {}
APS5_EXPORT_EXTERN("al3JzFI9MQ0", LibcHeapErrorReportForGame_nid_postfix);

struct HeapTraceInfo {
    std::uint64_t size;
    std::uint32_t unknown1;
    std::uint32_t unknown2;
    std::uint64_t* mspace_atomic_id_mask;
    std::uint64_t* mstate_table;
};
static std::uint64_t g_mspace_atomic_id_mask = 0;
static std::uint64_t g_mstate_table[64] = {};
extern "C" void LibcHeapGetTraceInfo_nid_postfix(HeapTraceInfo* info) {
    if (info == nullptr || info->size < sizeof(HeapTraceInfo)) return;
    info->mspace_atomic_id_mask = &g_mspace_atomic_id_mask;
    info->mstate_table = g_mstate_table;
}
APS5_EXPORT_EXTERN("NWtTN10cJzE", LibcHeapGetTraceInfo_nid_postfix);
