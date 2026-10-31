// libSceNpSessionSignaling on an offline (signed-out) console: state machine and error codes.
#include "minitest.hpp"

#include <cstdint>

namespace {
struct Handler { std::uint64_t fn, arg; };
struct ContextParam { std::int32_t user_id, reserved; Handler handlers[3]; };
constexpr int kUser = 0x10000000;
constexpr int kNotInitialized = static_cast<int>(0x80553301);
constexpr int kAlreadyInitialized = static_cast<int>(0x80553302);
constexpr int kInvalidArgument = static_cast<int>(0x80553303);
constexpr int kCtxIdNotAvailable = static_cast<int>(0x80553307);
constexpr int kCtxNotFound = static_cast<int>(0x80553308);
constexpr int kGrpNotFound = static_cast<int>(0x8055330A);
constexpr int kConnNotFound = static_cast<int>(0x8055330C);
constexpr int kSignedOut = static_cast<int>(0x80550006);
}  // namespace

extern "C" {
int sceNpSessionSignalingInitialize(const void*);
int sceNpSessionSignalingTerminate();
int sceNpSessionSignalingCreateContext2(const ContextParam*, std::uint32_t*);
int sceNpSessionSignalingDestroyContext(std::uint32_t);
int sceNpSessionSignalingActivateSession(std::uint32_t, const void*, std::uint32_t, void*, void*);
int sceNpSessionSignalingDeactivate(std::uint32_t, std::uint32_t);
int sceNpSessionSignalingGetConnectionInfo(std::uint32_t, std::uint32_t, int, void*);
int sceNpSessionSignalingGetConnectionStatus(std::uint32_t, std::uint32_t, int*, void*, std::uint16_t*);
void NpSessionSignalingResetForTests_nid_no_patch();
}

TEST(npsessionsignaling_offline_state_machine) {
    NpSessionSignalingResetForTests_nid_no_patch();
    const std::uint8_t init[40] = {};
    ContextParam param{kUser, 0, {{0x1000, 1}, {0x2000, 2}, {0x3000, 3}}};
    std::uint32_t ctx = 0;
    CHECK(sceNpSessionSignalingCreateContext2(&param, &ctx) == kNotInitialized);
    CHECK(sceNpSessionSignalingTerminate() == kNotInitialized);
    CHECK(sceNpSessionSignalingInitialize(nullptr) == kInvalidArgument);
    CHECK(sceNpSessionSignalingInitialize(init) == 0);
    CHECK(sceNpSessionSignalingInitialize(init) == kAlreadyInitialized);

    CHECK(sceNpSessionSignalingCreateContext2(nullptr, &ctx) == kInvalidArgument);
    CHECK(sceNpSessionSignalingCreateContext2(&param, nullptr) == kInvalidArgument);
    ContextParam bad = param;
    bad.user_id = -1;
    CHECK(sceNpSessionSignalingCreateContext2(&bad, &ctx) == kInvalidArgument);
    CHECK(sceNpSessionSignalingCreateContext2(&param, &ctx) == 0 && ctx != 0);

    int status = 0;
    std::uint64_t info = 0;
    std::uint32_t out1 = 0, out2 = 0;
    CHECK(sceNpSessionSignalingActivateSession(ctx, "session", 0, &out1, &out2) == kSignedOut);
    CHECK(sceNpSessionSignalingActivateSession(ctx + 99, "session", 0, &out1, &out2) == kCtxNotFound);
    CHECK(sceNpSessionSignalingDeactivate(ctx, 1) == kGrpNotFound);
    CHECK(sceNpSessionSignalingDeactivate(ctx + 99, 1) == kCtxNotFound);
    CHECK(sceNpSessionSignalingGetConnectionInfo(ctx, 1, 7, &info) == kConnNotFound);
    CHECK(sceNpSessionSignalingGetConnectionInfo(ctx, 1, 7, nullptr) == kInvalidArgument);
    CHECK(sceNpSessionSignalingGetConnectionStatus(ctx, 1, &status, nullptr, nullptr) == kConnNotFound);
    CHECK(sceNpSessionSignalingGetConnectionStatus(ctx, 1, nullptr, nullptr, nullptr) == kInvalidArgument);
    CHECK(sceNpSessionSignalingGetConnectionStatus(ctx + 99, 1, &status, nullptr, nullptr) == kCtxNotFound);

    // Context table: 8 live contexts at most, ids reusable after destroy.
    std::uint32_t more[7] = {};
    for (auto& id : more) CHECK(sceNpSessionSignalingCreateContext2(&param, &id) == 0);
    std::uint32_t extra = 0;
    CHECK(sceNpSessionSignalingCreateContext2(&param, &extra) == kCtxIdNotAvailable);
    CHECK(sceNpSessionSignalingDestroyContext(more[3]) == 0);
    CHECK(sceNpSessionSignalingDestroyContext(more[3]) == kCtxNotFound);
    CHECK(sceNpSessionSignalingCreateContext2(&param, &extra) == 0);

    // Terminate drops every context; calls after it see NOT_INITIALIZED.
    CHECK(sceNpSessionSignalingTerminate() == 0);
    CHECK(sceNpSessionSignalingDestroyContext(ctx) == kNotInitialized);
    CHECK(sceNpSessionSignalingInitialize(init) == 0);
    CHECK(sceNpSessionSignalingDestroyContext(ctx) == kCtxNotFound);
    CHECK(sceNpSessionSignalingTerminate() == 0);
}
