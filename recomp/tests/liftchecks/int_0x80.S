# EXPECT: exit 2, "int 0x80 (FreeBSD ia32 syscall gate) has no defined PS5 64-bit semantics"
.intel_syntax noprefix
.text
.globl f
f:
  int 0x80
  ret
