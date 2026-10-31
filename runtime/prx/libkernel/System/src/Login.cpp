#include "prx/libc/include/general/VabiMacros.hpp"
#include <array>
#include <cerrno>
#include <cstring>
#include <system_error>
#include <pwd.h>
#include <unistd.h>

namespace {
int ReadLogin(char* output, int size) {
    std::array<char, 16384> storage{};
    passwd entry{};
    passwd* account = nullptr;
    const int error = ::getpwuid_r(::geteuid(), &entry, storage.data(), storage.size(), &account);
    if (error != 0)
        throw std::system_error(error, std::generic_category(), "getlogin_r: getpwuid_r");
    if (account == nullptr || account->pw_name == nullptr || account->pw_name[0] == '\0')
        throw std::runtime_error("getlogin_r: host effective user has no account name");
    const std::size_t length = std::strlen(account->pw_name) + 1;
    if (length > static_cast<std::size_t>(size)) return 34;
    std::memcpy(output, account->pw_name, length);
    return 0;
}
}

extern "C" int APS5_VABI getlogin_r_nid_postfix(char* output, int size) {
    if (size <= 0) return 34;
    if (output == nullptr) return 14;
    const int saved = errno;
    const int result = ReadLogin(output, size);
    errno = saved;
    return result;
}
