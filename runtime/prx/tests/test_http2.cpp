// libSceHttp2 context lifecycle.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <cstddef>

extern "C" {
int sceHttp2Init_nid_postfix(int, int, std::size_t, int);
int sceHttp2Term_nid_postfix(int);
}

NID_POINTER(http2_term_nid, "YiBUtz-pGkc");

TEST(http2_contexts) {
    CHECK(sceHttp2Term_nid_postfix(1) == static_cast<int>(0x80431001));  // BEFORE_INIT
    CHECK(sceHttp2Init_nid_postfix(1, 1, 0, 8) == static_cast<int>(0x80020016));
    CHECK(sceHttp2Init_nid_postfix(1, 1, 128 * 1024, 0) == static_cast<int>(0x804311FE));
    const int a = sceHttp2Init_nid_postfix(1, 1, 128 * 1024, 8);
    const int b = sceHttp2Init_nid_postfix(1, 1, 128 * 1024, 8);
    CHECK(a > 0 && b > 0 && a != b);
    CHECK(sceHttp2Term_nid_postfix(b + 10) == static_cast<int>(0x80431100));  // INVALID_ID
    CHECK(Fn<int (*)(int)>(http2_term_nid)(a) == 0);
    CHECK(sceHttp2Term_nid_postfix(a) == static_cast<int>(0x80431100));
    CHECK(sceHttp2Term_nid_postfix(b) == 0);
    CHECK(sceHttp2Term_nid_postfix(b) == static_cast<int>(0x80431001));
}
