# EXPECT: exit 0, ""
# clang shape: guard on edi, index copied to eax before the load: bound 3 is proven.
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  cmp edi, 2
  ja 9f
  mov eax, edi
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
