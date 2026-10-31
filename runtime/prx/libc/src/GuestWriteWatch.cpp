// Guest write watching — the "write watch unavailable" configuration of AnyPS5
// core/libs/prx/libc/src/GuestWriteWatch.cpp (GPL-2.0, commit 5507642; the branches compiled without
// APS5_GUEST_WRITE_WATCH).
//
// AnyPS5's watch tracks host-visible writes to guest memory for the Vulkan backend (libSceAgcDriver); its
// macOS path write-protects pages and catches the faults. Whether the Metal backend needs page-level write
// tracking at all is a graphics-workstream decision (item PX-WWATCH, GX-SYNC), so this build reports the
// watch as unavailable and keeps the exact "unavailable" semantics:
//  * Available() is false, so no caller arms a watch; Register() — a caller ignoring Available() — aborts
//    loudly instead of AnyPS5's silent no-op (the fail-loudly rule).
//  * With no watch registered, Begin/EndHostWrite and ProtectionChanged have nothing to update, Covers and
//    the Collect calls report "not covered" (false), and Protection reports "no watched page" (-1) for the
//    whole range — the same answers AnyPS5 gives in this configuration.
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "prx/libc/include/General.hpp"

namespace GuestWriteWatch {

bool GuestWriteWatchAvailable_nid_postfix() { return false; }

void GuestWriteWatchRegister_nid_postfix(const void*, std::size_t) {
    NotImplemented_nid_no_patch("GuestWriteWatchRegister: guest write watching is not available on this build (PX-WWATCH)");
}

bool GuestWriteWatchUnregister_nid_postfix(const void*, std::size_t) { return false; }
bool GuestWriteWatchCovers_nid_postfix(std::uintptr_t, std::size_t) { return false; }
bool GuestWriteWatchCollect_nid_postfix(std::uintptr_t, std::size_t, void (*)(void*, std::uintptr_t, std::uintptr_t), void*) { return false; }
void GuestWriteWatchBeginHostWrite_nid_postfix(const void*, std::size_t) {}
void GuestWriteWatchEndHostWrite_nid_postfix(const void*, std::size_t) {}
void GuestWriteWatchProtectionChanged_nid_postfix(const void*, std::size_t, int) {}
int GuestWriteWatchProtection_nid_postfix(std::uintptr_t, std::uintptr_t limit, std::uintptr_t* runEnd) {
    *runEnd = limit;
    return -1;
}
bool GuestWriteWatchCollectArmed_nid_postfix(std::uintptr_t, std::size_t, void (*)(void*, std::uintptr_t, std::uintptr_t), void*) { return false; }
bool GuestWriteWatchCollectFresh_nid_postfix(std::uintptr_t, std::size_t, void (*)(void*, std::uintptr_t, std::uintptr_t), void*) { return false; }

}  // namespace GuestWriteWatch
