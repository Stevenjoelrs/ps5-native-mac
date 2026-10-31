# EXPECT: exit 2, "undecodable or non-executable code reached"
# A 0x66 prefix before a VEX prefix is #UD on the CPU (SDM Vol.2 2.3.2), but capstone decodes
# 66 C5 F8 58 C1 as vaddps. It must fail the build, not be lifted as an AVX add (review RC-1).
.intel_syntax noprefix
.text
.globl vexpfx_66
vexpfx_66:
  .byte 0x66, 0xc5, 0xf8, 0x58, 0xc1
  ret
