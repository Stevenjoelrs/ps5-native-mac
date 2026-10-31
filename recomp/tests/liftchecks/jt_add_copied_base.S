# EXPECT: exit 0, ""
# clang form of a relative table (eboot 0x4fe0c9c and 17 more): the base is copied
# (`mov rsi, rdx`) and the movsxd overwrites its own base register; the add uses the copy.
# 4609cda required the movsxd base to be the add operand and dispatched these.
# EXPECT-NOT-ERR: jump table not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto L_[0-9a-f]+;
.intel_syntax noprefix
.text
.globl sw
sw:
  mov ecx, esi
  cmp rcx, 2
  ja 9f
  lea rdx, [rip + T]
  mov rsi, rdx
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
