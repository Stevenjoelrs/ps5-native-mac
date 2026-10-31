# EXPECT: exit 0, "jump table not recognised for indirect jmp"
# The copy of the base is overwritten before the movsxd: not a relative jump table.
# EXPECT-NOT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  mov ecx, esi
  cmp rcx, 2
  ja 9f
  lea rdx, [rip + T]
  mov rsi, rdx
  mov rsi, qword ptr [rdi]
  movsxd rdx, dword ptr [rdx + rcx*4]
  mov eax, r14d
  add rdx, rsi
  jmp rdx
9: xor eax, eax
  ret
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
