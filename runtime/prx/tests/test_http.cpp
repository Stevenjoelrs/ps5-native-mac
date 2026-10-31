// libSceHttp offline: object lifecycle, URI helpers, requests failing with the disconnected-console error.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

namespace {
struct UriElement {
    bool opaque;
    char* scheme;
    char* username;
    char* password;
    char* hostname;
    char* path;
    char* query;
    char* fragment;
    std::uint16_t port;
    std::uint8_t reserved[10];
};
struct NBEvent {
    std::uint32_t events, eventDetail;
    int id;
    void* userArg;
};
constexpr int kBeforeInit = static_cast<int>(0x80431001);
constexpr int kOutOfMemory = static_cast<int>(0x80431022);
constexpr int kInvalidId = static_cast<int>(0x80431100);
constexpr int kInvalidValue = static_cast<int>(0x804311FE);
constexpr int kInvalidUrl = static_cast<int>(0x80433060);
constexpr int kUnknownScheme = static_cast<int>(0x80431061);
constexpr int kBeforeSend = static_cast<int>(0x80431065);
constexpr int kAfterSend = static_cast<int>(0x80431066);
constexpr int kInvalidVersion = static_cast<int>(0x8043106A);
constexpr int kUnknownMethod = static_cast<int>(0x8043106B);
constexpr int kAborted = static_cast<int>(0x80431080);
constexpr int kEagain = static_cast<int>(0x80431082);
constexpr int kResolverEnodns = static_cast<int>(0x80436002);
}  // namespace

extern "C" {
int sceHttpInit_nid_postfix(int, int, std::size_t);
int sceHttpTerm_nid_postfix(int);
int sceHttpCreateTemplate_nid_postfix(int, const char*, int, int);
int sceHttpDeleteTemplate_nid_postfix(int);
int sceHttpCreateConnectionWithURL_nid_postfix(int, const char*, int);
int sceHttpDeleteConnection_nid_postfix(int);
int sceHttpCreateRequestWithURL_nid_postfix(int, int, const char*, std::uint64_t);
int sceHttpCreateRequestWithURL2_nid_postfix(int, const char*, const char*, std::uint64_t);
int sceHttpDeleteRequest_nid_postfix(int);
int sceHttpAbortRequest_nid_postfix(int);
int sceHttpAddRequestHeader_nid_postfix(int, const char*, const char*, std::uint32_t);
int sceHttpSetNonblock_nid_postfix(int, int);
int sceHttpSendRequest_nid_postfix(int, const void*, std::size_t);
int sceHttpGetLastErrno_nid_postfix(int, int*);
int sceHttpGetStatusCode_nid_postfix(int, int*);
int sceHttpGetResponseContentLength_nid_postfix(int, int*, std::uint64_t*);
int sceHttpGetAllResponseHeaders_nid_postfix(int, char**, std::size_t*);
int sceHttpReadData_nid_postfix(int, void*, std::size_t);
int sceHttpCreateEpoll_nid_postfix(int, void**);
int sceHttpDestroyEpoll_nid_postfix(int, void*);
int sceHttpSetEpoll_nid_postfix(int, void*, void*);
int sceHttpWaitRequest_nid_postfix(void*, NBEvent*, int, int);
int sceHttpUriParse_nid_postfix(UriElement*, const char*, void*, std::size_t*, std::size_t);
int sceHttpUriBuild_nid_postfix(char*, std::size_t*, std::size_t, const UriElement*, std::uint32_t);
int sceHttpUriEscape_nid_postfix(char*, std::size_t*, std::size_t, const char*);
}

NID_POINTER(http_init_nid, "A9cVMUtEp4Y");

TEST(http_uri_parse_and_build) {
    std::size_t need = 0;
    const char* url = "https://user:pw@Example.COM:8443/a/./b/../c/?q=1&r=2#frag";
    CHECK(sceHttpUriParse_nid_postfix(nullptr, url, nullptr, &need, 0) == 0);
    CHECK(need == std::strlen("https") + std::strlen("user") + std::strlen("pw") + std::strlen("Example.COM") + std::strlen("/a/c/") +
                      std::strlen("?q=1&r=2") + std::strlen("#frag") + 7);
    char pool[256];
    UriElement e{};
    CHECK(sceHttpUriParse_nid_postfix(&e, url, pool, &need, 8) == kOutOfMemory);
    CHECK(sceHttpUriParse_nid_postfix(&e, url, pool, &need, sizeof(pool)) == 0);
    CHECK(!e.opaque && std::strcmp(e.scheme, "https") == 0 && std::strcmp(e.username, "user") == 0 && std::strcmp(e.password, "pw") == 0);
    CHECK(std::strcmp(e.hostname, "Example.COM") == 0 && e.port == 8443 && std::strcmp(e.path, "/a/c/") == 0);
    CHECK(std::strcmp(e.query, "?q=1&r=2") == 0 && std::strcmp(e.fragment, "#frag") == 0);
    CHECK(e.scheme == pool);  // strings live in the caller's pool
    // Default ports, IPv6 literals, opaque URIs, errors.
    CHECK(sceHttpUriParse_nid_postfix(&e, "http://host", pool, nullptr, sizeof(pool)) == 0 && e.port == 80 && e.path[0] == '\0');
    CHECK(sceHttpUriParse_nid_postfix(&e, "https://[::1]/x", pool, nullptr, sizeof(pool)) == 0 && std::strcmp(e.hostname, "::1") == 0 && e.port == 443);
    CHECK(sceHttpUriParse_nid_postfix(&e, "mailto:someone", pool, nullptr, sizeof(pool)) == 0 && e.opaque);
    CHECK(sceHttpUriParse_nid_postfix(&e, "http://host:99999/", pool, nullptr, sizeof(pool)) == kInvalidUrl);
    CHECK(sceHttpUriParse_nid_postfix(&e, "http://host:80x/", pool, nullptr, sizeof(pool)) == kInvalidUrl);
    CHECK(sceHttpUriParse_nid_postfix(&e, "http://[::1/", pool, nullptr, sizeof(pool)) == kInvalidUrl);
    CHECK(sceHttpUriParse_nid_postfix(&e, nullptr, pool, nullptr, sizeof(pool)) == kInvalidUrl);
    CHECK(sceHttpUriParse_nid_postfix(nullptr, "http://h/", nullptr, nullptr, 0) == kInvalidValue);
    // Build: all parts, default port dropped, selected parts only, sizing.
    CHECK(sceHttpUriParse_nid_postfix(&e, url, pool, nullptr, sizeof(pool)) == 0);
    char out[128];
    CHECK(sceHttpUriBuild_nid_postfix(out, &need, sizeof(out), &e, 0xFF) == 0);
    CHECK(std::string(out) == "https://user:pw@Example.COM:8443/a/c/?q=1&r=2#frag" && need == std::strlen(out) + 1);
    e.port = 443;
    CHECK(sceHttpUriBuild_nid_postfix(out, nullptr, sizeof(out), &e, 0x01 | 0x02 | 0x04 | 0x08) == 0 && std::string(out) == "https://Example.COM/a/c/");
    CHECK(sceHttpUriBuild_nid_postfix(nullptr, &need, 0, &e, 0xFF) == 0 && need == std::strlen("https://user:pw@Example.COM/a/c/?q=1&r=2#frag") + 1);
    CHECK(sceHttpUriBuild_nid_postfix(out, &need, 4, &e, 0xFF) == kOutOfMemory);
    CHECK(sceHttpUriBuild_nid_postfix(out, &need, sizeof(out), nullptr, 0xFF) == kInvalidUrl);
}

TEST(http_objects_and_offline_send) {
    CHECK(sceHttpCreateTemplate_nid_postfix(1, "ua", 2, 0) == kBeforeInit);
    CHECK(sceHttpInit_nid_postfix(1, 1, 0) == static_cast<int>(0x80020016));
    const int ctx = Fn<int (*)(int, int, std::size_t)>(http_init_nid)(1, 1, 64 * 1024);
    CHECK(ctx > 0);
    CHECK(sceHttpCreateTemplate_nid_postfix(ctx + 50, "ua", 2, 0) == kInvalidId);
    CHECK(sceHttpCreateTemplate_nid_postfix(ctx, "ua", 7, 0) == kInvalidVersion);
    const int tmpl = sceHttpCreateTemplate_nid_postfix(ctx, "SilentHill/1.0", 2, 1);
    CHECK(tmpl > 0);
    CHECK(sceHttpCreateConnectionWithURL_nid_postfix(tmpl, "ftp://host/", 1) == kUnknownScheme);
    CHECK(sceHttpCreateConnectionWithURL_nid_postfix(tmpl, "/relative", 1) == kInvalidUrl);
    CHECK(sceHttpCreateConnectionWithURL_nid_postfix(tmpl + 99, "https://h/", 1) == kInvalidId);
    const int conn = sceHttpCreateConnectionWithURL_nid_postfix(tmpl, "https://api.example.com/", 1);
    CHECK(conn > 0);
    CHECK(sceHttpCreateRequestWithURL_nid_postfix(conn, 3 /* OPTIONS */, "https://api.example.com/x", 0) == kUnknownMethod);
    CHECK(sceHttpCreateRequestWithURL2_nid_postfix(conn, "BAD METHOD", "https://api.example.com/x", 0) == kInvalidValue);
    CHECK(sceHttpAddRequestHeader_nid_postfix(tmpl, "X-Template", "1", 0) == 0);
    const int req = sceHttpCreateRequestWithURL_nid_postfix(conn, 0 /* GET */, "https://api.example.com/v1/news", 0);
    CHECK(req > 0 && req != conn && conn != tmpl);
    CHECK(sceHttpAddRequestHeader_nid_postfix(req, "Accept", "application/json", 0) == 0);
    CHECK(sceHttpAddRequestHeader_nid_postfix(req, "Bad\r\nName", "x", 0) == kInvalidValue);
    CHECK(sceHttpAddRequestHeader_nid_postfix(req, "Accept", "x", 2) == kInvalidValue);
    int status = 0, err = -1, lengthResult = 0;
    std::uint64_t length = 0;
    char* headers = nullptr;
    std::size_t headerSize = 0;
    char body[16];
    CHECK(sceHttpGetStatusCode_nid_postfix(req, &status) == kBeforeSend);
    CHECK(sceHttpGetLastErrno_nid_postfix(req, &err) == 0 && err == 0);
    // Blocking send: name resolution fails, there is no DNS server on a disconnected console.
    CHECK(sceHttpSendRequest_nid_postfix(req, nullptr, 0) == kResolverEnodns);
    CHECK(sceHttpGetLastErrno_nid_postfix(req, &err) == 0 && err == kResolverEnodns);
    CHECK(sceHttpSendRequest_nid_postfix(req, nullptr, 0) == kAfterSend);
    CHECK(sceHttpGetStatusCode_nid_postfix(req, &status) == kBeforeSend);
    CHECK(sceHttpGetResponseContentLength_nid_postfix(req, &lengthResult, &length) == kBeforeSend);
    CHECK(sceHttpGetAllResponseHeaders_nid_postfix(req, &headers, &headerSize) == kBeforeSend);
    CHECK(sceHttpReadData_nid_postfix(req, body, sizeof(body)) == kBeforeSend);
    CHECK(sceHttpAddRequestHeader_nid_postfix(req, "Late", "1", 0) == kAfterSend);
    CHECK(sceHttpGetStatusCode_nid_postfix(req, nullptr) == kInvalidValue);
    // Aborted before send.
    const int req2 = sceHttpCreateRequestWithURL2_nid_postfix(conn, "PATCH", "https://api.example.com/v1/x", 3);
    CHECK(req2 > 0);
    CHECK(sceHttpAbortRequest_nid_postfix(req2) == 0);
    CHECK(sceHttpSendRequest_nid_postfix(req2, "abc", 3) == kAborted);
    CHECK(sceHttpReadData_nid_postfix(req2, body, sizeof(body)) == kAborted);
    CHECK(sceHttpDeleteRequest_nid_postfix(req2) == 0 && sceHttpDeleteRequest_nid_postfix(req2) == kInvalidId);
    CHECK(sceHttpDeleteRequest_nid_postfix(req) == 0);
    CHECK(sceHttpDeleteConnection_nid_postfix(conn) == 0 && sceHttpDeleteConnection_nid_postfix(conn) == kInvalidId);
    CHECK(sceHttpDeleteTemplate_nid_postfix(tmpl) == 0 && sceHttpDeleteTemplate_nid_postfix(tmpl) == kInvalidId);
    CHECK(sceHttpTerm_nid_postfix(ctx + 50) == kInvalidId);
    CHECK(sceHttpTerm_nid_postfix(ctx) == 0);
    CHECK(sceHttpTerm_nid_postfix(ctx) == kBeforeInit);
}

TEST(http_nonblocking_epoll) {
    const int ctx = sceHttpInit_nid_postfix(1, 1, 64 * 1024);
    const int tmpl = sceHttpCreateTemplate_nid_postfix(ctx, "ua", 2, 0);
    void* eh = nullptr;
    CHECK(sceHttpCreateEpoll_nid_postfix(ctx, nullptr) == kInvalidValue);
    CHECK(sceHttpCreateEpoll_nid_postfix(ctx, &eh) == 0 && eh != nullptr);
    int cookie = 0;
    CHECK(sceHttpSetNonblock_nid_postfix(tmpl, 1) == 0);
    CHECK(sceHttpSetEpoll_nid_postfix(tmpl, eh, &cookie) == 0);  // inherited by the connection and request
    CHECK(sceHttpSetNonblock_nid_postfix(999999, 1) == kInvalidId);
    const int conn = sceHttpCreateConnectionWithURL_nid_postfix(tmpl, "http://example.com", 0);
    const int req = sceHttpCreateRequestWithURL_nid_postfix(conn, 1 /* POST */, "http://example.com/submit", 4);
    NBEvent events[4]{};
    CHECK(sceHttpWaitRequest_nid_postfix(eh, events, 4, 0) == 0);
    CHECK(sceHttpSendRequest_nid_postfix(req, "data", 4) == kEagain);
    CHECK(sceHttpWaitRequest_nid_postfix(eh, events, 4, -1) == 1);
    CHECK(events[0].id == req && events[0].userArg == &cookie && events[0].events == (0x20000u | 0x10u));
    CHECK(sceHttpSendRequest_nid_postfix(req, "data", 4) == kResolverEnodns);  // the poll that reports the failure
    CHECK(sceHttpSendRequest_nid_postfix(req, "data", 4) == kAfterSend);
    // A waiter returns 0 when its epoll is destroyed.
    int waited = -1;
    std::thread waiter([&] { waited = sceHttpWaitRequest_nid_postfix(eh, events, 4, -1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(sceHttpDestroyEpoll_nid_postfix(ctx, eh) == 0);
    waiter.join();
    CHECK(waited == 0);
    CHECK(sceHttpDestroyEpoll_nid_postfix(ctx, eh) == kInvalidId);
    CHECK(sceHttpWaitRequest_nid_postfix(eh, events, 4, 0) == kInvalidId);
    CHECK(sceHttpWaitRequest_nid_postfix(eh, events, 0, 0) == kInvalidValue);
    // Terminating the last context drops every object.
    CHECK(sceHttpTerm_nid_postfix(ctx) == 0);
    CHECK(sceHttpDeleteRequest_nid_postfix(req) == kBeforeInit);
}

// REVIEW_AGC_NET F3: sceHttpUriEscape (YuOW3dDAKYc) is imported by the game's libSceNpCppWebApi.prx.
NID_POINTER(http_uri_escape_nid, "YuOW3dDAKYc");

TEST(http_uri_escape) {
    CHECK(http_uri_escape_nid != nullptr);
    std::size_t need = 0;
    CHECK(sceHttpUriEscape_nid_postfix(nullptr, &need, 0, "a b/~\xC3\xA9") == 0 && need == 16);
    char out[32];
    std::memset(out, 'x', sizeof(out));
    CHECK(sceHttpUriEscape_nid_postfix(out, &need, sizeof(out), "a b/~\xC3\xA9") == 0);
    CHECK(std::string(out) == "a%20b%2F~%C3%A9" && need == std::strlen(out) + 1);
    CHECK(sceHttpUriEscape_nid_postfix(out, nullptr, sizeof(out), "AZaz09-._~") == 0 && std::string(out) == "AZaz09-._~");
    char small[4] = {'q', 'q', 'q', 'q'};
    CHECK(sceHttpUriEscape_nid_postfix(small, &need, sizeof(small), "a b") == kOutOfMemory && need == 6 && small[0] == 'q');
    CHECK(sceHttpUriEscape_nid_postfix(out, &need, sizeof(out), nullptr) == kInvalidValue);
    CHECK(sceHttpUriEscape_nid_postfix(out, &need, 1, "") == 0 && need == 1 && out[0] == '\0');
}

// REVIEW_AGC_NET (TSan): non-blocking sends post epoll events while waiters drain them and the epoll is
// destroyed; every waiter returns (events or 0), no event is delivered twice.
TEST(http_concurrent_wait_send_destroy) {
    const int ctx = sceHttpInit_nid_postfix(1, 1, 0x10000);
    REQUIRE(ctx > 0);
    const int tmpl = sceHttpCreateTemplate_nid_postfix(ctx, "ua", 2, 0);
    const int conn = sceHttpCreateConnectionWithURL_nid_postfix(tmpl, "http://example.com/", 1);
    REQUIRE(tmpl > 0 && conn > 0);
    void* eh = nullptr;
    REQUIRE(sceHttpCreateEpoll_nid_postfix(ctx, &eh) == 0);
    int got[2] = {0, 0};
    std::thread waiters[2];
    for (int w = 0; w < 2; ++w)
        waiters[w] = std::thread([&, w] {
            NBEvent ev[4];
            for (int i = 0; i < 200; ++i) {
                const int r = sceHttpWaitRequest_nid_postfix(eh, ev, 4, 20000);
                if (r < 0) return;  // destroyed: INVALID_ID
                got[w] += r;
            }
        });
    constexpr int kRequests = 16;
    for (int i = 0; i < kRequests; ++i) {
        const int req = sceHttpCreateRequestWithURL_nid_postfix(conn, 0, "http://example.com/x", 0);
        REQUIRE(req > 0);
        CHECK(sceHttpSetNonblock_nid_postfix(req, 1) == 0 && sceHttpSetEpoll_nid_postfix(req, eh, nullptr) == 0);
        CHECK(sceHttpSendRequest_nid_postfix(req, nullptr, 0) == kEagain);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(sceHttpDestroyEpoll_nid_postfix(ctx, eh) == 0);
    for (auto& t : waiters) t.join();
    CHECK(got[0] + got[1] == kRequests);
    CHECK(sceHttpTerm_nid_postfix(ctx) == 0);
}
