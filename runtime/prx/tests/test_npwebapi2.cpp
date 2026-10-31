// libSceNpWebApi2 offline: context/request/push-event object lifecycles, id encoding, NOT_SIGNED_IN sends.
#include "minitest.hpp"
#include "nid_pointer.hpp"

#include <cstdint>
#include <cstring>
#include <string>

namespace {
struct ContentParameter {
    std::uint64_t contentLength;
    const char* contentType;
    std::uint8_t reserved[16];
};
struct FilterParameter {
    char dataType[65];
    void* extdDataKey;
    std::uint64_t extdDataKeyNum;
};
struct PushContextId {
    char uuid[37];
};
constexpr int kInvalidArgument = static_cast<int>(0x80553402);
constexpr int kInvalidLibContextId = static_cast<int>(0x80553403);
constexpr int kLibNotFound = static_cast<int>(0x80553404);
constexpr int kUserNotFound = static_cast<int>(0x80553405);
constexpr int kRequestNotFound = static_cast<int>(0x80553406);
constexpr int kNotSignedIn = static_cast<int>(0x80553407);
constexpr int kInvalidContentParameter = static_cast<int>(0x80553408);
constexpr int kUserAlreadyExist = static_cast<int>(0x8055340A);
constexpr int kFilterNotFound = static_cast<int>(0x8055340B);
constexpr int kCallbackNotFound = static_cast<int>(0x8055340C);
constexpr int kHandleNotFound = static_cast<int>(0x8055340D);
constexpr int kTooLong = static_cast<int>(0x80553416);
constexpr int kAfterSend = static_cast<int>(0x8055341A);
constexpr int kPushContextNotFound = static_cast<int>(0x8055341C);
void GuestCallback() {}
}  // namespace

extern "C" {
int sceNpWebApi2Initialize_nid_postfix(int, std::size_t);
int sceNpWebApi2Terminate_nid_postfix(int);
int sceNpWebApi2CreateUserContext_nid_postfix(int, int);
int sceNpWebApi2DeleteUserContext_nid_postfix(int);
int sceNpWebApi2CreateRequest_nid_postfix(int, const char*, const char*, const char*, const ContentParameter*, std::int64_t*);
int sceNpWebApi2DeleteRequest_nid_postfix(std::int64_t);
int sceNpWebApi2AbortRequest_nid_postfix(std::int64_t);
int sceNpWebApi2AddHttpRequestHeader_nid_postfix(std::int64_t, const char*, const char*);
int sceNpWebApi2SetRequestTimeout_nid_postfix(std::int64_t, std::uint32_t);
int sceNpWebApi2SendRequest_nid_postfix(std::int64_t, void*, std::size_t, void*);
int sceNpWebApi2ReadData_nid_postfix(std::int64_t, void*, std::size_t);
int sceNpWebApi2GetHttpResponseHeaderValue_nid_postfix(std::int64_t, const char*, char*, std::size_t);
int sceNpWebApi2GetHttpResponseHeaderValueLength_nid_postfix(std::int64_t, const char*, std::size_t*);
int sceNpWebApi2PushEventCreateHandle_nid_postfix(int);
int sceNpWebApi2PushEventCreateFilter_nid_postfix(int, int, const char*, std::uint32_t, const FilterParameter*, std::size_t);
int sceNpWebApi2PushEventDeleteFilter_nid_postfix(int, int);
int sceNpWebApi2PushEventRegisterCallback_nid_postfix(int, int, void*, void*);
int sceNpWebApi2PushEventUnregisterCallback_nid_postfix(int, int);
int sceNpWebApi2PushEventRegisterPushContextCallback_nid_postfix(int, int, void*, void*);
int sceNpWebApi2PushEventUnregisterPushContextCallback_nid_postfix(int, int);
int sceNpWebApi2PushEventCreatePushContext_nid_postfix(int, PushContextId*);
int sceNpWebApi2PushEventDeletePushContext_nid_postfix(int, PushContextId*);
int sceNpWebApi2PushEventStartPushContextCallback_nid_postfix(int, const PushContextId*);
}

NID_POINTER(webapi2_send_nid, "lQOCF84lvzw");

TEST(npwebapi2_contexts_and_requests) {
    const int lib = sceNpWebApi2Initialize_nid_postfix(1, 128 * 1024);
    CHECK(lib > 0 && lib < 0x8000);
    CHECK(sceNpWebApi2CreateUserContext_nid_postfix(0x8000, 0x10000000) == kInvalidLibContextId);
    CHECK(sceNpWebApi2CreateUserContext_nid_postfix(lib, -1) == kInvalidArgument);
    CHECK(sceNpWebApi2CreateUserContext_nid_postfix(lib == 1 ? 2 : 1, 0x10000000) == kLibNotFound);
    const int user = sceNpWebApi2CreateUserContext_nid_postfix(lib, 0x10000000);
    CHECK(user > 0 && (user >> 16) == lib);
    CHECK(sceNpWebApi2CreateUserContext_nid_postfix(lib, 0x10000000) == kUserAlreadyExist);
    std::int64_t req = 0;
    CHECK(sceNpWebApi2CreateRequest_nid_postfix(user, nullptr, "/p", "GET", nullptr, &req) == kInvalidArgument);
    const ContentParameter noType{12, nullptr, {}};
    CHECK(sceNpWebApi2CreateRequest_nid_postfix(user, "g", "/p", "POST", &noType, &req) == kInvalidContentParameter);
    CHECK(sceNpWebApi2CreateRequest_nid_postfix(user, std::string(63, 'a').c_str(), "/p", "GET", nullptr, &req) == kTooLong);
    CHECK(sceNpWebApi2CreateRequest_nid_postfix(user + 1, "g", "/p", "GET", nullptr, &req) == kUserNotFound);
    const ContentParameter json{2, "application/json", {}};
    CHECK(sceNpWebApi2CreateRequest_nid_postfix(user, "sessionManager", "/v1/playerSessions", "POST", &json, &req) == 0);
    CHECK((req >> 32) == user);
    CHECK(sceNpWebApi2AddHttpRequestHeader_nid_postfix(req, "X-Test", "1") == 0);
    CHECK(sceNpWebApi2AddHttpRequestHeader_nid_postfix(req, nullptr, "1") == kInvalidArgument);
    CHECK(sceNpWebApi2SetRequestTimeout_nid_postfix(req, 5000000) == 0);
    // No PSN sign-in on a disconnected console.
    char body[3] = "{}";
    CHECK(Fn<int (*)(std::int64_t, void*, std::size_t, void*)>(webapi2_send_nid)(req, body, 2, nullptr) == kNotSignedIn);
    CHECK(sceNpWebApi2AddHttpRequestHeader_nid_postfix(req, "Late", "1") == kAfterSend);
    char value[32];
    std::size_t length = 0;
    CHECK(sceNpWebApi2GetHttpResponseHeaderValue_nid_postfix(req, "Content-Type", value, sizeof(value)) == static_cast<int>(0x80432060));
    CHECK(sceNpWebApi2GetHttpResponseHeaderValueLength_nid_postfix(req, "Content-Type", &length) == static_cast<int>(0x80432060));
    CHECK(sceNpWebApi2GetHttpResponseHeaderValue_nid_postfix(req, "Content-Type", value, 0) == kInvalidArgument);
    CHECK(sceNpWebApi2ReadData_nid_postfix(req, value, sizeof(value)) == static_cast<int>(0x80431100));
    CHECK(sceNpWebApi2ReadData_nid_postfix(req, nullptr, 4) == kInvalidArgument);
    CHECK(sceNpWebApi2DeleteRequest_nid_postfix(req) == 0);
    CHECK(sceNpWebApi2DeleteRequest_nid_postfix(req) == kRequestNotFound);
    CHECK(sceNpWebApi2SendRequest_nid_postfix(req, nullptr, 0, nullptr) == kRequestNotFound);
    CHECK(sceNpWebApi2DeleteUserContext_nid_postfix(user) == 0);
    CHECK(sceNpWebApi2DeleteUserContext_nid_postfix(user) == kUserNotFound);
    CHECK(sceNpWebApi2Terminate_nid_postfix(lib) == 0);
    CHECK(sceNpWebApi2Terminate_nid_postfix(lib) == kLibNotFound);
}

TEST(npwebapi2_push_events) {
    const int lib = sceNpWebApi2Initialize_nid_postfix(1, 128 * 1024);
    const int user = sceNpWebApi2CreateUserContext_nid_postfix(lib, 0x10000000);
    const int handle = sceNpWebApi2PushEventCreateHandle_nid_postfix(lib);
    CHECK(handle > 0);
    FilterParameter params[2]{};
    std::strcpy(params[0].dataType, "np:service:presence:onlineStatus");
    std::strcpy(params[1].dataType, "np:service:invitation");
    CHECK(sceNpWebApi2PushEventCreateFilter_nid_postfix(lib, handle, nullptr, 0, params, 0) == kInvalidArgument);
    CHECK(sceNpWebApi2PushEventCreateFilter_nid_postfix(lib, handle, "svc", 0xFFFFFFFFu, params, 2) == kInvalidArgument);
    CHECK(sceNpWebApi2PushEventCreateFilter_nid_postfix(lib, handle + 100, nullptr, 0, params, 2) == kHandleNotFound);
    const int filter = sceNpWebApi2PushEventCreateFilter_nid_postfix(lib, handle, nullptr, 0, params, 2);
    CHECK(filter > 0);
    void* fn = reinterpret_cast<void*>(&GuestCallback);
    CHECK(sceNpWebApi2PushEventRegisterCallback_nid_postfix(user, filter, nullptr, nullptr) == kInvalidArgument);
    CHECK(sceNpWebApi2PushEventRegisterCallback_nid_postfix(user, filter + 100, fn, nullptr) == kFilterNotFound);
    const int cb = sceNpWebApi2PushEventRegisterCallback_nid_postfix(user, filter, fn, &params);
    const int pcb = sceNpWebApi2PushEventRegisterPushContextCallback_nid_postfix(user, filter, fn, nullptr);
    CHECK(cb > 0 && pcb > 0 && cb != pcb);
    // Push contexts are identified by a v4 UUID string.
    PushContextId a{}, b{};
    CHECK(sceNpWebApi2PushEventCreatePushContext_nid_postfix(user, nullptr) == kInvalidArgument);
    CHECK(sceNpWebApi2PushEventCreatePushContext_nid_postfix(user, &a) == 0);
    CHECK(sceNpWebApi2PushEventCreatePushContext_nid_postfix(user, &b) == 0);
    CHECK(std::strlen(a.uuid) == 36 && a.uuid[8] == '-' && a.uuid[14] == '4' && std::strcmp(a.uuid, b.uuid) != 0);
    CHECK(sceNpWebApi2PushEventStartPushContextCallback_nid_postfix(user, &a) == 0);
    CHECK(sceNpWebApi2PushEventDeletePushContext_nid_postfix(user, &a) == 0);
    CHECK(sceNpWebApi2PushEventDeletePushContext_nid_postfix(user, &a) == kPushContextNotFound);
    CHECK(sceNpWebApi2PushEventStartPushContextCallback_nid_postfix(user, &a) == kPushContextNotFound);
    CHECK(sceNpWebApi2PushEventStartPushContextCallback_nid_postfix(user + 1, &b) == kUserNotFound);
    CHECK(sceNpWebApi2PushEventUnregisterCallback_nid_postfix(user, cb) == 0);
    CHECK(sceNpWebApi2PushEventUnregisterCallback_nid_postfix(user, cb) == kCallbackNotFound);
    CHECK(sceNpWebApi2PushEventUnregisterPushContextCallback_nid_postfix(user, pcb) == 0);
    CHECK(sceNpWebApi2PushEventUnregisterPushContextCallback_nid_postfix(user, pcb) == kCallbackNotFound);
    CHECK(sceNpWebApi2PushEventDeleteFilter_nid_postfix(lib, filter) == 0);
    CHECK(sceNpWebApi2PushEventDeleteFilter_nid_postfix(lib, filter) == kFilterNotFound);
    CHECK(sceNpWebApi2PushEventCreateHandle_nid_postfix(lib + 1000) == kLibNotFound);
    // Terminate takes the user contexts and handles with it.
    CHECK(sceNpWebApi2Terminate_nid_postfix(lib) == 0);
    CHECK(sceNpWebApi2PushEventCreatePushContext_nid_postfix(user, &a) == kLibNotFound);
}

// REVIEW_AGC_NET F3: sceNpWebApi2AbortRequest (zpiPsH7dbFQ) is imported by the game's libSceNpCppWebApi.prx.
NID_POINTER(npwebapi2_abort_nid, "zpiPsH7dbFQ");

TEST(npwebapi2_abort_request) {
    CHECK(npwebapi2_abort_nid != nullptr);
    const int lib = sceNpWebApi2Initialize_nid_postfix(1, 0x10000);
    REQUIRE(lib > 0);
    const int user = sceNpWebApi2CreateUserContext_nid_postfix(lib, 77);
    REQUIRE(user > 0);
    std::int64_t req = 0;
    REQUIRE(sceNpWebApi2CreateRequest_nid_postfix(user, "userProfile", "/v1/x", "GET", nullptr, &req) == 0);
    CHECK(sceNpWebApi2AbortRequest_nid_postfix(req) == 0);
    CHECK(sceNpWebApi2AbortRequest_nid_postfix(req) == 0);                    // idempotent
    CHECK(sceNpWebApi2AbortRequest_nid_postfix(req + 1) == kRequestNotFound);
    CHECK(sceNpWebApi2AbortRequest_nid_postfix((static_cast<std::int64_t>(user) + 1) << 32) == kUserNotFound);
    CHECK(sceNpWebApi2AbortRequest_nid_postfix(static_cast<std::int64_t>(0x7ff00001) << 32) == kLibNotFound);
    CHECK(sceNpWebApi2DeleteRequest_nid_postfix(req) == 0);
    CHECK(sceNpWebApi2AbortRequest_nid_postfix(req) == kRequestNotFound);
    CHECK(sceNpWebApi2Terminate_nid_postfix(lib) == 0);
}
