// libSceErrorDialog: state machine, native alert, headless path.
#include <cstdint>

#include "minitest.hpp"
#include "fake_alert_host.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

extern "C" {
int sceErrorDialogInitialize_nid_postfix(void);
int sceErrorDialogOpen_nid_postfix(const void* param);
int sceErrorDialogUpdateStatus_nid_postfix(void);
int sceErrorDialogGetStatus_nid_postfix(void);
int sceErrorDialogClose_nid_postfix(void);
int sceErrorDialogTerminate_nid_postfix(void);
}

namespace {
struct Param { std::int32_t size; std::int32_t errorCode; std::int32_t userId; std::int32_t reserved; };
constexpr int kNotInit = static_cast<int>(0x80ED0001u);
constexpr int kAlready = static_cast<int>(0x80ED0002u);
constexpr int kParam = static_cast<int>(0x80ED0003u);
constexpr int kState = static_cast<int>(0x80ED0005u);
}  // namespace

TEST(errordialog_lifecycle_headless) {
    dialogtest::Install(false);
    Param p{16, static_cast<std::int32_t>(0x80550006u), 1, 0};
    CHECK(sceErrorDialogOpen_nid_postfix(&p) == kNotInit);
    CHECK(sceErrorDialogTerminate_nid_postfix() == kNotInit);
    CHECK(sceErrorDialogInitialize_nid_postfix() == 0);
    CHECK(sceErrorDialogInitialize_nid_postfix() == kAlready);
    CHECK(sceErrorDialogClose_nid_postfix() == kState);
    CHECK(sceErrorDialogOpen_nid_postfix(nullptr) == kParam);
    Param bad{12, 0, 1, 0};
    CHECK(sceErrorDialogOpen_nid_postfix(&bad) == kParam);
    CHECK(sceErrorDialogOpen_nid_postfix(&p) == 0);
    CHECK(sceErrorDialogOpen_nid_postfix(&p) == kState);
    CHECK(sceErrorDialogUpdateStatus_nid_postfix() == rt::cdlg::kStatusRunning);
    CHECK(sceErrorDialogUpdateStatus_nid_postfix() == rt::cdlg::kStatusFinished);
    CHECK(sceErrorDialogOpen_nid_postfix(&p) == 0);  // reopen from FINISHED
    CHECK(sceErrorDialogClose_nid_postfix() == 0);
    CHECK(sceErrorDialogGetStatus_nid_postfix() == rt::cdlg::kStatusFinished);
    CHECK(sceErrorDialogTerminate_nid_postfix() == 0);
    CHECK(sceErrorDialogGetStatus_nid_postfix() == rt::cdlg::kStatusNone);
}

TEST(errordialog_native_alert) {
    auto host = dialogtest::Install(true);
    REQUIRE(sceErrorDialogInitialize_nid_postfix() == 0);
    Param p{16, static_cast<std::int32_t>(0x80550006u), 1, 0};
    REQUIRE(sceErrorDialogOpen_nid_postfix(&p) == 0);
    REQUIRE(host->requests.size() == 1);
    CHECK(host->requests[0].message == "Error code: 0x80550006");
    CHECK(host->requests[0].style == rt::display::AlertRequest::Style::Critical);
    for (int i = 0; i < 4; ++i) CHECK(sceErrorDialogUpdateStatus_nid_postfix() == rt::cdlg::kStatusRunning);
    host->Press(0);
    CHECK(sceErrorDialogUpdateStatus_nid_postfix() == rt::cdlg::kStatusFinished);
    REQUIRE(sceErrorDialogOpen_nid_postfix(&p) == 0);
    CHECK(sceErrorDialogTerminate_nid_postfix() == 0);  // terminating with the alert up dismisses it
    CHECK(host->OpenAlerts() == 0 && host->dismissed == 1);
}
