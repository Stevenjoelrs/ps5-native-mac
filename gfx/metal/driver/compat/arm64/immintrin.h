// Metal driver build, arm64 hosts only (item GX-CP-DRIVER-WIRE): the one x86 intrinsic the AnyPS5 driver TUs use
// outside GuestMemory.cpp is _mm_pause in WaitMemory.cpp's spin loop (Execution/src/Driver/Synchronization). This
// directory is on the include path only when the target is arm64 (CMake), so x86 builds keep the compiler's header.
// _mm_pause is a spin-wait hint; the arm64 equivalent is YIELD.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_DRIVER_COMPAT_IMMINTRIN_H
#define ANYPS5_GFX_DRIVER_COMPAT_IMMINTRIN_H

#if !defined(__aarch64__) && !defined(__arm64__)
#error "gfx/metal/driver/compat/arm64/immintrin.h is for arm64 targets only"
#endif

static inline void _mm_pause(void) { __asm__ __volatile__("yield" ::: "memory"); }

#endif
