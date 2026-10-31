#include "minitest.hpp"

#include <cstdint>

extern "C" int SysmoduleLoadModule_nid_postfix(std::uint16_t);
extern "C" int SysmoduleUnloadModule_nid_postfix(std::uint16_t);
extern "C" int SysmoduleIsLoaded_nid_postfix(std::uint16_t);

TEST(sysmodule_reference_lifecycle) {
    constexpr std::uint16_t kModule = 0x1234;
    constexpr int kModuleUnloaded = static_cast<int>(0x805a1001u);

    // The test module is unique, so no prior test can leave a reference behind.
    CHECK(SysmoduleIsLoaded_nid_postfix(kModule) == kModuleUnloaded);
    CHECK(SysmoduleUnloadModule_nid_postfix(kModule) == kModuleUnloaded);
    CHECK(SysmoduleLoadModule_nid_postfix(kModule) == 0);
    CHECK(SysmoduleLoadModule_nid_postfix(kModule) == 0);
    CHECK(SysmoduleIsLoaded_nid_postfix(kModule) == 0);
    CHECK(SysmoduleUnloadModule_nid_postfix(kModule) == 0);
    CHECK(SysmoduleIsLoaded_nid_postfix(kModule) == 0);
    CHECK(SysmoduleUnloadModule_nid_postfix(kModule) == 0);
    CHECK(SysmoduleIsLoaded_nid_postfix(kModule) == kModuleUnloaded);
    CHECK(SysmoduleUnloadModule_nid_postfix(kModule) == kModuleUnloaded);
}
