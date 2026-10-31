# review RC-2 SIMD/MXCSR adversarial snippets: (mxcsr, a_bits, b_bits, c_bits, sel)
# sel=0 -> MXCSR after, sel=1 -> result bits (low lane)
.intel_syntax noprefix
.text
.macro LDMX
  sub rsp, 8
  mov dword ptr [rsp], edi
  ldmxcsr dword ptr [rsp]
  add rsp, 8
.endm
.macro RET_MX_OR_X0
  sub rsp, 8
  stmxcsr dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 8
  test r8, r8
  jz 1f
  movq rax, xmm0
1: ret
.endm
.macro MX name, insn
.globl \name
\name:
  LDMX
  movq xmm0, rsi
  movq xmm1, rdx
  movq xmm2, rcx
  \insn
  RET_MX_OR_X0
.endm
MX divss_, "divss xmm0, xmm1"
MX divsd_, "divsd xmm0, xmm1"
MX mulss_, "mulss xmm0, xmm1"
MX addss_, "addss xmm0, xmm1"
MX addps_, "addps xmm0, xmm1"
MX subsd_, "subsd xmm0, xmm1"
MX sqrtss_, "sqrtss xmm0, xmm1"
MX sqrtsd_, "sqrtsd xmm0, xmm1"
MX minss_, "minss xmm0, xmm1"
MX maxsd_, "maxsd xmm0, xmm1"
MX cvtsd2ss_, "cvtsd2ss xmm0, xmm1"
MX cvtss2sd_, "cvtss2sd xmm0, xmm1"
MX cvtps2pd_, "cvtps2pd xmm0, xmm1"
MX cvtdq2ps_, "cvtdq2ps xmm0, xmm1"
MX cvtps2dq_, "cvtps2dq xmm0, xmm1"
MX cvttsd2si_, "cvttsd2si rax, xmm1; movq xmm0, rax"
MX cvtss2si_, "cvtss2si eax, xmm1; movd xmm0, eax"
MX cvtsi2ss_, "cvtsi2ss xmm0, rdx"
MX comiss_, "comiss xmm0, xmm1"
MX ucomiss_, "ucomiss xmm0, xmm1"
MX cmpltss_, "cmpltss xmm0, xmm1"
MX cmpeqsd_, "cmpeqsd xmm0, xmm1"
MX roundss_, "roundss xmm0, xmm1, 4"
MX roundsd9_, "roundsd xmm0, xmm1, 9"
MX fma231ss_, "vfmadd231ss xmm0, xmm1, xmm2"
MX fma213sd_, "vfmadd213sd xmm0, xmm1, xmm2"
MX dpps_, "dpps xmm0, xmm1, 0x31"
MX haddps_, "haddps xmm0, xmm1"
MX addsubpd_, "addsubpd xmm0, xmm1"
MX rcpss_, "rcpss xmm0, xmm1"
MX cvtph2ps_, "vcvtph2ps xmm0, xmm1"
MX cvtps2ph_, "vcvtps2ph xmm0, xmm1, 4"
# two lanes: lane0 = (a, b), lane1 = (c, b>>32 pattern): packed with different exceptions per lane
.globl addps2_
addps2_:
  LDMX
  movq xmm0, rsi
  movq xmm1, rdx
  addps xmm0, xmm1
  RET_MX_OR_X0
.globl mulpd2_
mulpd2_:
  LDMX
  movq xmm0, rsi
  movq xmm3, rcx
  punpcklqdq xmm0, xmm3
  movq xmm1, rdx
  punpcklqdq xmm1, xmm1
  mulpd xmm0, xmm1
  RET_MX_OR_X0
