# EXPECT: exit 2, "LOOP with an address-size prefix (ECX counter) is not lifted"
# addr32 loop counts in ECX; it was lifted as a 64-bit RCX loop. jecxz stays supported.
.intel_syntax noprefix
.text
.globl f
f:
1: addr32 loop 1b
  .byte 0x67, 0xe3, 0x00
  ret
