# Guest exceptions are delivered precisely through recomp_exception_hook (item RC-EXC-DE).
.intel_syntax noprefix
.text
.globl div_zero
div_zero:
  mov eax, 5
  xor ecx, ecx
  mov rdx, 77
  div ecx
  ret
.globl idiv_ovf
idiv_ovf:
  mov rax, 0
  mov rdx, 0x8000000000000000
  mov rcx, -1
  idiv rcx
  ret
.globl do_ud2
do_ud2:
  mov eax, 1
  ud2
.globl do_int41
# PS5 debug-assert break: #GP(0x41*8+2) at the int (a fault); resumable after it.
do_int41:
  mov eax, 1
  int 0x41
  add eax, 6
  ret
.globl do_int3n
# the two-byte `int 3` (CD 03) is the user #BP gate: a trap reported after it.
do_int3n:
  mov eax, 2
  .byte 0xcd, 0x03
  add eax, 6
  ret
.globl do_int4n
# `int 4` (CD 04) is the user #OF gate: a trap reported after it (FreeBSD T_OFLOW -> SIGFPE/FPE_INTOVF).
do_int4n:
  mov eax, 3
  .byte 0xcd, 0x04
  add eax, 6
  ret
.globl handler
handler:
  mov eax, 99
  ret
# call-to-next PC materialisation: returns (pc pushed) - (address of the label) = 0
.globl getpc_delta
getpc_delta:
  call 1f
1: pop rax
  lea rcx, [rip + 1b]
  sub rax, rcx
  ret
