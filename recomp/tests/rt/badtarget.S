# Unknown indirect targets must abort with a diagnostic (never interpret / guess).
.intel_syntax noprefix
.text
.globl jmp_mid
jmp_mid:
  lea rax, [rip + target]
  add rax, 1
  jmp rax
.globl call_mid
call_mid:
  push rbx
  lea rax, [rip + target]
  add rax, 1
  call rax
  pop rbx
  ret
.globl target
target:
  nop
  mov eax, 7
  ret
