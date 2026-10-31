// libSceNpAuth for the native runtime (offline, PSN signed-out console).
//
// Authorization codes and ID tokens are issued by the PSN auth server for a signed-in user; on this console the
// request machinery is real and every token request completes with SCE_NP_ERROR_SIGNED_OUT. The request model
// (ids from 0x10000001, 16 live requests, Ready -> Complete / Aborted states, async requests report through
// PollAsync) is shadPS4's src/core/libraries/np/np_auth.cpp (main, 2026) and KytyPS5's LibNpAuth
// (src/libs/libNet.cpp @16a7fe6), which agree; the parameter checks are shadPS4's.
//
// Eboot use (static disassembly of data/eboot.elf, never executed):
//   0xea75b8 / 0xea7f98  CreateAsyncRequest(&param) with param.size = 0x18 (size, cpu affinity, priority)
//   0xea7806  GetAuthorizationCodeV3(req, &param, &auth_code, &issuer_id); param = {size, user_id, client_id,
//             scope} (32 B); then PollAsync(req, &result) with result preset to -1 (0xea7515), and
//             DeleteRequest on any error (0xea7840)
//   0xea81d8  GetIdTokenV3(req, &param, &token)
// Error codes: SCE_NP_AUTH_ERROR_* 0x805503xx and SCE_NP_ERROR_SIGNED_OUT 0x80550006 (PS5 error list,
// apewalkers/PS5-Software-ErrorLookup; same values in shadPS4 np_error.h and Kyty).
// Choices (documented): the SDK's V3 parameter sizes are taken from the eboot (32 B for the authorization
// code, 40 B for the ID token: size, user_id, client_id, client_secret, scope); a user id of -1 is invalid
// as in shadPS4; output buffers are cleared when a token cannot be issued.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include "prx/libc/include/General.hpp"

struct NpAuthCreateAsyncRequestParameter {
    std::uint64_t size;
    std::uint64_t cpu_affinity_mask;
    std::int32_t thread_priority;
    std::uint8_t padding[4];
};

struct NpAuthGetAuthorizationCodeParameterV3 {
    std::uint64_t size;
    std::int32_t user_id;
    std::uint8_t padding[4];
    const void* client_id;
    const char* scope;
};

struct NpAuthGetIdTokenParameterV3 {
    std::uint64_t size;
    std::int32_t user_id;
    std::uint8_t padding[4];
    const void* client_id;
    const void* client_secret;
    const char* scope;
};

struct NpAuthorizationCode { char code[129]; std::uint8_t padding[7]; };
struct NpIdToken { char token[4097]; std::uint8_t padding[7]; };

static_assert(sizeof(NpAuthCreateAsyncRequestParameter) == 0x18);
static_assert(sizeof(NpAuthGetAuthorizationCodeParameterV3) == 32 && sizeof(NpAuthGetIdTokenParameterV3) == 40);
static_assert(sizeof(NpAuthorizationCode) == 136 && sizeof(NpIdToken) == 4104);

namespace {

constexpr int kInvalidArgument = static_cast<int>(0x80550301);
constexpr int kInvalidSize = static_cast<int>(0x80550302);
constexpr int kAborted = static_cast<int>(0x80550304);
constexpr int kRequestMax = static_cast<int>(0x80550305);
constexpr int kRequestNotFound = static_cast<int>(0x80550306);
constexpr int kInvalidId = static_cast<int>(0x80550307);
constexpr int kNpSignedOut = static_cast<int>(0x80550006);
constexpr int kRequestLimit = 16;
constexpr int kRequestIdOffset = 0x10000000;

enum class RequestState { None, Ready, Aborted, Complete };

struct Request {
    RequestState state = RequestState::None;
    bool async = false;
    int result = 0;
};

struct State {
    std::mutex mutex;
    std::vector<Request> requests;
    int active = 0;
};

State& Lib() {
    static State state;
    return state;
}

// Caller holds the lock.
Request* Find(State& lib, int req_id) {
    const long index = static_cast<long>(req_id) - kRequestIdOffset - 1;
    if (lib.active == 0 || index < 0 || static_cast<std::size_t>(index) >= lib.requests.size() ||
        lib.requests[static_cast<std::size_t>(index)].state == RequestState::None) {
        return nullptr;
    }
    return &lib.requests[static_cast<std::size_t>(index)];
}

int Create(bool async) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (lib.active >= kRequestLimit) return kRequestMax;
    std::size_t index = 0;
    while (index < lib.requests.size() && lib.requests[index].state != RequestState::None) ++index;
    if (index == lib.requests.size()) lib.requests.emplace_back();
    lib.requests[index] = Request{RequestState::Ready, async, 0};
    ++lib.active;
    return static_cast<int>(index) + kRequestIdOffset + 1;
}

// A token request on `req_id`: no token can be issued while signed out.
int CompleteSignedOut(int req_id) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    Request* request = Find(lib, req_id);
    if (request == nullptr) return kRequestNotFound;
    if (request->state == RequestState::Complete) {
        request->result = kInvalidArgument;
        return kInvalidArgument;
    }
    if (request->state == RequestState::Aborted) {
        request->result = kAborted;
        return kAborted;
    }
    request->state = RequestState::Complete;
    request->result = kNpSignedOut;
    return request->async ? 0 : kNpSignedOut;
}

int WaitOrPoll(int req_id, int* result) {
    if (result == nullptr) return kInvalidArgument;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    Request* request = Find(lib, req_id);
    if (request == nullptr) return kRequestNotFound;
    if (!request->async || request->state == RequestState::Ready) return kInvalidId;
    *result = request->result;
    return 0;   // finished (nothing is ever in flight)
}

}  // namespace

extern "C" {

int APS5_VABI sceNpAuthCreateAsyncRequest(const NpAuthCreateAsyncRequestParameter* param) {
    if (param == nullptr) return kInvalidArgument;
    if (param->size != sizeof(NpAuthCreateAsyncRequestParameter)) return kInvalidSize;
    return Create(true);
}

int APS5_VABI sceNpAuthDeleteRequest(int req_id) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    Request* request = Find(lib, req_id);
    if (request == nullptr) return kRequestNotFound;
    *request = Request{};
    --lib.active;
    return 0;
}

int APS5_VABI sceNpAuthGetAuthorizationCodeV3(int req_id, const NpAuthGetAuthorizationCodeParameterV3* param,
                                              NpAuthorizationCode* auth_code, int* issuer_id) {
    if (param == nullptr || auth_code == nullptr) return kInvalidArgument;
    if (param->size != sizeof(NpAuthGetAuthorizationCodeParameterV3)) return kInvalidSize;
    if (param->user_id == -1 || param->client_id == nullptr || param->scope == nullptr) return kInvalidArgument;
    std::memset(auth_code, 0, sizeof(*auth_code));
    if (issuer_id != nullptr) *issuer_id = 0;
    return CompleteSignedOut(req_id);
}

int APS5_VABI sceNpAuthGetIdTokenV3(int req_id, const NpAuthGetIdTokenParameterV3* param, NpIdToken* token) {
    if (param == nullptr || token == nullptr) return kInvalidArgument;
    if (param->size != sizeof(NpAuthGetIdTokenParameterV3)) return kInvalidSize;
    if (param->user_id == -1 || param->client_id == nullptr || param->client_secret == nullptr || param->scope == nullptr) {
        return kInvalidArgument;
    }
    std::memset(token, 0, sizeof(*token));
    return CompleteSignedOut(req_id);
}

int APS5_VABI sceNpAuthPollAsync(int req_id, int* result) {
    return WaitOrPoll(req_id, result);
}

// Host-only (tests).
void NpAuthResetForTests_nid_no_patch() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    lib.requests.clear();
    lib.active = 0;
}

}  // extern "C"

APS5_EXPORT("N+mr7GjTvr8", sceNpAuthCreateAsyncRequest);
APS5_EXPORT("H8wG9Bk-nPc", sceNpAuthDeleteRequest);
APS5_EXPORT("KI4dHLlTNl0", sceNpAuthGetAuthorizationCodeV3);
APS5_EXPORT("RdsFVsgSpZY", sceNpAuthGetIdTokenV3);
APS5_EXPORT("gjSyfzSsDcE", sceNpAuthPollAsync);
