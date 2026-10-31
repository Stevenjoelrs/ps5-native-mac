#include "prx/libc/include/General.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <system_error>
#ifdef __APPLE__
#include <sys/random.h>
#else
#include <unistd.h>
#endif

namespace {
// AnyPS5 libSceRandom/Export.cpp: one call returns at most 64 bytes; a null buffer or a larger request is
// SCE_RANDOM_ERROR_INVALID.
constexpr int SCE_RANDOM_ERROR_INVALID = static_cast<int>(0x817C0016);
constexpr std::size_t SCE_RANDOM_MAX_SIZE = 64;
}

extern "C" int APS5_VABI RandomGetRandomNumber_nid_postfix(void* buffer, std::size_t size) {
    if (buffer == nullptr || size > SCE_RANDOM_MAX_SIZE) return SCE_RANDOM_ERROR_INVALID;
    auto* bytes = static_cast<std::uint8_t*>(buffer);
    constexpr std::size_t chunk = 256;
    for (std::size_t offset = 0; offset < size; offset += chunk) {
        if (getentropy(bytes + offset, std::min(chunk, size - offset)) != 0) NotImplemented_nid_no_patch("sceRandomGetRandomNumber: host getentropy failed");
    }
    return 0;
}

APS5_EXPORT("PI7jIZj4pcE", RandomGetRandomNumber_nid_postfix);
