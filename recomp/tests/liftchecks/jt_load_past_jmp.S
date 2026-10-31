# EXPECT: exit 0, "jump table not recognised for indirect jmp"
# A case block of a switch ends in a function-pointer tail call `mov rax, [rdi+8];
# jmp rax`. Scanning back from that jmp must stop at the write to rax (and at the
# switch's own `jmp rax`), not take the switch's `movsxd; add` as its table load:
# that made it a second "table" whose guarded range the real table's targets enter
# (Silent Hill 0x4a3f836, 0x55cf683, 0x55cf69c) and would have lifted the tail call
# as a switch over the wrong targets.
# EXPECT-NOT-ERR: does not dominate
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: RECOMP_TAIL\(recomp_resolve\(c, _tgt_[0-9]+, 
.intel_syntax noprefix
.text
.globl sw
sw:
  mov eax, esi
  cmp rax, 2
  ja 9f
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rax*4]
  add rax, rcx
  jmp rax
1: mov rax, qword ptr [rdi]
  mov rax, qword ptr [rax + 0x38]
  jmp rax
2: mov rax, qword ptr [rdi + 8]
  test rax, rax
  je 9f
  jmp rax
3: mov eax, 12
  ret
9: xor eax, eax
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
