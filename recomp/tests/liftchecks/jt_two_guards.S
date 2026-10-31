# EXPECT: exit 0, ""
# clang shape (Silent Hill eboot, 40 sites): a second path re-checks the index
# with its own `cmp; jbe` straight into the shared table dispatch. Both guards
# bound rdi to 3 entries, so the bound holds on every path into (guard, jmp].
# EXPECT-NOT-ERR: does not dominate
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto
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
8: mov edi, esi
  cmp edi, 1
  jbe 7b
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
