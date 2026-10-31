# EXPECT: exit 0, ""
# Review RC-EBOOT-DIAG #2: `movsxd rax, [rcx + idx*4 + 8]` reads entries at T+8 that
# are relative to the lea base T. The displacement was ignored (entries read from T:
# wrong targets, here "not code" for a proven bound).
# EXPECT-NOT-ERR: not code
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto L_[0-9a-f]+;
.intel_syntax noprefix
.text
.globl sw
sw:
  mov eax, esi
  cmp rax, 2
  ja 9f
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rax*4 + 8]
  add rax, rcx
  jmp rax
9: xor eax, eax
  ret
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
.section .rodata
.p2align 2
T: .long 0x7ffffff0, 0x7ffffff0, 1b-T, 2b-T, 3b-T
