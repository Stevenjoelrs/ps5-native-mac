/*
 * guest_context.h — the bridge's name for the guest x86-64 register image.
 *
 * Since review R-0 / R-7 there is ONE definition of the guest state, shared by the recompiler, the
 * bridge, libkernel and difftest: shared/guest_state.h (`rt_guest_state`). This header
 * only aliases it for the runtime and adds the guest va_list. Build with -I<native>/shared.
 * Do not add fields here; propose them in shared/guest_state.h (reserved space only).
 */
#ifndef RT_GUEST_CONTEXT_H
#define RT_GUEST_CONTEXT_H

#include <stddef.h>
#include <stdint.h>

#include "guest_state.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef rt_guest_state rt_guest_context;

enum rt_gpr {
    RT_RAX = RT_GS_RAX, RT_RCX = RT_GS_RCX, RT_RDX = RT_GS_RDX, RT_RBX = RT_GS_RBX,
    RT_RSP = RT_GS_RSP, RT_RBP = RT_GS_RBP, RT_RSI = RT_GS_RSI, RT_RDI = RT_GS_RDI,
    RT_R8 = RT_GS_R8, RT_R9 = RT_GS_R9, RT_R10 = RT_GS_R10, RT_R11 = RT_GS_R11,
    RT_R12 = RT_GS_R12, RT_R13 = RT_GS_R13, RT_R14 = RT_GS_R14, RT_R15 = RT_GS_R15,
    RT_GPR_COUNT = RT_GS_GPR_COUNT
};

/* SysV x86-64 va_list as guest code lays it out (24 bytes, in guest memory). */
typedef struct rt_guest_va_list {
    uint32_t gp_offset;          /* 0..48: next GPR slot in reg_save_area   */
    uint32_t fp_offset;          /* 48..176: next XMM slot in reg_save_area */
    uint64_t overflow_arg_area;  /* guest address of the next stack argument */
    uint64_t reg_save_area;      /* guest address of the 176-byte save area  */
} rt_guest_va_list;

RT_GS_STATIC_ASSERT(sizeof(rt_guest_va_list) == 24, "va_list size");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_va_list, overflow_arg_area) == 8, "va_list overflow");
RT_GS_STATIC_ASSERT(offsetof(rt_guest_va_list, reg_save_area) == 16, "va_list save");

#ifdef __cplusplus
}
#endif

#endif /* RT_GUEST_CONTEXT_H */
