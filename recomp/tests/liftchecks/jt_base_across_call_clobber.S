# EXPECT: exit 0, "jump table not recognised for indirect jmp"
# The same with the base in rdx, which the call clobbers (caller-saved): the
# lea before the call says nothing about rdx at the movsxd.
.intel_syntax noprefix
.text
.globl sw
sw:
  push rbx
  mov ebx, edi
  lea rdx, [rip + T]
  mov edi, ebx
  call g
  mov ecx, eax
  cmp rcx, 2
  ja 9f
  movsxd rcx, dword ptr [rdx + rcx*4]
  add rcx, rdx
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
  mov eax, edi
  and eax, 1
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
