// GPU-resident render targets with safe lazy write-back (GX-RT-RESIDENT). API-neutral bookkeeping and the
// decisions the device executes (device/MetalTextures, device/MetalReadGuard); unit-tested headless.
// SPDX-License-Identifier: GPL-2.0-only
//
// Eager (today, APS5_RT_EAGER_WRITEBACK=1): every rendered colour target is retiled into guest memory at the end of
// every batch and before every label published mid-batch (GX-LABEL-WB-ORDER).
//
// Resident (default): a rendered colour target stays in its host texture. At the batch's Submit, before the command
// buffer is committed (so before any label of that batch can become visible), the target is PARKED: its guest
// pages are made inaccessible to the CPU (MetalReadGuard, PROT_NONE; the GPU ignores CPU protections). From then on
// the write-back is made exactly when something needs the guest bytes:
//  - a GPU reader or writer of the bytes through another path (an encoder's guest use: buffer binds, copies, fills,
//    vertex/index/indirect data, labels; uploads of other keys; scanout), recorded BEFORE that work (record order);
//  - a CPU access: the driver's own reads/stores (waitForAccess, GuestMemory flush/read hooks, CPU copies), guest
//    code and HLE code through the page fault (resolved before the faulting instruction is retried), host syscalls
//    writing guest buffers through GuestArena::HostWrite;
//  - eviction, device idle/teardown.
// A guarded page is released only once the batch holding the write-back COMPLETED, so no CPU access can ever see
// the guest bytes before the retile landed, and no retile can land after a CPU store (the store faults first and
// waits). A mapping change (unmap, remap, guest mprotect) under a parked target DISCARDS its pending write-back (the
// bytes now belong to another mapping): never applied later.
//
// Verify (APS5_VERIFY_RT_RESIDENT=1): eager write-backs as today, plus the resident bookkeeping in shadow (what
// would have been deferred and why it would have been flushed), guards for the fault counts, and invariant checks.
#ifndef ANYPS5_GFX_METAL_CORE_RESIDENTTARGETS_HPP
#define ANYPS5_GFX_METAL_CORE_RESIDENTTARGETS_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Metal {

enum class RtMode : std::uint8_t { Eager, Resident, Verify };
// APS5_RT_EAGER_WRITEBACK=1 wins over APS5_VERIFY_RT_RESIDENT=1; any other value of either is "unset" ("0" too).
RtMode RtModeFrom(const char* eagerWriteback, const char* verifyResident);
RtMode RtModeFromEnvironment();
const char* RtModeName(RtMode mode);

// Why a parked target was written back (the [rt-resident] counters).
enum class RtFlush : std::uint8_t {
    GpuRead,     // a recorded GPU read of the bytes (buffer bind, copy source, vertex/index/indirect data)
    GpuWrite,    // a recorded GPU store over part of the bytes (written back first, then the store lands on top)
    BroadWrite,  // a whole-window "may write" use (BDA shaders that can store): conservative
    Alias,       // an upload or render target of another key over the bytes
    CpuAccess,   // the driver's own CPU access (waitForAccess, GuestMemory hooks, CPU copy)
    Fault,       // guest/HLE code touched a guarded page
    HostWrite,   // a host syscall about to write a guest buffer (GuestArena::HostWrite)
    Scanout,     // the display buffer of a flip
    Evict,       // the target pool is over budget
    Idle,        // WaitIdle / device replacement / teardown
    Unguardable, // its pages could not be protected: written back at its batch end as today
    Count
};
const char* RtFlushName(RtFlush cause);
// Why a pending write-back was dropped instead of applied.
enum class RtDiscard : std::uint8_t {
    Overwrite,    // a recorded GPU store covers every byte of the target (fill / copy destination)
    Remap,        // the mapping identity under the target changed (unmap + map, mprotect)
    GuardBroken,  // its guard was lost without a resolved access (runtime invalidation, unresolvable store)
    NoPath,       // a depth/stencil plane without a write-back path (packed D32S8) that something needed in guest memory
    Count
};
const char* RtDiscardName(RtDiscard cause);

// How an encoder's guest use relates to parked targets.
enum class UseKind : std::uint8_t { Ignore, Read, Write, BroadRead, BroadWrite };
// `texture`/`host`: not a guest range. [0, UINT64_MAX): an ordering-only use (labels): ignored here, the label path
// orders itself. A use spanning its whole window (`windowBegin`..`windowEnd`, 0/0 when unknown) is broad: the BDA
// table's "may access anything in this window" uses, which name no bytes.
UseKind ClassifyGuestUse(bool texture, bool host, std::uint64_t begin, std::uint64_t end, bool write, std::uint64_t windowBegin, std::uint64_t windowEnd);

struct GuestUseView {
    std::uint64_t begin = 0, end = 0;
    UseKind kind = UseKind::Ignore;
};

class ResidentTargets {
public:
    enum class State : std::uint8_t {
        Dirty,      // rendered by the open batch (authoritative; as eager until its Submit)
        Parked,     // authoritative, its batch submitted: write-back deferred, guest pages guarded
        Releasing,  // write-back (or discard) recorded in batch `releaseSerial`; guard lifted once it completed
    };
    struct Target {
        std::uint64_t begin = 0, end = 0;
        State state = State::Dirty;
        std::uint64_t dirtySerial = 0;    // batch that last rendered it
        std::uint64_t releaseSerial = 0;  // Releasing: batch holding the write-back
        bool guarded = false;             // its guest pages are protected (MetalReadGuard owner = handle)
        bool cpuTouched = false;          // released for a CPU access: clean host copies over it go stale at release
        bool orphan = false;              // its host texture is gone (dropped while Releasing): only the guard remains
    };

    // A colour target the open batch renders (a bind that can store). A Parked or Releasing target becomes Dirty
    // again and keeps its guard.
    void NoteRendered(std::uint64_t handle, std::uint64_t begin, std::uint64_t end, std::uint64_t openSerial);
    // Submit of batch `serial`: every Dirty target becomes Parked. Returns the newly parked handles without a guard
    // (the caller guards them, NoteGuarded(true); a target that cannot be guarded is written back at once).
    std::vector<std::uint64_t> Park(std::uint64_t serial, std::size_t* parked = nullptr);
    void NoteGuarded(std::uint64_t handle, bool guarded);
    // The write-back or discard of `handle` is recorded in batch `serial` (the target is clean in the cache).
    // `cpuTouched`: for a CPU access. No effect for an unknown handle (eager-era state, depth planes).
    void NoteClean(std::uint64_t handle, std::uint64_t serial, bool cpuTouched = false);
    // Released targets (Releasing, batch completed). Guarded ones are returned for unguarding; all are forgotten.
    struct Released {
        std::uint64_t handle, begin, end;
        bool guarded, cpuTouched;
    };
    std::vector<Released> Release(std::uint64_t completedSerial);
    // The texture of `handle` is being dropped. Must be clean (Releasing or unknown): a Releasing guarded target
    // stays as an orphan until its batch completed (its guard belongs to the pending write-back).
    void Forget(std::uint64_t handle);
    // Stop tracking `handle` whatever its state (an unguardable depth plane keeps today's host-only behaviour).
    void Untrack(std::uint64_t handle);

    // Parked targets overlapping [begin, end) (deferred GPU results, guard up), lowest address first.
    std::vector<std::uint64_t> Parked(std::uint64_t begin, std::uint64_t end) const;
    // Every target holding a guard over [begin, end) (Parked, Releasing, orphans, and Dirty ones re-rendered while
    // guarded), lowest address first: a CPU access waits for all of them.
    std::vector<std::uint64_t> Guarded(std::uint64_t begin, std::uint64_t end) const;
    const Target* Find(std::uint64_t handle) const;
    bool Tracked(std::uint64_t handle) const { return Find(handle) != nullptr; }
    std::size_t Size() const { return targets.size(); }
    std::size_t Count(State state) const;
    std::uint64_t Bytes(State state) const;
    // Every handle (for teardown).
    std::vector<std::uint64_t> Handles() const;

private:
    template <typename F> void forEachOverlap(std::uint64_t begin, std::uint64_t end, F&& f) const;
    void index(std::uint64_t handle, const Target& t);
    void unindex(std::uint64_t handle, const Target& t);
    std::unordered_map<std::uint64_t, Target> targets;
    std::multimap<std::uint64_t, std::uint64_t> byBegin;  // begin -> handle
    std::uint64_t maxSpan = 0;
};

// Encoder hook plan: the parked targets an encoder's guest uses need written back first, lowest address first, each
// once, with the cause of its first trigger. Broad reads are skipped unless `broadReadsFlush` (APS5_RT_RESIDENT_BDA=1):
// a BDA table use names a whole window, not bytes, and recompiled BDA loads reach buffers, never tiled render-target
// memory, in every pass dump so far (counted in `broadReadsSkipped` when a parked target was in the window).
// Precise reads, precise writes and broad writes always flush.
struct UseWriteBacks {
    std::vector<std::pair<std::uint64_t, RtFlush>> handles;
    std::uint64_t broadReadsSkipped = 0;
};
UseWriteBacks PlanUseWriteBacks(const ResidentTargets& targets, std::span<const GuestUseView> uses, bool broadReadsFlush);

// GPU store over [begin, end) through another path (fill, copy destination): the parked targets it covers whole
// are discarded (`discard`), the ones it covers partly are written back first (`writeBack`).
struct StorePlan {
    std::vector<std::uint64_t> discard;
    std::vector<std::uint64_t> writeBack;
};
StorePlan PlanGpuStore(const ResidentTargets& targets, std::uint64_t begin, std::uint64_t end);

struct RtCounters {
    std::uint64_t deferred = 0;  // batch ends at which a target stayed resident (eager would have written it back)
    std::uint64_t parks = 0, guards = 0, releases = 0, unguardable = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(RtFlush::Count)> flushed{};
    std::array<std::uint64_t, static_cast<std::size_t>(RtDiscard::Count)> discarded{};
    std::uint64_t broadReadsSkipped = 0;
    std::uint64_t faults = 0, faultReads = 0, faultWrites = 0, faultsResolved = 0, faultFallbacks = 0;
    std::uint64_t violations = 0;  // verify mode invariant failures
    std::uint64_t FlushedTotal() const;
    std::uint64_t DiscardedTotal() const;
};
// One [rt-resident] line (no trailing newline).
std::string FormatRtCounters(RtMode mode, const RtCounters& c, std::size_t parked, std::uint64_t parkedBytes, std::size_t guardedTargets, std::uint64_t guardedPages);

}

#endif
