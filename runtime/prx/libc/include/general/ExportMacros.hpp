// Ported from AnyPS5 core/libs/prx/libc/include/general/ExportMacros.hpp (GPL-2.0, commit 5507642).
// APS5_EXPORT(nid, func) publishes func under "<nid>_nid_no_patch_cut" exactly as AnyPS5 does, so the
// NID tables and the thunk generator see the same names. Mach-O prefixes C symbols with '_', which the
// AnyPS5 macro did not account for (it only had ELF and PE paths); __USER_LABEL_PREFIX__ fixes both.
#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_EXPORTMACROS_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_EXPORTMACROS_HPP

#define APS5_EXPORT_STR2(x) #x
#define APS5_EXPORT_STR(x) APS5_EXPORT_STR2(x)
#if defined(__APPLE__)
#define APS5_EXPORT_PREFIX "_"
#else
#define APS5_EXPORT_PREFIX ""
#endif

// APS5_EXPORT only works when funcName is defined in the same translation unit: `.set` cannot alias an
// undefined symbol (GNU as/ELF silently drops the alias, the Mach-O assembler records it at a section offset of
// the aliasing object, i.e. a wrong address). Verified on the prx test binaries before APS5_EXPORT_EXTERN existed:
// all 98 libkernel/TitleExports.cpp aliases were absent from the ELF and mis-addressed in the Mach-O.
#define APS5_EXPORT(exportName, funcName)                                           \
    __asm__(".globl \"" APS5_EXPORT_PREFIX exportName "_nid_no_patch_cut\"\n\t"      \
            ".set \"" APS5_EXPORT_PREFIX exportName "_nid_no_patch_cut\", " APS5_EXPORT_PREFIX #funcName)

// APS5_EXPORT_EXTERN(nid, func) publishes a function defined in another translation unit under
// "<nid>_nid_no_patch_cut" as a one-instruction tail jump to it: every argument register, the stack and the
// return address pass through untouched, so the stub is signature-agnostic (same contract as the alias).
#if defined(__aarch64__)
#define APS5_EXPORT_TAILJUMP "b "
#define APS5_EXPORT_TAILJUMP_SUFFIX ""
#elif defined(__x86_64__)
#define APS5_EXPORT_TAILJUMP "jmp "
#if defined(__APPLE__)
#define APS5_EXPORT_TAILJUMP_SUFFIX ""
#else
#define APS5_EXPORT_TAILJUMP_SUFFIX "@PLT"
#endif
#else
#error "APS5_EXPORT_EXTERN: unsupported host architecture"
#endif
#if defined(__APPLE__)
#define APS5_EXPORT_TEXT_BEGIN ".text\n\t"
#define APS5_EXPORT_TEXT_END ""
#define APS5_EXPORT_FUNC_TYPE(name)
#else
#define APS5_EXPORT_TEXT_BEGIN ".pushsection .text\n\t"
#define APS5_EXPORT_TEXT_END "\n\t.popsection"
#define APS5_EXPORT_FUNC_TYPE(name) ".type \"" name "\", @function\n\t"
#endif
#define APS5_EXPORT_EXTERN(exportName, funcName)                                                        \
    __asm__(APS5_EXPORT_TEXT_BEGIN                                                                      \
            ".globl \"" APS5_EXPORT_PREFIX exportName "_nid_no_patch_cut\"\n\t"                          \
            APS5_EXPORT_FUNC_TYPE(APS5_EXPORT_PREFIX exportName "_nid_no_patch_cut")                     \
            ".p2align 4\n"                                                                             \
            "\"" APS5_EXPORT_PREFIX exportName "_nid_no_patch_cut\":\n\t"                                \
            APS5_EXPORT_TAILJUMP APS5_EXPORT_PREFIX #funcName APS5_EXPORT_TAILJUMP_SUFFIX                \
            APS5_EXPORT_TEXT_END)

#endif
