/*
 * recomp_launch.hpp - launcher bootstrap for recompiled guest modules.
 *
 * recomp_launch_install_runtime_hooks() is the one call a launcher makes before the first guest
 * thread runs: it installs the AOT guest bridge in runtime/prx (rt::guest::SetBridge) and points
 * recomp_exception_hook at libkernel's guest exception delivery,
 *     recomp_exception_hook = rt::kernel::exceptions::Hook();
 * so precise x86 exceptions from recompiled code (#DE #UD #GP incl. `int n`, #BP #OF #XM ...) reach
 * the PS5 guest signal handlers (sceKernelInstallExceptionHandler) or the PS5 default action
 * instead of recomp_rt's no-hook path. The final executable links runtime/prx's libkernel
 * (GuestExceptions.cpp) and support.cpp; this target does not compile them itself.
 */
#ifndef RECOMP_LAUNCH_HPP
#define RECOMP_LAUNCH_HPP

extern "C" void recomp_launch_install_runtime_hooks();

#endif
