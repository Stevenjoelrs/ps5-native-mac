// libSceSsl context lifecycle and CA certificate query.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <cstddef>
#include <cstring>

extern "C" {
int sceSslInit_nid_postfix(std::size_t);
int sceSslTerm_nid_postfix(int);
int sceSslGetCaCerts_nid_postfix(int, void*);
}

NID_POINTER(ssl_init_nid, "hdpVEUDFW3s");

TEST(ssl_contexts_and_ca_certs) {
    unsigned char certs[24 + 8];
    CHECK(sceSslTerm_nid_postfix(1) == static_cast<int>(0x80435001));
    CHECK(sceSslGetCaCerts_nid_postfix(1, certs) == static_cast<int>(0x80435001));
    CHECK(sceSslInit_nid_postfix(0) == static_cast<int>(0x804351FE));
    const int ctx = Fn<int (*)(std::size_t)>(ssl_init_nid)(256 * 1024);
    CHECK(ctx > 0);
    std::memset(certs, 0xCC, sizeof(certs));
    CHECK(sceSslGetCaCerts_nid_postfix(ctx, certs) == 0);
    for (int i = 0; i < 24; ++i) CHECK(certs[i] == 0);  // no certificates, no pool
    CHECK(certs[24] == 0xCC);
    CHECK(sceSslGetCaCerts_nid_postfix(ctx, nullptr) == static_cast<int>(0x804351FE));
    CHECK(sceSslGetCaCerts_nid_postfix(ctx + 5, certs) == static_cast<int>(0x804351FE));
    CHECK(sceSslTerm_nid_postfix(ctx + 5) == static_cast<int>(0x804351FE));
    CHECK(sceSslTerm_nid_postfix(ctx) == 0);
    CHECK(sceSslTerm_nid_postfix(ctx) == static_cast<int>(0x80435001));
}
