# EXPECT: exit 0, ""
# Eboot 0x19ee40 / 0x15cde0c shape: two switches share the base register r14
# with different tables (lea r14,[rip+U] on one path, lea r14,[rip+T] hoisted
# above the loop that dispatches through T). The register has no unique lea in
# the function, so the base comes from the reaching definitions at the jmp:
# only the T lea reaches it, and the T dispatch is still a jump table.
# EXPECT-NOT-ERR: jump table not recognised
# EXPECT-NOT-ERR: no proven bound
# EXPECT-C: case 0x[0-9a-f]+ull: goto
.intel_syntax noprefix
.text
.globl sw
sw:
  push r14
  test esi, esi
  je 7f
  lea r14, [rip + U]
  cmp esi, 1
  ja 9f
  mov eax, esi
  movsxd rax, dword ptr [r14 + rax*4]
  add rax, r14
  jmp rax
6: mov eax, 20
  pop r14
  ret
7: xor eax, eax
  lea r14, [rip + T]
  xor r11d, r11d
  jmp 5f
4: add eax, edx
  inc r11
  cmp r11, rdi
  je 8f
5: mov ecx, r11d
  and ecx, 3
  mov edx, ecx
  cmp ecx, 2
  ja 4b
  movsxd rcx, dword ptr [r14 + rcx*4]
  add rcx, r14
  jmp rcx
1: add eax, 10
  jmp 4b
2: add eax, 11
  jmp 4b
3: add eax, 12
  jmp 4b
9: mov eax, 21
8: pop r14
  ret
.section .rodata
.p2align 2
T: .long 1b-T, 2b-T, 3b-T
U: .long 6b-U, 9b-U
