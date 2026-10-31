# EXPECT: exit 0, ""
# Eboot 0x53ed738 shape: the table base `lea r12, [rip+T]` is hoisted above a
# loop whose body calls out before `movsxd rcx, [r12+rcx*4]; add rcx, r12; jmp
# rcx`. r12 is callee-saved, so the base survives the call: still a jump table.
# EXPECT-NOT-ERR: jump table not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  push r12
  push rbx
  mov ebx, edi
  lea r12, [rip + T]
5: mov edi, ebx
  call g
  mov ecx, eax
  cmp rcx, 2
  ja 9f
  movsxd rcx, dword ptr [r12 + rcx*4]
  add rcx, r12
  jmp rcx
1: dec ebx
  jne 5b
  jmp 9f
2: mov eax, 11
  jmp 8f
3: mov eax, 12
  jmp 8f
9: xor eax, eax
8: pop rbx
  pop r12
  ret
.globl g
g:
  mov eax, edi
  and eax, 1
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
