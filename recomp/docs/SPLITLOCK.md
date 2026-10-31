# Locked operations and split locks (item RC-MEM-SPLITLOCK)

## Problem
x86 makes every LOCK-prefixed or implicitly locked read-modify-write (xchg mem, xadd, cmpxchg,
cmpxchg8b/16b, lock add/or/and/sub/adc/sbb/inc/dec/neg/not, lock bts/btr/btc) atomic and a full
barrier **at any alignment**, including a *split lock* whose operand crosses a cache line. arm64
atomics need natural alignment (LL/SC always; LSE CAS/LDADD/SWP unless FEAT_LSE2 and the operand
sits inside one 16-byte granule), and no arm64 instruction updates bytes in two aligned 16-byte
granules atomically. Lifting `lock add [rdi+142], 1` straight to `__atomic_fetch_add` is a SIGBUS
(or a silently non-atomic access) on the Mac.

## Design
All lifted locked operations go through `recomp_cas/xadd/xchgN(c, addr, ...)` (runtime/recomp_rt.h);
`src/LiftC.cpp` no longer emits raw `__atomic_*` on guest memory. Each call picks one of three paths
from the address at run time:

| Path | Operand | Mechanism |
|---|---|---|
| A | naturally aligned (normal case) | native atomic, inline |
| B | misaligned, inside one aligned 8- or 16-byte container | out-of-line CAS on the container that changes only the operand's bytes (lock-free) |
| C | crosses a 16-byte boundary (split lock) | out of line: take the stripe locks of both granules, raise the global gate, wait until no thread is inside an A/B commit, read the operand, commit each 8-byte word with a byte-merging CAS |

Coordination between A/B and C (runtime/recomp_atomic.h, runtime/recomp_rt.c):
- Each guest thread owns one 64-byte slot in `recomp_atom_slots[4096]` (index stored in
  `RecompCtx::atomic_slot` at offset 0x0BC, previously `reserved0_`; 0 = not registered).
  Registration happens on first use; a context that has no slot is still correct, just serialized.
- A/B commits are bracketed by `busy = 1` / `busy = 0` and a seq_cst check of `recomp_atom_gate`
  (Dekker handshake). If the gate is up, the thread backs out and does its A/B operation under the
  stripe lock of its own 16-byte granule, which a split operation on that granule holds for its
  whole read-commit window.
- Result: every locked operation (any size, any alignment, overlapping sizes mixed) is linearizable
  with respect to every other locked operation, and plain stores by other threads to *neighbouring*
  bytes of the same words are never lost (the commits are byte-merging CASes).
- `RECOMP_SPLITLOCK_TRAP=1` turns any split lock into a fatal diagnostic (to find them in a title);
  `recomp_split_lock_count` counts path-C operations.

## Runtime obligation
The thread runtime (prx-port) **must call `recomp_atom_release(ctx)` when a guest thread exits**
so its slot is reused. Without it, a title that creates more than 4095 threads over its life falls
back to the serialized path for every later thread (correct, slower; a one-time warning is printed).

## Known limit
**Plain (non-locked) loads and stores to the split operand's own bytes that race with a split lock
can tear.** Path C commits the two 8-byte words one after the other, so a racing plain load can see
the new low half with the old high half, and a racing plain store can land between the two commits.
On x86 such accesses are ordered entirely before or after the locked operation. Correct programs
access a lock word only with locked operations or after acquiring it, so this is accepted; split
locks are also rare (and slow on real hardware: Zen 2 takes a bus lock). Path C is not
lock-free and costs a scan of all live slots.

## Tests
`tests/mt` (ctest `mt_atomics`, 4 threads, -O0/-O2): split `lock add dword` at +142 racing an aligned
`lock add word` on its upper half and a plain `inc word` on the neighbouring +140; a spinlock whose
lock dword crosses a 16-byte boundary guarding a plain counter; split `lock cmpxchg` (64-bit), split
`cmpxchg8b`, split `lock bts`/`btr` spinlocks; misaligned-in-container `xadd` (path B) against
aligned locked operations on overlapping bytes. The
harness checks the final values and that path C was (or was not) taken.
