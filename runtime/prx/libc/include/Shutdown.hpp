// Copied from AnyPS5 core/libs/prx/libc/include/Shutdown.hpp (GPL-2.0, commit 5507642). Port changes: clang C-linkage warning suppressed for one declaration.
#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_SHUTDOWN_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_SHUTDOWN_HPP

#include <stop_token>

class ProcessShutdown final {};

extern "C" void LibcRegisterShutdown_nid_postfix(void (*callback)());
extern "C" void LibcRunShutdown_nid_postfix();
// Host-internal; C linkage only fixes the name (clang -Wreturn-type-c-linkage, as in General.hpp).
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#endif
extern "C" std::stop_token LibcShutdownToken_nid_postfix();
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
extern "C" void LibcRequestShutdown_nid_postfix();
extern "C" void LibcRequestExit_nid_postfix(int code);
extern "C" [[noreturn]] void LibcAwaitExit_nid_postfix();
extern "C" [[noreturn]] void LibcExit_nid_no_patch(int code);
// Native port (Exit.cpp): marks the exit as requested so LibcAwaitExit callers park (AnyPS5 shared the flag
// inside one Process.cpp).
extern "C" void LibcMarkExitRequested_nid_no_patch();
extern "C" [[noreturn]] void LibcTerminate_nid_no_patch(int code);

#endif
