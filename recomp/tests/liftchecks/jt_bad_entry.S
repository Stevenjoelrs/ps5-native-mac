# EXPECT: exit 2, "of proven bound 4 is not code"
# A proven-bounded table with an entry that is not code must be a build error,
# not a silent fallback to function-table dispatch.
.intel_syntax noprefix
.text
.globl sw
sw:
  cmp edi, 3
  ja 9f
  lea rdx, [rip + T]
  movsxd rax, dword ptr [rdx + rdi*4]
  add rax, rdx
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
T: .long 1b-T, 2b-T, 3b-T, 0
