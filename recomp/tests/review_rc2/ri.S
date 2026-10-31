# review RC-2 integer adversarial snippets. Signature (val, count, flags_in, src, sel, mask):
# sel=0 -> rax = result register, sel!=0 -> rax = RFLAGS & mask.
.intel_syntax noprefix
.text
.macro SH name, insn
.globl \name
\name:
  mov r10, rcx
  mov rax, rdi
  mov rcx, rsi
  push rdx
  popfq
  \insn
  pushfq
  pop rdx
  test r8, r8
  jz 1f
  mov rax, rdx
  and rax, r9
1: ret
.endm
SH rcl8, "rcl al, cl"
SH rcl16, "rcl ax, cl"
SH rcl32, "rcl eax, cl"
SH rcl64, "rcl rax, cl"
SH rcr8, "rcr al, cl"
SH rcr16, "rcr ax, cl"
SH rcr32, "rcr eax, cl"
SH rcr64, "rcr rax, cl"
SH rclh, "rcl ah, cl"
SH shld16, "shld ax, r10w, cl"
SH shld32, "shld eax, r10d, cl"
SH shld64, "shld rax, r10, cl"
SH shrd16, "shrd ax, r10w, cl"
SH shrd32, "shrd eax, r10d, cl"
SH shrd64, "shrd rax, r10, cl"
SH shld32i31, "shld eax, r10d, 31"
SH shld32i32, "shld eax, r10d, 32"
SH shrd64i63, "shrd rax, r10, 63"
SH shrd16i16, "shrd ax, r10w, 16"
SH rcl8i9, "rcl al, 9"
SH rcr16i17, "rcr ax, 17"
SH rcl32i32, "rcl eax, 32"
SH rcl8i1, "rcl al, 1"
SH rcr8i1, "rcr al, 1"
SH adcx32, "adcx eax, r10d"
SH adcx64, "adcx rax, r10"
SH adox32, "adox eax, r10d"
SH adox64, "adox rax, r10"
SH movbe16, "movbe ax, [rsp-8]"
SH cmpxr32, "cmpxchg r10d, ecx"
SH cmpxr8h, "cmpxchg ah, cl"
SH cmpxr64, "cmpxchg r10, rcx"
SH xaddr32, "xadd eax, r10d"
SH xaddself, "xadd eax, eax"
SH sahf_, "sahf"
SH lahf_, "lahf"

# popf/pushf round trip: IF must survive (CPL3 IOPL0 popf leaves IF alone)
.globl popf_if
popf_if:
  pushfq
  pop rax
  push rax
  popfq
  pushfq
  pop rax
  and eax, 0x200
  ret
# 16-bit popf: load low 16 bits of rdi, return full rflags & rsi
.globl popfw_
popfw_:
  push di
  popfw
  pushfq
  pop rax
  and rax, rsi
  ret
# 16-bit pushf: flags from rdi, returns the 16-bit image and the rsp delta check
.globl pushfw_
pushfw_:
  mov r11, rsp
  push rdi
  popfq
  pushfw
  pop ax
  movzx eax, ax
  sub r11, rsp
  shl r11, 32
  or rax, r11
  and rax, rsi
  ret

# bit string: 64-byte buffer of pattern at rsp-..; op [buf+32], reg = rdi (offset); returns checksum*2+cf
.macro BTS name, insn, reg
.globl \name
\name:
  sub rsp, 128
  mov rax, 0x0123456789abcdef
  mov rcx, 0
2: mov [rsp+rcx*8], rax
  rol rax, 7
  inc rcx
  cmp rcx, 16
  jb 2b
  lea r10, [rsp+64]
  add r10, rsi           # misalignment of the base
  mov \reg, rdi
  \insn
  setc dl
  movzx edx, dl
  xor rax, rax
  mov rcx, 0
3: mov r11, [rsp+rcx*8]
  imul rax, rax, 31
  add rax, r11
  inc rcx
  cmp rcx, 16
  jb 3b
  shl rax, 1
  or rax, rdx
  add rsp, 128
  ret
.endm
BTS bts64, "bts qword ptr [r10], r8", r8
BTS btr32, "btr dword ptr [r10], r8d", r8
BTS btc16, "btc word ptr [r10], r8w", r8
BTS bt16, "bt word ptr [r10], r8w", r8
BTS lbts64, "lock bts qword ptr [r10], r8", r8
BTS lbtr32, "lock btr dword ptr [r10], r8d", r8
BTS lbtc16, "lock btc word ptr [r10], r8w", r8

# cmpxchg8b/16b at buf+rdi (rdi = misalignment); rsi selects compare equal (1) or not
.globl cx8b
cx8b:
  push rbx
  sub rsp, 64
  mov rax, 0x1111111122222222
  mov [rsp+16], rax
  mov [rsp+24], rax
  lea r10, [rsp+16]
  add r10, rdi
  mov rax, [r10]
  mov rdx, rax
  shr rdx, 32
  test rsi, rsi
  jnz 4f
  inc eax
4: mov rbx, 0x5555555533333333
  mov rcx, 0x7777777744444444
  cmpxchg8b [r10]
  setz cl
  movzx ecx, cl
  xor rax, rdx
  xor rax, [rsp+16]
  xor rax, [rsp+24]
  shl rax, 1
  or rax, rcx
  add rsp, 64
  pop rbx
  ret

# enter 24, level (rdi selects 0/1/2/3 via separate entry points)
.macro ENT name, lvl
.globl \name
\name:
  mov r11, rsp
  sub rsp, 256
  lea rbp, [rsp+128]
  mov qword ptr [rbp-8], 0x1000
  mov qword ptr [rbp-16], 0x2000
  mov qword ptr [rbp-24], 0x3000
  mov r10, rsp
  enter 24, \lvl
  mov rax, r10
  sub rax, rsp
  mov rcx, r10
  sub rcx, rbp
  shl rcx, 16
  or rax, rcx
  mov rcx, [rbp]
  sub rcx, r10
  shl rcx, 32
  xor rax, rcx
  mov rcx, [rbp-8]
  xor rax, rcx
  mov rcx, [rbp-16]
  rol rcx, 9
  xor rax, rcx
  mov rcx, [rbp-24]
  sub rcx, r10
  rol rcx, 40
  xor rax, rcx
  mov rsp, r11
  ret
.endm
ENT enter0, 0
ENT enter1, 1
ENT enter2, 2
ENT enter3, 3
ENT enter33, 33
