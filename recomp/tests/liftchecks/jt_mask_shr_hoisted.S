# EXPECT: exit 0, ""
# libfmod 0xa39c8 shape: the table base `lea r10, [rip + T]` is hoisted above a
# loop the linear walk cannot cross (padding before the loop head), and the
# index has no cmp/ja guard: `and r11d, 0x7fff; mov ebx, r11d; shr ebx, 13`
# bounds it to 0..3 ((0x7fff >> 13) + 1 = 4 entries). The and plays the guard.
# EXPECT-NOT-ERR: not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-NOT-ERR: speculative
# EXPECT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  lea r10, [rip + T]
  xor eax, eax
  mov r11d, edi
  jmp 5f
.p2align 4
4: add r11d, 0x1234
  dec esi
  jz 9f
5: and r11d, 0x7fff
  mov ebx, r11d
  shr ebx, 13
  movsxd rbx, dword ptr [r10 + rbx*4]
  add rbx, r10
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
