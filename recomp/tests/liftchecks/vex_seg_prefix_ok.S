# EXPECT: exit 0, ""
# Segment prefixes before VEX are legal (only 66/F2/F3/F0/REX are #UD): 2E C5 F8 58 C1 is vaddps.
# EXPECT-C: X_addps
.intel_syntax noprefix
.text
.globl vexseg
vexseg:
  .byte 0x2e, 0xc5, 0xf8, 0x58, 0xc1
  ret
