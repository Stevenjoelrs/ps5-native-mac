# EXPECT: exit 0, "took 3 speculative entries"
# eboot 0x1960018 shape (UTF-8 encoder): hoisted base, index from `lea edx,
# [rcx - 1]` with no bound. After explore() proves the base, entries are kept
# while they are instruction boundaries inside this function; the 4th points at
# sw2 (another function) and ends the table. The loop head is entered only
# by a branch (after the ret and padding), so the linear walk cannot see the lea. Other values still dispatch
# through the function table.
# EXPECT-NOT-ERR: overlapping
# EXPECT-NOT-ERR: error:
# EXPECT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  lea r10, [rip + T]
  xor eax, eax
  mov ecx, edi
  test esi, esi
  jnz 4f
  ret
.p2align 5
4: inc ecx
  dec esi
  jz 9f
5: lea edx, [rcx - 1]
  movsxd rbx, dword ptr [r10 + rdx*4]
  add rbx, r10
  jmp rbx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
9: ret
.globl sw2
sw2:
  mov eax, 7
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T, sw2-T, 1b-T
