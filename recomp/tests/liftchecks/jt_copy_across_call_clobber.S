# EXPECT: exit 0, "has no proven bound"
# Same shape with the copy in edx, which a call clobbers (caller-saved).
.intel_syntax noprefix
.text
.globl sw
sw:
  push rbx
  mov ebx, edi
  movzx edx, bl
  call g
  cmp bl, 2
  ja 9f
  lea rax, [rip + T]
  movsxd rcx, dword ptr [rax + rdx*4]
  add rcx, rax
  jmp rcx
1: mov eax, 10
  jmp 8f
2: mov eax, 11
  jmp 8f
3: mov eax, 12
  jmp 8f
9: xor eax, eax
8: pop rbx
  ret
.globl g
g:
  mov eax, 1
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
