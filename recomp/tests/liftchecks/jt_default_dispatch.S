# EXPECT: exit 0, "is entered by a branch at"
# Review RC-EBOOT-DIAG #3: an unbounded table whose load..jmp range is also entered from
# elsewhere (here `jmp 7f` with a function pointer in rax). Values that are not table
# entries must dispatch through the function table (a tail call when they are a function
# entry, a loud abort otherwise), never recomp_bad_jump on a correct tail call.
# EXPECT-C: ^    default:$
# EXPECT-C: RECOMP_TAIL\(recomp_resolve\(c, _tgt_[0-9]+, 
# EXPECT-NOT-C: recomp_bad_jump
.intel_syntax noprefix
.text
.globl sw
sw:
  test rdx, rdx
  jne 5f
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rsi*4]
  add rax, rcx
7: jmp rax
5: mov rax, qword ptr [rdi]
  jmp 7b
1: mov eax, 10
  ret
2: mov eax, 11
  ret
3: mov eax, 12
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
.p2align 3
U: .quad 0
.text
use_u:
  mov rax, qword ptr [rip + U]
  ret
