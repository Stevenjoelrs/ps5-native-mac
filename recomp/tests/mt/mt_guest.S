# Multithreaded atomicity tests for LOCK-prefixed / implicitly locked RMWs.
# Every function: rdi = shared block, rsi = iteration count (>0).
.intel_syntax noprefix
.text
.globl lock_inc32
lock_inc32:
1: lock inc dword ptr [rdi]
  dec rsi
  jnz 1b
  ret
.globl lock_add64
lock_add64:
1: lock add qword ptr [rdi + 8], 3
  dec rsi
  jnz 1b
  ret
# xchg-based spinlock guarding a plain read-modify-write.
.globl xchg_spin
xchg_spin:
1: mov eax, 1
2: xchg dword ptr [rdi + 16], eax
  test eax, eax
  jnz 2b
  mov rax, qword ptr [rdi + 24]
  inc rax
  mov qword ptr [rdi + 24], rax
  mov dword ptr [rdi + 16], 0
  dec rsi
  jnz 1b
  ret
# lock bts / lock btr spinlock (CF comes out of the CAS loop).
.globl bts_spin
bts_spin:
1: lock bts dword ptr [rdi + 32], 0
  jc 1b
  mov rax, qword ptr [rdi + 40]
  add rax, 1
  mov qword ptr [rdi + 40], rax
  lock btr dword ptr [rdi + 32], 0
  dec rsi
  jnz 1b
  ret
.globl lock_xadd
lock_xadd:
1: mov ecx, 2
  lock xadd qword ptr [rdi + 48], rcx
  dec rsi
  jnz 1b
  ret
.globl cas_inc
cas_inc:
1: mov rax, qword ptr [rdi + 56]
2: lea rcx, [rax + 1]
  lock cmpxchg qword ptr [rdi + 56], rcx
  jnz 2b
  dec rsi
  jnz 1b
  ret
# 16-bit lock sub with carry chain: lock adc must use the carry-in once per success.
.globl lock_adc16
lock_adc16:
1: stc
  lock adc word ptr [rdi + 64], 0
  dec rsi
  jnz 1b
  ret

# ---- RC-MEM-SPLITLOCK: misaligned and split (16-byte-crossing) locked operands, mixed with
# aligned locked operations on overlapping bytes and plain stores to neighbouring bytes.
# Split dword at +142 (bytes 142..145 cross 144) and the aligned word at +144 (its upper half).
.globl split_add32
split_add32:
1: lock add dword ptr [rdi + 142], 1
  dec rsi
  jnz 1b
  ret
.globl aligned_add16_hi
aligned_add16_hi:
1: lock add word ptr [rdi + 144], 1
  dec rsi
  jnz 1b
  ret
# Single writer of the neighbouring word +140 (same 8-byte word as the split operand's low bytes):
# a plain, non-locked increment must never be lost by the split commit.
.globl plain_neigh16
plain_neigh16:
1: inc word ptr [rdi + 140]
  dec rsi
  jnz 1b
  ret
# Spinlock whose lock word (+206..209) crosses 208, guarding a plain counter at +216.
.globl split_xchg_spin
split_xchg_spin:
1: mov eax, 1
2: xchg dword ptr [rdi + 206], eax
  test eax, eax
  jnz 2b
  mov rax, qword ptr [rdi + 216]
  inc rax
  mov qword ptr [rdi + 216], rax
  mov eax, 0
  xchg dword ptr [rdi + 206], eax
  dec rsi
  jnz 1b
  ret
# Misaligned inside one 16-byte granule but not one 8-byte word (+258..265): 128-bit container,
# mixed with an aligned byte add on its top byte (+265).
.globl mis16_xadd64
mis16_xadd64:
1: mov rcx, 1
  lock xadd qword ptr [rdi + 258], rcx
  dec rsi
  jnz 1b
  ret
.globl aligned_add8_top
aligned_add8_top:
1: lock add byte ptr [rdi + 265], 1
  dec rsi
  jnz 1b
  ret
# Misaligned inside one 8-byte word (+290..293), mixed with the aligned word at +292.
.globl mis8_add32
mis8_add32:
1: lock add dword ptr [rdi + 290], 1
  dec rsi
  jnz 1b
  ret
.globl aligned_inc16_292
aligned_inc16_292:
1: lock inc word ptr [rdi + 292]
  dec rsi
  jnz 1b
  ret
# Split qword (+316..323 crosses 320) incremented by a cmpxchg loop, mixed with an aligned
# dword add on its upper half (+320).
.globl split_cas64
split_cas64:
1: mov rax, qword ptr [rdi + 316]
2: lea rcx, [rax + 1]
  lock cmpxchg qword ptr [rdi + 316], rcx
  jnz 2b
  dec rsi
  jnz 1b
  ret
.globl aligned_add32_320
aligned_add32_320:
1: lock add dword ptr [rdi + 320], 1
  dec rsi
  jnz 1b
  ret
# One lock bit taken two ways: bit 20 of the split dword at +350 (crosses 352) == bit 4 of the
# aligned word at +352. Guards the plain counter at +360.
.globl split_bts_spin
split_bts_spin:
1: lock bts dword ptr [rdi + 350], 20
  jc 1b
  mov rax, qword ptr [rdi + 360]
  inc rax
  mov qword ptr [rdi + 360], rax
  lock btr dword ptr [rdi + 350], 20
  dec rsi
  jnz 1b
  ret
.globl aligned_bts_spin
aligned_bts_spin:
1: lock bts word ptr [rdi + 352], 4
  jc 1b
  mov rax, qword ptr [rdi + 360]
  inc rax
  mov qword ptr [rdi + 360], rax
  lock btr word ptr [rdi + 352], 4
  dec rsi
  jnz 1b
  ret
# cmpxchg8b on a split qword (+380..387 crosses 384) mixed with aligned xadd on its upper dword.
.globl split_cx8
split_cx8:
  push rbx
1: mov eax, dword ptr [rdi + 380]
  mov edx, dword ptr [rdi + 384]
2: mov ebx, eax
  mov ecx, edx
  add ebx, 1
  adc ecx, 0
  lock cmpxchg8b qword ptr [rdi + 380]
  jnz 2b
  dec rsi
  jnz 1b
  pop rbx
  ret
.globl aligned_xadd32_384
aligned_xadd32_384:
1: mov ecx, 1
  lock xadd dword ptr [rdi + 384], ecx
  dec rsi
  jnz 1b
  ret
# Register-offset (bit-string) lock bts/btr on a split dword: base +414, bit 20 -> dword +414..417
# (crosses 416), mixed with the aligned word +416 bit 4 (the same bit), guarding the counter at +424.
.globl split_btsr_spin
split_btsr_spin:
  mov edx, 20
1: lock bts dword ptr [rdi + 414], edx
  jc 1b
  mov rax, qword ptr [rdi + 424]
  inc rax
  mov qword ptr [rdi + 424], rax
  lock btr dword ptr [rdi + 414], edx
  dec rsi
  jnz 1b
  ret

.globl aligned_bts16_416
aligned_bts16_416:
1: lock bts word ptr [rdi + 416], 4
  jc 1b
  mov rax, qword ptr [rdi + 424]
  inc rax
  mov qword ptr [rdi + 424], rax
  lock btr word ptr [rdi + 416], 4
  dec rsi
  jnz 1b
  ret
