// libSceCommonDialog: process-level initialization and the exclusive-use flag of the common dialogs.
// sceCommonDialogInitialize succeeds once (ALREADY_SYSTEM_INITIALIZED afterwards, as shadPS4's
// commondialog.cpp and the SDK document); sceCommonDialogIsUsed reports whether a common dialog library is
// between its Initialize and Terminate (rt::cdlg::TryAcquireUse / ReleaseUse in include/CommonDialog.hpp).
#include "prx/libc/include/General.hpp"
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

extern "C" {

int APS5_VABI CommonDialogInitialize_nid_postfix() { return rt::cdlg::SystemInitialize(); }

bool APS5_VABI CommonDialogIsUsed_nid_postfix() { return rt::cdlg::InUse(); }

} // extern "C"

// NIDs are the values published by Kyty's libDialog registration for the CommonDialog module
// (sceCommonDialogInitialize / sceCommonDialogIsUsed; shadPS4 registers the same two NIDs).
APS5_EXPORT("uoUpLGNkygk", CommonDialogInitialize_nid_postfix);
APS5_EXPORT("BQ3tey0JmQM", CommonDialogIsUsed_nid_postfix);
