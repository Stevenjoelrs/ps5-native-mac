# Review RC-3b probes (reviewer-written; expected values from the Intel SDM, see reviews/RC-3b.md).
.intel_syntax noprefix
.text
.globl handler
handler:
  mov eax, 99
  ret
# R1a: FCOMI with ST(1) empty and IM unmasked (FCW 0x37E): #IS unmasked. SDM FCOMI: "set the OF, SF, and AF
# flags to zero ... (regardless of whether an invalid-operation exception is detected)"; ZF PF CF unchanged.
# 0x7f + 1 sets OF SF AF (0x890). Expect rflags & 0x8d5 = 0.
.globl fcomi_is_unmasked
fcomi_is_unmasked:
  fninit
  sub rsp, 8
  mov word ptr [rsp], 0x37E
  fldcw [rsp]
  add rsp, 8
  fld1
  mov al, 0x7f
  add al, 1
  fcomi st, st(1)
  pushfq
  pop rax
  and eax, 0x8d5
  fnclex
  fninit
  ret
# R1b: same with FUCOMIP and an SNaN operand (#IA unmasked). SNaN m80: 0x7fff A000000000000000.
.globl fucomip_snan_unmasked
fucomip_snan_unmasked:
  fninit
  sub rsp, 24
  mov word ptr [rsp + 16], 0x37E
  fldcw [rsp + 16]
  fld1
  mov rax, 0xA000000000000000
  mov qword ptr [rsp], rax
  mov word ptr [rsp + 8], 0x7fff
  fld tbyte ptr [rsp]
  add rsp, 24
  stc
  mov al, 0x7f
  add al, 1
  stc
  fucomip st, st(1)
  pushfq
  pop rax
  and eax, 0x8d5
  fnclex
  fninit
  ret
# R5a: compacted XRSTOR, FORMAT = AVX only (XCOMP_BV 2^63|4), RFBM = 7: FORCE_INIT x87+SSE -> MXCSR := 1F80H
# even though current MXCSR = 0x1fa0; x87 initialised (FSW = 0). Returns FSW << 16 | STMXCSR (expect 0x1f80).
.globl xrstorc_forceinit
xrstorc_forceinit:
  lea rcx, [rip + xb]
  xor eax, eax
  mov r8d, 128
1: mov qword ptr [rcx + r8 * 8 - 8], rax
  dec r8d
  jnz 1b
  mov rax, 0x8000000000000004
  mov qword ptr [rcx + 520], rax
  sub rsp, 8
  mov dword ptr [rsp], 0x1fa0
  ldmxcsr [rsp]
  fld1
  mov eax, 7
  xor edx, edx
  xrstor [rcx]
  stmxcsr [rsp]
  mov edx, dword ptr [rsp]
  fnstsw ax
  movzx eax, ax
  shl eax, 16
  or eax, edx
  add rsp, 8
  fninit
  ret
# R5b: XSAVEC (RFBM 6, XMM zero, MXCSR 0x1fa0) then LDMXCSR 1f80, XRSTOR same RFBM -> MXCSR back to 1fa0;
# returns STMXCSR | XSTATE_BV << 32 (expect 0x2_00001fa0).
.globl xsavec_roundtrip
xsavec_roundtrip:
  lea rcx, [rip + xb]
  xor eax, eax
  mov r8d, 128
2: mov qword ptr [rcx + r8 * 8 - 8], rax
  dec r8d
  jnz 2b
  sub rsp, 8
  mov dword ptr [rsp], 0x1fa0
  ldmxcsr [rsp]
  mov eax, 6
  xor edx, edx
  xsavec [rcx]
  mov dword ptr [rsp], 0x1f80
  ldmxcsr [rsp]
  mov eax, 6
  xor edx, edx
  xrstor [rcx]
  stmxcsr [rsp]
  mov eax, dword ptr [rsp]
  mov rdx, qword ptr [rcx + 512]
  shl rdx, 32
  or rax, rdx
  add rsp, 8
  ret
.bss
.balign 64
xb: .space 1024
