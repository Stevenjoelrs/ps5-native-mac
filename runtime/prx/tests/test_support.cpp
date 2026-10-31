// prx support layer: loud unimplemented entry points, guest errno, export macro, guest-call bridge.
#include <csignal>
#include <cerrno>
#include <thread>
#include <type_traits>

#include "minitest.hpp"
#include "prx/libc/include/General.hpp"
#include "rt/guest_call.hpp"
#include "SceTypes.hpp"
#include "native_bridge.hpp"
#include "../bridge/include/rt/guest_context.h"

extern "C" int* __error_nid_postfix();

extern "C" int prx_test_exported_fn(int x) { return x + 1; }
APS5_EXPORT("TestNid0000", prx_test_exported_fn);
extern "C" int TestNid0000_nid_no_patch_cut(int);

TEST(support_not_implemented_aborts) {
    const int sig = minitest::ChildSignal([] { NotImplemented_nid_no_patch("abcdEFGHijk"); });
    CHECK(sig == SIGABRT);
}

TEST(support_guest_errno_is_separate_from_host_errno) {
    *__error_nid_postfix() = 35;
    errno = 0;
    CHECK(*__error_nid_postfix() == 35);
    int other = -1;
    std::thread([&] { other = *__error_nid_postfix(); }).join();
    CHECK(other == 0);  // thread-local
}

TEST(support_export_alias_resolves_to_function) {
    CHECK(TestNid0000_nid_no_patch_cut(41) == 42);
}

TEST(support_guest_call_without_bridge_aborts) {
    if (rt::guest::HaveBridge()) return;  // another test registered the native test bridge first
    const int sig = minitest::ChildSignal([] { rt::guest::Call("unit", 0x1000, {1, 2}); });
    CHECK(sig == SIGABRT);
}

TEST(support_scetypes_layout_matches_ps5) {
    // FreeBSD amd64 LP64 layouts that the ported code relies on; arm64 LP64 agrees except long double.
    static_assert(sizeof(long) == 8 && sizeof(void*) == 8 && sizeof(wchar_t) == 4, "LP64");
    static_assert(sizeof(KernelTimespec) == 16, "timespec");
    CHECK(static_cast<char>(0x80) < 0);  // signed char, as on PS5 and Apple arm64
}

TEST(support_guest_state_is_the_shared_definition) {
    // One guest-state type: the bridge's rt_guest_context and prx's rt::guest::State are both rt_guest_state.
    static_assert(std::is_same_v<rt::guest::State, rt_guest_state>);
    static_assert(std::is_same_v<rt::guest::State, rt_guest_context>);
    prxtest::EnsureNativeBridge();
    rt::guest::State* main_state = rt::guest::CurrentState("unit");
    CHECK(main_state != nullptr);
    CHECK(main_state->mxcsr == RT_GS_INIT_MXCSR && main_state->fcw == RT_GS_INIT_FCW);
    CHECK(rt_gs_get_rflags(main_state) == 0x202);
    main_state->rip = 0x123456;
    CHECK(rt::guest::CurrentGuestPc("unit") == 0x123456);
    main_state->rip = 0;
    // A host thread that never entered guest code has no guest state.
    rt::guest::State* other = main_state;
    std::thread([&] { other = rt::guest::CurrentState("unit"); }).join();
    CHECK(other == nullptr);
}
