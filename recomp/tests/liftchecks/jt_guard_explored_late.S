# EXPECT: exit 0, ""
# eboot 0x54b11d0 shape: a loop with the table base hoisted into r12. The first iteration
# enters the dispatch through `cmp rdi, 3; jbe load` and the fall-through jumps forward into the
# loop body; later iterations reach it through the `cmp rdi, 3; ja` guard right above the load.
# Exploration reaches the load (jbe target) before the guard's block, so the table only resolves
# when the indirect jmp is retried once the whole function is explored.
# EXPECT-NOT-ERR: jump table not recognised
# EXPECT-NOT-ERR: does not dominate
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  push r12
  lea r12, [rip + T]
  xor edx, edx
  mov rdi, rsi
  cmp rdi, 3
  jbe 5f
  jmp 4f
1: mov eax, 10
  jmp 4f
2: mov eax, 11
  jmp 4f
3: mov eax, 12
4: inc rdx
  cmp rdx, 8
  jge 6f
  mov rdi, rdx
  cmp rdi, 3
  ja 4b
5: movsxd rcx, dword ptr [r12 + 4*rdi]
  add rcx, r12
  jmp rcx
6: pop r12
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T, 6b-T
