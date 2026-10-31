# EXPECT: exit 0, ""
# XLATB honours 0x67 (EBX + AL wrapped mod 2^32 before the base) and FS/GS overrides.
# EXPECT-C: RD8\(\(uint64_t\)\(rbx \+ \(rax & 0xffull\)\)\)
# EXPECT-C: RD8\(\(uint64_t\)\(\(uint64_t\)\(uint32_t\)\(rbx \+ \(rax & 0xffull\)\)\)\)
# EXPECT-C: RD8\(\(uint64_t\)\(c->fs_base \+ \(rbx \+ \(rax & 0xffull\)\)\)\)
# EXPECT-C: RD8\(\(uint64_t\)\(c->gs_base \+ \(\(uint64_t\)\(uint32_t\)\(rbx \+ \(rax & 0xffull\)\)\)\)\)
.intel_syntax noprefix
.text
.globl f
f:
  xlatb
  .byte 0x67, 0xd7
  .byte 0x64, 0xd7
  .byte 0x65, 0x67, 0xd7
  ret
