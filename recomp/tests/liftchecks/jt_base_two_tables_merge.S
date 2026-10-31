# EXPECT: exit 0, "not proven"
# Like jt_base_two_tables, but both leas (different tables T and U) reach the
# dispatch: the base at the jmp is not one value, so it stays a function-table
# dispatch (warning) and no table is read.
# EXPECT-NOT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  push r14
  xor eax, eax
  test esi, esi
  je 7f
  lea r14, [rip + U]
  jmp 6f
7: lea r14, [rip + T]
6: xor r11d, r11d
  jmp 5f
4: add eax, edx
  inc r11
  cmp r11, rdi
  je 8f
5: mov ecx, r11d
  and ecx, 3
  mov edx, ecx
  cmp ecx, 2
  ja 4b
  movsxd rcx, dword ptr [r14 + rcx*4]
  add rcx, r14
  jmp rcx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
8: pop r14
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
U: .long 3b-U, 2b-U, 1b-U
