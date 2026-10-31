#include "minitest.hpp"

#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

extern "C" int CommonDialogInitialize_nid_postfix();
extern "C" bool CommonDialogIsUsed_nid_postfix();

TEST(common_dialog_system_initialize_and_use_flag) {
    // Other dialog tests may already have initialized the system (one process): the first call is OK or
    // ALREADY_SYSTEM_INITIALIZED, every later call ALREADY_SYSTEM_INITIALIZED (shadPS4 commondialog.cpp).
    const int first = CommonDialogInitialize_nid_postfix();
    CHECK(first == 0 || first == rt::cdlg::kErrAlreadySystemInitialized);
    CHECK(CommonDialogInitialize_nid_postfix() == rt::cdlg::kErrAlreadySystemInitialized);
    CHECK(rt::cdlg::SystemInitialized());
    CHECK(!CommonDialogIsUsed_nid_postfix());
    CHECK(rt::cdlg::TryAcquireUse("a"));
    CHECK(CommonDialogIsUsed_nid_postfix());
    CHECK(!rt::cdlg::TryAcquireUse("b"));
    rt::cdlg::ReleaseUse("a");
    CHECK(!CommonDialogIsUsed_nid_postfix());
}

TEST(common_dialog_base_param_magic) {
    rt::cdlg::BaseParam param;
    rt::cdlg::InitBaseParam(&param);
    CHECK(param.size == 0x30);
    CHECK(rt::cdlg::CheckBaseParam(&param) == 0);
    CHECK(rt::cdlg::CheckBaseParam(nullptr) == rt::cdlg::kErrArgNull);
    rt::cdlg::BaseParam copy = param;  // the magic binds the param to its address
    CHECK(rt::cdlg::CheckBaseParam(&copy) == rt::cdlg::kErrParamInvalid);
    param.size = 0x28;
    CHECK(rt::cdlg::CheckBaseParam(&param) == rt::cdlg::kErrParamInvalid);
}

TEST(common_dialog_guest_text_cut_on_code_point) {
    CHECK(rt::cdlg::GuestText("hello", 16) == "hello");
    CHECK(rt::cdlg::GuestText("hello", 3) == "hel");
    // "a" + U+00E9 (2 bytes) + "b": a 2-byte limit must not split the sequence.
    CHECK(rt::cdlg::GuestText("a\xC3\xA9" "b", 2) == "a");
    CHECK(rt::cdlg::GuestText("a\xC3\xA9" "b", 3) == "a\xC3\xA9");
    CHECK(rt::cdlg::GuestText(nullptr, 8).empty());
}
