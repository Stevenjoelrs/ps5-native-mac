// libSceSaveDataDialog: the console save-data dialog (list, user message, system message, error code, progress
// bar) presented as a native NSAlert through the display host (rt::cdlg::Presenter), with the deterministic
// headless path when the host has no native UI.
//
// References: shadPS4 src/core/libraries/save_data/dialog/savedatadialog{,_ui}.{h,cpp} (lifecycle, modes,
// system-message texts and which button returns what), Kyty src/libs/dialog.cpp (PS5 param / result layouts:
// SaveDataDialogParam with the wizard pointer, 152 bytes), AnyPS5 libSceSaveDataDialog.native (same layouts,
// error values). Error values: include/CommonDialog.hpp (0x80B8xxxx).
//
// The list mode offers one button per directory the title passes (SceSaveDataDialogItems::dirName, at most
// kMaxListButtons, labelled with the directory name), a "New Saved Data" button when the title passes a new
// item, and Cancel. The chosen directory is copied to SceSaveDataDialogResult::dirName.
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "prx/libc/include/General.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

namespace {

using namespace rt::cdlg;

enum Mode : std::uint32_t { kModeList = 1, kModeUserMsg = 2, kModeSystemMsg = 3, kModeErrorCode = 4, kModeProgressBar = 5 };
enum DispType : std::uint32_t { kDispSave = 1, kDispLoad = 2, kDispDelete = 3 };
enum ButtonType : std::uint32_t { kButtonOk = 0, kButtonYesNo = 1, kButtonNone = 2, kButtonOkCancel = 3 };
enum ButtonId : std::int32_t { kButtonIdInvalid = 0, kButtonIdOk = 1, kButtonIdNo = 2 };  // OK == YES == 1
enum SystemMessageType : std::uint32_t {
    kSysNoData = 1, kSysConfirm = 2, kSysOverwrite = 3, kSysNoSpace = 4, kSysProgress = 5, kSysFileCorrupted = 6,
    kSysFinished = 7, kSysNoSpaceContinuable = 8, kSysCorruptedAndDeleted = 10, kSysCorruptedAndCreated = 11,
    kSysCorruptedAndRestore = 13, kSysTotalSizeExceeded = 14,
};
enum FocusPos : std::uint32_t { kFocusListHead = 0, kFocusListTail = 1, kFocusDataHead = 2, kFocusDataTail = 3,
                                kFocusDataLatest = 4, kFocusDataOldest = 5, kFocusDirName = 6 };
constexpr std::uint64_t kBlockSize = 32768;  // SCE_SAVE_DATA_BLOCK_SIZE
constexpr std::size_t kMaxListButtons = 16;
constexpr std::size_t kMaxMessage = 1024;  // SCE_SAVE_DATA_DIALOG_USER_MSG_MAXSIZE

struct DirName { char data[32]; };
struct TitleId { char data[10]; char padding[6]; };
struct AnimationParam { std::uint32_t userOK; std::uint32_t userCancel; std::uint8_t reserved[32]; };
struct NewItem { const char* title; void* iconBuf; std::size_t iconSize; std::uint8_t reserved[32]; };
struct Items {
    std::int32_t userId;
    std::int32_t pad0;
    const TitleId* titleId;
    const DirName* dirName;
    std::uint32_t dirNameNum;
    std::int32_t pad1;
    const NewItem* newItem;
    std::uint32_t focusPos;
    std::int32_t pad2;
    const DirName* focusPosDirName;
    std::uint32_t itemStyle;
    std::uint8_t reserved[32];
};
struct UserMessageParam { std::uint32_t buttonType; std::uint32_t msgType; const char* msg; std::uint8_t reserved[32]; };
struct SystemMessageParam { std::uint32_t msgType; std::int32_t pad; std::uint64_t value; std::uint8_t reserved[32]; };
struct ErrorCodeParam { std::uint32_t errorCode; std::uint8_t reserved[32]; };
struct ProgressBarParam { std::uint32_t barType; std::int32_t pad; const char* msg; std::uint32_t sysMsgType; std::uint8_t reserved[28]; };
struct OptionParam { std::uint32_t back; std::uint8_t reserved[32]; };
struct SaveDataDialogParam {
    BaseParam baseParam;
    std::int32_t size;
    std::uint32_t mode;
    std::uint32_t dispType;
    std::int32_t pad0;
    AnimationParam* animParam;
    Items* items;
    UserMessageParam* userMsgParam;
    SystemMessageParam* sysMsgParam;
    ErrorCodeParam* errorCodeParam;
    ProgressBarParam* progressBarParam;
    void* userData;
    OptionParam* optionParam;
    void* wizardParam;
    std::uint8_t reserved[16];
};
static_assert(sizeof(SaveDataDialogParam) == 152 && offsetof(SaveDataDialogParam, items) == 0x48);
struct SaveDataDialogResult {
    std::uint32_t mode;
    std::int32_t result;
    std::int32_t buttonId;
    std::int32_t pad0;
    DirName* dirName;
    void* param;
    void* userData;
    std::uint8_t reserved[32];
};
static_assert(sizeof(SaveDataDialogResult) == 72);

// What each button of the open alert means.
struct ButtonMeaning {
    std::int32_t result = kResultOk;
    std::int32_t buttonId = kButtonIdInvalid;
    std::string dirName;  // list mode: the directory chosen
};

std::mutex g_mutex;
std::int32_t g_status = kStatusNone;
std::uint32_t g_mode = 0;
void* g_userData = nullptr;
std::vector<ButtonMeaning> g_buttons;
std::uint32_t g_progress = 0;
bool g_closedByTitle = false;
std::int32_t g_resultCode = kResultOk;
std::int32_t g_resultButton = kButtonIdInvalid;
std::string g_resultDir;
rt::cdlg::Presenter& Ui() {
    static auto& presenter = *new rt::cdlg::Presenter();
    return presenter;
}

const char* ByDisp(std::uint32_t disp, const char* save, const char* load, const char* del) {
    return disp == kDispLoad ? load : disp == kDispDelete ? del : save;
}

std::string SpaceText(std::uint64_t blocks) {
    const double bytes = static_cast<double>(blocks) * static_cast<double>(kBlockSize);
    char text[64];
    if (bytes >= 1024.0 * 1024 * 1024) std::snprintf(text, sizeof(text), "%.1f GB", bytes / (1024.0 * 1024 * 1024));
    else if (bytes >= 1024.0 * 1024) std::snprintf(text, sizeof(text), "%.1f MB", bytes / (1024.0 * 1024));
    else std::snprintf(text, sizeof(text), "%.0f KB", bytes / 1024.0);
    return text;
}

std::string DirText(const DirName& name) { return std::string(name.data, strnlen(name.data, sizeof(name.data))); }

void Finish(int button) {
    g_resultDir.clear();
    if (button >= 0 && static_cast<std::size_t>(button) < g_buttons.size()) {
        const ButtonMeaning& meaning = g_buttons[static_cast<std::size_t>(button)];
        g_resultCode = meaning.result;
        g_resultButton = meaning.buttonId;
        g_resultDir = meaning.dirName;
    } else {
        // Closed by sceSaveDataDialogClose (OK, no button: shadPS4 Finish(INVALID)) or by the user without a
        // button (Escape with no cancel button, window closed): canceled.
        g_resultCode = g_closedByTitle ? kResultOk : kResultUserCanceled;
        g_resultButton = kButtonIdInvalid;
    }
    g_status = kStatusFinished;
}

void Poll(bool advance) {
    if (g_status != kStatusRunning) return;
    int button = -1;
    if (advance ? Ui().Update(&button) : Ui().Finished(&button)) Finish(button);
}

void AddButton(rt::display::AlertRequest* request, const std::string& label, std::int32_t result, std::int32_t id,
               std::string dir = {}) {
    request->buttons.push_back(label);
    g_buttons.push_back({result, id, std::move(dir)});
}

std::int32_t BuildList(const SaveDataDialogParam& param, rt::display::AlertRequest* request, int* headless) {
    const Items* items = param.items;
    if (items == nullptr) return kErrParamInvalid;
    if (items->dirNameNum > 0 && items->dirName == nullptr) return kErrParamInvalid;
    request->title = ByDisp(param.dispType, "Select the saved data to save to.", "Select the saved data to load.",
                            "Select the saved data to delete.");
    const std::size_t count = std::min<std::size_t>(items->dirNameNum, kMaxListButtons);
    int focus = -1;
    const bool offerNew = items->newItem != nullptr && param.dispType == kDispSave;
    if (offerNew) {
        AddButton(request, items->newItem->title != nullptr ? GuestText(items->newItem->title, 128) : "New Saved Data",
                  kResultOk, kButtonIdInvalid);
    }
    const int first = static_cast<int>(request->buttons.size());
    for (std::size_t i = 0; i < count; ++i) {
        const std::string dir = DirText(items->dirName[i]);
        if (dir.empty()) continue;
        AddButton(request, dir, kResultOk, kButtonIdInvalid, dir);
        if (items->focusPos == kFocusDirName && items->focusPosDirName != nullptr && dir == DirText(*items->focusPosDirName)) {
            focus = static_cast<int>(request->buttons.size()) - 1;
        }
    }
    const int last = static_cast<int>(request->buttons.size()) - 1;
    if (last < first && !offerNew) {
        // Nothing to choose: the console shows "There is no saved data." with OK, which cancels.
        request->title = "There is no saved data.";
        AddButton(request, "OK", kResultUserCanceled, kButtonIdInvalid);
        request->defaultButton = 0;
        request->cancelButton = 0;
        *headless = 0;
        return 0;
    }
    if (focus < 0) {
        switch (items->focusPos) {
        case kFocusListTail: case kFocusDataTail: case kFocusDataOldest: focus = last; break;
        case kFocusDataHead: case kFocusDataLatest: focus = last >= first ? first : 0; break;
        default: focus = 0; break;  // LISTHEAD: the new item when offered, else the first directory
        }
    }
    AddButton(request, "Cancel", kResultUserCanceled, kButtonIdInvalid);
    request->defaultButton = focus;
    request->cancelButton = static_cast<int>(request->buttons.size()) - 1;
    *headless = focus;
    return 0;
}

std::int32_t BuildSystemMessage(const SaveDataDialogParam& param, rt::display::AlertRequest* request, int* headless) {
    const SystemMessageParam* sys = param.sysMsgParam;
    if (sys == nullptr) return kErrParamInvalid;
    const std::uint32_t d = param.dispType;
    // shadPS4 SystemState: show_no -> Yes/No; return_cancel -> its OK reports USER_CANCELED; hide_ok -> no OK.
    bool yesNo = false, returnCancel = false, hideOk = false, showCancel = false;
    switch (sys->msgType) {
    case kSysNoData: returnCancel = true; request->title = "There is no saved data."; break;
    case kSysConfirm: yesNo = true;
        request->title = ByDisp(d, "Do you want to save?", "Do you want to load this saved data?", "Do you want to delete this saved data?");
        break;
    case kSysOverwrite: yesNo = true; request->title = "Do you want to overwrite the existing saved data?"; break;
    case kSysNoSpace: returnCancel = true;
        request->title = "There is not enough space to save the data. To continue, " + SpaceText(sys->value) + " of free space is required.";
        break;
    case kSysProgress: hideOk = true; showCancel = param.optionParam != nullptr && param.optionParam->back == 0;
        request->title = ByDisp(d, "Saving...", "Loading...", "Deleting...");
        break;
    case kSysFileCorrupted: returnCancel = true; request->title = "The saved data is corrupted."; break;
    case kSysFinished: returnCancel = true;
        request->title = ByDisp(d, "Saved successfully.", "Loading complete.", "Deletion complete.");
        break;
    case kSysNoSpaceContinuable: returnCancel = true;
        request->title = "There is not enough space to save the data. " + SpaceText(sys->value) + " of free space is required.";
        break;
    case kSysCorruptedAndDeleted: showCancel = param.optionParam == nullptr || param.optionParam->back == 0;
        request->title = "The saved data is corrupted and will be deleted.";
        break;
    case kSysCorruptedAndCreated: showCancel = param.optionParam == nullptr || param.optionParam->back == 0;
        request->title = "The saved data is corrupted. This saved data will be deleted and a new one will be created.";
        break;
    case kSysCorruptedAndRestore: showCancel = param.optionParam == nullptr || param.optionParam->back == 0;
        request->title = "The saved data is corrupted. The data that was backed up by the system will be restored.";
        break;
    case kSysTotalSizeExceeded: returnCancel = true;
        request->title = "The saved data cannot be saved because it exceeds the maximum total size.";
        break;
    default: return kErrParamInvalid;
    }
    if (yesNo) {
        AddButton(request, "Yes", kResultOk, kButtonIdOk);
        AddButton(request, "No", kResultOk, kButtonIdNo);
        request->defaultButton = 0;
        request->cancelButton = 1;
    } else if (!hideOk) {
        AddButton(request, "OK", returnCancel ? kResultUserCanceled : kResultOk, kButtonIdOk);
        request->defaultButton = 0;
        request->cancelButton = 0;
    } else {
        request->defaultButton = -1;
    }
    if (showCancel) {
        AddButton(request, "Cancel", kResultUserCanceled, kButtonIdInvalid);
        request->cancelButton = static_cast<int>(request->buttons.size()) - 1;
    }
    *headless = request->defaultButton;
    return 0;
}

}  // namespace

extern "C" {

int APS5_VABI sceSaveDataDialogInitialize_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (!SystemInitialized()) return kErrNotSystemInitialized;
    if (g_status != kStatusNone) return kErrAlreadyInitialized;
    if (!TryAcquireUse("libSceSaveDataDialog")) return kErrBusy;
    g_status = kStatusInitialized;
    return 0;
}

int APS5_VABI sceSaveDataDialogOpen_nid_postfix(const void* guestParam) {
    const auto* param = static_cast<const SaveDataDialogParam*>(guestParam);
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    if (g_status != kStatusInitialized && g_status != kStatusFinished) return kErrInvalidState;
    if (param == nullptr) return kErrArgNull;
    if (const std::int32_t error = CheckBaseParam(&param->baseParam)) return error;
    if (param->size != static_cast<std::int32_t>(sizeof(SaveDataDialogParam))) return kErrParamInvalid;
    if (param->dispType < kDispSave || param->dispType > kDispDelete) return kErrParamInvalid;
    if (std::getenv("APS5_TRACE_SAVEDATA") != nullptr) {
        std::fprintf(stderr, "[savedata-dialog] open mode=%u disp=%u error=0x%08x\n", param->mode, param->dispType,
                     param->errorCodeParam != nullptr ? param->errorCodeParam->errorCode : 0u);
    }

    g_buttons.clear();
    rt::display::AlertRequest request;
    int headless = -1;
    std::int32_t error = 0;
    switch (param->mode) {
    case kModeList:
        error = BuildList(*param, &request, &headless);
        break;
    case kModeUserMsg: {
        const UserMessageParam* user = param->userMsgParam;
        if (user == nullptr || user->msg == nullptr) { error = kErrParamInvalid; break; }
        request.title = GuestText(user->msg, kMaxMessage);
        request.style = user->msgType == 1 ? rt::display::AlertRequest::Style::Critical : rt::display::AlertRequest::Style::Informational;
        switch (user->buttonType) {
        case kButtonOk: AddButton(&request, "OK", kResultOk, kButtonIdOk); request.cancelButton = 0; break;
        case kButtonYesNo:
            AddButton(&request, "Yes", kResultOk, kButtonIdOk);
            AddButton(&request, "No", kResultOk, kButtonIdNo);
            request.cancelButton = 1;
            break;
        case kButtonNone: request.defaultButton = -1; break;
        case kButtonOkCancel:
            AddButton(&request, "OK", kResultOk, kButtonIdOk);
            AddButton(&request, "Cancel", kResultUserCanceled, kButtonIdInvalid);
            request.cancelButton = 1;
            break;
        default: error = kErrParamInvalid; break;
        }
        headless = request.defaultButton;
        break;
    }
    case kModeSystemMsg:
        error = BuildSystemMessage(*param, &request, &headless);
        break;
    case kModeErrorCode: {
        if (param->errorCodeParam == nullptr) { error = kErrParamInvalid; break; }
        char text[96];
        std::snprintf(text, sizeof(text), "An error occurred. (%08X)", param->errorCodeParam->errorCode);
        request.title = text;
        request.style = rt::display::AlertRequest::Style::Critical;
        AddButton(&request, "OK", kResultOk, kButtonIdOk);
        request.cancelButton = 0;
        headless = 0;
        break;
    }
    case kModeProgressBar: {
        const ProgressBarParam* bar = param->progressBarParam;
        if (bar == nullptr || bar->barType != 0) { error = kErrParamInvalid; break; }
        if (bar->sysMsgType == 1) request.title = ByDisp(param->dispType, "Saving...", "Loading...", "Deleting...");
        else if (bar->sysMsgType == 2) request.title = "Restoring...";
        else if (bar->msg != nullptr) request.title = GuestText(bar->msg, kMaxMessage);
        else { error = kErrParamInvalid; break; }
        request.progress = true;
        request.defaultButton = -1;
        break;
    }
    default:
        error = kErrParamInvalid;
        break;
    }
    if (error != 0) {
        g_buttons.clear();
        return error;
    }
    g_mode = param->mode;
    g_userData = param->userData;
    g_progress = 0;
    g_closedByTitle = false;
    g_resultCode = kResultOk;
    g_resultButton = kButtonIdInvalid;
    g_resultDir.clear();
    Ui().Reset();
    Ui().Open(request, headless);
    g_status = kStatusRunning;
    return 0;
}

int APS5_VABI sceSaveDataDialogUpdateStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(true);
    return g_status;
}

int APS5_VABI sceSaveDataDialogGetStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    return g_status;
}

int APS5_VABI sceSaveDataDialogGetResult_nid_postfix(void* guestResult) {
    auto* result = static_cast<SaveDataDialogResult*>(guestResult);
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    Poll(false);
    if (g_status != kStatusFinished) return kErrNotFinished;
    if (result == nullptr) return kErrArgNull;
    result->mode = g_mode;
    result->result = g_resultCode;
    result->buttonId = g_resultButton;
    result->userData = g_userData;
    if (result->dirName != nullptr) {
        std::memset(result->dirName->data, 0, sizeof(result->dirName->data));
        std::memcpy(result->dirName->data, g_resultDir.data(), std::min(g_resultDir.size(), sizeof(result->dirName->data) - 1));
    }
    // result->param (SceSaveDataParam of the chosen data) is left as the title passed it: the list is labelled
    // by directory only and no param is read for it.
    return 0;
}

int APS5_VABI sceSaveDataDialogClose_nid_postfix(const void* closeParam) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (g_status != kStatusRunning) return kErrNotRunning;
    g_closedByTitle = true;
    Ui().Dismiss();
    Finish(-1);
    return 0;
}

int APS5_VABI sceSaveDataDialogIsReadyToDisplay_nid_postfix(void) { return 1; }

int APS5_VABI sceSaveDataDialogTerminate_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    if (g_status == kStatusRunning) {
        g_closedByTitle = true;
        Ui().Dismiss();
        Finish(-1);
    }
    Ui().Reset();
    g_buttons.clear();
    g_status = kStatusNone;
    ReleaseUse("libSceSaveDataDialog");
    return 0;
}

namespace {
std::int32_t CheckProgress(std::int32_t target) {
    if (g_status != kStatusRunning) return kErrNotRunning;
    if (g_mode != kModeProgressBar) return kErrNotSupported;
    if (target != 0) return kErrParamInvalid;  // SCE_SAVE_DATA_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT
    return 0;
}
}  // namespace

int APS5_VABI sceSaveDataDialogProgressBarInc_nid_postfix(std::int32_t target, std::uint32_t delta) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (const std::int32_t error = CheckProgress(target)) return error;
    g_progress = std::min<std::uint32_t>(100, g_progress + std::min<std::uint32_t>(delta, 100));
    Ui().SetProgress(g_progress, nullptr);
    return 0;
}

int APS5_VABI sceSaveDataDialogProgressBarSetValue_nid_postfix(std::int32_t target, std::uint32_t rate) {
    std::lock_guard lock(g_mutex);
    Poll(false);
    if (const std::int32_t error = CheckProgress(target)) return error;
    g_progress = std::min<std::uint32_t>(rate, 100);
    Ui().SetProgress(g_progress, nullptr);
    return 0;
}

}  // extern "C"

// NIDs = NID(name) (prx/tools/nid.py); the eboot's imports match the title's import list.
APS5_EXPORT("s9e3+YpRnzw", sceSaveDataDialogInitialize_nid_postfix);
APS5_EXPORT("4tPhsP6FpDI", sceSaveDataDialogOpen_nid_postfix);
APS5_EXPORT("KK3Bdg1RWK0", sceSaveDataDialogUpdateStatus_nid_postfix);
APS5_EXPORT("ERKzksauAJA", sceSaveDataDialogGetStatus_nid_postfix);
APS5_EXPORT("yEiJ-qqr6Cg", sceSaveDataDialogGetResult_nid_postfix);
APS5_EXPORT("fH46Lag88XY", sceSaveDataDialogClose_nid_postfix);
APS5_EXPORT("en7gNVnh878", sceSaveDataDialogIsReadyToDisplay_nid_postfix);
APS5_EXPORT("YuH2FA7azqQ", sceSaveDataDialogTerminate_nid_postfix);
APS5_EXPORT("V-uEeFKARJU", sceSaveDataDialogProgressBarInc_nid_postfix);
APS5_EXPORT("hay1CfTmLyA", sceSaveDataDialogProgressBarSetValue_nid_postfix);
