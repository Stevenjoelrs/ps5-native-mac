# Review RC-3 regressions for the `gaps` x87 work (one block per fixed defect). Expected values are
# hand-derived from the Intel SDM (run_rt.sh).
.intel_syntax noprefix
.text
.globl handler
handler:
  mov eax, 99
  ret

# RC-3 #1: FCOMI/FCOMIP/FUCOMI/FUCOMIP set ZF PF CF and clear OF SF AF (SDM Vol.2 FCOMI "Flags
# Affected"). `add al, 1` on 0x7f sets OF SF AF first; returns rflags & (OF|SF|ZF|AF|PF|CF) = 0x8d5.
# fcomi_lt: 0 < 1 -> CF = 1
.globl fcomi_lt
fcomi_lt:
  fninit
  fld1
  fldz
  mov al, 0x7f
  add al, 1
  fcomi st, st(1)
  pushfq
  pop rax
  and eax, 0x8d5
  fninit
  ret
# fucomip_eq: 1 == 1 -> ZF = 1, one register popped (TOP 7 -> returns flags | TOP << 12)
.globl fucomip_eq
fucomip_eq:
  fninit
  fld1
  fld1
  mov al, 0x7f
  add al, 1
  fucomip st, st(1)
  pushfq
  pop rdx
  and edx, 0x8d5
  fnstsw ax
  and eax, 0x3800
  shl eax, 1
  or eax, edx
  fninit
  ret
# fucomi_nan: QNaN (0/0 masked) vs 1 -> unordered ZF PF CF = 0x45
.globl fucomi_nan
fucomi_nan:
  fninit
  fld1
  fldz
  fldz
  fdivp st(1), st
  mov al, 0x7f
  add al, 1
  fucomi st, st(1)
  pushfq
  pop rax
  and eax, 0x8d5
  fninit
  ret
# fcomip_gt: 2 > 1 -> all of ZF PF CF clear; also clears OF SF AF -> 0
.globl fcomip_gt
fcomip_gt:
  fninit
  fld1
  fld1
  fld1
  faddp st(1), st
  mov al, 0x7f
  add al, 1
  fcomip st, st(1)
  pushfq
  pop rax
  and eax, 0x8d5
  fninit
  ret

# RC-3 #2: storing a denormal ST0 raises no DE (SDM Vol.2: FST/FSTP m32/m64 #IS #IA #U #O #P;
# FIST/FISTP/FISTTP/FBSTP #IS #IA #P). DM is UNMASKED (FCW 0x37D), ST0 = smallest denormal loaded
# from m80 (FLD m80 raises no DE). Returns (FSW & 0xBF) | 0x100 when the store happened with value
# 0 (memory preset to all ones): m32/m64 -> UE|PE stored +0 = 0x130; integer/BCD -> PE stored 0 = 0x120.
.macro DENSTORE name, insn, chk
.globl \name
\name:
  fninit
  sub rsp, 48
  mov word ptr [rsp + 32], 0x37D
  fldcw word ptr [rsp + 32]
  mov qword ptr [rsp], 1
  mov word ptr [rsp + 8], 0
  fld tbyte ptr [rsp]
  mov qword ptr [rsp + 16], -1
  mov qword ptr [rsp + 24], -1
  \insn
  fnstsw ax
  and eax, 0xBF
  \chk
  jne 1f
  or eax, 0x100
1:
  add rsp, 48
  fninit
  ret
.endm
DENSTORE fstp_m32_den, "fstp dword ptr [rsp + 16]", "cmp dword ptr [rsp + 16], 0"
DENSTORE fst_m64_den, "fst qword ptr [rsp + 16]", "cmp qword ptr [rsp + 16], 0"
DENSTORE fistp_m32_den, "fistp dword ptr [rsp + 16]", "cmp dword ptr [rsp + 16], 0"
DENSTORE fisttp_m64_den, "fisttp qword ptr [rsp + 16]", "cmp qword ptr [rsp + 16], 0"
DENSTORE fistp_m16_den, "fistp word ptr [rsp + 16]", "cmp word ptr [rsp + 16], 0"
DENSTORE fbstp_den, "fbstp tbyte ptr [rsp + 16]", "cmp qword ptr [rsp + 16], 0"

# RC-3 #3: FLDENV / FRSTOR / FXRSTOR64 recompute FSW.ES and FSW.B from the loaded exception flags and
# FCW masks, ignoring the image's ES/B. Each takes FCW in edi, FSW in esi (tags empty) and returns
# the FSW read by FNSTSW (non-waiting, so a pending exception does not fault here).
.globl ldenv_sw
ldenv_sw:
  fninit
  sub rsp, 32
  mov qword ptr [rsp], 0
  mov qword ptr [rsp + 8], 0
  mov qword ptr [rsp + 16], 0
  mov dword ptr [rsp + 24], 0
  mov word ptr [rsp], di
  mov word ptr [rsp + 4], si
  mov word ptr [rsp + 8], 0xFFFF
  fldenv [rsp]
  fnstsw ax
  movzx eax, ax
  add rsp, 32
  fninit
  ret
.globl rstor_sw
rstor_sw:
  fninit
  sub rsp, 112
  xor eax, eax
  mov ecx, 14
2:
  mov qword ptr [rsp + rcx * 8 - 8], rax
  dec ecx
  jnz 2b
  mov word ptr [rsp], di
  mov word ptr [rsp + 4], si
  mov word ptr [rsp + 8], 0xFFFF
  frstor [rsp]
  fnstsw ax
  movzx eax, ax
  add rsp, 112
  fninit
  ret
.globl fxrstor_sw
fxrstor_sw:
  fninit
  push rbp
  mov rbp, rsp
  sub rsp, 1024
  and rsp, -64
  xor eax, eax
  mov ecx, 64
3:
  mov qword ptr [rsp + rcx * 8 - 8], rax
  dec ecx
  jnz 3b
  mov word ptr [rsp], di
  mov word ptr [rsp + 2], si
  mov dword ptr [rsp + 24], 0x1f80
  fxrstor64 [rsp]
  fnstsw ax
  movzx eax, ax
  mov rsp, rbp
  pop rbp
  fninit
  ret

# ---- shared helpers for RC-3 #4/#5 ----
# xfill: fill the 1024-byte 64-aligned buffer xb with the byte in dil; returns rcx = &xb
xfill:
  lea rcx, [rip + xb]
  movzx eax, dil
  mov r8, 0x0101010101010101
  imul rax, r8
  xor r8d, r8d
4:
  mov qword ptr [rcx + r8 * 8], rax
  inc r8
  cmp r8, 128
  jne 4b
  ret
# set_es: ZM unmasked, then 1/0 -> FSW = ZE|ES|B pending, TOP 7 (the next WAITING x87 op would #MF)
set_es:
  fninit
  lea rcx, [rip + cwbuf]
  mov word ptr [rcx], 0x037B
  fldcw [rcx]
  fld1
  fldz
  fdivp st(1), st
  ret

# RC-3 #4: FXSAVE/FXRSTOR and the XSAVE family do not check FSW.ES (SDM Vol.2 XSAVE/XSAVEOPT/XSAVEC/
# XRSTOR exception lists have no #MF; Vol.1 8.6 lists only the waiting x87 instructions). With an
# unmasked ZE pending each instruction completes; returns FNSTSW & 0x80FF = ZE|ES|B = 0x8084.
.globl nomf_xsave
nomf_xsave:
  xor edi, edi
  call xfill
  call set_es
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xsave [rcx]
  jmp nomf_out
.globl nomf_xsave64
nomf_xsave64:
  xor edi, edi
  call xfill
  call set_es
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xsave64 [rcx]
  jmp nomf_out
.globl nomf_xsaveopt
nomf_xsaveopt:
  xor edi, edi
  call xfill
  call set_es
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xsaveopt [rcx]
  jmp nomf_out
.globl nomf_xsavec
nomf_xsavec:
  xor edi, edi
  call xfill
  call set_es
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xsavec [rcx]
  jmp nomf_out
# XRSTOR of SSE only (standard form, XSTATE_BV = 0 -> XMM init, MXCSR 0x1f80 loaded): x87 untouched
.globl nomf_xrstor
nomf_xrstor:
  xor edi, edi
  call xfill
  mov dword ptr [rcx + 24], 0x1f80
  call set_es
  lea rcx, [rip + xb]
  mov eax, 2
  xor edx, edx
  xrstor [rcx]
  jmp nomf_out
# XRSTOR64 of x87 from an image whose FSW has ZE|ES|B (FCW ZM unmasked): loads without #MF
.globl nomf_xrstor_x87
nomf_xrstor_x87:
  xor edi, edi
  call xfill
  mov word ptr [rcx], 0x037B
  mov word ptr [rcx + 2], 0xB884
  mov byte ptr [rcx + 4], 0x80
  mov dword ptr [rcx + 24], 0x1f80
  mov byte ptr [rcx + 512], 1
  call set_es
  lea rcx, [rip + xb]
  mov eax, 1
  xor edx, edx
  xrstor64 [rcx]
  jmp nomf_out
nomf_out:
  fnstsw ax
  and eax, 0x80ff
  fninit
  ret
# XSAVES / XRSTORS at CPL 3: #GP(0) (SDM: "#GP(0) If CPL > 0"), never #MF, with ES pending
.globl nomf_xsaves
nomf_xsaves:
  call set_es
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xsaves [rcx]
  fninit
  ret
.globl nomf_xrstors
nomf_xrstors:
  call set_es
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xrstors [rcx]
  fninit
  ret

# RC-3 #5: compacted format (SDM Vol.2 XSAVEC / XRSTOR Operation; XCR0 = 7, AVX is the first extended
# component, so its compacted offset is 576 whenever RFBM[2] = 1, independent of RFBM[1]).
# xsavec_rfbm4: MXCSR 0x1fa0, RFBM = AVX only. TO_BE_SAVED[1] = 0 -> MXCSR/MXCSR_MASK NOT written
# (unlike standard XSAVE). Buffer preset to 0xFF. Returns dword [24] (expect 0xffffffff).
.globl xsavec_rfbm4
xsavec_rfbm4:
  mov edi, 0xff
  call xfill
  sub rsp, 8
  mov dword ptr [rsp], 0x1fa0
  ldmxcsr [rsp]
  add rsp, 8
  lea rcx, [rip + xb]
  mov eax, 4
  xor edx, edx
  xsavec [rcx]
  mov eax, dword ptr [rcx + 24]
  ret
# xsavec_hdr: same, returns XSTATE_BV (AVX init -> 0) ^ XCOMP_BV (0x8000000000000004)
.globl xsavec_hdr
xsavec_hdr:
  mov edi, 0xff
  call xfill
  lea rcx, [rip + xb]
  mov eax, 4
  xor edx, edx
  xsavec [rcx]
  mov rax, qword ptr [rcx + 512]
  xor rax, qword ptr [rcx + 520]
  ret
# xsavec_hdr_rest: XSAVEC writes no header bytes other than XSTATE_BV/XCOMP_BV -> bytes 16..63 keep 0xFF;
# returns AND of the six qwords (expect all ones)
.globl xsavec_hdr_rest
xsavec_hdr_rest:
  mov edi, 0xff
  call xfill
  lea rcx, [rip + xb]
  mov eax, 7
  xor edx, edx
  xsavec [rcx]
  mov rax, qword ptr [rcx + 528]
  and rax, qword ptr [rcx + 536]
  and rax, qword ptr [rcx + 544]
  and rax, qword ptr [rcx + 552]
  and rax, qword ptr [rcx + 560]
  and rax, qword ptr [rcx + 568]
  ret
# xsavec_mx: XMM all zero (XINUSE[1] = 0) but MXCSR 0x1fa0 != 0x1f80 and RFBM[1] = 1 -> SSE saved,
# XSTATE_BV[1] = 1. Returns XSTATE_BV << 32 | dword [24] = 0x2_00001fa0.
.globl xsavec_mx
xsavec_mx:
  mov edi, 0xff
  call xfill
  sub rsp, 8
  mov dword ptr [rsp], 0x1fa0
  ldmxcsr [rsp]
  add rsp, 8
  lea rcx, [rip + xb]
  mov eax, 2
  xor edx, edx
  xsavec [rcx]
  mov rax, qword ptr [rcx + 512]
  shl rax, 32
  mov edx, dword ptr [rcx + 24]
  or rax, rdx
  ret
# xsavec_off: x87 + AVX (RFBM = 5, no SSE): ymm0 upper dword 0 = 0x55 lands at offset 576; the XMM area
# (160..415) and MXCSR are not written (0xFF kept). Returns dword[576] | (dword[160] == ~0) << 32 |
# (dword[24] == ~0) << 33 | XSTATE_BV << 40 = 0x403_00000055 (x87 in init after FNINIT: XSTATE_BV = 4).
.globl xsavec_off
xsavec_off:
  mov edi, 0xff
  call xfill
  fninit
  mov eax, 0x55
  vmovd xmm1, eax
  vpxor xmm0, xmm0, xmm0
  vinserti128 ymm0, ymm0, xmm1, 1
  lea rcx, [rip + xb]
  mov eax, 5
  xor edx, edx
  xsavec [rcx]
  vzeroupper
  mov eax, dword ptr [rcx + 576]
  xor r8d, r8d
  cmp dword ptr [rcx + 160], -1
  sete r8b
  shl r8, 32
  or rax, r8
  xor r8d, r8d
  cmp dword ptr [rcx + 24], -1
  sete r8b
  shl r8, 33
  or rax, r8
  mov r8, qword ptr [rcx + 512]
  shl r8, 40
  or rax, r8
  ret
# compacted image: XCOMP_BV = 0x8000000000000006, XSTATE_BV = 6, MXCSR image = esi, ymm0 upper = 0x77
# at 576. xrstorc <rfbm> <image mxcsr>: XRSTOR (compacted) then returns STMXCSR | ymm0.upper.dw0 << 32.
.globl xrstorc
xrstorc:
  push rdi
  push rsi
  xor edi, edi
  call xfill
  pop rsi
  pop rdi
  mov dword ptr [rcx + 24], esi
  mov dword ptr [rcx + 28], 0x2ffff
  mov qword ptr [rcx + 512], 6
  mov rax, 0x8000000000000006
  mov qword ptr [rcx + 520], rax
  mov dword ptr [rcx + 576], 0x77
  mov eax, edi
  xor edx, edx
  xrstor [rcx]
  vextracti128 xmm1, ymm0, 1
  vmovd edx, xmm1
  vzeroupper
  sub rsp, 8
  stmxcsr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  shl rdx, 32
  or rax, rdx
  ret
# xrstorc_init: compacted, RFBM = 2, XSTATE_BV = 0 (XCOMP_BV = 0x8000000000000002): SSE initialised,
# MXCSR := 0x1f80 (not loaded from the image). Current MXCSR 0x1fa0, image 0x1fc0. Returns STMXCSR.
.globl xrstorc_init
xrstorc_init:
  xor edi, edi
  call xfill
  mov dword ptr [rcx + 24], 0x1fc0
  mov rax, 0x8000000000000002
  mov qword ptr [rcx + 520], rax
  sub rsp, 8
  mov dword ptr [rsp], 0x1fa0
  ldmxcsr [rsp]
  mov eax, 2
  xor edx, edx
  xrstor [rcx]
  stmxcsr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  ret
# xrstor_std4: STANDARD form, RFBM = 4 only: MXCSR IS loaded (SDM footnote) -> returns STMXCSR = image
.globl xrstor_std4
xrstor_std4:
  xor edi, edi
  call xfill
  mov dword ptr [rcx + 24], 0x1fc0
  mov qword ptr [rcx + 512], 4
  mov eax, 4
  xor edx, edx
  xrstor [rcx]
  sub rsp, 8
  stmxcsr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  ret

# RC-3 #7: FreeBSD amd64 fast_syscall returns through sysretq with r11 = the frame's final RFLAGS, which
# carries the result CF (cpu_set_syscall_retval sets/clears PSL_C). syscall_r11 <rdi> <rsi> <nr>:
# returns (r11 & 1) << 1 | CF. CF is forced to the opposite of the expected result before the syscall.
.globl syscall_r11_ok
syscall_r11_ok:
  mov eax, edx
  stc
  syscall
  jmp sysr11_out
.globl syscall_r11_err
syscall_r11_err:
  mov eax, edx
  clc
  syscall
sysr11_out:
  setc cl
  movzx ecx, cl
  mov rax, r11
  and eax, 1
  shl eax, 1
  or eax, ecx
  ret

# RC-3b #1 (reviewer probe R1a): FCOMI with ST(1) empty and IM unmasked (FCW 0x37E): #IS unmasked. SDM FCOMI: "set the OF, SF, and AF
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
# RC-3b #1 (reviewer probe R1b): same with FUCOMIP and an SNaN operand (#IA unmasked). SNaN m80: 0x7fff A000000000000000.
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

.bss
.balign 64
xb: .space 1024
cwbuf: .space 16
