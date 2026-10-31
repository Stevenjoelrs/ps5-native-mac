# EXPECT: exit 0, "has no proven bound"
# The copy source is rewritten between the copy and the guard: no equivalence.
.intel_syntax noprefix
.text
.globl sw
sw:
  mov edx, ebx
  add ebx, 1
  cmp ebx, 2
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
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
