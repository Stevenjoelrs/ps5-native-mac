// libSceNpCommerce on a signed-out console: the store dialog shows the "not signed in" notice and finishes as
// user-cancelled; common-dialog lifecycle and error codes; PS Store icon state.
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "fake_alert_host.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

namespace {
using namespace rt::cdlg;

struct Param {
    BaseParam base;
    std::int32_t size, user_id, mode;
    std::uint32_t service_label;
    const char* const* targets;
    std::uint32_t num_targets, padding;
    std::uint64_t features;
    void* user_data;
    std::uint8_t reserved[32];
};
struct CommerceResult { std::int32_t result; bool authorized; void* user_data; std::uint8_t reserved[32]; };
static_assert(sizeof(Param) == 128 && sizeof(CommerceResult) == 48);

// sceNpCommerceDialogParamInitialize (SDK inline): zero, base param, size.
void InitParam(Param* p) {
    std::memset(p, 0, sizeof(*p));
    InitBaseParam(&p->base);
    p->size = sizeof(Param);
}
}  // namespace

extern "C" {
int sceNpCommerceDialogInitialize();
int sceNpCommerceDialogTerminate();
int sceNpCommerceDialogOpen(const Param*);
int sceNpCommerceDialogUpdateStatus();
int sceNpCommerceDialogGetResult(CommerceResult*);
int sceNpCommerceShowPsStoreIcon(int);
int sceNpCommerceHidePsStoreIcon();
bool NpCommerceStoreIconState_nid_no_patch(int*);
void NpCommerceResetForTests_nid_no_patch();
bool CommonDialogIsUsed_nid_postfix();
}

TEST(npcommerce_dialog_signed_out_headless) {
    dialogtest::Install(false);
    (void)SystemInitialize();
    NpCommerceResetForTests_nid_no_patch();
    Param p;
    InitParam(&p);
    p.user_id = 0x10000000;
    p.mode = 1;
    int marker = 0;
    p.user_data = &marker;
    CommerceResult r{};
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusNone);
    CHECK(sceNpCommerceDialogOpen(&p) == kErrNotInitialized);
    CHECK(sceNpCommerceDialogGetResult(&r) == kErrNotInitialized);
    CHECK(sceNpCommerceDialogTerminate() == kErrNotInitialized);
    CHECK(sceNpCommerceDialogInitialize() == 0);
    CHECK(CommonDialogIsUsed_nid_postfix());
    CHECK(sceNpCommerceDialogInitialize() == kErrAlreadyInitialized);
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusInitialized);
    CHECK(sceNpCommerceDialogGetResult(&r) == kErrNotFinished);
    CHECK(sceNpCommerceDialogOpen(nullptr) == kErrArgNull);

    CHECK(sceNpCommerceDialogOpen(&p) == 0);
    CHECK(sceNpCommerceDialogOpen(&p) == kErrInvalidState);   // running
    CHECK(sceNpCommerceDialogGetResult(&r) == kErrNotFinished);
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusRunning);
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusFinished);
    CHECK(sceNpCommerceDialogGetResult(nullptr) == kErrArgNull);
    std::memset(&r, 0xcc, sizeof(r));
    CHECK(sceNpCommerceDialogGetResult(&r) == 0);
    CHECK(r.result == kResultUserCanceled && !r.authorized && r.user_data == &marker && r.reserved[31] == 0);

    // Bad params finish the dialog with PARAM_INVALID as its result.
    Param bad = p;   // copied: the base-param magic no longer matches the address
    CHECK(sceNpCommerceDialogOpen(&bad) == kErrParamInvalid);
    CHECK(sceNpCommerceDialogGetResult(&r) == 0 && r.result == kErrParamInvalid && r.user_data == &marker);
    p.mode = 6;
    CHECK(sceNpCommerceDialogOpen(&p) == kErrParamInvalid);
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusFinished);
    p.mode = 5;
    p.size = 64;
    CHECK(sceNpCommerceDialogOpen(&p) == kErrParamInvalid);
    CHECK(sceNpCommerceDialogGetResult(&r) == 0 && r.result == kErrParamInvalid && r.user_data == nullptr);
    p.size = sizeof(Param);
    p.reserved[5] = 1;
    CHECK(sceNpCommerceDialogOpen(&p) == kErrParamInvalid);
    p.reserved[5] = 0;

    // Terminate while running backs out of the notice and releases the common-dialog use.
    CHECK(sceNpCommerceDialogOpen(&p) == 0);
    CHECK(sceNpCommerceDialogTerminate() == 0);
    CHECK(!CommonDialogIsUsed_nid_postfix());
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusNone);
}

TEST(npcommerce_dialog_native_notice_and_busy) {
    auto host = dialogtest::Install(true);
    (void)SystemInitialize();
    NpCommerceResetForTests_nid_no_patch();
    REQUIRE(TryAcquireUse("test-other-dialog"));
    CHECK(sceNpCommerceDialogInitialize() == kErrBusy);   // another common dialog holds the use
    ReleaseUse("test-other-dialog");
    REQUIRE(sceNpCommerceDialogInitialize() == 0);
    Param p;
    InitParam(&p);
    p.mode = 0;
    REQUIRE(sceNpCommerceDialogOpen(&p) == 0);
    REQUIRE(host->requests.size() == 1);
    CHECK(host->requests[0].buttons.size() == 1 && host->requests[0].buttons[0] == "OK");
    CHECK(host->requests[0].title == "PlayStation Store is not available.");
    for (int i = 0; i < 3; ++i) CHECK(sceNpCommerceDialogUpdateStatus() == kStatusRunning);   // waits for the user
    host->Press(0);
    CHECK(sceNpCommerceDialogUpdateStatus() == kStatusFinished);
    CommerceResult r{};
    CHECK(sceNpCommerceDialogGetResult(&r) == 0 && r.result == kResultUserCanceled && !r.authorized);
    CHECK(sceNpCommerceDialogTerminate() == 0);
    CHECK(!CommonDialogIsUsed_nid_postfix());
}

TEST(npcommerce_store_icon_state) {
    NpCommerceResetForTests_nid_no_patch();
    int pos = -1;
    CHECK(!NpCommerceStoreIconState_nid_no_patch(&pos) && pos == 0);
    CHECK(sceNpCommerceShowPsStoreIcon(2) == 0);
    CHECK(NpCommerceStoreIconState_nid_no_patch(&pos) && pos == 2);
    CHECK(sceNpCommerceShowPsStoreIcon(7) == 0);   // outside LEFT..RIGHT -> CENTER (shadPS4)
    CHECK(NpCommerceStoreIconState_nid_no_patch(&pos) && pos == 0);
    CHECK(sceNpCommerceHidePsStoreIcon() == 0);
    CHECK(!NpCommerceStoreIconState_nid_no_patch(nullptr));
}
