#include "minitest.hpp"

#include <array>
#include <cstdint>

extern "C" int RandomGetRandomNumber_nid_postfix(void*, std::size_t);

TEST(random_fills_buffer_up_to_64_bytes) {
    constexpr int kInvalid = static_cast<int>(0x817C0016);
    std::array<std::uint8_t, 65> bytes{};
    CHECK(RandomGetRandomNumber_nid_postfix(bytes.data(), 64) == 0);
    bool nonzero = false;
    for (int i = 0; i < 64; ++i) nonzero = nonzero || bytes[static_cast<std::size_t>(i)] != 0;
    CHECK(nonzero);
    CHECK(RandomGetRandomNumber_nid_postfix(bytes.data(), 0) == 0);
    CHECK(RandomGetRandomNumber_nid_postfix(bytes.data(), 65) == kInvalid);  // SCE_RANDOM_MAX_SIZE is 64
    CHECK(RandomGetRandomNumber_nid_postfix(nullptr, 0) == kInvalid);
    CHECK(RandomGetRandomNumber_nid_postfix(nullptr, 1) == kInvalid);
}
