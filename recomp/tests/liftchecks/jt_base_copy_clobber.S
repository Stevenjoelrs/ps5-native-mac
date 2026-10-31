# EXPECT: exit 0, "not proven"
# jt_base_copy, but the copy's source is written between the lea and the copy
# (`lea r12,[rip+T]; mov r12, rsi; mov r11, r12`): r11 does not hold T.
# EXPECT-NOT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  push r12
  xor eax, eax
  lea r12, [rip + T]
  mov r12, rsi
  mov r11, r12
  xor r10d, r10d
  jmp 5f
4: add eax, edx
  inc r10
  cmp r10, rdi
  je 8f
5: mov ecx, r10d
  and ecx, 3
  mov edx, ecx
  cmp ecx, 2
  ja 4b
  movsxd rcx, dword ptr [r11 + rcx*4]
  add rcx, r11
  jmp rcx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
8: pop r12
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
