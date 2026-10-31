# EXPECT: exit 0, "jump table not recognised for indirect jmp"
# Review RC-EBOOT-DIAG #1: the add-form table load `movsxd rax, [rcx+idx*4]; add rax, rcx`
# only holds when nothing writes rax between the movsxd and the add. Here rax is
# reloaded with a function pointer first, so `jmp rax` is a tail call, not a switch.
# EXPECT-NOT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  mov eax, esi
  cmp rax, 2
  ja 9f
  lea rcx, [rip + T]
  movsxd rax, dword ptr [rcx + rax*4]
  mov rax, qword ptr [rdi]
  add rax, rcx
  jmp rax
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
