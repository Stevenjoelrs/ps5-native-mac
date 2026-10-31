# EXPECT: exit 2, "does not dominate the jmp"
# Copy before the guard, but a second path enters at the cmp with edx != ebx:
# the bound on ebx says nothing about edx there.
.intel_syntax noprefix
.text
.globl sw
sw:
  test esi, esi
  jne 8f
  mov edx, ebx
7: cmp ebx, 2
  ja 9f
  mov eax, edx
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rax*4]
  add rax, rcx
  jmp rax
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
8: mov edx, edi
  jmp 7b
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
