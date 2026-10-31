# EXPECT: exit 2, "maskmovdqu with 32-bit address size"
# 67 66 0F F7 stores through [edi]; lifting it through rdi would write to the wrong address (review RC-1).
.intel_syntax noprefix
.text
.globl mm32
mm32:
  .byte 0x67, 0x66, 0x0f, 0xf7, 0xc1
  ret
