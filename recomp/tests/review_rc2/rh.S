.intel_syntax noprefix
.text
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
.globl handler
handler:
  mov eax, 99
  ret
# int3 is a trap: the reported rip is the next instruction (+6 here: mov eax,1 = 5 bytes, int3 = 1)
.globl do_int3
do_int3:
  mov eax, 1
  int3
  mov eax, 2
  ret
# aligned-SSE #GP: rsi = misalignment added to a 32-byte aligned buffer
.macro GPT name, insn
.globl \name
\name:
  push rbp
  mov rbp, rsp
  sub rsp, 128
  and rsp, -32
  mov eax, 0
  lea rdx, [rsp+32]
  add rdx, rsi
  \insn
  mov eax, 1
  leave
  ret
.endm
GPT gp_movaps, "movaps xmm0, [rdx]"
GPT gp_movaps_st, "movaps [rdx], xmm0"
GPT gp_addps, "addps xmm0, [rdx]"
GPT gp_addss, "addss xmm0, [rdx]"
GPT gp_cmpss, "cmpss xmm0, [rdx], 7"
GPT gp_movups, "movups xmm0, [rdx]"
GPT gp_vmovaps256, "vmovaps ymm0, [rdx]"
GPT gp_vaddps256, "vaddps ymm0, ymm0, [rdx]"
GPT gp_vmovdqa128, "vmovdqa xmm0, [rdx]"
GPT gp_aesenc, "aesenc xmm0, [rdx]"
GPT gp_vaesenc, "vaesenc xmm0, xmm0, [rdx]"
GPT gp_pclmul, "pclmulqdq xmm0, [rdx], 0x11"
GPT gp_sha1msg1, "sha1msg1 xmm0, [rdx]"
GPT gp_pcmpistri, "pcmpistri xmm0, [rdx], 0"
GPT gp_movntdqa, "movntdqa xmm0, [rdx]"
GPT gp_lddqu, "lddqu xmm0, [rdx]"
GPT gp_pmovzxbw, "pmovzxbw xmm0, [rdx]"
GPT gp_cvtps2pd, "cvtps2pd xmm0, [rdx]"
GPT gp_punpcklbw, "punpcklbw xmm0, [rdx]"
GPT gp_ptest, "ptest xmm0, [rdx]"
GPT gp_movhps, "movhps xmm0, [rdx]"
GPT gp_insertps, "insertps xmm0, [rdx], 0x10"
GPT gp_roundss, "roundss xmm0, [rdx], 1"
GPT gp_cvtdq2pd, "cvtdq2pd xmm0, [rdx]"
GPT gp_movddup, "movddup xmm0, [rdx]"
GPT gp_movsldup, "movsldup xmm0, [rdx]"
GPT gp_pshufb, "pshufb xmm0, [rdx]"
GPT gp_aeskeygen, "aeskeygenassist xmm0, [rdx], 1"
GPT gp_aesimc, "aesimc xmm0, [rdx]"
GPT gp_sha256rnds2, "sha256rnds2 xmm1, [rdx]"
GPT gp_cvtsd2ss, "cvtsd2ss xmm0, [rdx]"
GPT gp_rcpss, "rcpss xmm0, [rdx]"
GPT gp_ucomisd, "ucomisd xmm0, [rdx]"
GPT gp_cmpxchg16b, "cmpxchg16b [rdx]"
# packed #XM: lane0 1+denormal (DE masked, PE), lane1 inf-inf (IE unmasked): only pre flags recorded
.globl xm_packed
xm_packed:
  LDMX
  mov rax, 0x7f8000003f800000
  movq xmm0, rax
  mov rax, 0xff80000000000001
  movq xmm1, rax
  mov eax, 7
  addps xmm0, xmm1
  mov eax, 8
  ret
# exact tiny result with UE unmasked: #XM UE (no PE)
.globl xm_ue_exact
xm_ue_exact:
  LDMX
  mov eax, 0x00800000
  movd xmm0, eax
  mov eax, 0x3f000000
  movd xmm1, eax
  mov eax, 7
  mulss xmm0, xmm1
  mov eax, 8
  ret
# PE unmasked while PE already sticky: still #XM
.globl xm_pe_sticky
xm_pe_sticky:
  LDMX
  mov eax, 0x3f800000
  movd xmm0, eax
  mov eax, 0x40400000
  movd xmm1, eax
  mov eax, 7
  divss xmm0, xmm1
  mov eax, 8
  ret
# lazy PE across a call: caller sets PE, callee clears flags (ldmxcsr 0x1f80), caller 1/3 again -> PE
.globl callee_clear
callee_clear:
  sub rsp, 8
  mov dword ptr [rsp], 0x1f80
  ldmxcsr dword ptr [rsp]
  add rsp, 8
  ret
.globl lazy_call
lazy_call:
  LDMX
  mov eax, 0x3f800000
  movd xmm0, eax
  mov eax, 0x40400000
  movd xmm1, eax
  movaps xmm2, xmm0
  divss xmm2, xmm1
  call callee_clear
  STMX_EAX
  mov esi, eax
  movaps xmm2, xmm0
  divss xmm2, xmm1
  STMX_EAX
  shl rsi, 16
  or rax, rsi
  ret
# callee raises a flag; caller must see it after return
.globl callee_ze
callee_ze:
  xorps xmm3, xmm3
  movaps xmm4, xmm0
  divss xmm4, xmm3
  ret
.globl call_flag
call_flag:
  LDMX
  mov eax, 0x3f800000
  movd xmm0, eax
  call callee_ze
  STMX_EAX
  ret
