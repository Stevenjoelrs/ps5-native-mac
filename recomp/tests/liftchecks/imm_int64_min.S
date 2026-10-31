# EXPECT: exit 0, ""
# Full-eboot compile (Silent Hill 0x15c64 `movabs rsi, 0x8000000000000000`): INT64_MIN was
# emitted as `-9223372036854775808ll`, the negation of an out-of-range literal
# (-Wimplicitly-unsigned-literal, 137 sites). It is now the cast of its bit pattern.
# EXPECT-NOT-C: 9223372036854775808
# EXPECT-C: rsi = \(\(\(uint64_t\)\(\(int64_t\)0x8000000000000000ull\)\)\);
.intel_syntax noprefix
.text
.globl f
f:
  movabs rsi, 0x8000000000000000
  mov rax, rsi
  ret
