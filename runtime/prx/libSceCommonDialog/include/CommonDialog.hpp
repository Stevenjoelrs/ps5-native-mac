// libSceCommonDialog core shared by the common dialogs (libSceMsgDialog, libSceSaveDataDialog,
// libSceWebBrowserDialog, libScePlayerInvitationDialog) and the alert-backed dialogs (libSceErrorDialog).
//
// Console contract (SDK common_dialog.h; error values: shadPS4 src/core/libraries/system/commondialog.h,
// psdevwiki "Error Codes" 0x80B8xxxx; AnyPS5 libSceMsgDialog/Export.cpp uses the same values):
//  * sceCommonDialogInitialize once per process (NOT_SYSTEM_INITIALIZED before it, ALREADY_SYSTEM_INITIALIZED
//    on a second call); every common dialog library checks it in its Initialize.
//  * At most one common dialog library is "in use" at a time, from its Initialize to its Terminate
//    (sceCommonDialogIsUsed; a second library's Initialize gets BUSY).
//  * Each library is a state machine NONE(0) -> INITIALIZED(1) -> RUNNING(2) -> FINISHED(3) driven by
//    Open / UpdateStatus / Close / GetResult / Terminate. Every Open param starts with
//    SceCommonDialogBaseParam {size_t size = 0x30; uint8 reserved[36]; uint32 magic}, where the SDK's inline
//    _sceCommonDialogBaseParamInit stores magic = 0xC0D1A109 + (uint32)(uintptr)&param; a wrong size or magic
//    is PARAM_INVALID.
//
// Presentation: rt::cdlg::Presenter shows one native alert through the display host (Host::ShowAlert: an
// NSAlert on the main thread, a sheet on the game window) and reports the pressed button. When the host has no
// native UI (unit tests, a headless launch) it takes the deterministic headless path: the dialog stays RUNNING
// for the first UpdateStatus after Open and finishes on the second with the request's default button (what
// Return would press). Alerts without buttons (progress bars, "please wait") never finish on their own on
// either path: the title closes them.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "prx/libSceVideoOut/include/DisplayHost.hpp"

namespace rt::cdlg {

enum Status : std::int32_t { kStatusNone = 0, kStatusInitialized = 1, kStatusRunning = 2, kStatusFinished = 3 };
enum Result : std::int32_t { kResultOk = 0, kResultUserCanceled = 1 };

constexpr std::int32_t kErrNotSystemInitialized = static_cast<std::int32_t>(0x80B80001u);
constexpr std::int32_t kErrAlreadySystemInitialized = static_cast<std::int32_t>(0x80B80002u);
constexpr std::int32_t kErrNotInitialized = static_cast<std::int32_t>(0x80B80003u);
constexpr std::int32_t kErrAlreadyInitialized = static_cast<std::int32_t>(0x80B80004u);
constexpr std::int32_t kErrNotFinished = static_cast<std::int32_t>(0x80B80005u);
constexpr std::int32_t kErrInvalidState = static_cast<std::int32_t>(0x80B80006u);
constexpr std::int32_t kErrResultNone = static_cast<std::int32_t>(0x80B80007u);
constexpr std::int32_t kErrBusy = static_cast<std::int32_t>(0x80B80008u);
constexpr std::int32_t kErrOutOfMemory = static_cast<std::int32_t>(0x80B80009u);
constexpr std::int32_t kErrParamInvalid = static_cast<std::int32_t>(0x80B8000Au);
constexpr std::int32_t kErrNotRunning = static_cast<std::int32_t>(0x80B8000Bu);
constexpr std::int32_t kErrAlreadyClose = static_cast<std::int32_t>(0x80B8000Cu);
constexpr std::int32_t kErrArgNull = static_cast<std::int32_t>(0x80B8000Du);
constexpr std::int32_t kErrUnexpectedFatal = static_cast<std::int32_t>(0x80B8000Eu);
constexpr std::int32_t kErrNotSupported = static_cast<std::int32_t>(0x80B8000Fu);

struct BaseParam {
    std::uint64_t size;
    std::uint8_t reserved[36];
    std::uint32_t magic;
};
static_assert(sizeof(BaseParam) == 0x30 && offsetof(BaseParam, magic) == 0x2C);
constexpr std::uint32_t kMagicNumber = 0xC0D1A109u;

// SDK _sceCommonDialogBaseParamInit (for tests and for callers that build a param).
void InitBaseParam(BaseParam* param);
// ARG_NULL for null, PARAM_INVALID for a wrong size or magic.
std::int32_t CheckBaseParam(const BaseParam* param);

// sceCommonDialogInitialize state.
bool SystemInitialized();
std::int32_t SystemInitialize();
// Exclusive use (sceCommonDialogIsUsed): true and taken when no library holds it. `owner` is for messages.
bool TryAcquireUse(const char* owner);
void ReleaseUse(const char* owner);
bool InUse();

// Copies a guest NUL-terminated UTF-8 string of at most `limit` bytes (the SDK's documented maximum for the
// field); a longer string is cut at the limit on a code point boundary.
std::string GuestText(const char* text, std::size_t limit);

// One native alert at a time (one Presenter per dialog library). Thread-safe.
class Presenter {
public:
    Presenter();
    ~Presenter();
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    // Shows `request` (replacing nothing: call Dismiss/Reset first). `headlessButton` is the button the headless
    // path reports (-1: none, the alert waits for Dismiss).
    void Open(const rt::display::AlertRequest& request, int headlessButton);
    // Advances the headless path by one UpdateStatus. Returns true once the alert has closed, with the button
    // index (or -1: dismissed / no button) in *button.
    bool Update(int* button);
    // True once closed (no headless advance). *button as for Update.
    bool Finished(int* button) const;
    // Progress (0..100) and optional new message of a progress alert.
    void SetProgress(double progress, const std::string* message);
    // Closes the alert without a button: Finished() then reports -1. No-op when nothing is open.
    void Dismiss();
    // Forgets the current alert (dismissing it if still shown); a late host completion is ignored.
    void Reset();
    // Whether the current alert is presented natively (false: headless or none).
    bool Native() const;

private:
    struct Shared;
    std::shared_ptr<Shared> shared_;
};

}  // namespace rt::cdlg
