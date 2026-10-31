# EXPECT: exit 2, "undecodable or non-executable code reached"
# A 0xf2 prefix before a VEX prefix is #UD on the CPU (SDM Vol.2 2.3.2), but capstone decodes
# f2 C5 F8 58 C1 as vaddps. It must fail the build, not be lifted as an AVX add (review RC-1).
.intel_syntax noprefix
.text
.globl vexpfx_f2
vexpfx_f2:
  .byte 0xf2, 0xc5, 0xf8, 0x58, 0xc1
  ret
