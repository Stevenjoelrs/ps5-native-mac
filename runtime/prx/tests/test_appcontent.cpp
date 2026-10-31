// libSceAppContent: installed-app metadata and temporary-data mount lifecycle.
#include "SceTypes.hpp"
#include "guest_fs.hpp"
#include "minitest.hpp"

#include <cstdint>
#include <cstring>

extern "C" {
int sceAppContentInitialize(const AppContentInitParam*, AppContentBootParam*);
int sceAppContentAppParamGetInt(std::uint32_t, std::int32_t*);
int sceAppContentTemporaryDataMount2(std::uint32_t, AppContentMountPoint*);
int sceAppContentTemporaryDataUnmount(const AppContentMountPoint*);
}

TEST(appcontent_boot_queries_and_temporary_mount) {
    prxtest::EnsureGuestFs();
    constexpr int kParameter = static_cast<int>(0x80D90002);
    constexpr int kBusy = static_cast<int>(0x80D90003);
    constexpr int kNotMounted = static_cast<int>(0x80D90004);

    AppContentBootParam boot{};
    CHECK(sceAppContentInitialize(nullptr, nullptr) == kParameter);
    CHECK(sceAppContentInitialize(nullptr, &boot) == 0);
    std::int32_t value = -1;
    CHECK(sceAppContentAppParamGetInt(0, &value) == 0 && value == 3);
    CHECK(sceAppContentAppParamGetInt(99, &value) == kParameter && value == 3);
    CHECK(sceAppContentAppParamGetInt(0, nullptr) == kParameter);

    AppContentMountPoint mount{};
    CHECK(sceAppContentTemporaryDataMount2(2, &mount) == kParameter);
    CHECK(sceAppContentTemporaryDataMount2(0, nullptr) == kParameter);
    CHECK(sceAppContentTemporaryDataMount2(0, &mount) == 0);
    CHECK(std::strcmp(mount.data, "/temp0") == 0);
    AppContentMountPoint second{};
    CHECK(sceAppContentTemporaryDataMount2(0, &second) == kBusy);
    CHECK(sceAppContentTemporaryDataUnmount(&mount) == 0);
    CHECK(sceAppContentTemporaryDataUnmount(&mount) == kNotMounted);
}
