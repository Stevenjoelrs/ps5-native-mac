// libSceErrorDialog: the system error dialog ("An error has occurred" + the SCE error code, one OK button)
// presented as a native NSAlert through the display host (rt::cdlg::Presenter), with the deterministic
// headless path (finishes on the second UpdateStatus) when the host has no native UI.
//
// References: AnyPS5 libSceErrorDialog/Export.cpp (state machine, the 16-byte SceErrorDialogParam
// {int32 size; int32 errorCode; int32 userId; int32 reserved}, the library's own 0x80ED00xx error values, which
// psdevwiki lists for libSceErrorDialog), shadPS4 src/core/libraries/ime/error_dialog.cpp (open / close /
// terminate behaviour, message text). It is not a common dialog: no sceCommonDialogInitialize requirement and
// no exclusive-use flag (Kyty dialog.cpp keeps it separate as well).
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "prx/libc/include/General.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

namespace {

using rt::cdlg::kStatusFinished;
using rt::cdlg::kStatusInitialized;
using rt::cdlg::kStatusNone;
using rt::cdlg::kStatusRunning;

constexpr std::int32_t kErrNotInitialized = static_cast<std::int32_t>(0x80ED0001u);
constexpr std::int32_t kErrAlreadyInitialized = static_cast<std::int32_t>(0x80ED0002u);
constexpr std::int32_t kErrParamInvalid = static_cast<std::int32_t>(0x80ED0003u);
constexpr std::int32_t kErrInvalidState = static_cast<std::int32_t>(0x80ED0005u);

struct ErrorDialogParam {
    std::int32_t size;
    std::int32_t errorCode;
    std::int32_t userId;
    std::int32_t reserved;
};
static_assert(sizeof(ErrorDialogParam) == 16);

std::mutex g_mutex;
std::int32_t g_status = kStatusNone;
rt::cdlg::Presenter& Ui() {
    static auto& presenter = *new rt::cdlg::Presenter();
    return presenter;
}

void Poll(bool advance) {
    if (g_status != kStatusRunning) return;
    int button = -1;
    if (advance ? Ui().Update(&button) : Ui().Finished(&button)) g_status = kStatusFinished;
}

}  // namespace

extern "C" {

int APS5_VABI sceErrorDialogInitialize_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (g_status != kStatusNone) return kErrAlreadyInitialized;
    g_status = kStatusInitialized;
    return 0;
}

int APS5_VABI sceErrorDialogOpen_nid_postfix(const void* guestParam) {
    const auto* param = static_cast<const ErrorDialogParam*>(guestParam);
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    if (g_status != kStatusInitialized && g_status != kStatusFinished) return kErrInvalidState;
    if (param == nullptr || param->size != static_cast<std::int32_t>(sizeof(ErrorDialogParam))) return kErrParamInvalid;
    char text[64];
    std::snprintf(text, sizeof(text), "Error code: 0x%08X", static_cast<std::uint32_t>(param->errorCode));
    rt::display::AlertRequest request;
    request.style = rt::display::AlertRequest::Style::Critical;
    request.title = "An error has occurred.";
    request.message = text;
    request.buttons = {"OK"};
    request.defaultButton = 0;
    request.cancelButton = 0;
    Ui().Reset();
    Ui().Open(request, 0);
    g_status = kStatusRunning;
    return 0;
}

int APS5_VABI sceErrorDialogUpdateStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(true);
    return g_status;
}

int APS5_VABI sceErrorDialogGetStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    return g_status;
}

int APS5_VABI sceErrorDialogClose_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (g_status != kStatusRunning) return kErrInvalidState;
    Ui().Dismiss();
    g_status = kStatusFinished;
    return 0;
}

int APS5_VABI sceErrorDialogTerminate_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    Ui().Reset();  // dismisses a dialog still on screen
    g_status = kStatusNone;
    return 0;
}

}  // extern "C"

// NIDs: the four the eboot imports (Initialize I88KChlynSs, Open M2ZF-ClLhgY, UpdateStatus WWiGuh9XfgQ, Terminate
// 9XAxK2PMwk8; the title's import list) plus GetStatus / Close, all checked with prx/tools/nid.py.
APS5_EXPORT("I88KChlynSs", sceErrorDialogInitialize_nid_postfix);
APS5_EXPORT("M2ZF-ClLhgY", sceErrorDialogOpen_nid_postfix);
APS5_EXPORT("WWiGuh9XfgQ", sceErrorDialogUpdateStatus_nid_postfix);
APS5_EXPORT("t2FvHRXzgqk", sceErrorDialogGetStatus_nid_postfix);
APS5_EXPORT("ekXHb1kDBl0", sceErrorDialogClose_nid_postfix);
APS5_EXPORT("9XAxK2PMwk8", sceErrorDialogTerminate_nid_postfix);
