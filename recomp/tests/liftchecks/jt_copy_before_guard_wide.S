# EXPECT: exit 0, "has no proven bound"
# A 64-bit copy (mov rdx, rbx) of a register whose guard compares only the low
# 32 bits (cmp ebx, 2): rdx's high half is unbounded.
.intel_syntax noprefix
.text
.globl sw
sw:
  mov rdx, rbx
  cmp ebx, 2
  ja 9f
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rdx*4]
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
