// Ported from AnyPS5 core/libs/prx/libc/src/General.cpp (GPL-2.0, commit 5507642), the non-Windows
// KeepHostStandardError/HostStandardError pair: the runtime keeps its own duplicate of the host stderr so a
// guest that closes or redirects descriptor 2 never silences the runtime's diagnostics (NotImplemented
// aborts, traces). Unchanged apart from the file split.
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <mutex>
#include <system_error>

#include <fcntl.h>
#include <unistd.h>

#include "prx/libc/include/General.hpp"

namespace {
std::mutex g_hostStandardErrorMutex;
std::atomic<int> g_hostStandardError{-1};
}

extern "C" int KeepHostStandardError_nid_no_patch() {
    const std::lock_guard lock(g_hostStandardErrorMutex);
    if (const int kept = g_hostStandardError.load(); kept >= 0) return kept;
    const int kept = ::fcntl(2, F_DUPFD_CLOEXEC, 3);
    if (kept < 0) {
        if (errno == EBADF) return -1;
        throw std::system_error(errno, std::generic_category(), "Keeping the host standard error");
    }
    std::FILE* const stream = ::fdopen(kept, "w");
    if (stream == nullptr) {
        const int error = errno;
        ::close(kept);
        throw std::system_error(error, std::generic_category(), "Keeping the host standard error");
    }
    std::setvbuf(stream, nullptr, _IONBF, 0);
    std::fflush(stderr);
    stderr = stream;
    g_hostStandardError.store(kept);
    return kept;
}

extern "C" int HostStandardError_nid_no_patch() {
    return g_hostStandardError.load();
}
