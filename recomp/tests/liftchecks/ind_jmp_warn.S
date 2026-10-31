# EXPECT: exit 0, "jump table not recognised for indirect jmp"
.intel_syntax noprefix
.text
.globl tramp
tramp:
  mov rax, qword ptr [rdi]
  jmp rax
