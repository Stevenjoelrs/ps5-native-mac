// Process and user identifiers — split out of AnyPS5 core/libs/prx/libkernel/System/src/Process.cpp
// (GPL-2.0, commit 5507642) so they build before the rest of Process.cpp (which needs the libc heap and
// AppMetadata ports). Windows branches removed; behaviour unchanged: the host pid/ppid (range-checked), the
// guest runs as uid/gid 0 like a PS5 title, getsid knows only the calling process.
#include <cstdint>
#include <limits>
#include <stdexcept>

#include <unistd.h>

#include "prx/libc/include/general/VabiMacros.hpp"

extern "C" int* APS5_VABI __error_nid_postfix();

namespace {
constexpr int errnoNoSuchProcess = 3;
}

extern "C" {

int APS5_VABI getpid_nid_postfix(void) {
    const auto pid = ::getpid();
    if (pid == 0 || static_cast<std::uint64_t>(pid) > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("Process identifier is outside the guest range");
    return static_cast<int>(pid);
}

int APS5_VABI getsid_nid_postfix(int pid) {
    const int self = getpid_nid_postfix();
    if (pid == 0 || pid == self) return self;
    *__error_nid_postfix() = errnoNoSuchProcess;
    return -1;
}

int APS5_VABI getppid_nid_postfix(void) {
    const auto pid = ::getppid();
    if (static_cast<std::uint64_t>(pid) > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("Parent process identifier is outside the guest range");
    return static_cast<int>(pid);
}

int APS5_VABI getuid_nid_postfix(void) {
    return 0;
}

int APS5_VABI geteuid_nid_postfix(void) {
    return 0;
}

int APS5_VABI getgid_nid_postfix(void) {
    return 0;
}

int APS5_VABI getegid_nid_postfix(void) {
    return 0;
}

int APS5_VABI issetugid_nid_postfix(void) {
    return 0;
}

}
