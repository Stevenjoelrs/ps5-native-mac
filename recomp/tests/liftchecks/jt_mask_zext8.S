# EXPECT: exit 0, ""
# eboot 0x139d9cb shape: `and r10b, 3; movzx r11d, r10b` bounds the index of a
# hoisted-base table to 0..3: the movzx zero-extends the masked byte.
# EXPECT-NOT-ERR: not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-NOT-ERR: speculative
# EXPECT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  lea r9, [rip + T]
  xor eax, eax
  mov ecx, edi
  jmp 5f
.p2align 4
4: inc ecx
  dec esi
  jz 9f
5: mov r10d, ecx
  and r10b, 3
  movzx r11d, r10b
  movsxd rbx, dword ptr [r9 + r11*4]
  mov r11, rcx
  add rbx, r9
  jmp rbx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
6: add eax, 13
  jmp 4b
9: ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T, 6b-T
