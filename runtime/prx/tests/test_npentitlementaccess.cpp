// libSceNpEntitlementAccess: entitlement lists of the installed app (add-on content under /addcont), no PSN.
#include "minitest.hpp"
#include "guest_fs.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>

namespace {
struct Entry { char label[17]; std::uint8_t pad[3]; std::uint8_t reserved[44]; };
static_assert(sizeof(Entry) == 64);
constexpr int kUser = 0x10000000;
constexpr int kNotInitialized = static_cast<int>(0x817D0001);
constexpr int kParameter = static_cast<int>(0x817D0002);
constexpr int kRequestNotFound = static_cast<int>(0x817D0015);
constexpr int kUserNotFound = static_cast<int>(0x817D0017);
}  // namespace

extern "C" {
int sceNpEntitlementAccessInitialize(const void*, void*);
int sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(int, std::uint32_t, std::uint32_t, std::uint32_t,
                                                            const void*, std::int64_t*);
int sceNpEntitlementAccessRequestServiceEntitlementInfoList(int, std::uint32_t, std::uint32_t, std::uint32_t,
                                                            const void*, std::int64_t*);
int sceNpEntitlementAccessPollUnifiedEntitlementInfoList(std::int64_t, std::uint32_t*, void*, std::uint32_t,
                                                         std::uint32_t*, std::uint32_t*, std::uint32_t*);
int sceNpEntitlementAccessPollServiceEntitlementInfoList(std::int64_t, std::uint32_t*, void*, std::uint32_t,
                                                         std::uint32_t*, std::uint32_t*, std::uint32_t*);
int sceNpEntitlementAccessDeleteRequest(std::int64_t);
void NpEntitlementAccessResetForTests_nid_no_patch();
void AddPathAlias_nid_no_patch(const char* guestPrefix, const char* hostPath);
void RemovePathAlias_nid_no_patch(const char* guestPrefix);
}

TEST(npentitlementaccess_installed_app_lists) {
    const auto& fs = prxtest::EnsureGuestFs();
    NpEntitlementAccessResetForTests_nid_no_patch();
    std::uint8_t init[32] = {}, boot[32];
    std::memset(boot, 0xcc, sizeof(boot));
    std::int64_t req = -1;
    CHECK(sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(kUser, 1, 0, 0, nullptr, &req) == kNotInitialized);
    CHECK(sceNpEntitlementAccessInitialize(nullptr, boot) == kParameter);
    CHECK(sceNpEntitlementAccessInitialize(init, boot) == 0);
    CHECK(boot[0] == 0 && boot[31] == 0);
    CHECK(sceNpEntitlementAccessInitialize(init, boot) == 0);  // idempotent

    CHECK(sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(-1, 1, 0, 0, nullptr, &req) == kParameter);
    CHECK(sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(kUser + 1, 1, 0, 0, nullptr, &req) == kUserNotFound);
    CHECK(sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(kUser, 1, 0, 0, nullptr, nullptr) == kParameter);

    // No /addcont mount (Silent Hill's configuration): the unified list is empty and the request is done.
    static Entry list[100];
    std::uint32_t a = 7, hit = 99, b = 7, c = 7;
    CHECK(sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(kUser, 1, 0, 0, nullptr, &req) == 0);
    CHECK(sceNpEntitlementAccessPollUnifiedEntitlementInfoList(req, &a, list, 100, &hit, &b, &c) == 0);
    CHECK(hit == 0 && a == 0 && b == 0 && c == 0);
    CHECK(sceNpEntitlementAccessPollServiceEntitlementInfoList(req, &a, list, 100, &hit, &b, &c) == kRequestNotFound);
    CHECK(sceNpEntitlementAccessPollUnifiedEntitlementInfoList(req, &a, list, 100, nullptr, &b, &c) == kParameter);
    CHECK(sceNpEntitlementAccessDeleteRequest(req) == 0);
    CHECK(sceNpEntitlementAccessDeleteRequest(req) == kRequestNotFound);
    CHECK(sceNpEntitlementAccessPollUnifiedEntitlementInfoList(req, &a, list, 100, &hit, &b, &c) == kRequestNotFound);

    // Installed add-on packages are listed by label (sorted); names longer than 16 characters are not labels.
    const auto addcont = fs.root / "Addcont";
    std::filesystem::create_directories(addcont / "SHTSMDLC00000002");
    std::filesystem::create_directories(addcont / "SHTSMDLC00000001");
    std::filesystem::create_directories(addcont / "THIS_NAME_IS_TOO_LONG_17");
    AddPathAlias_nid_no_patch("addcont", addcont.c_str());
    CHECK(sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(kUser, 1, 0, 0, nullptr, &req) == 0);
    std::memset(list, 0xcc, sizeof(list));
    CHECK(sceNpEntitlementAccessPollUnifiedEntitlementInfoList(req, &a, list, 100, &hit, &b, &c) == 0);
    CHECK(hit == 2);
    CHECK(std::strcmp(list[0].label, "SHTSMDLC00000001") == 0);
    CHECK(std::strcmp(list[1].label, "SHTSMDLC00000002") == 0);
    CHECK(list[0].reserved[43] == 0 && reinterpret_cast<std::uint8_t*>(&list[2])[0] == 0xcc);
    hit = 99;
    CHECK(sceNpEntitlementAccessPollUnifiedEntitlementInfoList(req, &a, list, 1, &hit, &b, &c) == 0 && hit == 1);
    CHECK(sceNpEntitlementAccessDeleteRequest(req) == 0);

    // Consumable (service) entitlements are server balances: nothing installed, empty list.
    CHECK(sceNpEntitlementAccessRequestServiceEntitlementInfoList(kUser, 1, 0, 0, nullptr, &req) == 0);
    CHECK(sceNpEntitlementAccessPollServiceEntitlementInfoList(req, &a, list, 100, &hit, &b, &c) == 0 && hit == 0);
    CHECK(sceNpEntitlementAccessDeleteRequest(req) == 0);
    RemovePathAlias_nid_no_patch("addcont");
    std::filesystem::remove_all(addcont);
    NpEntitlementAccessResetForTests_nid_no_patch();
}
