// Ported from AnyPS5 core/libs/prx/libSceNpManager/Export.cpp (GPL-2.0, commit 5507642).
// Builds unchanged for macOS arm64 (PSN signed out). Registered guest callbacks are stored, never called,
// so no bridge call is needed; the NotImplemented entries are listed in the project open-items list.
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include <atomic>
#include <mutex>
#include <unordered_map>

// PSN is not emulated: the user is reported as signed out and online queries fail.
static constexpr int SCE_NP_ERROR_INVALID_ARGUMENT = static_cast<int>(0x80550003);
static constexpr int SCE_NP_ERROR_INVALID_SIZE = static_cast<int>(0x80550011);
static constexpr int SCE_NP_ERROR_SIGNED_OUT = static_cast<int>(0x80550006);
static constexpr int SCE_NP_ERROR_USER_NOT_FOUND = static_cast<int>(0x80550007);
static constexpr int SCE_NP_ERROR_CALLBACK_ALREADY_REGISTERED = static_cast<int>(0x80550008);
static constexpr int SCE_NP_ERROR_CALLBACK_NOT_REGISTERED = static_cast<int>(0x80550009);
static constexpr int SCE_NP_ERROR_ABORTED = static_cast<int>(0x80550012);
static constexpr int SCE_NP_ERROR_REQUEST_MAX = static_cast<int>(0x80550013);
static constexpr int SCE_NP_ERROR_REQUEST_NOT_FOUND = static_cast<int>(0x80550014);
static constexpr int SCE_NP_ERROR_INVALID_ID = static_cast<int>(0x80550015);
static constexpr int NP_REQUEST_LIMIT = 0x20;
static constexpr uint32_t NP_STATE_SIGNED_OUT = 1;
static constexpr uint32_t NP_REACHABILITY_STATE_UNAVAILABLE = 0;

static std::atomic<int> g_nextRequest{1};

namespace {
std::mutex reachabilityMutex;
void* reachabilityCallback = nullptr;
void* reachabilityUserdata = nullptr;
std::mutex requestMutex;
enum class RequestState { Ready, Aborted, Complete };
struct Request {
    bool async;
    RequestState state;
    int result;
};
std::unordered_map<int, Request> liveRequests;

int AddRequest(bool async) {
    std::lock_guard lock(requestMutex);
    if (liveRequests.size() >= NP_REQUEST_LIMIT) return SCE_NP_ERROR_REQUEST_MAX;
    const int reqId = g_nextRequest.fetch_add(1, std::memory_order_relaxed);
    liveRequests.emplace(reqId, Request{async, RequestState::Ready, 0});
    return reqId;
}
}

extern "C" {

int APS5_VABI sceNpAbortRequest(int req_id) {
    std::lock_guard lock(requestMutex);
    const auto it = liveRequests.find(req_id);
    if (it == liveRequests.end()) return SCE_NP_ERROR_REQUEST_NOT_FOUND;
    if (it->second.state != RequestState::Complete) it->second.state = RequestState::Aborted;
    return 0;
}

int APS5_VABI sceNpCheckCallback(void) {
    return 0;
}

int APS5_VABI sceNpCheckNpAvailability(int req_id, const NpOnlineId* online_id) {
 (void)req_id;
 if (!online_id) return SCE_NP_ERROR_INVALID_ARGUMENT;
 return SCE_NP_ERROR_USER_NOT_FOUND;
}

int APS5_VABI sceNpCheckNpReachability(int req_id, int user_id) {
 (void)req_id;
 (void)user_id;
 return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpCheckPremium(int req_id, const NpCheckPremiumParameter* param, NpCheckPremiumResult* result) {
    (void)req_id;
    (void)param;
    (void)result;
    return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpCreateAsyncRequest(const NpCreateAsyncRequestParameter* param) {
    if (!param) return SCE_NP_ERROR_INVALID_ARGUMENT;
    if (param->size != sizeof(NpCreateAsyncRequestParameter)) return SCE_NP_ERROR_INVALID_SIZE;
    return AddRequest(true);
}

int APS5_VABI sceNpCreateRequest(void) {
    return AddRequest(false);
}

int APS5_VABI sceNpDeleteRequest(int req_id) {
    std::lock_guard lock(requestMutex);
    return liveRequests.erase(req_id) ? 0 : SCE_NP_ERROR_REQUEST_NOT_FOUND;
}

int APS5_VABI sceNpGetAccountAge(int req_id, int user_id, uint8_t* age) {
 (void)req_id;
 (void)user_id;
 if (!age) return SCE_NP_ERROR_INVALID_ARGUMENT;
 return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpGetAccountCountryA(int user_id, void* country_code) {
    (void)user_id;
    (void)country_code;
    return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpGetAccountIdA(int user_id, uint64_t* account_id) {
    (void)user_id;
    (void)account_id;
    return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpGetNpId(int user_id, NpId* np_id) {
    (void)user_id;
    if (!np_id) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpGetNpReachabilityState(int user_id, uint32_t* state) {
    (void)user_id;
    if (!state) return SCE_NP_ERROR_INVALID_ARGUMENT;
    *state = NP_REACHABILITY_STATE_UNAVAILABLE;
    return 0;
}

int APS5_VABI sceNpGetOnlineId(int user_id, NpOnlineId* online_id) {
    (void)user_id;
    (void)online_id;
    return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpGetState(int user_id, uint32_t* state) {
    (void)user_id;
    if (!state) return SCE_NP_ERROR_INVALID_ARGUMENT;
    *state = NP_STATE_SIGNED_OUT;
    return 0;
}

int APS5_VABI sceNpHasSignedUp(int user_id, bool* has_signed_up) {
    (void)user_id;
    if (!has_signed_up) return SCE_NP_ERROR_INVALID_ARGUMENT;
    *has_signed_up = false;
    return 0;
}

int APS5_VABI sceNpPollAsync(int req_id, int* result) {
    if (!result) return SCE_NP_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(requestMutex);
    const auto it = liveRequests.find(req_id);
    if (it == liveRequests.end()) return SCE_NP_ERROR_REQUEST_NOT_FOUND;
    // No manager operation has completed this request yet. Polling a synchronous or ready async
    // request is an invalid ID, matching shadPS4's request-state model.
    if (!it->second.async || it->second.state == RequestState::Ready) return SCE_NP_ERROR_INVALID_ID;
    if (it->second.state == RequestState::Aborted) {
        it->second.result = SCE_NP_ERROR_ABORTED;
    }
    *result = it->second.result;
    return 0;
}

void APS5_VABI sceNpRegisterGamePresenceCallback(void* callback, void* userdata) {
 (void)callback;
 (void)userdata;
 NotImplemented_nid_no_patch(__func__);
}

int APS5_VABI sceNpRegisterNpReachabilityStateCallback(void* callback, void* userdata) {
    if (!callback) return SCE_NP_ERROR_INVALID_ARGUMENT;
    std::lock_guard lock(reachabilityMutex);
    if (reachabilityCallback) return SCE_NP_ERROR_CALLBACK_ALREADY_REGISTERED;
    reachabilityCallback = callback;
    reachabilityUserdata = userdata;
    return 0;
}

int APS5_VABI sceNpUnregisterNpReachabilityStateCallback(void) {
    std::lock_guard lock(reachabilityMutex);
    if (!reachabilityCallback) return SCE_NP_ERROR_CALLBACK_NOT_REGISTERED;
    reachabilityCallback = nullptr;
    reachabilityUserdata = nullptr;
    return 0;
}

int APS5_VABI sceNpRegisterPlusEventCallback(void* callback, void* userdata) {
    (void)userdata;
    if (!callback) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return 0;
}

int APS5_VABI sceNpRegisterPremiumEventCallback(void* callback, void* userdata) {
    (void)userdata;
    if (!callback) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return 0;
}

int APS5_VABI sceNpRegisterStateCallback(void* callback, void* userdata) {
    (void)userdata;
    if (!callback) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return 0;
}

int APS5_VABI sceNpSetContentRestriction(const NpContentRestriction* restriction) {
 (void)restriction;
 NotImplemented_nid_no_patch(__func__);
 return 0;
}

int APS5_VABI sceNpSetNpTitleId(const NpTitleId* title_id, const NpTitleSecret* title_secret) {
    (void)title_id;
    (void)title_secret;
    return 0;
}

int APS5_VABI sceNpSetTimeout(int reqId, int32_t resolveRetry, uint32_t resolveTimeout, uint32_t connTimeout,
    uint32_t sendTimeout, uint32_t recvTimeout) {
    constexpr uint32_t minResolveTimeout = 1000000;
    constexpr uint32_t minTransferTimeout = 10000000;
    auto belowMinimum = [](uint32_t timeout, uint32_t minimum) { return timeout != 0 && timeout < minimum; };
    if (reqId <= 0 || resolveRetry < 0) return SCE_NP_ERROR_INVALID_ARGUMENT;
    if (resolveRetry == 0 && resolveTimeout == 0 && connTimeout == 0 && sendTimeout == 0 && recvTimeout == 0) {
        return SCE_NP_ERROR_INVALID_ARGUMENT;
    }
    if (belowMinimum(resolveTimeout, minResolveTimeout) || belowMinimum(connTimeout, minTransferTimeout) ||
        belowMinimum(sendTimeout, minTransferTimeout) || belowMinimum(recvTimeout, minTransferTimeout)) {
        return SCE_NP_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard lock(requestMutex);
    return liveRequests.count(reqId) ? 0 : SCE_NP_ERROR_REQUEST_NOT_FOUND;
}

int APS5_VABI sceNpUnregisterStateCallback(void) {
    return 0;
}

int APS5_VABI sceNpGetAccountLanguage2(int req_id, int user_id, void* language) {
    (void)req_id;
    (void)user_id;
    (void)language;
    return SCE_NP_ERROR_SIGNED_OUT;
}

// SDK: int sceNpNotifyPremiumFeature(const SceNpNotifyPremiumFeatureParameter* param), the PS5 successor of
// sceNpNotifyPlusFeature. It only tells the PSN service that a premium (PS Plus) feature is in use; on a console
// with no PSN sign-in there is nothing to report, so a valid notification is accepted and dropped (shadPS4
// sceNpNotifyPlusFeature and AnyPS5 also return SCE_OK). A null parameter is rejected like every other NP entry.
int APS5_VABI sceNpNotifyPremiumFeature(const void* param) {
    if (!param) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return 0;
}

int APS5_VABI sceNpRegisterStateCallbackA(void* callback, void* userdata) {
    (void)userdata;
    if (!callback) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return 1;
}

int APS5_VABI sceNpUnregisterStateCallbackA(int callback_id) {
    (void)callback_id;
    return 0;
}

int APS5_VABI sceNpUnregisterPremiumEventCallback(void) {
    return 0;
}

// SDK: int sceNpGetUserIdByAccountId(SceNpAccountId accountId, SceUserServiceUserId* userId). AnyPS5 left it
// unimplemented (the game imports it). No local user is signed in to a PSN account on this build (every
// sceNpGetAccountIdA answers SIGNED_OUT), so no account id can be resolved. shadPS4 (np_manager.cpp
// sceNpGetUserIdByAccountId): account id 0 or a null out pointer -> INVALID_ARGUMENT; without a PSN session ->
// SIGNED_OUT (USER_NOT_FOUND only when the account resolves to a local user that is not logged in, which needs a
// session). *user_id is left untouched on failure.
int APS5_VABI sceNpGetUserIdByAccountId(uint64_t account_id, int* user_id) {
    if (account_id == 0 || !user_id) return SCE_NP_ERROR_INVALID_ARGUMENT;
    return SCE_NP_ERROR_SIGNED_OUT;
}

int APS5_VABI sceNpGetSandboxInfo(void* sandbox_info) {
    (void)sandbox_info;
    NotImplemented_nid_no_patch(__func__);
    return 0;
}

}

APS5_EXPORT("3Zl8BePTh9Y", sceNpCheckCallback);
APS5_EXPORT("GpLQDNKICac", sceNpCreateRequest);
APS5_EXPORT("O80NrhUOPGY", sceNpCheckPremium);
APS5_EXPORT("S7QTn72PrDw", sceNpDeleteRequest);
APS5_EXPORT("rbknaUjpqWo", sceNpGetAccountIdA);
APS5_EXPORT("XDncXQIJUSk", sceNpGetOnlineId);
APS5_EXPORT("qQJfO8HAiaY", sceNpRegisterStateCallbackA);
APS5_EXPORT("KfGZg2y73oM", sceNpCheckNpReachability);
APS5_EXPORT("Oad3rvY-NJQ", sceNpHasSignedUp);
APS5_EXPORT("Ec63y59l9tw", sceNpSetNpTitleId);
APS5_EXPORT("P6piso307SE", sceNpNotifyPremiumFeature);
APS5_EXPORT("VgYczPGB5ss", sceNpGetUserIdByAccountId);
