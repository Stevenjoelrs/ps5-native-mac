# Review RC-2 regressions for the `gaps` lifter work (one block per fixed bug). Expected values are
# hand-derived from the SDM and, where QEMU models the behaviour, equal to qemu-x86_64 11.1.
.intel_syntax noprefix
.text
.globl handler
handler:
  mov eax, 99
  ret
# popfq at CPL 3 / IOPL 0 leaves IF alone: a pushfq/popfq/pushfq round trip keeps IF = 1 (0x200).
.globl popf_keeps_if
popf_keeps_if:
  pushfq
  pop rax
  push rax
  popfq
  pushfq
  pop rax
  and eax, 0x200
  ret
# 16-bit popf of an image with IF = 0 also leaves IF = 1 (returns rflags & 0xfff, flags image 0x8d5).
.globl popfw_keeps_if
popfw_keeps_if:
  mov eax, 0x8d5
  push ax
  popfw
  pushfq
  pop rax
  and eax, 0xfff
  ret
# int3 is a trap: the exception reports the address AFTER the int3 (+6: mov eax,1 is 5 bytes).
.globl int3_trap
int3_trap:
  mov eax, 1
  int3
  mov eax, 2
  ret
# divss/divsd under MXCSR edi of float/double bits esi/rsi by edx/rdx; returns MXCSR. ZE is only for a
# FINITE nonzero dividend (SDM Vol.1 4.9.1.3): inf/0 = inf exactly, no flag (qemu agrees).
.globl divss_mx
divss_mx:
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  movd xmm0, esi
  movd xmm1, edx
  divss xmm0, xmm1
  stmxcsr dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  ret
.globl divsd_mx
divsd_mx:
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  movq xmm0, rsi
  movq xmm1, rdx
  divsd xmm0, xmm1
  stmxcsr dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  ret
# vfmadd231ss xmm0, xmm1, xmm2 (xmm0 = xmm1*xmm2 + xmm0) under MXCSR 0x1f80; xmm0/1/2 = esi/edx/ecx bits.
# Returns MXCSR. 0*inf + QNaN: no IE (SDM Vol.1 14.5.2); 0*inf + SNaN: IE; 0*inf + 1: IE.
.globl fma_mx
fma_mx:
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  movd xmm0, esi
  movd xmm1, edx
  movd xmm2, ecx
  vfmadd231ss xmm0, xmm1, xmm2
  stmxcsr dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  ret
.globl fma_res
fma_res:
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  movd xmm0, esi
  movd xmm1, edx
  movd xmm2, ecx
  vfmadd231ss xmm0, xmm1, xmm2
  movd eax, xmm0
  add rsp, 8
  ret
# same for double: vfmadd213sd xmm0, xmm1, xmm2 (xmm0 = xmm1*xmm0 + xmm2)
.globl fmad_mx
fmad_mx:
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  movq xmm0, rsi
  movq xmm1, rdx
  movq xmm2, rcx
  vfmadd213sd xmm0, xmm1, xmm2
  stmxcsr dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  ret
