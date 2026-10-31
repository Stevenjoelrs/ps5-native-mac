/* recomp_atomic.h — LOCK-prefixed / implicitly locked guest operations (item RC-MEM-SPLITLOCK).
 * Included by recomp_rt.h; implementation in recomp_rt.c. Design and proof: docs/SPLITLOCK.md.
 *
 * x86 makes every locked RMW atomic and a full barrier whatever the operand's alignment, including
 * a "split lock" whose operand crosses a cache line. arm64 atomics need natural alignment (LL/SC
 * always, LSE CAS/LDADD/SWP without FEAT_LSE2), and no arm64 instruction can update bytes that lie
 * in two different aligned 16-byte granules atomically. The guest operation therefore takes one of
 * three paths, chosen at run time from the address:
 *
 *   A  naturally aligned (the normal case): the native atomic, inline. It is bracketed by a per-thread
 *      `busy` flag and a check of the global split gate (Dekker handshake, seq_cst on both sides).
 *   B  misaligned but inside one aligned 8- or 16-byte container: a hardware CAS on the container
 *      that changes only the operand's bytes (out of line, lock-free, same busy/gate bracket).
 *   C  crossing a 16-byte boundary (a split lock): out of line. Takes the stripe locks of both
 *      granules, raises the gate, waits until no thread is inside an A/B commit, then reads the
 *      operand and commits each of the two 8-byte words with a byte-merging CAS.
 *
 * A thread that finds the gate raised (or that has no slot yet) does its A/B operation under the
 * stripe lock of its own 16-byte granule instead, which a split operation on that granule holds for
 * its whole read-commit window. Result: every locked operation (any size, any alignment, any mix of
 * overlapping sizes) is linearizable with respect to every other locked operation, and neighbouring
 * bytes written concurrently by plain stores are never lost. Not covered (documented in SPLITLOCK.md):
 * PLAIN loads/stores to the operand's own bytes that race with a split lock can observe or create
 * the two-word interleaving (x86 would order them before or after the whole locked operation).
 */
#ifndef RECOMP_ATOMIC_H
#define RECOMP_ATOMIC_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RecompCtx is a typedef of shared/guest_state.h rt_guest_state (RC-CTX-UNIFY); name the struct
 * tag here so this header does not need guest_state.h. */
struct rt_guest_state;

/* One cache line per thread: owner = the RecompCtx that registered it (copied or re-initialised
 * contexts do not match and register their own slot); busy = 1 while the thread is inside a
 * path-A/B hardware commit. Slot 0 is never owned. */
typedef struct RecompAtomSlot {
    const struct rt_guest_state* owner;
    uint32_t busy;
    uint8_t pad_[64 - sizeof(void*) - sizeof(uint32_t)];
} __attribute__((aligned(64))) RecompAtomSlot;

#define RECOMP_ATOM_SLOTS 4096u
extern RecompAtomSlot recomp_atom_slots[RECOMP_ATOM_SLOTS];
extern uint32_t recomp_atom_gate;           /* number of split operations in progress */
extern uint64_t recomp_split_lock_count;    /* path-C operations executed (diagnostics) */

/* Slow paths (recomp_rt.c). `e` holds the expected value and receives the current value on failure;
 * values are the operand's little-endian bytes in a uint8/16/32/64 or __uint128_t. n = 1, 2, 4, 8, 16. */
bool recomp_atom_cas_slow(struct rt_guest_state* c, uint64_t a, unsigned n, void* e, const void* d);
/* Register the calling thread's context in a slot (done on first use). The runtime calls
 * recomp_atom_release when a guest thread's context dies, so the slot can be reused. */
void recomp_atom_release(struct rt_guest_state* c);

#ifdef __cplusplus
}
#endif
#endif
