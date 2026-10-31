// Ported from AnyPS5 core/libs/prx/libc/src/HostEntropy.cpp (GPL-2.0, commit 5507642): Windows rand_s branch removed.
#include "prx/libc/include/HostEntropy.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <system_error>
#ifdef __APPLE__
#include <sys/random.h>
#else
#include <unistd.h>
#endif

void HostEntropy_nid_no_patch(void* buffer, std::size_t size) {
    auto* bytes = static_cast<unsigned char*>(buffer);
    constexpr std::size_t MaxChunk = 256;
    for (std::size_t offset = 0; offset < size; offset += MaxChunk) {
        if (getentropy(bytes + offset, std::min(MaxChunk, size - offset)) != 0)
            throw std::system_error(errno, std::generic_category(), "HostEntropy: getentropy failed");
    }
}
