# EXPECT: exit 2, "does not dominate the jmp"
# The jbe is itself a branch target (from 6), so its flags need not come from
# the cmp before it: not a guard.
.intel_syntax noprefix
.text
.globl sw
sw:
  test esi, esi
  jne 8f
  cmp edi, 2
  ja 9f
7: mov eax, edi
  lea rdx, [rip + T]
  movsxd rax, dword ptr [rdx + rax*4]
  add rax, rdx
  jmp rax
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
8: cmp esi, 5
  je 6f
  cmp edi, 1
6: jbe 7b
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
