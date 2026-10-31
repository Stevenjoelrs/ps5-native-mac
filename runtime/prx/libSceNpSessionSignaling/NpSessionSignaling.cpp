// libSceNpSessionSignaling for the native runtime: the library state machine of an offline, PSN signed-out PS5.
//
// Peer-to-peer signaling only ever runs between members of a PSN player session, which a signed-out console
// can never join, so no connection or group ever exists here. Everything that does not need the network is
// real: initialisation state, contexts (with their handlers, never called because no event can occur), id
// validation and the error a title sees for each misuse.
//
// Signatures: the Silent Hill eboot's call sites (static disassembly of data/eboot.elf, never executed):
//   0xee2956  Initialize(&param)                       param = {int32, int64, int64 0, int32 700, int64}
//   0xee5010  CreateContext2(&param, &ctx_id)          param = {int32 user_id, int32 0, then three
//             (handler, arg) pairs}; on failure the caller zeroes its ctx_id
//   0xee5304  DestroyContext(ctx_id)                   0xee2409 Terminate()
//   0xee72ce  ActivateSession(ctx_id, a1, a2, &out1, &out2)
//   0xee525b / 0xeea62e  Deactivate(ctx_id, id)
//   0xee5c22  GetConnectionInfo(ctx_id, conn_id, 7, &info) and checks info != 0
//   0xee5c51  GetConnectionStatus(ctx_id, conn_id, &status, &peer_addr, &peer_port)
// Error codes: SCE_NP_SESSION_SIGNALING_ERROR_* 0x805533xx from the PS5 error list (psdevwiki "Error Codes";
// github.com/apewalkers/PS5-Software-ErrorLookup Default.csv); AnyPS5's 0x80552D06 "UNAVAILABLE" is not a
// session-signaling code and is not used.
// Choices (documented):
//   * ActivateSession on a valid context -> SCE_NP_ERROR_SIGNED_OUT (0x80550006): activation needs the user's
//     PSN session, and every NP library of this runtime answers the signed-out state with that code
//     (libSceNpManager, libSceNpAuth as shadPS4/Kyty do).
//   * Deactivate of an id that was never activated -> GRP_NOT_FOUND; connection queries -> CONN_NOT_FOUND
//     (nothing was ever connected).
//   * At most 8 contexts (CTXID_NOT_AVAILABLE for the 9th), as libSceNpUniversalDataSystem/Trophy2 here.
//   * A negative user id in the context parameter -> INVALID_ARGUMENT.
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>

#include "prx/libc/include/General.hpp"

struct NpSessionSignalingHandler {
    std::uint64_t fn, arg;
};

struct NpSessionSignalingContextParam {   // CreateContext2 parameter as the eboot fills it (0xee4fcf..0xee5008)
    std::int32_t user_id;
    std::int32_t reserved;
    NpSessionSignalingHandler handlers[3];
};
static_assert(sizeof(NpSessionSignalingContextParam) == 56);

namespace {

constexpr int kNotInitialized = static_cast<int>(0x80553301);
constexpr int kAlreadyInitialized = static_cast<int>(0x80553302);
constexpr int kInvalidArgument = static_cast<int>(0x80553303);
constexpr int kCtxIdNotAvailable = static_cast<int>(0x80553307);
constexpr int kCtxNotFound = static_cast<int>(0x80553308);
constexpr int kGrpNotFound = static_cast<int>(0x8055330A);
constexpr int kConnNotFound = static_cast<int>(0x8055330C);
constexpr int kNpSignedOut = static_cast<int>(0x80550006);
constexpr std::size_t kMaxContexts = 8;



struct Context {
    std::int32_t user_id;
    NpSessionSignalingHandler handlers[3];
};

struct State {
    std::mutex mutex;
    bool initialized = false;
    std::map<std::uint32_t, Context> contexts;
    std::uint32_t next_id = 1;
};

State& Lib() {
    static State state;
    return state;
}

// Common prologue of every call that takes a context id; returns 0 when it exists.
int CheckContext(State& lib, std::uint32_t ctx_id) {
    if (!lib.initialized) return kNotInitialized;
    return lib.contexts.count(ctx_id) != 0 ? 0 : kCtxNotFound;
}

}  // namespace

extern "C" {

int APS5_VABI sceNpSessionSignalingInitialize(const void* param) {
    if (param == nullptr) return kInvalidArgument;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (lib.initialized) return kAlreadyInitialized;
    lib.initialized = true;
    lib.contexts.clear();
    lib.next_id = 1;
    return 0;
}

int APS5_VABI sceNpSessionSignalingTerminate() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    lib.initialized = false;
    lib.contexts.clear();
    return 0;
}

int APS5_VABI sceNpSessionSignalingCreateContext2(const NpSessionSignalingContextParam* param, std::uint32_t* ctx_id) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    if (param == nullptr || ctx_id == nullptr || param->user_id < 0) return kInvalidArgument;
    if (lib.contexts.size() >= kMaxContexts) return kCtxIdNotAvailable;
    std::uint32_t id = lib.next_id;
    while (id == 0 || lib.contexts.count(id) != 0) ++id;
    lib.next_id = id + 1;
    Context ctx{param->user_id, {param->handlers[0], param->handlers[1], param->handlers[2]}};
    lib.contexts.emplace(id, ctx);
    *ctx_id = id;
    return 0;
}

int APS5_VABI sceNpSessionSignalingDestroyContext(std::uint32_t ctx_id) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (const int error = CheckContext(lib, ctx_id); error != 0) return error;
    lib.contexts.erase(ctx_id);
    return 0;
}

int APS5_VABI sceNpSessionSignalingActivateSession(std::uint32_t ctx_id, const void* session, std::uint32_t arg,
                                                   void* out1, void* out2) {
    (void)session;
    (void)arg;
    (void)out1;
    (void)out2;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (const int error = CheckContext(lib, ctx_id); error != 0) return error;
    return kNpSignedOut;
}

int APS5_VABI sceNpSessionSignalingDeactivate(std::uint32_t ctx_id, std::uint32_t id) {
    (void)id;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (const int error = CheckContext(lib, ctx_id); error != 0) return error;
    return kGrpNotFound;   // nothing was ever activated
}

int APS5_VABI sceNpSessionSignalingGetConnectionInfo(std::uint32_t ctx_id, std::uint32_t conn_id, int code, void* info) {
    (void)conn_id;
    (void)code;
    if (info == nullptr) return kInvalidArgument;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (const int error = CheckContext(lib, ctx_id); error != 0) return error;
    return kConnNotFound;
}

int APS5_VABI sceNpSessionSignalingGetConnectionStatus(std::uint32_t ctx_id, std::uint32_t conn_id, int* status,
                                                       void* peer_addr, std::uint16_t* peer_port) {
    (void)conn_id;
    (void)peer_addr;
    (void)peer_port;
    if (status == nullptr) return kInvalidArgument;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (const int error = CheckContext(lib, ctx_id); error != 0) return error;
    return kConnNotFound;
}

// Host-only (tests): back to the not-initialised state.
void NpSessionSignalingResetForTests_nid_no_patch() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    lib.initialized = false;
    lib.contexts.clear();
    lib.next_id = 1;
}

}  // extern "C"

APS5_EXPORT("ysmw6J-P8Ak", sceNpSessionSignalingInitialize);
APS5_EXPORT("CqJuNXo5yiM", sceNpSessionSignalingTerminate);
APS5_EXPORT("aBuX0PX-T7I", sceNpSessionSignalingCreateContext2);
APS5_EXPORT("Z9Q9LzQDXf0", sceNpSessionSignalingDestroyContext);
APS5_EXPORT("r4XacqHvkn4", sceNpSessionSignalingActivateSession);
APS5_EXPORT("cQkBH-pXhF0", sceNpSessionSignalingDeactivate);
APS5_EXPORT("yJw2m6UWDYU", sceNpSessionSignalingGetConnectionInfo);
APS5_EXPORT("n1fn2KFeLDA", sceNpSessionSignalingGetConnectionStatus);
