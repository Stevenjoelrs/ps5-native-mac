# EXPECT: exit 0, "took 2 valid entries"
# An unproven jump table (guard on esi, index rdi) stops before the next
# referenced data address: T2 belongs to sw2. Its entries are relative to T2,
# so read from T1's base they point 8 bytes early (still decodable nops here);
# in the Silent Hill eboot such junk targets landed inside instructions and
# produced the bulk of the 677 overlap diagnostics.
# EXPECT-NOT-ERR: overlapping
.intel_syntax noprefix
.text
.globl sw1
sw1:
  cmp esi, 1
  ja 9f
  lea rdx, [rip + T1]
  movsxd rax, dword ptr [rdx + rdi*4]
  add rax, rdx
  jmp rax
1: mov eax, 10
  ret
2: mov eax, 11
  ret
9: xor eax, eax
  ret
.globl sw2
sw2:
  cmp edi, 1
  ja 8f
  lea rcx, [rip + T2]
  movsxd rax, dword ptr [rcx + rdi*4]
  add rax, rcx
  jmp rax
.fill 8, 1, 0x90
5: mov eax, 20
  ret
.fill 8, 1, 0x90
6: mov eax, 21
  ret
8: xor eax, eax
  ret
.section .rodata
.p2align 2
T1: .long 1b-T1, 2b-T1
T2: .long 5b-T2, 6b-T2
.long 0x40000000
