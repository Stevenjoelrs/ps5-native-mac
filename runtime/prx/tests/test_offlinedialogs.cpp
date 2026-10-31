// libSceWebBrowserDialog and libScePlayerInvitationDialog: offline results through the common-dialog lifecycle.
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "fake_alert_host.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

extern "C" {
int sceWebBrowserDialogInitialize_nid_postfix(void);
int sceWebBrowserDialogOpen_nid_postfix(const void* param);
int sceWebBrowserDialogOpenForPredeterminedContent_nid_postfix(const void* param);
int sceWebBrowserDialogUpdateStatus_nid_postfix(void);
int sceWebBrowserDialogGetResult_nid_postfix(void* result);
int sceWebBrowserDialogClose_nid_postfix(void);
int sceWebBrowserDialogTerminate_nid_postfix(void);
int sceWebBrowserDialogResetCookie_nid_postfix(const void* param);
int scePlayerInvitationDialogInitialize_nid_postfix(void);
int scePlayerInvitationDialogOpen_nid_postfix(const void* param);
int scePlayerInvitationDialogUpdateStatus_nid_postfix(void);
int scePlayerInvitationDialogClose_nid_postfix(void);
int scePlayerInvitationDialogTerminate_nid_postfix(void);
bool CommonDialogIsUsed_nid_postfix();
}

namespace {
using namespace rt::cdlg;
struct OpenParam { BaseParam base; std::uint64_t size; std::int32_t mode; std::int32_t userId; const char* url; std::uint8_t rest[64]; };
}  // namespace

TEST(webbrowserdialog_offline_result) {
    auto host = dialogtest::Install(true);
    (void)SystemInitialize();
    OpenParam p{};
    InitBaseParam(&p.base);
    p.size = sizeof(p);
    p.url = "https://example.com/";
    CHECK(sceWebBrowserDialogOpen_nid_postfix(&p) == kErrNotInitialized);
    CHECK(sceWebBrowserDialogResetCookie_nid_postfix(&p) == kErrNotInitialized);
    REQUIRE(sceWebBrowserDialogInitialize_nid_postfix() == 0);
    CHECK(CommonDialogIsUsed_nid_postfix());
    CHECK(sceWebBrowserDialogInitialize_nid_postfix() == kErrAlreadyInitialized);
    CHECK(sceWebBrowserDialogResetCookie_nid_postfix(&p) == 0);
    CHECK(sceWebBrowserDialogResetCookie_nid_postfix(nullptr) == kErrArgNull);
    CHECK(sceWebBrowserDialogOpen_nid_postfix(nullptr) == kErrArgNull);
    OpenParam copy = p;
    CHECK(sceWebBrowserDialogOpen_nid_postfix(&copy) == kErrParamInvalid);
    std::int32_t result[9] = {-1};
    CHECK(sceWebBrowserDialogGetResult_nid_postfix(result) == kErrNotFinished);
    REQUIRE(sceWebBrowserDialogOpen_nid_postfix(&p) == 0);
    CHECK(sceWebBrowserDialogOpen_nid_postfix(&p) == kErrInvalidState);
    CHECK(host->requests.back().title == "Cannot display the page.");
    CHECK(sceWebBrowserDialogUpdateStatus_nid_postfix() == kStatusRunning);
    host->Press(0);
    CHECK(sceWebBrowserDialogUpdateStatus_nid_postfix() == kStatusFinished);
    REQUIRE(sceWebBrowserDialogGetResult_nid_postfix(result) == 0);
    CHECK(result[0] == kResultUserCanceled);
    REQUIRE(sceWebBrowserDialogOpenForPredeterminedContent_nid_postfix(&p) == 0);
    CHECK(sceWebBrowserDialogClose_nid_postfix() == 0);
    CHECK(sceWebBrowserDialogClose_nid_postfix() == kErrNotRunning);
    REQUIRE(sceWebBrowserDialogGetResult_nid_postfix(result) == 0);
    CHECK(result[0] == kResultOk);
    CHECK(sceWebBrowserDialogTerminate_nid_postfix() == 0);
    CHECK(!CommonDialogIsUsed_nid_postfix());
    CHECK(sceWebBrowserDialogTerminate_nid_postfix() == kErrNotInitialized);
}

TEST(playerinvitationdialog_offline_headless) {
    dialogtest::Install(false);
    (void)SystemInitialize();
    OpenParam p{};
    InitBaseParam(&p.base);
    CHECK(scePlayerInvitationDialogOpen_nid_postfix(&p) == kErrNotInitialized);
    REQUIRE(scePlayerInvitationDialogInitialize_nid_postfix() == 0);
    CHECK(sceWebBrowserDialogInitialize_nid_postfix() == kErrBusy);  // one common dialog library at a time
    CHECK(scePlayerInvitationDialogClose_nid_postfix() == kErrNotRunning);
    REQUIRE(scePlayerInvitationDialogOpen_nid_postfix(&p) == 0);
    CHECK(scePlayerInvitationDialogUpdateStatus_nid_postfix() == kStatusRunning);
    CHECK(scePlayerInvitationDialogUpdateStatus_nid_postfix() == kStatusFinished);
    CHECK(scePlayerInvitationDialogTerminate_nid_postfix() == 0);
    CHECK(scePlayerInvitationDialogUpdateStatus_nid_postfix() == kStatusNone);
}
