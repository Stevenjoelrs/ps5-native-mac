# EXPECT: exit 2, "gather with overlapping destination/index/mask registers is #UD"
# VGATHER* with the same register as destination and mask (or index) raises #UD; capstone still
# decodes it, so the lifter must refuse it rather than emit a gather (review RC-1).
.intel_syntax noprefix
.text
.globl gov
gov:
  vgatherdps xmm0, [rax + xmm1*2], xmm0
  ret
