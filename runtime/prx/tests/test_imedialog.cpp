// libSceImeDialog: deterministic headless lifecycle and native text-entry handoff.
#include <cstdint>
#include <cstring>
#include <thread>

#include "minitest.hpp"
#include "fake_alert_host.hpp"
#include "nid_pointer.hpp"
#include "prx/libSceImeDialog/include/ImeDialogTypes.hpp"
#include "prx/libSceImeDialog/include/ImeText.hpp"

extern "C" {
int sceImeDialogGetPanelSize_nid_postfix(const void* param, std::uint32_t* width, std::uint32_t* height);
int sceImeDialogGetPanelSizeExtended_nid_postfix(const void* param, const void* extended, std::uint32_t* width,
                                                  std::uint32_t* height);
int sceImeDialogInit_nid_postfix(const void* param, const void* extended);
int sceImeDialogGetStatus_nid_postfix(void);
int sceImeDialogGetResult_nid_postfix(void* result);
int sceImeDialogTerm_nid_postfix(void);
int sceImeDialogAbort_nid_postfix(void);
int sceImeDialogGetPanelPositionAndForm_nid_postfix(void* form);
}

NID_POINTER(g_nidInit, "NUeBrN7hzf0");
NID_POINTER(g_nidStatus, "IADmD4tScBY");
NID_POINTER(g_nidResult, "x01jxu+vxlc");
NID_POINTER(g_nidTerm, "gyTyVn+bXMw");
NID_POINTER(g_nidAbort, "oBmw4xrmfKs");
NID_POINTER(g_nidPanelSize, "wqsJvRXwl58");
NID_POINTER(g_nidPanelSizeExtended, "CRD+jSErEJQ");
NID_POINTER(g_nidPanelPosition, "8jqzzPioYl8");

namespace {

using ImeDialog::ExtendedParam;
using ImeDialog::Param;
using ImeDialog::PositionAndForm;
using ImeDialog::Result;

constexpr int kErrInvalidAddress = static_cast<int>(0x80BC0031u);
constexpr int kErrInvalidReserved = static_cast<int>(0x80BC0032u);
constexpr int kErrNotFinished = static_cast<int>(0x80BC0106u);
constexpr int kErrNotRunning = static_cast<int>(0x80BC0105u);
constexpr int kErrNotInUse = static_cast<int>(0x80BC0107u);
constexpr int kErrBusy = static_cast<int>(0x80BC0001u);

Param MakeParam(char16_t* text, std::uint32_t capacity, const char16_t* title = nullptr,
                const char16_t* placeholder = nullptr) {
    Param param{};
    param.userId = 0;
    param.maxTextLength = capacity;
    param.inputTextBuffer = text;
    param.title = title;
    param.placeholder = placeholder;
    param.posx = 10.0f;
    param.posy = 20.0f;
    return param;
}

}  // namespace

TEST(imedialog_headless_lifecycle_and_panel_form) {
    dialogtest::Install(false);
    char16_t text[32] = u"draft";
    Param param = MakeParam(text, 31, u"Enter name", u"Name");

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    using PanelSize = int (*)(const void*, std::uint32_t*, std::uint32_t*);
    using Init = int (*)(const void*, const void*);
    using Status = int (*)();
    using PanelPosition = int (*)(void*);
    using GetResult = int (*)(void*);
    using Term = int (*)();
    CHECK(Fn<PanelSize>(g_nidPanelSize)(&param, &width, &height) == 0);
    CHECK(width == 793 && height == 528);
    REQUIRE(Fn<Init>(g_nidInit)(&param, nullptr) == 0);

    PositionAndForm form{};
    REQUIRE(Fn<PanelPosition>(g_nidPanelPosition)(&form) == 0);
    CHECK(form.type == 2 && form.posx == 10.0f && form.posy == 20.0f);
    CHECK(Fn<Status>(g_nidStatus)() == 1);
    CHECK(Fn<Status>(g_nidStatus)() == 2);

    Result result{};
    REQUIRE(Fn<GetResult>(g_nidResult)(&result) == 0);
    CHECK(result.endStatus == 0);
    CHECK(std::u16string(text) == u"draft");
    CHECK(Fn<Term>(g_nidTerm)() == 0);
}

TEST(imedialog_registered_extended_panel_export) {
    dialogtest::Install(false);
    char16_t text[8] = u"x";
    Param param = MakeParam(text, 7);
    param.option = 0x00000010;  // SCE_IME_DIALOG_OPTION_EXT_KEYBOARD
    ExtendedParam extended{};
    extended.option = 0x00000400;  // SCE_IME_DIALOG_EXT_OPTION_HIDE_KEY_PANEL

    std::uint32_t width = 0;
    std::uint32_t height = 0;
    using PanelSizeExtended = int (*)(const void*, const void*, std::uint32_t*, std::uint32_t*);
    CHECK(Fn<PanelSizeExtended>(g_nidPanelSizeExtended)(&param, &extended, &width, &height) == 0);
    CHECK(width == 793 && height == 168);
}

TEST(imedialog_registered_abort_finishes_and_dismisses) {
    auto host = dialogtest::Install(true);
    char16_t text[32] = u"draft";
    Param param = MakeParam(text, 31);
    REQUIRE(sceImeDialogInit_nid_postfix(&param, nullptr) == 0);
    REQUIRE(host->textRequests.size() == 1);
    CHECK(sceImeDialogGetStatus_nid_postfix() == 1);

    using Abort = int (*)();
    CHECK(Fn<Abort>(g_nidAbort)() == 0);
    CHECK(host->dismissed == 1);
    CHECK(sceImeDialogGetStatus_nid_postfix() == 2);
    Result result{};
    REQUIRE(sceImeDialogGetResult_nid_postfix(&result) == 0);
    CHECK(result.endStatus == 2);  // SCE_IME_DIALOG_END_STATUS_ABORTED
    CHECK(sceImeDialogTerm_nid_postfix() == 0);
    CHECK(Fn<Abort>(g_nidAbort)() == kErrNotInUse);
}

TEST(imedialog_abort_during_host_registration_dismisses_late_panel) {
    auto host = dialogtest::Install(true);
    host->BlockNextTextInput();
    char16_t text[32] = u"draft";
    Param param = MakeParam(text, 31);
    int initResult = kErrBusy;
    std::thread initThread([&] { initResult = sceImeDialogInit_nid_postfix(&param, nullptr); });
    const bool entered = host->WaitForTextInputEntered();
    CHECK(entered);
    if (!entered) {
        host->ReleaseTextInput();
        initThread.join();
        return;
    }

    CHECK(sceImeDialogAbort_nid_postfix() == 0);
    CHECK(sceImeDialogGetStatus_nid_postfix() == 2);
    Result result{};
    CHECK(sceImeDialogGetResult_nid_postfix(&result) == 0);
    CHECK(result.endStatus == 2);  // SCE_IME_DIALOG_END_STATUS_ABORTED
    CHECK(sceImeDialogTerm_nid_postfix() == kErrNotFinished);
    CHECK(host->dismissed == 0);  // Init is still inside ShowTextInput.

    host->ReleaseTextInput();
    initThread.join();
    CHECK(initResult == 0);
    CHECK(host->dismissed == 1);
    CHECK(sceImeDialogTerm_nid_postfix() == 0);
}

TEST(imedialog_term_and_reinit_wait_for_async_abort_cleanup) {
    auto host = dialogtest::Install(true);
    char16_t text[32] = u"draft";
    Param param = MakeParam(text, 31);
    REQUIRE(sceImeDialogInit_nid_postfix(&param, nullptr) == 0);
    REQUIRE(host->textRequests.size() == 1);

    host->DeferNextTextInputDismiss();
    int abortResult = kErrBusy;
    std::thread abortThread([&] { abortResult = sceImeDialogAbort_nid_postfix(); });
    REQUIRE(host->WaitForTextInputDismissRequested());
    abortThread.join();
    CHECK(abortResult == 0);
    CHECK(host->dismissed == 0);  // dispatch returned, but the modal cleanup callback is still pending

    char16_t replacement[32] = u"replacement";
    Param replacementParam = MakeParam(replacement, 31);
    int termResult = kErrNotFinished;
    int initResult = kErrBusy;
    std::thread termThread([&] { termResult = sceImeDialogTerm_nid_postfix(); });
    std::thread initThread([&] { initResult = sceImeDialogInit_nid_postfix(&replacementParam, nullptr); });
    termThread.join();
    initThread.join();
    CHECK(termResult == kErrNotFinished);
    CHECK(initResult == kErrBusy);

    host->CompleteDeferredTextInputDismiss();
    CHECK(host->dismissed == 1);
    CHECK(sceImeDialogTerm_nid_postfix() == 0);
}

TEST(imedialog_lifecycle_and_error_paths) {
    dialogtest::Install(false);
    char16_t text[32] = u"draft";
    Param param = MakeParam(text, 31);
    Result result{};
    PositionAndForm form{};

    CHECK(sceImeDialogGetStatus_nid_postfix() == 0);
    CHECK(sceImeDialogGetResult_nid_postfix(&result) == kErrNotInUse);
    CHECK(sceImeDialogTerm_nid_postfix() == kErrNotInUse);
    CHECK(Fn<int (*)()>(g_nidAbort)() == kErrNotInUse);
    CHECK(sceImeDialogGetPanelSize_nid_postfix(nullptr, nullptr, nullptr) == kErrInvalidAddress);
    CHECK(sceImeDialogGetPanelSize_nid_postfix(&param, nullptr, nullptr) == kErrInvalidAddress);
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    CHECK(sceImeDialogGetPanelSize_nid_postfix(&param, &width, nullptr) == kErrInvalidAddress);
    ExtendedParam invalidExtended{};
    invalidExtended.reserved[0] = 1;
    CHECK(sceImeDialogGetPanelSizeExtended_nid_postfix(&param, &invalidExtended, &width, &height) ==
          static_cast<int>(0x80BC001Cu));
    CHECK(sceImeDialogInit_nid_postfix(nullptr, nullptr) == kErrInvalidAddress);
    CHECK(sceImeDialogGetPanelPositionAndForm_nid_postfix(&form) == kErrNotInUse);

    REQUIRE(sceImeDialogInit_nid_postfix(&param, nullptr) == 0);
    CHECK(sceImeDialogInit_nid_postfix(&param, nullptr) == kErrBusy);
    CHECK(sceImeDialogGetResult_nid_postfix(nullptr) == kErrInvalidAddress);
    CHECK(sceImeDialogGetResult_nid_postfix(&result) == kErrNotFinished);
    CHECK(sceImeDialogTerm_nid_postfix() == kErrNotFinished);
    CHECK(sceImeDialogGetStatus_nid_postfix() == 1);
    CHECK(sceImeDialogGetStatus_nid_postfix() == 2);
    result.reserved[0] = 1;
    CHECK(sceImeDialogGetResult_nid_postfix(&result) == kErrInvalidReserved);
    result = {};
    REQUIRE(sceImeDialogGetResult_nid_postfix(&result) == 0);
    CHECK(Fn<int (*)()>(g_nidAbort)() == kErrNotRunning);
    REQUIRE(sceImeDialogTerm_nid_postfix() == 0);
    CHECK(sceImeDialogGetResult_nid_postfix(&result) == kErrNotInUse);
}

TEST(imedialog_native_accept_updates_guest_buffer) {
    auto host = dialogtest::Install(true);
    char16_t text[32] = u"old";
    Param param = MakeParam(text, 31, u"Enter name", u"Name");
    REQUIRE(sceImeDialogInit_nid_postfix(&param, nullptr) == 0);
    REQUIRE(host->textRequests.size() == 1);
    CHECK(host->textRequests.back().title == "Enter name");
    CHECK(host->textRequests.back().placeholder == "Name");
    CHECK(host->textRequests.back().text == "old");
    CHECK(host->textRequests.back().maxLength == 31);
    CHECK(!host->textRequests.back().password && !host->textRequests.back().multiline);
    CHECK(sceImeDialogGetStatus_nid_postfix() == 1);

    REQUIRE(host->Type(true, "new \xF0\x9F\x99\x82"));
    CHECK(sceImeDialogGetStatus_nid_postfix() == 2);
    Result result{};
    REQUIRE(sceImeDialogGetResult_nid_postfix(&result) == 0);
    CHECK(result.endStatus == 0);
    CHECK(std::u16string(text) == u"new \U0001F642");
    CHECK(sceImeDialogTerm_nid_postfix() == 0);
}
