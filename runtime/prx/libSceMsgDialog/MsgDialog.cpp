// libSceMsgDialog: the console message dialog (user message, progress bar, system message) presented as a
// native NSAlert through the display host (rt::cdlg::Presenter), with the deterministic headless path when the
// host has no native UI.
//
// References: shadPS4 src/core/libraries/system/msgdialog.cpp + msgdialog_ui.{h,cpp} (state machine, param and
// result layouts, button types and the button -> result mapping), Kyty src/libs/dialog.cpp (PS5 NIDs and the
// common-dialog lifecycle), AnyPS5 libSceMsgDialog/Export.cpp (param offsets 0x38 mode / 0x40 userMsg, error
// values). Error values: include/CommonDialog.hpp.
//
// Lifecycle: Initialize (needs sceCommonDialogInitialize, takes the exclusive common-dialog use) -> Open ->
// RUNNING until the user presses a button (or the title calls Close) -> FINISHED -> GetResult -> Open again or
// Terminate (which closes a running dialog and releases the use).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "prx/libc/include/General.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

namespace {

using namespace rt::cdlg;

enum Mode : std::uint32_t { kModeUserMsg = 1, kModeProgressBar = 2, kModeSystemMsg = 3 };
enum ButtonType : std::uint32_t {
    kButtonOk = 0,
    kButtonYesNo = 1,
    kButtonNone = 2,
    kButtonOkCancel = 3,
    kButtonWait = 5,
    kButtonWaitCancel = 6,
    kButtonYesNoFocusNo = 7,
    kButtonOkCancelFocusCancel = 8,
    kButtonTwoButtons = 9,
};
enum ButtonId : std::int32_t { kButtonIdInvalid = 0, kButtonId1 = 1, kButtonId2 = 2 };  // OK/YES = 1, NO = 2
enum ProgressBarType : std::uint32_t { kProgressPercentage = 0, kProgressPercentageCancel = 1 };

struct ButtonsParam {
    const char* msg1;
    const char* msg2;
    char reserved[32];
};
struct UserMessageParam {
    std::uint32_t buttonType;
    std::int32_t pad;
    const char* msg;
    ButtonsParam* buttonsParam;
    char reserved[24];
};
struct ProgressBarParam {
    std::uint32_t barType;
    std::int32_t pad;
    const char* msg;
    char reserved[64];
};
struct SystemMessageParam {
    std::uint32_t sysMsgType;
    char reserved[32];
};
struct MsgDialogParam {
    BaseParam baseParam;
    std::uint64_t size;
    std::uint32_t mode;
    std::int32_t pad0;
    UserMessageParam* userMsgParam;
    ProgressBarParam* progBarParam;
    SystemMessageParam* sysMsgParam;
    std::int32_t userId;
    char reserved[40];
    std::int32_t pad1;
};
static_assert(sizeof(MsgDialogParam) == 0x88);
static_assert(offsetof(MsgDialogParam, mode) == 0x38 && offsetof(MsgDialogParam, userMsgParam) == 0x40);
static_assert(sizeof(UserMessageParam) == 0x30 && sizeof(ProgressBarParam) == 0x50);

struct MsgDialogResult {
    std::uint32_t mode;
    std::int32_t result;
    std::int32_t buttonId;
    char reserved[32];
};
static_assert(sizeof(MsgDialogResult) == 44);

// SCE_MSG_DIALOG_SYSMSG_TYPE_* texts (the console's English strings).
const char* SystemMessageText(std::uint32_t type) {
    switch (type) {
    case 0: return "There is no content available in PlayStation Store.";             // TRC_EMPTY_STORE
    case 1: return "Chat is restricted for this account.";                             // TRC_PSN_CHAT_RESTRICTION
    case 2: return "Viewing and sharing user-generated content is restricted for this account.";  // UGC
    case 4: return "Connect a camera to use this feature.";                            // CAMERA_NOT_CONNECTED
    case 5: return "Your profile picture and name are not shared with other players.";
    default: return nullptr;
    }
}

constexpr std::size_t kMaxMessage = 1024;  // SCE_MSG_DIALOG_USER_MSG_SIZE (bytes, UTF-8)
constexpr std::size_t kMaxButtonText = 64;  // SCE_MSG_DIALOG_BUTTON_MSG_SIZE

std::mutex g_mutex;
std::int32_t g_status = kStatusNone;
std::uint32_t g_mode = 0;
std::uint32_t g_buttonType = 0;
std::uint32_t g_barType = 0;
std::uint32_t g_progress = 0;
bool g_closedByTitle = false;
MsgDialogResult g_result{};
rt::cdlg::Presenter& Ui() {
    static auto& presenter = *new rt::cdlg::Presenter();  // outlives static destruction (host callbacks)
    return presenter;
}

// Maps the pressed button (index into the request's buttons, -1 for none) to the console result.
void Finish(int button) {
    g_result = {};
    g_result.mode = g_mode;
    g_result.result = kResultOk;
    g_result.buttonId = kButtonIdInvalid;
    if (button < 0) {
        // Closed by sceMsgDialogClose: OK without a button (shadPS4 Finish(INVALID)); closed by the user without
        // a button (Escape with no cancel button, window closed): canceled.
        g_result.result = g_closedByTitle ? kResultOk : kResultUserCanceled;
    } else if (g_mode == kModeUserMsg) {
        switch (g_buttonType) {
        case kButtonOkCancel:
        case kButtonOkCancelFocusCancel:
            if (button == 1) g_result.result = kResultUserCanceled;
            else g_result.buttonId = kButtonId1;
            break;
        case kButtonWaitCancel:
            g_result.result = kResultUserCanceled;  // its only button is Cancel
            break;
        default:  // OK, YESNO, YESNO_FOCUS_NO, TWO_BUTTONS
            g_result.buttonId = button == 0 ? kButtonId1 : kButtonId2;
            break;
        }
    } else if (g_mode == kModeProgressBar) {
        g_result.result = kResultUserCanceled;  // PERCENTAGE_CANCEL's Cancel
    } else {
        g_result.buttonId = kButtonId1;  // system message: OK
    }
    g_status = kStatusFinished;
}

// Folds a host completion into the state machine; `advance` = one UpdateStatus step of the headless path.
void Poll(bool advance) {
    if (g_status != kStatusRunning) return;
    int button = -1;
    if (advance ? Ui().Update(&button) : Ui().Finished(&button)) Finish(button);
}

std::int32_t BuildUserMessage(const UserMessageParam* user, rt::display::AlertRequest* request, int* headless) {
    if (user == nullptr || user->msg == nullptr) return kErrParamInvalid;
    request->title = GuestText(user->msg, kMaxMessage);
    auto add = [&](const char* label) { request->buttons.emplace_back(label); };
    switch (user->buttonType) {
    case kButtonOk: add("OK"); request->defaultButton = 0; request->cancelButton = 0; break;
    case kButtonYesNo: add("Yes"); add("No"); request->defaultButton = 0; request->cancelButton = 1; break;
    case kButtonNone: case kButtonWait: request->defaultButton = -1; break;
    case kButtonOkCancel: add("OK"); add("Cancel"); request->defaultButton = 0; request->cancelButton = 1; break;
    case kButtonWaitCancel: add("Cancel"); request->defaultButton = -1; request->cancelButton = 0; break;
    case kButtonYesNoFocusNo: add("Yes"); add("No"); request->defaultButton = 1; request->cancelButton = 1; break;
    case kButtonOkCancelFocusCancel: add("OK"); add("Cancel"); request->defaultButton = 1; request->cancelButton = 1; break;
    case kButtonTwoButtons:
        if (user->buttonsParam == nullptr || user->buttonsParam->msg1 == nullptr || user->buttonsParam->msg2 == nullptr) return kErrParamInvalid;
        request->buttons.push_back(GuestText(user->buttonsParam->msg1, kMaxButtonText));
        request->buttons.push_back(GuestText(user->buttonsParam->msg2, kMaxButtonText));
        request->defaultButton = 0;
        request->cancelButton = 1;
        break;
    default: return kErrParamInvalid;
    }
    *headless = request->defaultButton;
    return 0;
}

}  // namespace

extern "C" {

int APS5_VABI sceMsgDialogInitialize_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (!SystemInitialized()) return kErrNotSystemInitialized;
    if (g_status != kStatusNone) return kErrAlreadyInitialized;
    if (!TryAcquireUse("libSceMsgDialog")) return kErrBusy;
    g_status = kStatusInitialized;
    return 0;
}

int APS5_VABI sceMsgDialogOpen_nid_postfix(const void* guestParam) {
    const auto* param = static_cast<const MsgDialogParam*>(guestParam);
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    if (g_status != kStatusInitialized && g_status != kStatusFinished) return kErrInvalidState;
    if (param == nullptr) return kErrArgNull;
    if (const std::int32_t error = CheckBaseParam(&param->baseParam)) return error;
    if (param->size != sizeof(MsgDialogParam)) return kErrParamInvalid;

    rt::display::AlertRequest request;
    int headless = -1;
    switch (param->mode) {
    case kModeUserMsg:
        if (const std::int32_t error = BuildUserMessage(param->userMsgParam, &request, &headless)) return error;
        g_buttonType = param->userMsgParam->buttonType;
        break;
    case kModeProgressBar: {
        const ProgressBarParam* bar = param->progBarParam;
        if (bar == nullptr || bar->msg == nullptr) return kErrParamInvalid;
        if (bar->barType != kProgressPercentage && bar->barType != kProgressPercentageCancel) return kErrParamInvalid;
        request.title = GuestText(bar->msg, kMaxMessage);
        request.progress = true;
        request.progressValue = 0;
        request.defaultButton = -1;
        if (bar->barType == kProgressPercentageCancel) {
            request.buttons.emplace_back("Cancel");
            request.cancelButton = 0;
        }
        g_barType = bar->barType;
        break;
    }
    case kModeSystemMsg: {
        if (param->sysMsgParam == nullptr) return kErrParamInvalid;
        const char* text = SystemMessageText(param->sysMsgParam->sysMsgType);
        if (text == nullptr) return kErrParamInvalid;
        request.title = text;
        request.buttons.emplace_back("OK");
        request.defaultButton = 0;
        request.cancelButton = 0;
        headless = 0;
        break;
    }
    default:
        return kErrParamInvalid;
    }
    g_mode = param->mode;
    g_progress = 0;
    g_closedByTitle = false;
    g_result = {};
    if (std::getenv("APS5_TRACE_SAVEDATA") != nullptr) {
        std::fprintf(stderr, "[msg-dialog] open mode=%u title=%s buttons=%zu\n", param->mode, request.title.c_str(), request.buttons.size());
    }
    Ui().Reset();
    Ui().Open(request, headless);
    g_status = kStatusRunning;
    return 0;
}

int APS5_VABI sceMsgDialogUpdateStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(true);
    return g_status;
}

int APS5_VABI sceMsgDialogGetStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    return g_status;
}

int APS5_VABI sceMsgDialogGetResult_nid_postfix(void* guestResult) {
    auto* result = static_cast<MsgDialogResult*>(guestResult);
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    Poll(false);
    if (g_status != kStatusFinished) return kErrNotFinished;
    if (result == nullptr) return kErrArgNull;
    *result = g_result;
    return 0;
}

int APS5_VABI sceMsgDialogClose_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (g_status != kStatusRunning) return kErrNotRunning;
    g_closedByTitle = true;
    Ui().Dismiss();
    Finish(-1);
    return 0;
}

int APS5_VABI sceMsgDialogTerminate_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    if (g_status == kStatusRunning) {
        g_closedByTitle = true;
        Ui().Dismiss();
        Finish(-1);
    }
    Ui().Reset();
    g_status = kStatusNone;
    ReleaseUse("libSceMsgDialog");
    return 0;
}

namespace {
std::int32_t CheckProgressTarget(std::int32_t target) {
    if (g_status != kStatusRunning) return kErrNotRunning;
    if (g_mode != kModeProgressBar) return kErrNotSupported;
    if (target != 0) return kErrParamInvalid;  // SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT
    return 0;
}
}  // namespace

int APS5_VABI sceMsgDialogProgressBarInc_nid_postfix(std::int32_t target, std::uint32_t delta) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (const std::int32_t error = CheckProgressTarget(target)) return error;
    g_progress = std::min<std::uint32_t>(100, g_progress + std::min<std::uint32_t>(delta, 100));
    Ui().SetProgress(g_progress, nullptr);
    return 0;
}

int APS5_VABI sceMsgDialogProgressBarSetValue_nid_postfix(std::int32_t target, std::uint32_t rate) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (const std::int32_t error = CheckProgressTarget(target)) return error;
    g_progress = std::min<std::uint32_t>(rate, 100);
    Ui().SetProgress(g_progress, nullptr);
    return 0;
}

int APS5_VABI sceMsgDialogProgressBarSetMsg_nid_postfix(std::int32_t target, const char* msg) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (const std::int32_t error = CheckProgressTarget(target)) return error;
    if (msg == nullptr) return kErrArgNull;
    const std::string text = GuestText(msg, kMaxMessage);
    Ui().SetProgress(g_progress, &text);
    return 0;
}

}  // extern "C"

// NIDs: shadPS4 msgdialog.cpp RegisterLib (the eboot imports Initialize lDqxaY1UbEo, Open b06Hh0DPEaE,
// UpdateStatus 6fIC3XKt2k0, GetResult Lr8ovHH9l6A, Terminate ePw-kqZmelo; each equals NID(name)).
APS5_EXPORT("lDqxaY1UbEo", sceMsgDialogInitialize_nid_postfix);
APS5_EXPORT("b06Hh0DPEaE", sceMsgDialogOpen_nid_postfix);
APS5_EXPORT("6fIC3XKt2k0", sceMsgDialogUpdateStatus_nid_postfix);
APS5_EXPORT("CWVW78Qc3fI", sceMsgDialogGetStatus_nid_postfix);
APS5_EXPORT("Lr8ovHH9l6A", sceMsgDialogGetResult_nid_postfix);
APS5_EXPORT("HTrcDKlFKuM", sceMsgDialogClose_nid_postfix);
APS5_EXPORT("ePw-kqZmelo", sceMsgDialogTerminate_nid_postfix);
APS5_EXPORT("Gc5k1qcK4fs", sceMsgDialogProgressBarInc_nid_postfix);
APS5_EXPORT("wTpfglkmv34", sceMsgDialogProgressBarSetValue_nid_postfix);
APS5_EXPORT("6H-71OdrpXM", sceMsgDialogProgressBarSetMsg_nid_postfix);
