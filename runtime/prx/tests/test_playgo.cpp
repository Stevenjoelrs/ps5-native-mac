#include "minitest.hpp"

#include <cstdint>
#include <cstdlib>

extern "C" int PlayGoInitialize_nid_postfix(const void*);
extern "C" int PlayGoTerminate_nid_postfix();
extern "C" int PlayGoOpen_nid_postfix(int*, const void*);
extern "C" int PlayGoGetLocus_nid_postfix(int, const std::uint16_t*, std::uint32_t, std::int8_t*);
extern "C" int PlayGoGetInstallSpeed_nid_postfix(int, std::int32_t*);
extern "C" int PlayGoSetInstallSpeed_nid_postfix(int, std::int32_t);
extern "C" int PlayGoPrefetch_nid_postfix(int, const std::uint16_t*, std::uint32_t, std::int8_t);
extern "C" int PlayGoGetEta_nid_postfix(int, const std::uint16_t*, std::uint32_t, std::int64_t*);
extern "C" int PlayGoGetProgress_nid_postfix(int, const std::uint16_t*, std::uint32_t, void*);
extern "C" int PlayGoClose_nid_postfix(int);

namespace {
constexpr int kNotInitialized = static_cast<int>(0x80B20005);
constexpr int kBadHandle = static_cast<int>(0x80B20009);
constexpr int kBadPointer = static_cast<int>(0x80B2000A);
constexpr int kBadSize = static_cast<int>(0x80B2000B);
constexpr int kBadSpeed = static_cast<int>(0x80B2000D);
constexpr int kBadLocus = static_cast<int>(0x80B20010);
}  // namespace

TEST(playgo_installed_state) {
    const int sig = minitest::ChildSignal([] {
        int h = 0;
        if (PlayGoOpen_nid_postfix(&h, nullptr) != kNotInitialized) std::abort();
        if (PlayGoTerminate_nid_postfix() != kNotInitialized) std::abort();
    });
    CHECK(sig == 0);
    const std::uint8_t init_params[16]{};
    CHECK(PlayGoInitialize_nid_postfix(nullptr) == kBadPointer);
    CHECK(PlayGoInitialize_nid_postfix(init_params) == 0);
    int h = 0;
    CHECK(PlayGoOpen_nid_postfix(nullptr, nullptr) == kBadPointer);
    CHECK(PlayGoOpen_nid_postfix(&h, nullptr) == 0);
    std::uint16_t c[2] = {0, 1};
    std::int8_t locus[2]{};
    CHECK(PlayGoGetLocus_nid_postfix(h + 1, c, 2, locus) == kBadHandle);
    CHECK(PlayGoGetLocus_nid_postfix(h, c, 2, nullptr) == kBadPointer);
    CHECK(PlayGoGetLocus_nid_postfix(h, nullptr, 2, locus) == kBadPointer);
    CHECK(PlayGoGetLocus_nid_postfix(h, c, 0, locus) == kBadSize);
    CHECK(PlayGoGetLocus_nid_postfix(h, c, 2, locus) == 0);
    CHECK(locus[0] == 3 && locus[1] == 3);
    std::int32_t speed = -1;
    CHECK(PlayGoGetInstallSpeed_nid_postfix(h, nullptr) == kBadPointer);
    CHECK(PlayGoGetInstallSpeed_nid_postfix(h, &speed) == 0 && speed == 2);
    CHECK(PlayGoSetInstallSpeed_nid_postfix(h, 3) == kBadSpeed);
    CHECK(PlayGoSetInstallSpeed_nid_postfix(h, 0) == 0);
    CHECK(PlayGoPrefetch_nid_postfix(h, c, 2, 4) == kBadLocus);
    CHECK(PlayGoPrefetch_nid_postfix(h, c, 0, 3) == kBadSize);
    CHECK(PlayGoPrefetch_nid_postfix(h, c, 2, 3) == 0);
    std::int64_t eta = -1;
    CHECK(PlayGoGetEta_nid_postfix(h, c, 2, nullptr) == kBadPointer);
    CHECK(PlayGoGetEta_nid_postfix(h, c, 2, &eta) == 0 && eta == 0);
    std::uint64_t progress[2]{};
    CHECK(PlayGoGetProgress_nid_postfix(h, c, 2, nullptr) == kBadPointer);
    CHECK(PlayGoGetProgress_nid_postfix(h, c, 2, progress) == 0);
    CHECK(progress[0] == progress[1]);  // fully installed
    CHECK(PlayGoClose_nid_postfix(h + 1) == kBadHandle);
    CHECK(PlayGoClose_nid_postfix(h) == 0);
    CHECK(PlayGoTerminate_nid_postfix() == 0);
}
