# EXPECT: exit 0, ""
# Silent Hill sub_40b1ed0 shape: `movzx r12d, bl`, a call, then `cmp bl, 2; ja`
# and the table indexed by r12. rbx and r12 are SysV callee-saved, so the call
# keeps r12 == zext(bl) and the byte guard bounds the table at 3.
# EXPECT-NOT-ERR: no proven bound
# EXPECT-NOT-ERR: does not dominate
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  push rbx
  push r12
  mov ebx, edi
  movzx r12d, bl
  mov edi, r12d
  call g
  test al, al
  je 9f
  cmp bl, 2
  ja 9f
  lea rax, [rip + T]
  movsxd rcx, dword ptr [rax + r12*4]
  add rcx, rax
  jmp rcx
1: mov eax, 10
  jmp 8f
2: mov eax, 11
  jmp 8f
3: mov eax, 12
  jmp 8f
9: xor eax, eax
8: pop r12
  pop rbx
  ret
.globl g
g:
  mov eax, 1
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
U: .long 1b-U, 9b-U, 9b-U, 9b-U
