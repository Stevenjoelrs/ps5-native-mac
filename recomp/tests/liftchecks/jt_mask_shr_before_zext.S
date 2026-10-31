# EXPECT: exit 0, "took 2 speculative entries"
# Not a mask bound: `and r11b, 3; shr r11d, 1; movzx ebx, r11b` - the shr runs
# on the full register after the narrow and, so the byte the movzx takes holds
# bits 1..8 (up to 127). The hoisted-base table is then read speculatively: the
# entries up to the first one outside this function (sw2).
# EXPECT-NOT-ERR: error:
# EXPECT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  lea r10, [rip + T]
  xor eax, eax
  mov ecx, edi
  test esi, esi
  jnz 4f
  ret
.p2align 5
4: inc ecx
  dec esi
  jz 9f
5: mov r11d, ecx
  and r11b, 3
  shr r11d, 1
  movzx ebx, r11b
  movsxd rbx, dword ptr [r10 + rbx*4]
  add rbx, r10
  jmp rbx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
9: ret
.globl sw2
sw2:
  mov eax, 7
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, sw2-T, 1b-T
