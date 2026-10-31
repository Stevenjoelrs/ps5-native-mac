# EXPECT: exit 0, ""
# The guard's taken edge loops through a shared body after the index copy and
# re-enters the same guard. A local interval check calls this a gap; CFG reach
# proves the edge cannot reach the dispatch without re-running the guard.
# EXPECT-NOT-ERR: does not dominate the jmp
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  mov eax, edi
  mov edx, eax
body:
  add edi, 1
  cmp eax, 3
  ja body
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rdx*4]
  add rax, rcx
  jmp rax
case0:
  mov eax, 11
  ret
case1:
  mov eax, 12
  ret
case2:
  mov eax, 13
  ret
case3:
  mov eax, 14
  ret
.section .rodata
.p2align 2
T:
  .long case0-T, case1-T, case2-T, case3-T
