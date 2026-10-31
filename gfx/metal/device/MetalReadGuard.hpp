// Guest page guard for GPU-resident render targets (GX-RT-RESIDENT, core/ResidentTargets.hpp).
// SPDX-License-Identifier: GPL-2.0-only
//
// A parked target's guest pages are PROT_NONE: every CPU access (guest code, HLE code, the driver reading raw) raises
// EXC_BAD_ACCESS, which a task-level Mach exception server catches on its own threads (the faulting thread stays
// suspended; a guest SIGSEGV/SIGBUS handler installed through sigaction is not involved). The resolver (the device)
// records the write-back, waits for it and releases the guard; the faulting instruction is then retried and sees
// the written-back bytes, or, for a store, overwrites them: a retile can never land after a CPU store.
// A fault on a page this guard does not hold is answered KERN_FAILURE (the BSD signal path, unchanged).
//
// The GPU does not go through the CPU page tables (probe 2026-10-22 on this Mac, and 2026-10-17 on the M5: blit
// fill + copy through an existing bytesNoCopy buffer over PROT_NONE and PROT_READ pages complete with the expected
// bytes), so write-backs, uploads and every recorded GPU access keep working under the guard.
// A NoCopy buffer CREATED while any of its pages is not read-write is unusable: over PROT_NONE pages it is refused, and
// over PROT_READ pages it is accepted but every GPU store to the WHOLE buffer is silently dropped (status Completed, no
// error; probe 2026-10-22 - this broke the first resident boot: labels in such a window never landed and the command
// processor waited forever). A window over guarded pages is therefore wrapped through an ALIAS (CreateWrapAlias):
// mach_vm_remap shares the same physical pages at a private address that carries the pages' protection from before the
// guard; the guest's own addresses stay PROT_NONE throughout (no unguarded instant), GPU stores through the alias land
// in the guest's pages and CPU stores through the guest address are seen by the GPU (probe, shm + anonymous regions).
//
// Fallbacks (no device lock can be taken: the faulting thread holds it, or it stays held past the timeout): a read
// fault "peeks" the page (PROT_READ: the read proceeds, possibly stale, a store still faults); a store fault (or a
// second fault on a peeked page) BREAKS the page's owners: their pages are released now and the device discards their
// pending results instead of ever retiling them (counted; never a clobber).
//
// Runtime mapping/protection mutations (GuestAllocations invalidator, chained through GuestMemory's forget hook): a
// guarded page whose protection the mutation changed is forgotten (never restored, it belongs to the new state) and its
// owners are broken.
#ifndef ANYPS5_GFX_METAL_DEVICE_METALREADGUARD_HPP
#define ANYPS5_GFX_METAL_DEVICE_METALREADGUARD_HPP

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Metal {

class ReadGuard {
public:
    enum class Access : std::uint8_t { Unknown, Read, Write };
    struct Fault {
        std::uintptr_t address = 0;
        std::uint32_t thread = 0;  // the faulting thread's Mach port name in this task
        std::uint64_t pc = 0;
        Access access = Access::Unknown;
    };
    // Runs on an exception thread while the faulting thread is suspended. Must not hold the guard's lock. The guard
    // checks the page afterwards: still guarded -> fallback (peek / break).
    using Resolver = void (*)(void* context, const Fault& fault);

    static ReadGuard& Get();
    // Installs the exception server (once). False when it cannot (then nothing is ever guarded).
    bool Start();
    bool Available() const { return available.load(std::memory_order_acquire); }
    std::uintptr_t PageBytes() const { return page; }
    void SetResolver(Resolver resolver, void* context);
    // APS5_RT_FAULT_TIMEOUT_MS (default 3000): how long a resolver may wait for the device lock.
    static std::uint32_t LockTimeoutMs();

    // Guard [begin, end) for `owner` (page rounded outward). Pages that are unmapped or already inaccessible are
    // skipped (nothing to protect). False when no page could be guarded or mprotect failed (nothing held then).
    bool Guard(std::uint64_t owner, std::uintptr_t begin, std::uintptr_t end);
    // Drop `owner`'s guard: pages no other owner holds get their protection from before the guard back.
    void Release(std::uint64_t owner);
    bool Holds(std::uint64_t owner) const;
    // Release from the exception thread (the device cannot record it): the owner is listed in TakeLifted so the device
    // re-guards the target if it is parked again.
    void Lift(std::uint64_t owner);
    std::vector<std::uint64_t> TakeLifted();
    // Owners broken by a fallback or an invalidation since the last call (their pages are already released).
    std::vector<std::uint64_t> TakeBroken();
    bool Broken(std::uint64_t owner) const;
    // GX-HOSTWRITE-PIN: [begin, end) (page rounded outward) is being written by a host call (a syscall copyout between
    // GuestArena Begin/EndHostWrite): while pinned no NEW guard is armed over any of its pages (Guard returns false; the
    // device then writes the target back into its batch instead of parking it), so the copyout cannot meet a guard armed
    // after the host-write hook resolved the range (EFAULT). Pins nest (a multiset); Unpin of a range never pinned is a
    // no-op. ClearPins: device teardown.
    void Pin(std::uintptr_t begin, std::uintptr_t end);
    void Unpin(std::uintptr_t begin, std::uintptr_t end);
    void ClearPins();
    std::size_t Pins() const;
    // Any page of [begin, end) held (closed or peeked).
    bool AnyGuarded(std::uintptr_t begin, std::uintptr_t end) const;
    bool PageHeld(std::uintptr_t address) const;
    // Owners with a page in [begin, end).
    std::vector<std::uint64_t> OwnersOf(std::uintptr_t begin, std::uintptr_t end) const;

    // Runtime invalidation: [begin, end) changed mapping or protection.
    void Invalidate(std::uintptr_t begin, std::uintptr_t end);
    // GuestMemory page-state queries: a held page reads as its protection from before the guard. Returns false when
    // `address` is not held; else `readable`/`writable` and the end of the run of held pages with the same protection
    // (at most `limit`).
    bool LogicalProtection(std::uintptr_t address, std::uintptr_t limit, bool* readable, bool* writable, std::uintptr_t* runEnd) const;
    // A window [begin, end) about to be wrapped: when a page of it is held, a private alias of the same pages with
    // the pre-guard protection (wrap the alias, release it with ReleaseWrapAlias from the buffer's deallocator);
    // 0 when no page is held (wrap the guest address itself) or the alias cannot be made (`failed` set: do not wrap).
    // GX-RT-NATIVE: with `scanHost`, the host protection of the pages the guard does not hold is read too (one
    // mach_vm_region per VM entry): a page that is not read-write there (a protection change racing the registry, a
    // fallback peek of another owner, anything outside this guard) would make Metal drop every GPU store to the whole
    // window just the same, so such pages are aliased read-write as well. `scan` (optional) reports what was found.
    struct WrapScan {
        std::size_t heldPages = 0;     // guarded / peeked pages: aliased with their pre-guard protection
        std::size_t otherPages = 0;    // not held, host protection not read-write (or unmapped): aliased read-write
        std::uintptr_t firstOther = 0;
        int otherProtection = 0;       // PROT_* of `firstOther` (-1: unmapped)
    };
    std::uintptr_t CreateWrapAlias(std::uintptr_t begin, std::uintptr_t end, bool* failed, bool scanHost = false, WrapScan* scan = nullptr);
    static void ReleaseWrapAlias(std::uintptr_t alias, std::size_t bytes);

    std::size_t Owners() const { return ownerCount.load(std::memory_order_relaxed); }
    std::size_t Pages() const;

    struct Stats {
        std::atomic<std::uint64_t> faults{0}, reads{0}, writes{0}, resolved{0}, peeks{0}, breaks{0}, foreign{0}, invalidated{0}, mprotectFailures{0}, aliases{0}, aliasFailures{0}, hostAliases{0};
        std::atomic<std::uint64_t> pinRefusals{0};  // GX-HOSTWRITE-PIN: guards not armed over a pinned page
    };
    Stats& Counters() { return stats; }

    // Exception-thread entry (public for the thread trampoline only).
    void Serve();
    // Test hook: handle a fault as the exception server would (true = the page is ours).
    bool HandleForTest(const Fault& fault) { return handle(fault); }

private:
    ReadGuard();
    struct PageState {
        std::uint32_t owners = 0;
        int before = 0;  // PROT_* before the first guard
        bool peeked = false;
    };
    struct Owner {
        std::uintptr_t begin = 0, end = 0;  // page rounded
        std::vector<bool> claimed;           // per page of [begin, end): this owner holds it
    };
    bool handle(const Fault& fault);
    void releaseLocked(std::uint64_t owner, Owner& o);
    void breakLocked(std::uint64_t owner);
    void restoreLocked(std::vector<std::pair<std::uintptr_t, int>>& pages);
    template <typename F> void forEachOwnerOverlap(std::uintptr_t begin, std::uintptr_t end, F&& f) const;

    std::atomic<bool> available{false};
    std::atomic<std::size_t> ownerCount{0};
    std::uintptr_t page = 16384;
    std::uint32_t port = 0;
    mutable std::mutex mutex;
    std::unordered_map<std::uintptr_t, PageState> pages;
    std::unordered_map<std::uint64_t, Owner> owners;
    std::multimap<std::uintptr_t, std::uint64_t> ownersByBegin;
    std::uintptr_t maxSpan = 0;
    std::vector<std::uint64_t> broken;
    std::vector<std::uint64_t> lifted;
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> pins;  // GX-HOSTWRITE-PIN (page rounded)
    Resolver resolver = nullptr;
    void* resolverContext = nullptr;
    std::mutex startMutex;
    bool started = false;
    Stats stats;
};

}

#endif
