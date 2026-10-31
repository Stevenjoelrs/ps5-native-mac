# x87 state images, #MF, BCD, and system instructions through the lifter (item RC-X87, RC-SYS,
# RC-SYSCALL, XSAVE). Expected values are hand-derived from the SDM/APM layouts (run_rt.sh).
.intel_syntax noprefix
.text

# FNSTENV after fld1; fldz: returns tag word | (fsw << 16) | (fcw_after << 32)
# tags: R7 = 1.0 (valid 00), R6 = 0.0 (zero 01), others empty (11) -> 0x1FFF; fsw TOP=6 -> 0x3000
.globl env_tags
env_tags:
  fninit
  fld1
  fldz
  sub rsp, 32
  fnstenv [rsp]
  movzx eax, word ptr [rsp + 8]
  movzx ecx, word ptr [rsp + 4]
  shl rcx, 16
  or rax, rcx
  fnstcw word ptr [rsp + 28]
  movzx ecx, word ptr [rsp + 28]
  shl rcx, 32
  or rax, rcx
  add rsp, 32
  fninit
  ret

# FNSTENV / FLDENV round trip changes nothing observable: returns fsw after
.globl env_roundtrip
env_roundtrip:
  fninit
  fld1
  fld1
  faddp st(1), st
  sub rsp, 32
  fnstenv [rsp]
  fninit
  fldenv [rsp]
  fistp dword ptr [rsp]
  mov eax, dword ptr [rsp]
  add rsp, 32
  ret

# FXSAVE64 image fields: FCW | FSW<<16 | abridged FTW<<32 | FOP<<40 (after fld1; fsqrt)
# fsqrt = D9 FA -> FOP = 0x1FA; FTW: R7 valid -> 0x80; FSW TOP=7 -> 0x3800
.globl fxsave_fields
fxsave_fields:
  fninit
  fld1
  fsqrt
  push rbp
  mov rbp, rsp
  sub rsp, 1024
  and rsp, -64
  fxsave64 [rsp]
  movzx eax, word ptr [rsp]
  movzx ecx, word ptr [rsp + 2]
  shl rcx, 16
  or rax, rcx
  movzx ecx, byte ptr [rsp + 4]
  shl rcx, 32
  or rax, rcx
  movzx ecx, word ptr [rsp + 6]
  shl rcx, 40
  or rax, rcx
  mov rsp, rbp
  pop rbp
  fninit
  ret

# FXSAVE / FXRSTOR round trip of xmm3 and ST0 and MXCSR; returns (int)ST0 + xmm3.low32 + (mxcsr==0x9fc0)
.globl fxrstor_rt
fxrstor_rt:
  fninit
  push rbp
  mov rbp, rsp
  sub rsp, 1024
  and rsp, -64
  mov eax, 1000
  movd xmm3, eax
  mov dword ptr [rsp + 600], 0x9fc0
  ldmxcsr [rsp + 600]
  mov dword ptr [rsp + 600], 7
  fild dword ptr [rsp + 600]
  fxsave [rsp]
  fninit
  pxor xmm3, xmm3
  mov dword ptr [rsp + 600], 0x1f80
  ldmxcsr [rsp + 600]
  fxrstor [rsp]
  fistp dword ptr [rsp + 600]
  mov eax, dword ptr [rsp + 600]
  movd ecx, xmm3
  add eax, ecx
  stmxcsr [rsp + 600]
  cmp dword ptr [rsp + 600], 0x9fc0
  sete cl
  movzx ecx, cl
  add eax, ecx
  mov dword ptr [rsp + 600], 0x1f80
  ldmxcsr [rsp + 600]
  mov rsp, rbp
  pop rbp
  ret

# FXRSTOR with a reserved MXCSR bit -> #GP(0) before any state change (handler resumes)
.globl fxrstor_gp
fxrstor_gp:
  lea rcx, [rip + fxbuf]
  fxsave [rcx]
  mov dword ptr [rcx + 24], 0x80000
  mov eax, 5
  fxrstor [rcx]
  ret
# FXSAVE to a misaligned address -> #GP(0)
.globl fxsave_misaligned
fxsave_misaligned:
  lea rcx, [rip + fxbuf + 8]
  mov eax, 6
  fxsave [rcx]
  ret
# WRFSBASE with a non-canonical address -> #GP(0)
.globl fsbase_gp
fsbase_gp:
  mov rdi, 0x0001000000000000
  mov eax, 4
  wrfsbase rdi
  ret

# XSAVE (rfbm = 7) / XRSTOR round trip of ymm2 upper half: returns ymm2 lane 4 (+ XSTATE_BV << 32)
.globl xsave_rt
xsave_rt:
  push rbp
  mov rbp, rsp
  sub rsp, 2048
  and rsp, -64
  vpxor xmm0, xmm0, xmm0
  mov ecx, 64
  lea rdi, [rsp]
1: mov qword ptr [rdi], 0
  add rdi, 8
  dec ecx
  jnz 1b
  mov eax, 1234
  vmovd xmm1, eax
  vpbroadcastd ymm2, xmm1
  mov eax, 7
  xor edx, edx
  xsave [rsp]
  vpxor ymm2, ymm2, ymm2
  mov eax, 7
  xor edx, edx
  xrstor [rsp]
  vextracti128 xmm1, ymm2, 1
  vmovd eax, xmm1
  mov rcx, qword ptr [rsp + 512]
  shl rcx, 32
  or rax, rcx
  vzeroupper
  mov rsp, rbp
  pop rbp
  ret

# FBSTP of 1234567890123 then FBLD back: returns low 64 bits of the BCD image xor (FBLD value != input)
.globl bcd_rt
bcd_rt:
  fninit
  sub rsp, 32
  mov rax, 1234567890123
  mov qword ptr [rsp], rax
  fild qword ptr [rsp]
  fbstp tbyte ptr [rsp + 8]
  fbld tbyte ptr [rsp + 8]
  fistp qword ptr [rsp + 16]
  mov rax, qword ptr [rsp + 8]
  mov rcx, qword ptr [rsp + 16]
  cmp rcx, qword ptr [rsp]
  setne cl
  movzx ecx, cl
  xor rax, rcx
  add rsp, 32
  ret

# Unmasked ZE: fdiv by zero sets ES; the next waiting instruction (fld1) raises #MF before executing.
.globl mf_pending
mf_pending:
  fninit
  lea rcx, [rip + fxbuf]
  mov word ptr [rcx], 0x037B     # ZM clear
  fldcw [rcx]
  fld1
  fldz
  fdivp st(1), st
  mov eax, 3
  fld1
  ret

# FSIN of 2^63 (out of range): C2 = 1, ST0 unchanged -> returns fsw & 0x400 | (ST0 == 2^63)
.globl fsin_range
fsin_range:
  fninit
  sub rsp, 16
  mov rax, 0x8000000000000000
  mov qword ptr [rsp], rax
  mov word ptr [rsp + 8], 0x403e
  fld tbyte ptr [rsp]
  fsin
  fnstsw ax
  and eax, 0x400
  fstp tbyte ptr [rsp]
  mov rcx, 0x8000000000000000
  cmp qword ptr [rsp], rcx
  sete cl
  movzx ecx, cl
  or eax, ecx
  add rsp, 16
  ret

# cpuid leaf edi: returns eax | (ebx << 32)
.globl do_cpuid
do_cpuid:
  push rbx
  mov eax, edi
  xor ecx, ecx
  cpuid
  shl rbx, 32
  or rax, rbx
  pop rbx
  ret
# cpuid leaf edi: returns ecx | (edx << 32)
.globl do_cpuid_cd
do_cpuid_cd:
  push rbx
  mov eax, edi
  xor ecx, ecx
  cpuid
  shl rdx, 32
  mov eax, ecx
  or rax, rdx
  pop rbx
  ret

.globl do_xgetbv
do_xgetbv:
  mov ecx, edi
  xgetbv
  shl rdx, 32
  or rax, rdx
  ret

# rdtsc twice, rdtscp: returns (t2 >= t1) | (tsc_aux << 8)
.globl do_rdtsc
do_rdtsc:
  rdtsc
  shl rdx, 32
  or rax, rdx
  mov rsi, rax
  rdtscp
  shl rdx, 32
  or rax, rdx
  cmp rax, rsi
  setae al
  movzx eax, al
  shl ecx, 8
  or eax, ecx
  ret

# wrfsbase / rdfsbase round trip
.globl do_fsbase
do_fsbase:
  rdfsbase rcx
  wrfsbase rdi
  rdfsbase rax
  wrfsbase rcx
  ret

# extrq xmm0, len=8 idx=4 on rdi: (rdi >> 4) & 0xff ; insertq: insert low 12 bits of rsi at bit 20 of rdi
.globl do_extrq
do_extrq:
  movq xmm0, rdi
  extrq xmm0, 8, 4
  movq rax, xmm0
  ret
.globl do_insertq
do_insertq:
  movq xmm0, rdi
  movq xmm1, rsi
  insertq xmm0, xmm1, 12, 20
  movq rax, xmm0
  ret

# syscall 42 (handler: rdi + rsi) and 43 (handler: EINVAL): returns rax | (CF << 63)
.globl do_syscall
do_syscall:
  mov eax, edx
  syscall
  setc cl
  movzx rcx, cl
  shl rcx, 63
  or rax, rcx
  ret

.globl handler
handler:
  mov eax, 99
  ret

.bss
.balign 64
fxbuf: .space 1024
