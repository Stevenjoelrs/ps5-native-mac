# EXPECT: exit 0, ""
# `call $+N` (PC materialisation) is a push of the next guest address plus fall-through, never a
# native call (which would run the following code twice).
# EXPECT-C: rsp -= 8; S?WR64\(rsp, \(rb \+ 0x[0-9a-f]+ull\)\);
# EXPECT-NOT-C: recomp_call_indirect
.intel_syntax noprefix
.text
.globl getpc
getpc:
  call 1f
1: pop rax
  ret
