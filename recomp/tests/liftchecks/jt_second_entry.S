# EXPECT: exit 2, "does not dominate the jmp"
# A second path enters below the guard with an unchecked index.
.intel_syntax noprefix
.text
.globl sw
sw:
  test esi, esi
  jne 8f
  cmp edi, 2
  ja 9f
7: lea rdx, [rip + T]
  movsxd rax, dword ptr [rdx + rdi*4]
  add rax, rdx
  jmp rax
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
8: mov edi, esi
  jmp 7b
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
