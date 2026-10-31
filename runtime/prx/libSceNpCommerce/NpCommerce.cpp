// libSceNpCommerce for the native runtime: the PlayStation Store dialog and store icon on a console that is not
// signed in to PSN.
//
// The commerce dialog is a common dialog (rt::cdlg core: needs sceCommonDialogInitialize, holds the exclusive
// common-dialog use from Initialize to Terminate, base-param size/magic check). On a signed-out console the store
// cannot open: the system shows a "not signed in" notice whose only way out is to back out of it, and the title
// gets SCE_COMMON_DIALOG_RESULT_USER_CANCELED with authorized = false. The notice is a native alert
// (rt::cdlg::Presenter: NSAlert on the game window; headless path RUNNING on the first UpdateStatus, FINISHED on
// the second when the host has no native UI).
//
// References: KytyPS5 src/libs/libNet.cpp LibNpCommerce @16a7fe6 (param 128 B / result 48 B layouts, mode 0..5,
// reserved bytes must be zero, a bad param finishes the dialog with PARAM_INVALID as its result, user_data copied
// only from a correctly sized param); shadPS4 src/core/libraries/np/np_commerce/np_commerce.{h,cpp} (Open allowed
// from INITIALIZED or FINISHED, result USER_CANCELED unless purchased, authorized only for a PLUS purchase,
// ShowPsStoreIcon position outside 0..2 -> CENTER, Show/Hide return OK). AnyPS5's 0x80B80006 / 0x80B80009 for
// NOT_FINISHED / ARG_NULL are INVALID_STATE / OUT_OF_MEMORY and are not used.
// Error codes: SCE_COMMON_DIALOG_ERROR_* 0x80B800xx (include/CommonDialog.hpp: shadPS4 commondialog.h,
// psdevwiki "Error Codes").
//
// Eboot use (static disassembly of data/eboot.elf, never executed): Initialize at 0xeb3bae / 0xf000a9,
// Open(&param) at 0xeb3d2e, UpdateStatus at 0xea6743 / 0xeb2279 (== 3 FINISHED -> GetResult(&result 48 B
// zeroed)), Terminate at 0xeb2390; Show/HidePsStoreIcon from the store-icon code.
// Choices (documented):
//   * GetResult returns SCE_OK with the result in the structure (common-dialog convention, shadPS4); Kyty
//     returned the result value itself.
//   * Open while RUNNING -> INVALID_STATE (as libSceMsgDialog; shadPS4 answered NOT_INITIALIZED).
//   * The PS Store icon is a system overlay. The runtime keeps the shown/hidden state and position
//     (NpCommerceStoreIconState_nid_no_patch) for the presentation layer; drawing it is item P-NPCOMMERCE-ICON.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>

#include "prx/libSceCommonDialog/include/CommonDialog.hpp"
#include "prx/libc/include/General.hpp"

namespace {

using namespace rt::cdlg;

struct NpCommerceDialogParam {
    BaseParam base_param;
    std::int32_t size;
    std::int32_t user_id;
    std::int32_t mode;
    std::uint32_t service_label;
    const char* const* targets;
    std::uint32_t num_targets;
    std::uint32_t padding;
    std::uint64_t features;
    void* user_data;
    std::uint8_t reserved[32];
};

struct NpCommerceDialogResult {
    std::int32_t result;
    bool authorized;
    void* user_data;
    std::uint8_t reserved[32];
};

static_assert(sizeof(NpCommerceDialogParam) == 128 && offsetof(NpCommerceDialogParam, size) == 48);
static_assert(offsetof(NpCommerceDialogParam, mode) == 56 && offsetof(NpCommerceDialogParam, user_data) == 88);
static_assert(sizeof(NpCommerceDialogResult) == 48 && offsetof(NpCommerceDialogResult, user_data) == 8);

constexpr std::int32_t kModeMax = 5;   // CATEGORY 0, PRODUCT 1, PRODUCT_CODE 2, CHECKOUT 3, DOWNLOADLIST 4, PLUS 5
constexpr int kIconCenter = 0;         // SCE_NP_COMMERCE_PS_STORE_ICON_CENTER; LEFT 1, RIGHT 2
constexpr int kIconMax = 2;
constexpr const char* kOwner = "libSceNpCommerce";

std::mutex g_mutex;
std::int32_t g_status = kStatusNone;
NpCommerceDialogResult g_result{};
void* g_user_data = nullptr;
bool g_icon_shown = false;
int g_icon_position = kIconCenter;

Presenter& Ui() {
    static auto& presenter = *new Presenter();   // outlives static destruction (host callbacks)
    return presenter;
}

// Any way out of the signed-out notice (its OK, Escape, the window closing, Terminate) is backing out.
void Finish() {
    g_result = {};
    g_result.result = kResultUserCanceled;
    g_result.authorized = false;
    g_result.user_data = g_user_data;
    g_status = kStatusFinished;
}

void Poll(bool advance) {
    if (g_status != kStatusRunning) return;
    int button = -1;
    if (advance ? Ui().Update(&button) : Ui().Finished(&button)) Finish();
}

// A rejected param finishes the dialog with PARAM_INVALID as its result (Kyty, shadPS4).
std::int32_t FinishInvalid(void* user_data) {
    g_result = {};
    g_result.result = kErrParamInvalid;
    g_result.user_data = user_data;
    g_status = kStatusFinished;
    return kErrParamInvalid;
}

}  // namespace

extern "C" {

int APS5_VABI sceNpCommerceDialogInitialize() {
    std::lock_guard lock(g_mutex);
    if (!SystemInitialized()) return kErrNotSystemInitialized;
    if (g_status != kStatusNone) return kErrAlreadyInitialized;
    if (!TryAcquireUse(kOwner)) return kErrBusy;
    g_status = kStatusInitialized;
    g_result = {};
    return 0;
}

int APS5_VABI sceNpCommerceDialogOpen(const NpCommerceDialogParam* param) {
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    Poll(false);
    if (g_status != kStatusInitialized && g_status != kStatusFinished) return kErrInvalidState;
    if (param == nullptr) return kErrArgNull;
    const bool sized = param->size == static_cast<std::int32_t>(sizeof(NpCommerceDialogParam));
    void* user_data = sized ? param->user_data : nullptr;
    if (CheckBaseParam(&param->base_param) != 0 || !sized || param->mode < 0 || param->mode > kModeMax ||
        std::any_of(std::begin(param->reserved), std::end(param->reserved), [](std::uint8_t b) { return b != 0; }))
        return FinishInvalid(user_data);

    g_user_data = user_data;
    rt::display::AlertRequest request;
    request.style = rt::display::AlertRequest::Style::Informational;
    request.title = "PlayStation Store is not available.";
    request.message = "You are not signed in to PlayStation Network. Sign in to use PlayStation Store.";
    request.buttons.emplace_back("OK");
    request.defaultButton = 0;
    request.cancelButton = 0;
    g_result = {};
    Ui().Reset();
    Ui().Open(request, 0);
    g_status = kStatusRunning;
    return 0;
}

int APS5_VABI sceNpCommerceDialogUpdateStatus() {
    std::lock_guard lock(g_mutex);
    Poll(true);
    return g_status;
}

int APS5_VABI sceNpCommerceDialogGetResult(NpCommerceDialogResult* result) {
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    Poll(false);
    if (g_status != kStatusFinished) return kErrNotFinished;
    if (result == nullptr) return kErrArgNull;
    *result = g_result;
    return 0;
}

int APS5_VABI sceNpCommerceDialogTerminate() {
    std::lock_guard lock(g_mutex);
    if (g_status == kStatusNone) return kErrNotInitialized;
    if (g_status == kStatusRunning) {
        Ui().Dismiss();
        Finish();
    }
    Ui().Reset();
    g_status = kStatusNone;
    g_result = {};
    g_user_data = nullptr;
    ReleaseUse(kOwner);
    return 0;
}

int APS5_VABI sceNpCommerceShowPsStoreIcon(int position) {
    std::lock_guard lock(g_mutex);
    g_icon_shown = true;
    g_icon_position = position >= 0 && position <= kIconMax ? position : kIconCenter;
    return 0;
}

int APS5_VABI sceNpCommerceHidePsStoreIcon() {
    std::lock_guard lock(g_mutex);
    g_icon_shown = false;
    return 0;
}

// Host-only: store icon state for the presentation layer (and tests).
bool NpCommerceStoreIconState_nid_no_patch(int* position) {
    std::lock_guard lock(g_mutex);
    if (position != nullptr) *position = g_icon_position;
    return g_icon_shown;
}

void NpCommerceResetForTests_nid_no_patch() {
    std::lock_guard lock(g_mutex);
    if (g_status != kStatusNone) ReleaseUse(kOwner);
    Ui().Reset();
    g_status = kStatusNone;
    g_result = {};
    g_user_data = nullptr;
    g_icon_shown = false;
    g_icon_position = kIconCenter;
}

}  // extern "C"

APS5_EXPORT("0aR2aWmQal4", sceNpCommerceDialogInitialize);
APS5_EXPORT("m-I92Ab50W8", sceNpCommerceDialogTerminate);
APS5_EXPORT("DfSCDRA3EjY", sceNpCommerceDialogOpen);
APS5_EXPORT("LR5cwFMMCVE", sceNpCommerceDialogUpdateStatus);
APS5_EXPORT("r42bWcQbtZY", sceNpCommerceDialogGetResult);
APS5_EXPORT("DHmwsa6S8Tc", sceNpCommerceShowPsStoreIcon);
APS5_EXPORT("dsqCVsNM0Zg", sceNpCommerceHidePsStoreIcon);
