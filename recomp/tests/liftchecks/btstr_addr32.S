# EXPECT: exit 0, ""
# 0x67 bt* m32, r32: the bit-string displacement (offset >> 5) * 4 is added inside the 32-bit effective
# address, so the sum wraps mod 2^32 (review RC-2; qemu computes it the same way).
# EXPECT-C: = \(uint64_t\)\(uint32_t\)\(\(uint64_t\)\(\(uint64_t\)\(uint32_t\)\(rax\)\) \+ \(uint64_t\)\(\(t[0-9]+ >> 5\) \* 4\)\);
# EXPECT-NOT-C: = \(uint64_t\)\(\(uint64_t\)\(uint32_t\)\(rax\)\) \+ \(uint64_t\)\(\(t[0-9]+ >> 5\)
.intel_syntax noprefix
.text
.globl bt32
bt32:
  bts dword ptr [eax], ecx
  lock btr dword ptr [eax], edx
  ret
