# EXPECT: exit 0, ""
# Distinct destination, index and mask: lifted (counterpart of gather_overlap).
# EXPECT-C: RD32\(
.intel_syntax noprefix
.text
.globl gok
gok:
  vgatherdps xmm0, [rax + xmm1*2], xmm2
  ret
