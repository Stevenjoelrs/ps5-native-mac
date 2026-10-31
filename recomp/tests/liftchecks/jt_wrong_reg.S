# EXPECT: exit 0, "has no proven bound"
# The cmp guards esi but the table is indexed by rdi: no bound may be inferred
# (HEAD 68eec3a took count 3 from it, silently dropping case 3).
.intel_syntax noprefix
.text
.globl sw
sw:
  cmp esi, 2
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
4: mov eax, 13
  ret
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T, 4b-T
