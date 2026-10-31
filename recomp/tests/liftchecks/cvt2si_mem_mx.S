# EXPECT: exit 0, ""
# Full-eboot compile (Silent Hill 0xe0da84 `vcvttss2si esi, dword ptr [rdi+8]`): a scalar
# float->int conversion with a memory source has no vector register operand, so simdScan did
# not declare the MXCSR local `mx` and the generated C did not compile ("undeclared 'mx'").
# EXPECT-C: uint32_t mx = c->mxcsr;
# EXPECT-C: xf_toi32\(mx,
# EXPECT-C: xd_toi64\(mx,
.intel_syntax noprefix
.text
.globl f
f:
  push rbp
  mov rbp, rsp
  vcvttss2si esi, dword ptr [rdi + 8]
  cvtsd2si rax, qword ptr [rdi + 16]
  add eax, esi
  pop rbp
  ret
