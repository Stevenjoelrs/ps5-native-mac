#include "minitest.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int ShareInitialize_nid_postfix(std::size_t, int, std::uint64_t);
extern "C" int ShareTerminate_nid_postfix();
extern "C" int ShareFeaturePermit_nid_postfix(std::uint32_t);
extern "C" int ShareFeatureProhibit_nid_postfix(std::uint32_t);
extern "C" int ShareSetContentParam_nid_postfix(const char*);
extern "C" std::uint32_t SharePermittedFeatures_nid_no_patch();
extern "C" bool ShareIsInitialized_nid_no_patch();

TEST(share_offline_lifecycle) {
    constexpr int kInvalidParameter = -2120876030;
    CHECK(!ShareIsInitialized_nid_no_patch());
    CHECK(ShareSetContentParam_nid_postfix(nullptr) == kInvalidParameter);
    CHECK(ShareFeaturePermit_nid_postfix(0) == kInvalidParameter);
    CHECK(ShareFeatureProhibit_nid_postfix(0) == kInvalidParameter);

    CHECK(ShareInitialize_nid_postfix(64 * 1024, 0, 0) == 0);
    CHECK(ShareIsInitialized_nid_no_patch());
    CHECK(ShareSetContentParam_nid_postfix("silent-hill") == 0);
    CHECK(ShareFeaturePermit_nid_postfix(0x5) == 0);
    CHECK(SharePermittedFeatures_nid_no_patch() == 0x5);
    CHECK(ShareFeatureProhibit_nid_postfix(0x1) == 0);
    CHECK(SharePermittedFeatures_nid_no_patch() == 0x4);
    CHECK(ShareTerminate_nid_postfix() == 0);
    CHECK(!ShareIsInitialized_nid_no_patch());
    CHECK(SharePermittedFeatures_nid_no_patch() == 0);
}
