// libSceSaveDataDialog: state machine, list / system message / progress modes, native and headless results.
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "fake_alert_host.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

extern "C" {
int sceSaveDataDialogInitialize_nid_postfix(void);
int sceSaveDataDialogOpen_nid_postfix(const void* param);
int sceSaveDataDialogUpdateStatus_nid_postfix(void);
int sceSaveDataDialogGetStatus_nid_postfix(void);
int sceSaveDataDialogGetResult_nid_postfix(void* result);
int sceSaveDataDialogClose_nid_postfix(const void* closeParam);
int sceSaveDataDialogTerminate_nid_postfix(void);
int sceSaveDataDialogProgressBarSetValue_nid_postfix(std::int32_t target, std::uint32_t rate);
int sceSaveDataDialogProgressBarInc_nid_postfix(std::int32_t target, std::uint32_t delta);
}

namespace {

using namespace rt::cdlg;

struct DirName { char data[32]; };
struct NewItem { const char* title; void* iconBuf; std::size_t iconSize; std::uint8_t reserved[32]; };
struct Items {
    std::int32_t userId; std::int32_t pad0; const void* titleId; const DirName* dirName; std::uint32_t dirNameNum; std::int32_t pad1;
    const NewItem* newItem; std::uint32_t focusPos; std::int32_t pad2; const DirName* focusPosDirName; std::uint32_t itemStyle; std::uint8_t reserved[32];
};
struct UserMessageParam { std::uint32_t buttonType; std::uint32_t msgType; const char* msg; std::uint8_t reserved[32]; };
struct SystemMessageParam { std::uint32_t msgType; std::int32_t pad; std::uint64_t value; std::uint8_t reserved[32]; };
struct ErrorCodeParam { std::uint32_t errorCode; std::uint8_t reserved[32]; };
struct ProgressBarParam { std::uint32_t barType; std::int32_t pad; const char* msg; std::uint32_t sysMsgType; std::uint8_t reserved[28]; };
struct Param {
    BaseParam base; std::int32_t size; std::uint32_t mode; std::uint32_t dispType; std::int32_t pad0;
    void* anim; Items* items; UserMessageParam* user; SystemMessageParam* sys; ErrorCodeParam* error; ProgressBarParam* bar;
    void* userData; void* option; void* wizard; std::uint8_t reserved[16];
};
static_assert(sizeof(Param) == 152);
struct SdResult { std::uint32_t mode; std::int32_t result; std::int32_t buttonId; std::int32_t pad0; DirName* dirName; void* param; void* userData; std::uint8_t reserved[32]; };

void InitParam(Param* p, std::uint32_t mode, std::uint32_t disp) {
    std::memset(p, 0, sizeof(*p));
    InitBaseParam(&p->base);
    p->size = sizeof(Param);
    p->mode = mode;
    p->dispType = disp;
}

// Opens, lets the dialog run one update, presses `press` (native) and returns the result.
SdResult Run(dialogtest::AlertHost* host, const Param& p, int press, DirName* dir = nullptr) {
    SdResult r{};
    r.dirName = dir;
    if (sceSaveDataDialogOpen_nid_postfix(&p) != 0) { r.result = -1; return r; }
    if (sceSaveDataDialogUpdateStatus_nid_postfix() != kStatusRunning) { r.result = -2; return r; }
    if (host != nullptr) host->Press(press);
    for (int i = 0; i < 4 && sceSaveDataDialogUpdateStatus_nid_postfix() == kStatusRunning; ++i) {}
    if (sceSaveDataDialogGetResult_nid_postfix(&r) != 0) r.result = -3;
    return r;
}

}  // namespace

TEST(savedatadialog_lifecycle_and_params) {
    dialogtest::Install(false);
    (void)SystemInitialize();
    Param p;
    InitParam(&p, 3, 1);
    CHECK(sceSaveDataDialogOpen_nid_postfix(&p) == kErrNotInitialized);
    REQUIRE(sceSaveDataDialogInitialize_nid_postfix() == 0);
    CHECK(sceSaveDataDialogInitialize_nid_postfix() == kErrAlreadyInitialized);
    CHECK(sceSaveDataDialogOpen_nid_postfix(nullptr) == kErrArgNull);
    CHECK(sceSaveDataDialogOpen_nid_postfix(&p) == kErrParamInvalid);  // system message without its param
    SystemMessageParam sys{};
    sys.msgType = 99;
    p.sys = &sys;
    CHECK(sceSaveDataDialogOpen_nid_postfix(&p) == kErrParamInvalid);
    sys.msgType = 2;
    p.dispType = 4;
    CHECK(sceSaveDataDialogOpen_nid_postfix(&p) == kErrParamInvalid);
    p.dispType = 1;
    p.size = 144;
    CHECK(sceSaveDataDialogOpen_nid_postfix(&p) == kErrParamInvalid);
    p.size = sizeof(Param);
    SdResult r{};
    CHECK(sceSaveDataDialogGetResult_nid_postfix(&r) == kErrNotFinished);
    CHECK(sceSaveDataDialogClose_nid_postfix(nullptr) == kErrNotRunning);
    // Headless CONFIRM: Yes (default) on the second update.
    int userData = 0;
    p.userData = &userData;
    r = Run(nullptr, p, 0);
    CHECK(r.mode == 3 && r.result == kResultOk && r.buttonId == 1 && r.userData == &userData);
    CHECK(sceSaveDataDialogTerminate_nid_postfix() == 0);
    CHECK(sceSaveDataDialogTerminate_nid_postfix() == kErrNotInitialized);
}

TEST(savedatadialog_native_list_mode) {
    auto host = dialogtest::Install(true);
    (void)SystemInitialize();
    REQUIRE(sceSaveDataDialogInitialize_nid_postfix() == 0);
    DirName dirs[3] = {};
    std::strcpy(dirs[0].data, "SAVE0000");
    std::strcpy(dirs[1].data, "SAVE0001");
    std::strcpy(dirs[2].data, "AUTOSAVE");
    NewItem fresh{};
    fresh.title = "New Saved Data";
    Items items{};
    items.dirName = dirs;
    items.dirNameNum = 3;
    items.newItem = &fresh;
    items.focusPos = 6;  // DIRNAME
    items.focusPosDirName = &dirs[1];
    Param p;
    InitParam(&p, 1, 1);  // LIST, SAVE
    p.items = &items;
    DirName out{};
    SdResult r = Run(host.get(), p, 3, &out);  // [New, SAVE0000, SAVE0001, AUTOSAVE, Cancel]: press AUTOSAVE
    const auto& req = host->requests.back();
    REQUIRE(req.buttons.size() == 5);
    CHECK(req.buttons[0] == "New Saved Data" && req.buttons[3] == "AUTOSAVE" && req.buttons[4] == "Cancel");
    CHECK(req.defaultButton == 2 && req.cancelButton == 4);  // focus on SAVE0001
    CHECK(r.result == kResultOk && std::strcmp(out.data, "AUTOSAVE") == 0);
    r = Run(host.get(), p, 0, &out);  // new item: empty directory name
    CHECK(r.result == kResultOk && out.data[0] == '\0');
    r = Run(host.get(), p, 4, &out);
    CHECK(r.result == kResultUserCanceled);
    // LOAD with no directories: "There is no saved data." whose OK cancels.
    items.dirNameNum = 0;
    InitParam(&p, 1, 2);
    p.items = &items;
    r = Run(host.get(), p, 0, &out);
    CHECK(host->requests.back().title == "There is no saved data.");
    CHECK(r.result == kResultUserCanceled);
    CHECK(sceSaveDataDialogTerminate_nid_postfix() == 0);
}

TEST(savedatadialog_messages_errors_progress) {
    auto host = dialogtest::Install(true);
    (void)SystemInitialize();
    REQUIRE(sceSaveDataDialogInitialize_nid_postfix() == 0);
    Param p;
    InitParam(&p, 3, 1);
    SystemMessageParam sys{};
    sys.msgType = 4;  // NOSPACE: 64 blocks = 2 MB; its OK reports USER_CANCELED (shadPS4 return_cancel)
    sys.value = 64;
    p.sys = &sys;
    SdResult r = Run(host.get(), p, 0);
    CHECK(host->requests.back().title.find("2.0 MB") != std::string::npos);
    CHECK(r.result == kResultUserCanceled && r.buttonId == 1);
    sys.msgType = 3;  // OVERWRITE: No
    r = Run(host.get(), p, 1);
    CHECK(r.result == kResultOk && r.buttonId == 2);

    UserMessageParam user{};
    user.buttonType = 3;
    user.msgType = 1;  // ERROR style
    user.msg = "Failed to save.";
    InitParam(&p, 2, 1);
    p.user = &user;
    r = Run(host.get(), p, 1);
    CHECK(host->requests.back().style == rt::display::AlertRequest::Style::Critical);
    CHECK(r.result == kResultUserCanceled && r.buttonId == 0);

    ErrorCodeParam code{};
    code.errorCode = 0x809F0008u;
    InitParam(&p, 4, 2);
    p.error = &code;
    r = Run(host.get(), p, 0);
    CHECK(host->requests.back().title.find("809F0008") != std::string::npos);
    CHECK(r.mode == 4 && r.result == kResultOk);

    ProgressBarParam bar{};
    bar.sysMsgType = 1;  // PROGRESS
    InitParam(&p, 5, 2);
    p.bar = &bar;
    REQUIRE(sceSaveDataDialogOpen_nid_postfix(&p) == 0);
    CHECK(host->requests.back().title == "Loading..." && host->requests.back().progress);
    CHECK(sceSaveDataDialogProgressBarSetValue_nid_postfix(0, 30) == 0);
    CHECK(sceSaveDataDialogProgressBarInc_nid_postfix(0, 20) == 0);
    CHECK(host->Progress() == 50);
    CHECK(sceSaveDataDialogProgressBarInc_nid_postfix(2, 20) == kErrParamInvalid);
    for (int i = 0; i < 4; ++i) CHECK(sceSaveDataDialogUpdateStatus_nid_postfix() == kStatusRunning);
    CHECK(sceSaveDataDialogClose_nid_postfix(nullptr) == 0);
    CHECK(sceSaveDataDialogGetStatus_nid_postfix() == kStatusFinished);
    REQUIRE(sceSaveDataDialogGetResult_nid_postfix(&r) == 0);
    CHECK(r.mode == 5 && r.result == kResultOk);
    CHECK(sceSaveDataDialogProgressBarInc_nid_postfix(0, 1) == kErrNotRunning);
    CHECK(sceSaveDataDialogTerminate_nid_postfix() == 0);
}
