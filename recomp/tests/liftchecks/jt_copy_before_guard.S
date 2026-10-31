# EXPECT: exit 0, ""
# Silent Hill sub_25e22d0 shape: the index is copied (mov edx, ebx) BEFORE the
# guard, which checks the source (cmp ebx, 2; ja). edx == ebx at the cmp, so the
# table is bounded at 3; unbounded it would read on into the next table.
# EXPECT-NOT-ERR: no proven bound
# EXPECT-NOT-ERR: does not dominate
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  mov ebx, edi
  mov edx, ebx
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
U: .long 1b-U, 9b-U, 9b-U, 9b-U
