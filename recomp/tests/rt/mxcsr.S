# MXCSR sticky flags and #XM (item RC-SIMD-MXCSR-FLAGS). Expected values are hand-derived from the
# SDM (QEMU does not deliver #XM, so these are not oracle-checked).
.intel_syntax noprefix
.text
# set MXCSR to edi
.macro LDMX
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  add rsp, 8
.endm
.macro STMX_EAX
  sub rsp, 8
  stmxcsr dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
.endm
# float(esi) OP float(edx) under MXCSR edi; returns the resulting MXCSR (flags | control)
.globl mx_div
mx_div:
  LDMX
  movd xmm0, esi
  movd xmm1, edx
  divss xmm0, xmm1
  STMX_EAX
  ret
.globl mx_mul
mx_mul:
  LDMX
  movd xmm0, esi
  movd xmm1, edx
  mulss xmm0, xmm1
  STMX_EAX
  ret
.globl mx_add
mx_add:
  LDMX
  movd xmm0, esi
  movd xmm1, edx
  addps xmm0, xmm1
  STMX_EAX
  ret
# result bits of mulss (FTZ / after-rounding checks)
.globl mul_res
mul_res:
  LDMX
  movd xmm0, esi
  movd xmm1, edx
  mulss xmm0, xmm1
  movd eax, xmm0
  ret
# flags accumulate (sticky) across instructions and ldmxcsr clears them
.globl sticky
sticky:
  LDMX
  mov eax, 0x3f800000
  movd xmm0, eax
  mov eax, 0x40400000
  movd xmm1, eax
  divss xmm0, xmm1        # 1/3: PE
  xorps xmm2, xmm2
  divss xmm1, xmm2        # 3/0: ZE
  STMX_EAX
  ret
# #XM: the hook sees MXCSR with the flag set and xmm0 unchanged
.globl xm_div
xm_div:
  LDMX
  movd xmm0, esi
  movd xmm1, edx
  mov eax, 7
  divss xmm0, xmm1
  mov eax, 8
  ret
# ldmxcsr with a reserved bit -> #GP
.globl ldmx_gp
ldmx_gp:
  mov eax, 5
  LDMX
  ret
.globl handler
handler:
  mov eax, 99
  ret
# resume target for a fault inside LDMX (rsp is 8 below the entry value there)
.globl handler_pop8
handler_pop8:
  add rsp, 8
  mov eax, 98
  ret
