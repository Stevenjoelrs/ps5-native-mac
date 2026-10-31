# EXPECT: exit 0, ""
# A table base can be hoisted into a predecessor that jumps over the dispatch
# setup. The predecessor edge must be transparent to jump-table discovery.
# (This mirrors libc's 0x1059 LEA -> 0x1060 JMP -> 0x108f sequence.)
# EXPECT-NOT-ERR: jump table not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  cmp edi, 2
  ja default
  lea rax, [rip + T]
  jmp dispatch
dispatch:
  movsxd rcx, dword ptr [rax + rdi*4]
  add rcx, rax
  jmp rcx
case0:
  mov eax, 11
  ret
case1:
  mov eax, 12
  ret
case2:
  mov eax, 13
  ret
default:
  xor eax, eax
  ret
.section .rodata
.p2align 2
T:
  .long case0-T, case1-T, case2-T
