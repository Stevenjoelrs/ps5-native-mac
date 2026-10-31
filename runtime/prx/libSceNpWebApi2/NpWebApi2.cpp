// libSceNpWebApi2 on an offline console: real library/user contexts, requests, push-event handles, filters,
// callbacks and push contexts; nothing reaches PSN because no user is signed in.
//
// References: shadPS4 src/core/libraries/np/np_web_api2/{np_web_api2,np_web_api2_internal,np_web_api2_context}.cpp
// and np/np_error.h (GPL-2.0-or-later; reverse-engineered id encoding, argument checks and error order),
// AnyPS5 core/libs/prx/libSceNpWebApi2/Export.cpp (signatures).
//
// Model:
//  * Library context ids are 1..0x7FFF. A user context id is (library id << 16) | n, a request id is
//    (user context id << 32) | n, so every call finds its library and user context from the id it is given
//    (LIB_CONTEXT_NOT_FOUND, USER_CONTEXT_NOT_FOUND, REQUEST_NOT_FOUND in that order).
//  * sceNpWebApi2SendRequest needs a PSN sign-in, which a console without network never has:
//    SCE_NP_WEBAPI2_ERROR_NOT_SIGNED_IN (0x80553407), checked after the request lookup and before any HTTP
//    request is created. Consequently the response does not exist: header queries fail the way libhttp's
//    sceHttpParseResponseHeader fails on no header block (SCE_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE
//    0x80432060), and ReadData reads from an HTTP request that was never created (SCE_HTTP_ERROR_INVALID_ID
//    0x80431100), the codes the library forwards from libhttp2.
//  * Push events: handles, filters (with their data types), callbacks and push contexts (random v4 UUIDs) are
//    real objects with real ids; callbacks are stored and never called, since no push event can arrive offline
//    (ABI_BRIDGE §5: a stored guest callback needs rt::GuestFn before it may ever be invoked).
//  * Terminate deletes the library context with all its user contexts, requests, handles and filters.
#include "prx/libc/include/General.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int ERROR_INVALID_ARGUMENT = static_cast<int>(0x80553402);
constexpr int ERROR_INVALID_LIB_CONTEXT_ID = static_cast<int>(0x80553403);
constexpr int ERROR_LIB_CONTEXT_NOT_FOUND = static_cast<int>(0x80553404);
constexpr int ERROR_USER_CONTEXT_NOT_FOUND = static_cast<int>(0x80553405);
constexpr int ERROR_REQUEST_NOT_FOUND = static_cast<int>(0x80553406);
constexpr int ERROR_NOT_SIGNED_IN = static_cast<int>(0x80553407);
constexpr int ERROR_INVALID_CONTENT_PARAMETER = static_cast<int>(0x80553408);
constexpr int ERROR_USER_CONTEXT_ALREADY_EXIST = static_cast<int>(0x8055340A);
constexpr int ERROR_PUSH_EVENT_FILTER_NOT_FOUND = static_cast<int>(0x8055340B);
constexpr int ERROR_PUSH_EVENT_CALLBACK_NOT_FOUND = static_cast<int>(0x8055340C);
constexpr int ERROR_HANDLE_NOT_FOUND = static_cast<int>(0x8055340D);
constexpr int ERROR_PARAMETER_TOO_LONG = static_cast<int>(0x80553416);
constexpr int ERROR_LIB_CONTEXT_MAX = static_cast<int>(0x80553418);
constexpr int ERROR_USER_CONTEXT_MAX = static_cast<int>(0x80553419);
constexpr int ERROR_AFTER_SEND = static_cast<int>(0x8055341A);
constexpr int ERROR_PUSH_CONTEXT_NOT_FOUND = static_cast<int>(0x8055341C);
constexpr int SCE_HTTP_ERROR_INVALID_ID = static_cast<int>(0x80431100);
constexpr int SCE_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE = static_cast<int>(0x80432060);
constexpr int USER_ID_INVALID = -1;
constexpr std::uint32_t SERVICE_LABEL_INVALID = 0xFFFFFFFFu;

struct ContentParameter {  // SceNpWebApi2ContentParameter
    std::uint64_t contentLength;
    const char* contentType;
    std::uint8_t reserved[16];
};
struct FilterParameter {  // SceNpWebApi2PushEventFilterParameter
    char dataType[65];
    void* extdDataKey;  // SceNpWebApi2PushEventExtdDataKey[extdDataKeyNum] (char[33] each)
    std::uint64_t extdDataKeyNum;
};
static_assert(sizeof(FilterParameter) == 88 && offsetof(FilterParameter, extdDataKey) == 72);
struct PushContextId {  // SceNpWebApi2PushEventPushContextId
    char uuid[37];
};

struct Request {
    std::string apiGroup, path, method, contentType;
    std::uint64_t contentLength = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::uint32_t timeoutUs = 0;
    bool sent = false;
    bool aborted = false;  // sceNpWebApi2AbortRequest (no transfer is ever in flight offline)
};
struct Callback {
    int filter;
    void* function;  // guest code, stored only
    void* userArg;
};
struct PushContext {
    bool started = false;
};
struct UserContext {
    int userId;
    std::map<std::int64_t, Request> requests;
    std::map<int, Callback> callbacks;
    std::map<int, Callback> pushContextCallbacks;
    std::map<std::string, PushContext> pushContexts;
};
struct Filter {
    int handle;
    std::string serviceName;
    std::uint32_t serviceLabel;
    std::vector<std::string> dataTypes;
};
struct LibraryContext {
    int http2Context;
    std::size_t poolSize;
    std::map<int, UserContext> users;
    std::map<int, bool> handles;  // handle id -> aborted
    std::map<int, Filter> filters;
};

struct State {
    std::mutex mutex;
    std::map<int, LibraryContext> libraries;
    int nextLibrary = 0;
    int nextUser = 0;
    std::uint32_t nextRequest = 0;
    int nextHandle = 0;
    int nextFilter = 0;
    int nextCallback = 0;
};

State& WebApi() {
    static State state;
    return state;
}

int NextId(int& counter, int limit) {
    counter = counter + 1 < limit ? counter + 1 : 1;
    return counter;
}

struct Found {
    int error = 0;
    LibraryContext* library = nullptr;
    UserContext* user = nullptr;
    Request* request = nullptr;
};

Found FindUser(State& s, int userCtxId) {
    Found f;
    const auto lib = s.libraries.find(userCtxId >> 16);
    if (lib == s.libraries.end()) return {ERROR_LIB_CONTEXT_NOT_FOUND};
    f.library = &lib->second;
    const auto user = lib->second.users.find(userCtxId);
    if (user == lib->second.users.end()) return {ERROR_USER_CONTEXT_NOT_FOUND};
    f.user = &user->second;
    return f;
}

Found FindRequest(State& s, std::int64_t requestId) {
    Found f = FindUser(s, static_cast<int>(requestId >> 32));
    if (f.error != 0) return f;
    const auto it = f.user->requests.find(requestId);
    if (it == f.user->requests.end()) return {ERROR_REQUEST_NOT_FOUND};
    f.request = &it->second;
    return f;
}

std::string NewUuid() {
    static std::mutex mutex;
    static std::mt19937_64 engine{std::random_device{}()};
    std::lock_guard lock(mutex);
    std::uint8_t b[16];
    for (int i = 0; i < 16; i += 8) {
        const std::uint64_t r = engine();
        std::memcpy(b + i, &r, 8);
    }
    b[6] = static_cast<std::uint8_t>((b[6] & 0x0F) | 0x40);  // version 4
    b[8] = static_cast<std::uint8_t>((b[8] & 0x3F) | 0x80);  // RFC 4122 variant
    char text[37];
    std::snprintf(text, sizeof(text), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4],
                  b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return text;
}

std::string UuidOf(const PushContextId* id) { return std::string(id->uuid, strnlen(id->uuid, sizeof(id->uuid))); }

int RegisterCallback(int userCtxId, int filterId, void* function, void* userArg, bool pushContext) {
    if (function == nullptr) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    if (f.library->filters.find(filterId) == f.library->filters.end()) return ERROR_PUSH_EVENT_FILTER_NOT_FOUND;
    const int id = NextId(s.nextCallback, 0x70000000);
    (pushContext ? f.user->pushContextCallbacks : f.user->callbacks)[id] = Callback{filterId, function, userArg};
    return id;
}

int UnregisterCallback(int userCtxId, int callbackId, bool pushContext) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    return (pushContext ? f.user->pushContextCallbacks : f.user->callbacks).erase(callbackId) != 0 ? 0 : ERROR_PUSH_EVENT_CALLBACK_NOT_FOUND;
}

}  // namespace

extern "C" {

// ---- library and user contexts ------------------------------------------------------------------------------

int APS5_VABI sceNpWebApi2Initialize_nid_postfix(int libHttp2CtxId, std::size_t poolSize) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    if (s.libraries.size() >= 0x7FFF) return ERROR_LIB_CONTEXT_MAX;
    int id;
    do id = NextId(s.nextLibrary, 0x8000);
    while (s.libraries.count(id) != 0);
    s.libraries[id] = LibraryContext{libHttp2CtxId, poolSize, {}, {}, {}};
    return id;
}

int APS5_VABI sceNpWebApi2Terminate_nid_postfix(int libCtxId) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    return s.libraries.erase(libCtxId) != 0 ? 0 : ERROR_LIB_CONTEXT_NOT_FOUND;
}

int APS5_VABI sceNpWebApi2CreateUserContext_nid_postfix(int libCtxId, int userId) {
    if (libCtxId >= 0x8000) return ERROR_INVALID_LIB_CONTEXT_ID;
    if (userId == USER_ID_INVALID) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    const auto lib = s.libraries.find(libCtxId);
    if (lib == s.libraries.end()) return ERROR_LIB_CONTEXT_NOT_FOUND;
    for (const auto& [id, user] : lib->second.users)
        if (user.userId == userId) return ERROR_USER_CONTEXT_ALREADY_EXIST;
    if (lib->second.users.size() >= 0xFFFF) return ERROR_USER_CONTEXT_MAX;
    int id;
    do id = (libCtxId << 16) | NextId(s.nextUser, 0x10000);
    while (lib->second.users.count(id) != 0);
    lib->second.users[id] = UserContext{userId, {}, {}, {}, {}};
    return id;
}

int APS5_VABI sceNpWebApi2DeleteUserContext_nid_postfix(int userCtxId) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    f.library->users.erase(userCtxId);
    return 0;
}

// ---- requests -----------------------------------------------------------------------------------------------

int APS5_VABI sceNpWebApi2CreateRequest_nid_postfix(int userCtxId, const char* apiGroup, const char* path, const char* method,
                                                     const ContentParameter* contentParameter, std::int64_t* requestId) {
    if (apiGroup == nullptr || path == nullptr || method == nullptr) return ERROR_INVALID_ARGUMENT;
    if (contentParameter != nullptr && contentParameter->contentLength != 0 && contentParameter->contentType == nullptr)
        return ERROR_INVALID_CONTENT_PARAMETER;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    if (std::strlen(apiGroup) >= 63) return ERROR_PARAMETER_TOO_LONG;
    std::int64_t id;
    do {
        s.nextRequest = s.nextRequest + 1 != 0 ? s.nextRequest + 1 : 1;
        id = (static_cast<std::int64_t>(userCtxId) << 32) | s.nextRequest;
    } while (f.user->requests.count(id) != 0);
    Request request;
    request.apiGroup = apiGroup;
    request.path = path;
    request.method = method;
    if (contentParameter != nullptr) {
        request.contentLength = contentParameter->contentLength;
        if (contentParameter->contentType != nullptr) request.contentType = contentParameter->contentType;
    }
    f.user->requests.emplace(id, std::move(request));
    if (requestId != nullptr) *requestId = id;
    return 0;
}

int APS5_VABI sceNpWebApi2DeleteRequest_nid_postfix(std::int64_t requestId) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    f.user->requests.erase(requestId);
    return 0;
}

// Aborts the request's transfer. Offline nothing is ever in flight (SendRequest fails at the sign-in check), so
// this validates the id like every request call (LIB/USER/REQUEST_NOT_FOUND) and records the abort; the request
// stays until DeleteRequest. Imported by the game's libSceNpCppWebApi.prx (REVIEW_AGC_NET F3).
int APS5_VABI sceNpWebApi2AbortRequest_nid_postfix(std::int64_t requestId) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    f.request->aborted = true;
    return 0;
}

int APS5_VABI sceNpWebApi2AddHttpRequestHeader_nid_postfix(std::int64_t requestId, const char* fieldName, const char* fieldValue) {
    if (fieldName == nullptr || fieldValue == nullptr) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    if (f.request->sent) return ERROR_AFTER_SEND;
    f.request->headers.emplace_back(fieldName, fieldValue);
    return 0;
}

int APS5_VABI sceNpWebApi2SetRequestTimeout_nid_postfix(std::int64_t requestId, std::uint32_t timeout) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    f.request->timeoutUs = timeout;
    return 0;
}

int APS5_VABI sceNpWebApi2SendRequest_nid_postfix(std::int64_t requestId, void* data, std::size_t dataSize, void* responseInformationOption) {
    (void)data;
    (void)dataSize;
    (void)responseInformationOption;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    f.request->sent = true;
    return ERROR_NOT_SIGNED_IN;  // no PSN sign-in on a console without network
}

int APS5_VABI sceNpWebApi2ReadData_nid_postfix(std::int64_t requestId, void* data, std::size_t size) {
    if (data == nullptr || size == 0) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    return SCE_HTTP_ERROR_INVALID_ID;  // the underlying libhttp2 request was never created
}

int APS5_VABI sceNpWebApi2GetHttpResponseHeaderValue_nid_postfix(std::int64_t requestId, const char* fieldName, char* value, std::size_t valueSize) {
    if (fieldName == nullptr || value == nullptr || valueSize == 0) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    return SCE_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;  // no response header block exists
}

int APS5_VABI sceNpWebApi2GetHttpResponseHeaderValueLength_nid_postfix(std::int64_t requestId, const char* fieldName, std::size_t* length) {
    if (fieldName == nullptr || length == nullptr) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindRequest(s, requestId);
    if (f.error != 0) return f.error;
    return SCE_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
}

// ---- push events --------------------------------------------------------------------------------------------

int APS5_VABI sceNpWebApi2PushEventCreateHandle_nid_postfix(int libCtxId) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    const auto lib = s.libraries.find(libCtxId);
    if (lib == s.libraries.end()) return ERROR_LIB_CONTEXT_NOT_FOUND;
    const int id = NextId(s.nextHandle, 0x70000000);
    lib->second.handles[id] = false;
    return id;
}

int APS5_VABI sceNpWebApi2PushEventCreateFilter_nid_postfix(int libCtxId, int handleId, const char* npServiceName, std::uint32_t npServiceLabel,
                                                            const FilterParameter* filterParam, std::size_t filterParamNum) {
    if ((npServiceName != nullptr && npServiceLabel == SERVICE_LABEL_INVALID) || filterParam == nullptr || filterParamNum == 0)
        return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    const auto lib = s.libraries.find(libCtxId);
    if (lib == s.libraries.end()) return ERROR_LIB_CONTEXT_NOT_FOUND;
    if (lib->second.handles.find(handleId) == lib->second.handles.end()) return ERROR_HANDLE_NOT_FOUND;
    Filter filter{handleId, npServiceName != nullptr ? npServiceName : "", npServiceLabel, {}};
    for (std::size_t i = 0; i < filterParamNum; ++i)
        filter.dataTypes.emplace_back(filterParam[i].dataType, strnlen(filterParam[i].dataType, sizeof(filterParam[i].dataType)));
    const int id = NextId(s.nextFilter, 0x70000000);
    lib->second.filters[id] = std::move(filter);
    return id;
}

int APS5_VABI sceNpWebApi2PushEventDeleteFilter_nid_postfix(int libCtxId, int filterId) {
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    const auto lib = s.libraries.find(libCtxId);
    if (lib == s.libraries.end()) return ERROR_LIB_CONTEXT_NOT_FOUND;
    return lib->second.filters.erase(filterId) != 0 ? 0 : ERROR_PUSH_EVENT_FILTER_NOT_FOUND;
}

int APS5_VABI sceNpWebApi2PushEventRegisterCallback_nid_postfix(int userCtxId, int filterId, void* callback, void* userArg) {
    return RegisterCallback(userCtxId, filterId, callback, userArg, false);
}
int APS5_VABI sceNpWebApi2PushEventUnregisterCallback_nid_postfix(int userCtxId, int callbackId) {
    return UnregisterCallback(userCtxId, callbackId, false);
}
int APS5_VABI sceNpWebApi2PushEventRegisterPushContextCallback_nid_postfix(int userCtxId, int filterId, void* callback, void* userArg) {
    return RegisterCallback(userCtxId, filterId, callback, userArg, true);
}
int APS5_VABI sceNpWebApi2PushEventUnregisterPushContextCallback_nid_postfix(int userCtxId, int callbackId) {
    return UnregisterCallback(userCtxId, callbackId, true);
}

int APS5_VABI sceNpWebApi2PushEventCreatePushContext_nid_postfix(int userCtxId, PushContextId* pushCtxId) {
    if (pushCtxId == nullptr) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    std::string uuid;
    do uuid = NewUuid();
    while (f.user->pushContexts.count(uuid) != 0);
    f.user->pushContexts[uuid] = PushContext{};
    PushContextId out{};
    std::memcpy(out.uuid, uuid.c_str(), uuid.size() + 1);
    std::memcpy(pushCtxId, &out, sizeof(out));
    return 0;
}

int APS5_VABI sceNpWebApi2PushEventDeletePushContext_nid_postfix(int userCtxId, PushContextId* pushCtxId) {
    if (pushCtxId == nullptr) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    return f.user->pushContexts.erase(UuidOf(pushCtxId)) != 0 ? 0 : ERROR_PUSH_CONTEXT_NOT_FOUND;
}

// Starts delivery for the push context; offline nothing is ever delivered.
int APS5_VABI sceNpWebApi2PushEventStartPushContextCallback_nid_postfix(int userCtxId, const PushContextId* pushCtxId) {
    if (pushCtxId == nullptr) return ERROR_INVALID_ARGUMENT;
    auto& s = WebApi();
    std::lock_guard lock(s.mutex);
    Found f = FindUser(s, userCtxId);
    if (f.error != 0) return f.error;
    const auto it = f.user->pushContexts.find(UuidOf(pushCtxId));
    if (it == f.user->pushContexts.end()) return ERROR_PUSH_CONTEXT_NOT_FOUND;
    it->second.started = true;
    return 0;
}

}  // extern "C"

APS5_EXPORT("+o9816YQhqQ", sceNpWebApi2Initialize_nid_postfix);
APS5_EXPORT("zpiPsH7dbFQ", sceNpWebApi2AbortRequest_nid_postfix);
APS5_EXPORT("bEvXpcEk200", sceNpWebApi2Terminate_nid_postfix);
APS5_EXPORT("sk54bi6FtYM", sceNpWebApi2CreateUserContext_nid_postfix);
APS5_EXPORT("9X9+cneTGUU", sceNpWebApi2DeleteUserContext_nid_postfix);
APS5_EXPORT("3EI-OSJ65Xc", sceNpWebApi2CreateRequest_nid_postfix);
APS5_EXPORT("vvzWO-DvG1s", sceNpWebApi2DeleteRequest_nid_postfix);
APS5_EXPORT("egOOvrnF6mI", sceNpWebApi2AddHttpRequestHeader_nid_postfix);
APS5_EXPORT("TjAutbrkr60", sceNpWebApi2SetRequestTimeout_nid_postfix);
APS5_EXPORT("lQOCF84lvzw", sceNpWebApi2SendRequest_nid_postfix);
APS5_EXPORT("OOY9+ObfKec", sceNpWebApi2ReadData_nid_postfix);
APS5_EXPORT("hksbskNToEA", sceNpWebApi2GetHttpResponseHeaderValue_nid_postfix);
APS5_EXPORT("HwP3aM+c85c", sceNpWebApi2GetHttpResponseHeaderValueLength_nid_postfix);
APS5_EXPORT("WV1GwM32NgY", sceNpWebApi2PushEventCreateHandle_nid_postfix);
APS5_EXPORT("MsaFhR+lPE4", sceNpWebApi2PushEventCreateFilter_nid_postfix);
APS5_EXPORT("KJdPcOGmK58", sceNpWebApi2PushEventDeleteFilter_nid_postfix);
APS5_EXPORT("fY3QqeNkF8k", sceNpWebApi2PushEventRegisterCallback_nid_postfix);
APS5_EXPORT("hOnIlcGrO6g", sceNpWebApi2PushEventUnregisterCallback_nid_postfix);
APS5_EXPORT("lxtHJMwBsaU", sceNpWebApi2PushEventRegisterPushContextCallback_nid_postfix);
APS5_EXPORT("PmyrbbJSFz0", sceNpWebApi2PushEventUnregisterPushContextCallback_nid_postfix);
APS5_EXPORT("NNVf18SlbT8", sceNpWebApi2PushEventCreatePushContext_nid_postfix);
APS5_EXPORT("QafxeZM3WK4", sceNpWebApi2PushEventDeletePushContext_nid_postfix);
APS5_EXPORT("AAj9X+4aGYA", sceNpWebApi2PushEventStartPushContextCallback_nid_postfix);
