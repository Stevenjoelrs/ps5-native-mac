// Ported from AnyPS5 core/libs/prx/libc/include/general/VabiMacros.hpp (GPL-2.0, commit 5507642).
// Native macOS arm64 build: the libraries are ordinary AAPCS64 code. Guest (SysV x86-64) callers reach
// them only through generated bridge thunks (runtime/ABI_BRIDGE.md §3-4), so APS5_VABI is empty here.
#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_GENERALMACROS_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_GENERALMACROS_HPP

#if defined(_WIN32)
#error "The native Mac port does not build the Windows host path"
#endif
#define APS5_VABI

#endif
