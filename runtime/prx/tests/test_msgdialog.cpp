// libSceMsgDialog: console state machine, native alert requests and results, headless path.
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "fake_alert_host.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

extern "C" {
int sceMsgDialogInitialize_nid_postfix(void);
int sceMsgDialogOpen_nid_postfix(const void* param);
int sceMsgDialogUpdateStatus_nid_postfix(void);
int sceMsgDialogGetStatus_nid_postfix(void);
int sceMsgDialogGetResult_nid_postfix(void* result);
int sceMsgDialogClose_nid_postfix(void);
int sceMsgDialogTerminate_nid_postfix(void);
int sceMsgDialogProgressBarInc_nid_postfix(std::int32_t target, std::uint32_t delta);
int sceMsgDialogProgressBarSetValue_nid_postfix(std::int32_t target, std::uint32_t rate);
int sceMsgDialogProgressBarSetMsg_nid_postfix(std::int32_t target, const char* msg);
bool CommonDialogIsUsed_nid_postfix();
}

namespace {

using namespace rt::cdlg;

struct ButtonsParam { const char* msg1; const char* msg2; char reserved[32]; };
struct UserMessageParam { std::uint32_t buttonType; std::int32_t pad; const char* msg; ButtonsParam* buttons; char reserved[24]; };
struct ProgressBarParam { std::uint32_t barType; std::int32_t pad; const char* msg; char reserved[64]; };
struct SystemMessageParam { std::uint32_t type; char reserved[32]; };
struct Param {
    BaseParam base; std::uint64_t size; std::uint32_t mode; std::int32_t pad0;
    UserMessageParam* user; ProgressBarParam* bar; SystemMessageParam* sys; std::int32_t userId; char reserved[40]; std::int32_t pad1;
};
static_assert(sizeof(Param) == 0x88);
struct MsgResult { std::uint32_t mode; std::int32_t result; std::int32_t buttonId; char reserved[32]; };

// sceMsgDialogParamInitialize (SDK inline): zero, base param, size.
void InitParam(Param* p) {
    std::memset(p, 0, sizeof(*p));
    InitBaseParam(&p->base);
    p->size = sizeof(Param);
}

void EnsureSystem() { (void)SystemInitialize(); }

MsgResult RunUser(dialogtest::AlertHost* host, std::uint32_t type, int press, ButtonsParam* buttons = nullptr) {
    Param p;
    InitParam(&p);
    UserMessageParam user{};
    user.buttonType = type;
    user.msg = "Overwrite the saved data?";
    user.buttons = buttons;
    p.mode = 1;
    p.user = &user;
    MsgResult r{};
    if (sceMsgDialogOpen_nid_postfix(&p) != 0) { r.result = -1; return r; }
    if (sceMsgDialogUpdateStatus_nid_postfix() != kStatusRunning) { r.result = -2; return r; }
    if (host != nullptr) host->Press(press);
    for (int i = 0; i < 4 && sceMsgDialogUpdateStatus_nid_postfix() == kStatusRunning; ++i) {}
    if (sceMsgDialogGetResult_nid_postfix(&r) != 0) r.result = -3;
    return r;
}

}  // namespace

TEST(msgdialog_lifecycle_errors) {
    dialogtest::Install(false);
    EnsureSystem();
    Param p;
    InitParam(&p);
    MsgResult r{};
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == kErrNotInitialized);
    CHECK(sceMsgDialogTerminate_nid_postfix() == kErrNotInitialized);
    CHECK(sceMsgDialogUpdateStatus_nid_postfix() == kStatusNone);
    CHECK(sceMsgDialogInitialize_nid_postfix() == 0);
    CHECK(CommonDialogIsUsed_nid_postfix());
    CHECK(sceMsgDialogInitialize_nid_postfix() == kErrAlreadyInitialized);
    CHECK(sceMsgDialogGetStatus_nid_postfix() == kStatusInitialized);
    CHECK(sceMsgDialogGetResult_nid_postfix(&r) == kErrNotFinished);
    CHECK(sceMsgDialogClose_nid_postfix() == kErrNotRunning);
    CHECK(sceMsgDialogOpen_nid_postfix(nullptr) == kErrArgNull);
    Param bad = p;  // copied: the magic no longer matches the address
    CHECK(sceMsgDialogOpen_nid_postfix(&bad) == kErrParamInvalid);
    p.mode = 1;
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == kErrParamInvalid);  // no user message param
    p.mode = 7;
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == kErrParamInvalid);
    p.mode = 1;
    p.size = 0x80;
    UserMessageParam user{};
    user.msg = "x";
    p.user = &user;
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == kErrParamInvalid);
    p.size = sizeof(Param);
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == 0);
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == kErrInvalidState);  // already running
    CHECK(sceMsgDialogProgressBarSetValue_nid_postfix(0, 5) == kErrNotSupported);
    CHECK(sceMsgDialogTerminate_nid_postfix() == 0);  // closes the running dialog
    CHECK(!CommonDialogIsUsed_nid_postfix());
    CHECK(sceMsgDialogGetStatus_nid_postfix() == kStatusNone);
}

TEST(msgdialog_headless_default_button) {
    dialogtest::Install(false);
    EnsureSystem();
    REQUIRE(sceMsgDialogInitialize_nid_postfix() == 0);
    // Headless: RUNNING for the first UpdateStatus, FINISHED with the default (Return) button on the second.
    MsgResult r = RunUser(nullptr, 1, 0);  // YESNO -> Yes
    CHECK(r.mode == 1 && r.result == kResultOk && r.buttonId == 1);
    r = RunUser(nullptr, 7, 0);  // YESNO_FOCUS_NO -> No
    CHECK(r.result == kResultOk && r.buttonId == 2);
    r = RunUser(nullptr, 8, 0);  // OK_CANCEL_FOCUS_CANCEL -> Cancel
    CHECK(r.result == kResultUserCanceled && r.buttonId == 0);
    // NONE: no button, stays RUNNING until the title closes it.
    Param p;
    InitParam(&p);
    UserMessageParam user{};
    user.buttonType = 2;
    user.msg = "Saving...";
    p.mode = 1;
    p.user = &user;
    REQUIRE(sceMsgDialogOpen_nid_postfix(&p) == 0);
    for (int i = 0; i < 5; ++i) CHECK(sceMsgDialogUpdateStatus_nid_postfix() == kStatusRunning);
    CHECK(sceMsgDialogClose_nid_postfix() == 0);
    CHECK(sceMsgDialogUpdateStatus_nid_postfix() == kStatusFinished);
    REQUIRE(sceMsgDialogGetResult_nid_postfix(&r) == 0);
    CHECK(r.result == kResultOk && r.buttonId == 0);
    CHECK(sceMsgDialogGetResult_nid_postfix(nullptr) == kErrArgNull);
    CHECK(sceMsgDialogTerminate_nid_postfix() == 0);
}

TEST(msgdialog_native_alert_buttons_and_results) {
    auto host = dialogtest::Install(true);
    EnsureSystem();
    REQUIRE(sceMsgDialogInitialize_nid_postfix() == 0);
    MsgResult r = RunUser(host.get(), 1, 1);  // Yes/No, user presses No
    REQUIRE(host->requests.size() == 1);
    const auto& yesno = host->requests[0];
    CHECK(yesno.title == "Overwrite the saved data?");
    CHECK(yesno.buttons.size() == 2 && yesno.buttons[0] == "Yes" && yesno.buttons[1] == "No");
    CHECK(yesno.defaultButton == 0 && yesno.cancelButton == 1);
    CHECK(r.result == kResultOk && r.buttonId == 2);
    r = RunUser(host.get(), 3, 1);  // OK/Cancel, Cancel
    CHECK(r.result == kResultUserCanceled && r.buttonId == 0);
    r = RunUser(host.get(), 3, 0);
    CHECK(r.result == kResultOk && r.buttonId == 1);
    ButtonsParam two{"Retry", "Quit", {}};
    r = RunUser(host.get(), 9, 1, &two);
    CHECK(host->requests.back().buttons[0] == "Retry" && host->requests.back().buttons[1] == "Quit");
    CHECK(r.result == kResultOk && r.buttonId == 2);
    r = RunUser(host.get(), 0, -1);  // OK dialog closed by the user without a button
    CHECK(r.result == kResultUserCanceled && r.buttonId == 0);
    // Native: no button press -> stays RUNNING however often it is polled.
    Param p;
    InitParam(&p);
    UserMessageParam user{};
    user.msg = "Press OK";
    p.mode = 1;
    p.user = &user;
    REQUIRE(sceMsgDialogOpen_nid_postfix(&p) == 0);
    for (int i = 0; i < 5; ++i) CHECK(sceMsgDialogUpdateStatus_nid_postfix() == kStatusRunning);
    CHECK(sceMsgDialogClose_nid_postfix() == 0);  // the title closes it: the alert is dismissed
    CHECK(host->dismissed == 1 && host->OpenAlerts() == 0);
    REQUIRE(sceMsgDialogGetResult_nid_postfix(&r) == 0);
    CHECK(r.result == kResultOk && r.buttonId == 0);
    CHECK(sceMsgDialogTerminate_nid_postfix() == 0);
}

TEST(msgdialog_progress_bar_and_system_message) {
    auto host = dialogtest::Install(true);
    EnsureSystem();
    REQUIRE(sceMsgDialogInitialize_nid_postfix() == 0);
    Param p;
    InitParam(&p);
    ProgressBarParam bar{};
    bar.barType = 1;  // PERCENTAGE_CANCEL
    bar.msg = "Loading";
    p.mode = 2;
    p.bar = &bar;
    REQUIRE(sceMsgDialogOpen_nid_postfix(&p) == 0);
    CHECK(host->requests.back().progress && host->requests.back().buttons.size() == 1);
    CHECK(sceMsgDialogProgressBarSetValue_nid_postfix(0, 40) == 0);
    CHECK(host->Progress() == 40);
    CHECK(sceMsgDialogProgressBarInc_nid_postfix(0, 30) == 0);
    CHECK(host->Progress() == 70);
    CHECK(sceMsgDialogProgressBarInc_nid_postfix(0, 90) == 0);
    CHECK(host->Progress() == 100);
    CHECK(sceMsgDialogProgressBarSetMsg_nid_postfix(0, "Almost") == 0);
    CHECK(host->Message() == "Almost");
    CHECK(sceMsgDialogProgressBarSetValue_nid_postfix(1, 5) == kErrParamInvalid);
    CHECK(sceMsgDialogProgressBarSetMsg_nid_postfix(0, nullptr) == kErrArgNull);
    host->Press(0);  // Cancel
    CHECK(sceMsgDialogUpdateStatus_nid_postfix() == kStatusFinished);
    MsgResult r{};
    REQUIRE(sceMsgDialogGetResult_nid_postfix(&r) == 0);
    CHECK(r.mode == 2 && r.result == kResultUserCanceled);
    CHECK(sceMsgDialogProgressBarSetValue_nid_postfix(0, 5) == kErrNotRunning);

    SystemMessageParam sys{};
    sys.type = 4;  // CAMERA_NOT_CONNECTED
    InitParam(&p);
    p.mode = 3;
    p.sys = &sys;
    REQUIRE(sceMsgDialogOpen_nid_postfix(&p) == 0);
    CHECK(host->requests.back().title.find("camera") != std::string::npos);
    host->Press(0);
    CHECK(sceMsgDialogUpdateStatus_nid_postfix() == kStatusFinished);
    REQUIRE(sceMsgDialogGetResult_nid_postfix(&r) == 0);
    CHECK(r.mode == 3 && r.result == kResultOk && r.buttonId == 1);
    sys.type = 3;  // not a system message type
    InitParam(&p);
    p.mode = 3;
    p.sys = &sys;
    CHECK(sceMsgDialogOpen_nid_postfix(&p) == kErrParamInvalid);
    CHECK(sceMsgDialogTerminate_nid_postfix() == 0);
}

TEST(msgdialog_busy_while_another_dialog_in_use) {
    dialogtest::Install(false);
    EnsureSystem();
    REQUIRE(TryAcquireUse("other"));
    CHECK(sceMsgDialogInitialize_nid_postfix() == kErrBusy);
    ReleaseUse("other");
    CHECK(sceMsgDialogInitialize_nid_postfix() == 0);
    CHECK(sceMsgDialogTerminate_nid_postfix() == 0);
}
