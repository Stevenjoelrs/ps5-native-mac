#include "prx/libkernel/File/include/DirectoryDescriptor.hpp"
#include "prx/libkernel/File/include/File.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libc/include/HostThreadLocal.hpp"

#include <cerrno>
#include <string>

#include <fcntl.h>
#include <sys/param.h>


namespace {
struct DirectoryPathTag {};  // port: tag at namespace scope (an empty struct inside extern "C" is -Wextern-c-compat)
}

namespace File {

std::optional<std::filesystem::path> DirectoryDescriptorPath(int fd) {
    if (fd < 0) return std::nullopt;
    std::error_code error;
#if defined(__APPLE__)
    // Port: Darwin has no /proc; F_GETPATH returns the descriptor's current path.
    char buffer[MAXPATHLEN];
    if (::fcntl(fd, F_GETPATH, buffer) != 0) return std::nullopt;
    const std::filesystem::path target(buffer);
#else
    const auto link = std::filesystem::path("/proc/self/fd") / std::to_string(fd);
    const auto target = std::filesystem::read_symlink(link, error);
    if (error) return std::nullopt;
#endif
    if (!std::filesystem::is_directory(target, error)) return std::nullopt;
    return target;
}

}


extern "C" const char* GetDirectoryDescriptorPath_nid_no_patch(int fd, int* error) {
    if (error == nullptr) return nullptr;
    if (!DescriptorIsOpen_nid_no_patch(fd)) {
        *error = EBADF;
        return nullptr;
    }
    const auto directory = File::DirectoryDescriptorPath(fd);
    if (!directory) {
        *error = ENOTDIR;
        return nullptr;
    }
    auto& path = HostThreadLocal<std::string, DirectoryPathTag>();
    const auto utf8Path = directory->u8string();
    path.assign(reinterpret_cast<const char*>(utf8Path.data()), utf8Path.size());
    *error = 0;
    return path.c_str();
}
