# EXPECT: exit 0, "not proven"
# The jt_base_caller_saved shape, but the loop calls out: the call clobbers the
# caller-saved base rsi on the back edge, so the hoisted lea proves nothing at
# the jmp and the dispatch stays a function-table dispatch (warning).
.intel_syntax noprefix
.text
.globl sw
sw:
  push rbx
  xor ebx, ebx
  lea rsi, [rip + T]
  xor r11d, r11d
  jmp 5f
4: mov edi, ecx
  call g
  add ebx, eax
  inc r11
  cmp r11, 8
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
1: add ebx, 10
  jmp 4b
2: add ebx, 11
  jmp 4b
3: add ebx, 12
  jmp 4b
9: mov eax, ebx
  pop rbx
  ret
.globl g
g:
  mov eax, edi
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
