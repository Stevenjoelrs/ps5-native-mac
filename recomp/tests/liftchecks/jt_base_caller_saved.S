# EXPECT: exit 0, ""
# Eboot 0x49b0b86 shape: a caller-saved table base `lea rsi, [rip + T]` is
# hoisted above a loop with no call; the loop head is entered by `jmp` and the
# dispatch `movsxd rcx, [rsi+rcx*4]; add rcx, rsi; jmp rcx` (eboot 0x49b0c23)
# sits after more than the linear-walk window. Every path from the lea to the
# jmp leaves rsi alone, so it is still a jump table.
# EXPECT-NOT-ERR: jump table not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  xor eax, eax
  lea rsi, [rip + T]
  xor r11d, r11d
  jmp 5f
4: add eax, edx
  inc r11
  cmp r11, rdi
  je 9f
5: mov ecx, r11d
  and ecx, 3
  mov edx, ecx
  shl edx, 1
  add edx, 1
  xor edx, 5
  sub edx, 1
  shr edx, 1
  add edx, 2
  imul edx, edx, 3
  xor edx, ecx
  and edx, 0x7f
  or edx, 1
  add edx, ecx
  sub edx, 1
  shl edx, 2
  shr edx, 1
  add edx, 3
  xor edx, 2
  and edx, 0xff
  add edx, 4
  sub edx, 2
  cmp ecx, 2
  ja 4b
  movsxd rcx, dword ptr [rsi + rcx*4]
  add rcx, rsi
  jmp rcx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
9: ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
