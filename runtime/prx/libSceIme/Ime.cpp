// libSceIme for the native runtime: the hardware-keyboard half of the library (Silent Hill imports
// sceImeKeyboardOpen/Close/GetInfo/GetResourceId and sceImeUpdate; it never opens an IME text session).
//
// Behaviour follows AnyPS5's libSceIme (core/libs/prx/libSceIme/Export.cpp, rev 7181fe9) on a host with no
// PS5 USB keyboard attached:
//  * KeyboardOpen records the user's keyboard as open; no keyboard device ever connects, so no resource id is
//    ever handed out: GetResourceId on an open user answers CONNECTION_FAILED with a zeroed array, GetInfo
//    answers NO_RESOURCE_ID (NOT_OPENED while no user has the keyboard open).
//  * sceImeUpdate delivers nothing: there is no IME session (sceImeOpen is not provided) and no keyboard event
//    (open/connect/key) is ever raised, so the guest handler is never called from here.
// Deliberate differences from AnyPS5 (it throws on these to find titles that do them): a second open of the
// same user returns BUSY and a close of a keyboard that is not open returns NOT_OPENED, the library's own
// codes for those states, instead of terminating the title.
// SPDX-License-Identifier: GPL-2.0-only
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>

#include "prx/libc/include/General.hpp"

namespace {

constexpr int kErrorBusy = static_cast<int>(0x80bc0001u);
constexpr int kErrorNotOpened = static_cast<int>(0x80bc0002u);
constexpr int kErrorConnectionFailed = static_cast<int>(0x80bc0004u);
constexpr int kErrorInvalidUserId = static_cast<int>(0x80bc0010u);
constexpr int kErrorInvalidHandler = static_cast<int>(0x80bc0022u);
constexpr int kErrorNoResourceId = static_cast<int>(0x80bc0023u);
constexpr int kErrorInvalidAddress = static_cast<int>(0x80bc0031u);
constexpr std::int32_t kUserIdInvalid = -1;
constexpr std::size_t kKeyboardMax = 5;  // SCE_IME_KEYBOARD_MAX_NUMBER

// SceImeKeyboardParam (SDK layout, 0x28 bytes): option, reserved1, arg, handler, reserved2[2].
struct KeyboardParam {
    std::uint32_t option;
    std::uint32_t reserved1;
    void* arg;
    void* handler;
    std::uint64_t reserved2[2];
};
static_assert(sizeof(KeyboardParam) == 0x28);

// SceImeKeyboardResourceIdArray: userId, resourceId[5].
struct KeyboardResourceIdArray {
    std::int32_t userId;
    std::uint32_t resourceId[kKeyboardMax];
};
static_assert(sizeof(KeyboardResourceIdArray) == 24);

struct State {
    std::mutex mutex;
    std::set<std::int32_t> open;
};

State& Lib() {
    static State state;
    return state;
}

}  // namespace

extern "C" {

int APS5_VABI sceImeKeyboardOpen_nid_postfix(std::int32_t userId, const KeyboardParam* param) {
    if (userId == kUserIdInvalid) return kErrorInvalidUserId;
    if (param == nullptr) return kErrorInvalidAddress;
    if (param->handler == nullptr) return kErrorInvalidHandler;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    return lib.open.insert(userId).second ? 0 : kErrorBusy;
}

int APS5_VABI sceImeKeyboardClose_nid_postfix(std::int32_t userId) {
    if (userId == kUserIdInvalid) return kErrorInvalidUserId;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    return lib.open.erase(userId) != 0 ? 0 : kErrorNotOpened;
}

int APS5_VABI sceImeKeyboardGetResourceId_nid_postfix(std::int32_t userId, KeyboardResourceIdArray* ids) {
    if (ids == nullptr) return kErrorInvalidAddress;
    if (userId == kUserIdInvalid) return kErrorInvalidUserId;
    std::memset(ids, 0, sizeof(*ids));
    ids->userId = userId;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    return lib.open.contains(userId) ? kErrorConnectionFailed : kErrorNotOpened;
}

int APS5_VABI sceImeKeyboardGetInfo_nid_postfix(std::uint32_t resourceId, void* info) {
    (void)resourceId;  // no keyboard is connected, so no resource id is valid
    if (info == nullptr) return kErrorInvalidAddress;
    auto& lib = Lib();
    std::lock_guard lock(lib.mutex);
    return lib.open.empty() ? kErrorNotOpened : kErrorNoResourceId;
}

int APS5_VABI sceImeUpdate_nid_postfix(void* handler) {
    if (handler == nullptr) return kErrorInvalidHandler;
    return 0;  // no IME session and no keyboard event: nothing to deliver
}

}  // extern "C"

APS5_EXPORT("eaFXjfJv3xs", sceImeKeyboardOpen_nid_postfix);
APS5_EXPORT("PMVehSlfZ94", sceImeKeyboardClose_nid_postfix);
APS5_EXPORT("dKadqZFgKKQ", sceImeKeyboardGetResourceId_nid_postfix);
APS5_EXPORT("VkqLPArfFdc", sceImeKeyboardGetInfo_nid_postfix);
APS5_EXPORT("-4GCfYdNF1s", sceImeUpdate_nid_postfix);
