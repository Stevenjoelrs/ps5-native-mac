# EXPECT: exit 0, ""
# Escaping frame: its rsp accesses must keep barriers (RD/WR, not SRD/SWR).
# EXPECT-C: [^S]WR32\(\(uint64_t\)\(rsp
# EXPECT-C: [^S]RD32\(\(uint64_t\)\(rsp
# EXPECT-NOT-C: S(RD|WR)32\(\(uint64_t\)\(rsp
# Private frame keeps the fast path.
# EXPECT-C: SWR16\(\(uint64_t\)\(rsp
# Frame pointer reused as a data pointer: rbp accesses must keep barriers.
# EXPECT-C: [^S]RD8\(\(uint64_t\)\(rbp
# EXPECT-NOT-C: SRD8\(\(uint64_t\)\(rbp
# Shrink-wrapped frame whose rbp-derived address escapes.
# EXPECT-C: [^S]WR64\(\(uint64_t\)\(rsp
.intel_syntax noprefix
.text
.globl escapes
escapes:
  sub rsp, 24
  mov dword ptr [rsp + 8], 1
  lea rdi, [rsp + 8]
  call sink
  mov eax, dword ptr [rsp + 8]
  add rsp, 24
  ret
.globl private_frame
private_frame:
  sub rsp, 24
  mov word ptr [rsp + 8], 7
  movzx eax, word ptr [rsp + 8]
  add rsp, 24
  ret
.globl rbp_reused
rbp_reused:
  push rbp
  mov rbp, rsp
  mov rbp, rdi
  mov al, byte ptr [rbp + 8]
  pop rbp
  ret
.globl shrinkwrap
shrinkwrap:
  test rdi, rdi
  je 1f
  push rbp
  mov rbp, rsp
  sub rsp, 16
  mov qword ptr [rsp], rdi
  mov rdi, rbp
  call sink
  leave
1: ret
.globl sink
sink:
  ret
