// Ported from AnyPS5 core/libs/prx/libc/src/AllocatingStrings.cpp (GPL-2.0, commit 5507642).
// Port changes: ENOMEM goes to guest errno (AnyPS5 set the host errno). asprintf is not here: on the Mac a
// guest variadic export cannot take a host `...` (Apple arm64 va_list is not the SysV one), so it moves to
// the Formatting port as a guest-variadic export with vasprintf (P-33).
#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libc/include/General.hpp"
#include "SceTypes.hpp"
#include <cerrno>
#include "rt/guest_errno.hpp"
#include <cstring>
#include <new>

extern "C" {

char* APS5_VABI strndup_nid_postfix(const char* source, std::size_t limit) {
    std::size_t length = 0;
    while (length < limit && source[length] != '\0') ++length;
    try {
        auto* result = static_cast<char*>(ApplicationHeapAllocate_nid_no_patch(length + 1));
        if (!result) { rt::guest_errno::Set(rt::guest_errno::kENOMEM); return nullptr; }
        std::memcpy(result, source, length);
        result[length] = '\0';
        return result;
    } catch (const std::bad_alloc&) {
        rt::guest_errno::Set(rt::guest_errno::kENOMEM);
        return nullptr;
    }
}

char* APS5_VABI strdup_nid_postfix(const char* source) {
    return strndup_nid_postfix(source, static_cast<std::size_t>(-1));
}

}
