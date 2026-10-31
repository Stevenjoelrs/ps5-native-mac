# Indirect tail calls (jmp reg / jmp [mem]) must not grow the host stack.
# ping(n) bounces n times between ping and pong through register/memory jumps.
.intel_syntax noprefix
.text
.globl ping
ping:
  dec rdi
  jz 1f
  lea rax, [rip + pong]
  jmp rax
1: mov eax, 42
  ret
.globl pong
pong:
  lea rax, [rip + ptr_ping]
  jmp qword ptr [rax]
.section .data.rel.ro,"aw"
.p2align 3
ptr_ping: .quad ping
