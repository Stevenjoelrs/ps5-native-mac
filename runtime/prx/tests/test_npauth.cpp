// libSceNpAuth on an offline (signed-out) console: request lifecycle, parameter checks, SIGNED_OUT results.
#include "minitest.hpp"

#include <cstdint>
#include <cstring>

namespace {
struct AsyncParam { std::uint64_t size, affinity; std::int32_t priority; std::uint8_t pad[4]; };
struct CodeParam { std::uint64_t size; std::int32_t user_id; std::uint8_t pad[4]; const void* client_id; const char* scope; };
struct TokenParam {
    std::uint64_t size; std::int32_t user_id; std::uint8_t pad[4];
    const void* client_id; const void* client_secret; const char* scope;
};
struct AuthCode { char code[129]; std::uint8_t pad[7]; };
struct IdToken { char token[4097]; std::uint8_t pad[7]; };
constexpr int kInvalidArgument = static_cast<int>(0x80550301);
constexpr int kInvalidSize = static_cast<int>(0x80550302);
constexpr int kRequestMax = static_cast<int>(0x80550305);
constexpr int kRequestNotFound = static_cast<int>(0x80550306);
constexpr int kInvalidId = static_cast<int>(0x80550307);
constexpr int kSignedOut = static_cast<int>(0x80550006);
}  // namespace

extern "C" {
int sceNpAuthCreateAsyncRequest(const AsyncParam*);
int sceNpAuthDeleteRequest(int);
int sceNpAuthGetAuthorizationCodeV3(int, const CodeParam*, AuthCode*, int*);
int sceNpAuthGetIdTokenV3(int, const TokenParam*, IdToken*);
int sceNpAuthPollAsync(int, int*);
void NpAuthResetForTests_nid_no_patch();
}

TEST(npauth_offline_signed_out) {
    NpAuthResetForTests_nid_no_patch();
    AsyncParam ap{sizeof(AsyncParam), 0, 0, {}};
    CHECK(sceNpAuthCreateAsyncRequest(nullptr) == kInvalidArgument);
    AsyncParam bad = ap; bad.size = 8;
    CHECK(sceNpAuthCreateAsyncRequest(&bad) == kInvalidSize);
    const int req = sceNpAuthCreateAsyncRequest(&ap);
    CHECK(req == 0x10000001);
    int result = -1;
    CHECK(sceNpAuthPollAsync(req, &result) == kInvalidId);  // nothing started yet
    CHECK(sceNpAuthPollAsync(req, nullptr) == kInvalidArgument);
    CHECK(sceNpAuthPollAsync(0x10000005, &result) == kRequestNotFound);

    const char client[] = "client";
    CodeParam cp{sizeof(CodeParam), 0x10000000, {}, client, "psn:s2s"};
    AuthCode code; std::memset(&code, 0x5a, sizeof(code));
    int issuer = 7;
    CodeParam cbad = cp; cbad.size = 24;
    CHECK(sceNpAuthGetAuthorizationCodeV3(req, &cbad, &code, &issuer) == kInvalidSize);
    cbad = cp; cbad.user_id = -1;
    CHECK(sceNpAuthGetAuthorizationCodeV3(req, &cbad, &code, &issuer) == kInvalidArgument);
    cbad = cp; cbad.scope = nullptr;
    CHECK(sceNpAuthGetAuthorizationCodeV3(req, &cbad, &code, &issuer) == kInvalidArgument);
    CHECK(sceNpAuthGetAuthorizationCodeV3(req, &cp, nullptr, &issuer) == kInvalidArgument);
    // async: the call is accepted, the result arrives through PollAsync
    CHECK(sceNpAuthGetAuthorizationCodeV3(req, &cp, &code, &issuer) == 0);
    CHECK(code.code[0] == 0 && issuer == 0);
    CHECK(sceNpAuthPollAsync(req, &result) == 0);
    CHECK(result == kSignedOut);
    // a completed request cannot be reused
    CHECK(sceNpAuthGetAuthorizationCodeV3(req, &cp, &code, &issuer) == kInvalidArgument);
    CHECK(sceNpAuthPollAsync(req, &result) == 0 && result == kInvalidArgument);
    CHECK(sceNpAuthDeleteRequest(req) == 0);
    CHECK(sceNpAuthDeleteRequest(req) == kRequestNotFound);
    CHECK(sceNpAuthPollAsync(req, &result) == kRequestNotFound);

    const int req2 = sceNpAuthCreateAsyncRequest(&ap);
    CHECK(req2 == 0x10000001);  // slot reused
    TokenParam tp{sizeof(TokenParam), 0x10000000, {}, client, "secret", "openid"};
    static IdToken token;
    std::memset(&token, 0x5a, sizeof(token));
    TokenParam tbad = tp; tbad.client_secret = nullptr;
    CHECK(sceNpAuthGetIdTokenV3(req2, &tbad, &token) == kInvalidArgument);
    tbad = tp; tbad.size = 32;
    CHECK(sceNpAuthGetIdTokenV3(req2, &tbad, &token) == kInvalidSize);
    CHECK(sceNpAuthGetIdTokenV3(0x10000009, &tp, &token) == kRequestNotFound);
    CHECK(sceNpAuthGetIdTokenV3(req2, &tp, &token) == 0);
    CHECK(token.token[0] == 0);
    CHECK(sceNpAuthPollAsync(req2, &result) == 0 && result == kSignedOut);

    // 16 live requests at most
    int ids[15];
    for (int& id : ids) { id = sceNpAuthCreateAsyncRequest(&ap); CHECK(id > 0x10000001); }
    CHECK(sceNpAuthCreateAsyncRequest(&ap) == kRequestMax);
    for (int id : ids) CHECK(sceNpAuthDeleteRequest(id) == 0);
    CHECK(sceNpAuthDeleteRequest(req2) == 0);
    NpAuthResetForTests_nid_no_patch();
}
