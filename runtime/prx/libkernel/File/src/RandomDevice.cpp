#include "prx/libkernel/File/include/RandomDevice.hpp"
#include "prx/libc/include/HostEntropy.hpp"

#include <mutex>
#include <set>

#include <fcntl.h>
#include <unistd.h>

namespace {

std::mutex g_mutex;
std::set<int> g_descriptors;

}

namespace File {

bool IsRandomDevicePath(std::string_view path) {
    return path == "/dev/random" || path == "/dev/urandom";
}

int OpenRandomDevice() {
    const int fd = ::open("/dev/null", O_RDONLY);
    if (fd < 0) return -1;
    std::lock_guard lock(g_mutex);
    g_descriptors.insert(fd);
    return fd;
}

bool IsRandomDevice(int fd) {
    std::lock_guard lock(g_mutex);
    return g_descriptors.contains(fd);
}

bool ReadRandomDevice(int fd, void* buf, std::size_t nbytes) {
    std::lock_guard lock(g_mutex);
    if (!g_descriptors.contains(fd)) return false;
    HostEntropy_nid_no_patch(buf, nbytes);
    return true;
}

void RememberRandomDevice(int fd) {
    std::lock_guard lock(g_mutex);
    g_descriptors.insert(fd);
}

void ForgetRandomDevice(int fd) {
    std::lock_guard lock(g_mutex);
    g_descriptors.erase(fd);
}

}
