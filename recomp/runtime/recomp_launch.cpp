// Launcher bootstrap (item RC-INT-HOOK): runtime/prx bridge + libkernel exception hook.
#include "recomp_launch.hpp"

#include <type_traits>

#include "prx/libkernel/System/include/GuestExceptions.hpp"
#include "recomp_guest_bridge.hpp"
#include "recomp_rt.h"

static_assert(std::is_same_v<RecompExceptionHook, rt::kernel::exceptions::RecompHook>,
              "libkernel's exception hook must have recomp_rt.h's RecompExceptionHook signature");

extern "C" void recomp_launch_install_runtime_hooks() {
    recomp::guest_bridge::Install();
    recomp_exception_hook = rt::kernel::exceptions::Hook();
}
