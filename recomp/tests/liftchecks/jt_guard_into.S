# EXPECT: exit 0, "has no proven bound"
# `ja` jumps INTO the table code, so it guards nothing.
.intel_syntax noprefix
.text
.globl sw
sw:
  cmp edi, 1
  ja 5f
5: lea rdx, [rip + T]
  movsxd rax, dword ptr [rdx + rdi*4]
  add rax, rdx
  jmp rax
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
