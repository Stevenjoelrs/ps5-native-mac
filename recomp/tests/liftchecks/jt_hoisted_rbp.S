# EXPECT: exit 0, ""
# libfmod 0x83fe8 shape: frame pointer omitted, `lea rbp, [rip + T]` hoisted
# above the loop; `cmp ecx, 3; ja; movsxd rdx, [rbp + rcx*4]; add rdx, rbp`.
# rbp is a general register here; provenHoistedBase still rejects any other
# write to it (push is a read).
# EXPECT-NOT-ERR: not recognised
# EXPECT-NOT-ERR: speculative
# EXPECT-C: switch \(t[0-9]+ - rb\)
.intel_syntax noprefix
.text
.globl sw
sw:
  push rbp
  lea rbp, [rip + T]
  xor eax, eax
  mov ecx, edi
  jmp 5f
.p2align 4
4: inc ecx
  dec esi
  jz 9f
5: cmp ecx, 3
  ja 4b
  movsxd rdx, dword ptr [rbp + rcx*4]
  add rdx, rbp
  jmp rdx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
6: add eax, 13
  jmp 4b
9: pop rbp
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T, 6b-T
