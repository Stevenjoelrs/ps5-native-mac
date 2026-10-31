// libSceNpGameIntent for the native runtime: the library state of a PS5 that never delivers a game intent.
//
// A game intent (Activities "launch into", join session, ...) is delivered by the system shell through a
// SCE_SYSTEM_SERVICE_EVENT_GAME_INTENT event; this runtime's libSceSystemService never raises that event, so
// no intent is ever pending. Everything else is real: initialisation state, argument validation, and the error
// a title sees when it asks for an intent or a property that does not exist.
//
// Signatures (Silent Hill eboot, static disassembly only):
//   0x17438ab  Initialize(&param)   param = {uint64 size = 0x28, 32 zero bytes}; result ignored
//   ReceiveIntent(info*), GetPropertyValueString(info*, key, buf, size), Terminate(): SDK shapes.
// Error codes (documented choice): SCE_NP_GAME_INTENT_ERROR_* is not in the public PS5 error lists; codes are
// taken from the NP facility (0x8055xxxx) with this library's own 0x80553Fxx block:
//   NOT_INITIALIZED 0x80553F01, ALREADY_INITIALIZED 0x80553F02, INVALID_ARGUMENT 0x80553F03,
//   NOT_FOUND 0x80553F04 (no intent pending / no such property).
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "prx/libc/include/General.hpp"

namespace {

constexpr int kNotInitialized = static_cast<int>(0x80553F01);
constexpr int kAlreadyInitialized = static_cast<int>(0x80553F02);
constexpr int kInvalidArgument = static_cast<int>(0x80553F03);
constexpr int kNotFound = static_cast<int>(0x80553F04);

struct State {
    std::mutex mutex;
    bool initialized = false;
};

State& Lib() {
    static State state;
    return state;
}

}  // namespace

extern "C" {

int APS5_VABI sceNpGameIntentInitialize(const void* param) {
    if (param == nullptr) return kInvalidArgument;
    const auto size = *static_cast<const std::uint64_t*>(param);
    if (size < sizeof(std::uint64_t)) return kInvalidArgument;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (lib.initialized) return kAlreadyInitialized;
    lib.initialized = true;
    return 0;
}

int APS5_VABI sceNpGameIntentTerminate() {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    lib.initialized = false;
    return 0;
}

int APS5_VABI sceNpGameIntentReceiveIntent(void* info) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    if (info == nullptr) return kInvalidArgument;
    std::fprintf(stderr, "[libSceNpGameIntent] ReceiveIntent: no intent pending\n");
    return kNotFound;
}

int APS5_VABI sceNpGameIntentGetPropertyValueString(const void* info, const char* key, char* value, std::size_t size) {
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    if (!lib.initialized) return kNotInitialized;
    if (info == nullptr || key == nullptr || value == nullptr || size == 0) return kInvalidArgument;
    value[0] = '\0';
    return kNotFound;  // no intent was ever received, so it carries no property
}

}  // extern "C"

APS5_EXPORT("m87BHxt-H60", sceNpGameIntentInitialize);
APS5_EXPORT("0HBYxYAjmf0", sceNpGameIntentTerminate);
APS5_EXPORT("jEIXUAr9XE8", sceNpGameIntentReceiveIntent);
APS5_EXPORT("rPl0INNc-M8", sceNpGameIntentGetPropertyValueString);
