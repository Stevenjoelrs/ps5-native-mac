# A function may reach a shared block below its declared entry address.
# Entering the address-sorted first block skips the initial value and returns 35.
.intel_syntax noprefix
.text
.Lshared:
  add eax, 35
  ret
.p2align 4
.globl backward_entry
.type backward_entry,@function
backward_entry:
  mov eax, 7
  jmp .Lshared
.size backward_entry, .-backward_entry
