# EXPECT: exit 0, ""
# Silent Hill 0x124d735 shape: a debug-assert `int 0x41` behind a flag, then
# code that continues after it. Lowered to recomp_rt_int (guest #GP / SIGBUS
# through the exception hook), not refused, and the fall-through stays lifted.
# EXPECT-C: if \(!recomp_rt_int\(0x41ull, c, \(rb \+ 0x[0-9a-f]+ull\)\)\) \{ RECOMP_TAIL\(recomp_resume\(c\)\(c\)\); \}
# EXPECT-C: recomp_rt_int\(0x45ull, c,
# EXPECT-NOT-ERR: unlifted instruction
.intel_syntax noprefix
.text
.globl f
f:
  mov al, byte ptr [rip + flag]
  test al, al
  je 1f
  int 0x41
  mov eax, 2
1: int 0x45
  mov eax, 1
  ret
.data
flag: .byte 0
