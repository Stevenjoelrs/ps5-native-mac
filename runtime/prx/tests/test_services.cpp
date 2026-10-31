// libSceUserService, libSceSystemService, libSceNpManager (AnyPS5 ports, no host dependencies).
#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

#include "minitest.hpp"
#include "SceTypes.hpp"
#include "prx/libSceUserService/UserService.hpp"
#include "prx/libSceSystemService/SystemService.hpp"

extern "C" {
int sceUserServiceInitialize(const void* params);
int sceUserServiceGetInitialUser(int* user_id);
int sceUserServiceGetUserName(int user_id, char* name, std::size_t size);
int sceUserServiceGetAgeLevel(int user_id, std::uint32_t* age_level);
int sceUserServiceTerminate(void);
int sceSystemServiceParamGetInt(int paramId, int* value);
int sceSystemServiceLoadExec(const char* path, const char* const* arguments);
int sceSystemServiceInitializePlayerDialogParam(void* param);
int sceSystemServiceLaunchPlayerDialog(const void* param);
int sceNpCheckNpReachability(int req_id, int user_id);
int sceNpCreateRequest(void);
int sceNpCreateAsyncRequest(const NpCreateAsyncRequestParameter* param);
int sceNpAbortRequest(int req_id);
int sceNpDeleteRequest(int req_id);
int sceNpPollAsync(int req_id, int* result);
int sceNpRegisterStateCallback(void* callback, void* userdata);
int sceNpSetContentRestriction(const void* restriction);
int sceNpGetUserIdByAccountId(std::uint64_t account_id, int* user_id);
int sceNpNotifyPremiumFeature(const void* param);
}

TEST(services_user_service_initial_user) {
    CHECK(sceUserServiceInitialize(nullptr) == 0);
    int user = 0;
    CHECK(sceUserServiceGetInitialUser(&user) == 0);
    CHECK(user == USER_SERVICE_INITIAL_USER_ID);
    char name[USER_SERVICE_MAX_USER_NAME_LENGTH + 1] = {};
    CHECK(sceUserServiceGetUserName(user, name, sizeof(name)) == 0);
    CHECK(std::strcmp(name, USER_SERVICE_INITIAL_USER_NAME) == 0);
    std::uint32_t age = 0;
    CHECK(sceUserServiceGetAgeLevel(user + 1, &age) == USER_SERVICE_ERROR_NOT_LOGGED_IN);
    CHECK(sceUserServiceGetAgeLevel(user, &age) == 0 && age == 0xFFFFFFFFu);
}

TEST(services_np_manager_concurrent_request_lifecycle) {
    constexpr int kWorkers = 8;
    constexpr int kRounds = 64;
    constexpr int kAborted = static_cast<int>(0x80550012);
    constexpr int kRequestNotFound = static_cast<int>(0x80550014);
    constexpr int kInvalidId = static_cast<int>(0x80550015);
    NpCreateAsyncRequestParameter param{sizeof(NpCreateAsyncRequestParameter), 0, 0, {}};
    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::atomic<int> failures{0};
    std::atomic<int> completed{0};
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (int worker = 0; worker < kWorkers; ++worker) {
        workers.emplace_back([&, worker] {
            (void)worker;
            int localFailures = 0;
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (int round = 0; round < kRounds; ++round) {
                const int request = sceNpCreateAsyncRequest(&param);
                if (request <= 0) {
                    ++localFailures;
                    continue;
                }
                int result = -1;
                if (sceNpPollAsync(request, &result) != kInvalidId) ++localFailures;
                if (sceNpAbortRequest(request) != 0) ++localFailures;
                if (sceNpPollAsync(request, &result) != 0 || result != kAborted) ++localFailures;
                if (sceNpDeleteRequest(request) != 0) ++localFailures;
                if (sceNpPollAsync(request, &result) != kRequestNotFound) ++localFailures;
                ++completed;
            }
            failures.fetch_add(localFailures, std::memory_order_relaxed);
        });
    }
    while (ready.load(std::memory_order_acquire) != kWorkers) std::this_thread::yield();
    start.store(true, std::memory_order_release);
    for (auto& worker : workers) worker.join();
    CHECK(completed.load() == kWorkers * kRounds);
    CHECK(failures.load() == 0);
}

TEST(services_system_player_dialog_parameters) {
    constexpr int kParameter = SYSTEM_SERVICE_ERROR_PARAMETER;
    CHECK(sceSystemServiceInitializePlayerDialogParam(nullptr) == kParameter);
    CHECK(sceSystemServiceLaunchPlayerDialog(nullptr) == kParameter);
    std::uint8_t param[64] = {};
    CHECK(sceSystemServiceInitializePlayerDialogParam(param) == 0);
    CHECK(sceSystemServiceLaunchPlayerDialog(param) == 0);
}

TEST(services_system_service_language_and_loadexec_fails_loudly) {
    int lang = -1;
    CHECK(sceSystemServiceParamGetInt(1 /* LANG */, &lang) == 0);
    CHECK(lang == 1);  // English (US) unless ANYPS5_LANGUAGE is set
    CHECK(minitest::ChildSignal([] { sceSystemServiceLoadExec("/app0/other.elf", nullptr); }) == SIGABRT);
    // "exit" ends the title through libc exit (P-23): a normal exit with status 0, no signal.
    CHECK(minitest::ChildSignal([] { sceSystemServiceLoadExec("exit", nullptr); }) == 0);
}

TEST(services_np_manager_signed_out) {
    constexpr int kInvalidArgument = static_cast<int>(0x80550003);
    constexpr int kInvalidSize = static_cast<int>(0x80550011);
    constexpr int kSignedOut = static_cast<int>(0x80550006);
    constexpr int kInvalidId = static_cast<int>(0x80550015);
    constexpr int kRequestNotFound = static_cast<int>(0x80550014);
    CHECK(sceNpCheckNpReachability(1, USER_SERVICE_INITIAL_USER_ID) == kSignedOut);
    CHECK(sceNpCreateAsyncRequest(nullptr) == kInvalidArgument);
    int result = -1;
    CHECK(sceNpPollAsync(0x7fffffff, &result) == kRequestNotFound);
    CHECK(sceNpPollAsync(1, nullptr) == kInvalidArgument);
    const int request = sceNpCreateRequest();
    CHECK(request > 0);
    CHECK(sceNpPollAsync(request, &result) == kInvalidId);
    CHECK(sceNpDeleteRequest(request) == 0);
    CHECK(sceNpDeleteRequest(request) == kRequestNotFound);
    NpCreateAsyncRequestParameter async_param{sizeof(NpCreateAsyncRequestParameter), 0, 0, {}};
    async_param.size = 8;
    CHECK(sceNpCreateAsyncRequest(&async_param) == kInvalidSize);
    async_param.size = sizeof(NpCreateAsyncRequestParameter);
    const int async_request = sceNpCreateAsyncRequest(&async_param);
    CHECK(async_request > 0);
    CHECK(sceNpPollAsync(async_request, &result) == kInvalidId);
    CHECK(sceNpAbortRequest(async_request) == 0);
    CHECK(sceNpPollAsync(async_request, &result) == 0 && result == static_cast<int>(0x80550012));
    CHECK(sceNpAbortRequest(async_request) == 0);  // idempotent while the request is live
    CHECK(sceNpDeleteRequest(async_request) == 0);
    CHECK(sceNpAbortRequest(async_request) == kRequestNotFound);

    // The manager keeps at most 32 live requests, matching shadPS4's request pool.
    int requests[32] = {};
    for (int& id : requests) {
        id = sceNpCreateAsyncRequest(&async_param);
        CHECK(id > 0);
    }
    CHECK(sceNpCreateAsyncRequest(&async_param) == static_cast<int>(0x80550013));
    for (const int id : requests) CHECK(sceNpDeleteRequest(id) == 0);
    int dummy = 0;
    CHECK(sceNpRegisterStateCallback(&dummy, nullptr) == 0);  // stored, never called
    CHECK(sceNpRegisterStateCallback(nullptr, nullptr) == static_cast<int>(0x80550003));
    CHECK(minitest::ChildSignal([] { sceNpSetContentRestriction(nullptr); }) == SIGABRT);  // unimplemented: loud
    int user = -1;
    CHECK(sceNpGetUserIdByAccountId(0x1234567890ull, &user) == static_cast<int>(0x80550006));  // SIGNED_OUT
    CHECK(user == -1);
    CHECK(sceNpGetUserIdByAccountId(0x1234567890ull, nullptr) == static_cast<int>(0x80550003));
    CHECK(sceNpGetUserIdByAccountId(0, &user) == static_cast<int>(0x80550003));
    unsigned char premium[64] = {};  // SceNpNotifyPremiumFeatureParameter: accepted, nothing to report offline
    CHECK(sceNpNotifyPremiumFeature(premium) == 0);
    CHECK(sceNpNotifyPremiumFeature(nullptr) == static_cast<int>(0x80550003));
}
