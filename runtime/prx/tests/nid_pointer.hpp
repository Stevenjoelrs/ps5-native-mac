// Test helper: the address of a "<nid>_nid_no_patch_cut" export, the name the NID tables and the bridge bind.
#pragma once

#include "prx/libc/include/general/ExportMacros.hpp"

// NIDs contain '+' and '-' and may start with a digit, which compilers do not quote in call instructions, so each stub's address is taken
// from a pointer emitted in assembly (quoted symbol names are valid in data directives) and called through it.
#if defined(__APPLE__)
#define NID_RODATA ".section __DATA,__const\n\t"
#define NID_RODATA_END ""
#else
#define NID_RODATA ".pushsection .data.rel.ro\n\t"
#define NID_RODATA_END "\n\t.popsection"
#endif
#define NID_POINTER(var, nid)                                                                       \
    extern "C" void* const var;                                                                     \
    __asm__(NID_RODATA ".p2align 3\n\t.globl " APS5_EXPORT_PREFIX #var "\n" APS5_EXPORT_PREFIX #var   \
            ":\n\t.quad \"" APS5_EXPORT_PREFIX nid "_nid_no_patch_cut\"" NID_RODATA_END)
template <class F>
F Fn(void* const p) { return reinterpret_cast<F>(p); }
