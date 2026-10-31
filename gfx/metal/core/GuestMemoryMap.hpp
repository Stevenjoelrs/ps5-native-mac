// Zero-copy guest memory as a GPU working set (METAL_DESIGN §3.1, redesigned after review G-0).
// SPDX-License-Identifier: GPL-2.0-only
//
// Review G-0: one NoCopy wrap per guest mapping, all in one residency set, makes everything the title
// maps resident at map time (console titles map multi-GiB pools up front), which breaks the 16 GB
// budget by itself. Instead:
//  - A GPU-visible mapping is only *registered* (no MTLBuffer, nothing resident).
//  - The GPU references guest bytes through *windows*: newBufferWithBytesNoCopy wraps created lazily on
//    the first GPU reference. Canonical windows start at multiples of `stride` (guest VA) and are
//    2 * stride long, clipped to their run of mappings, so any access of at most `stride` bytes fits one
//    window (consecutive windows overlap by `stride`). A larger access gets a dedicated window over exactly
//    its pages. A run is a sequence of back-to-back GPU mappings with equal permissions: titles map pools
//    piecewise (Silent Hill TSM maps 64 KiB..3 MiB pieces of scattered physical memory at consecutive VAs
//    and places one 4 MiB VideoOut image across three of them, boot b31). Metal wraps such a span of
//    several host VM regions with one NoCopy buffer: gfx/metal/tests/probe_nocopy_multiregion.mm checks
//    GPU reads and writes across the region boundaries on the Mac.
//  - Residency is per batch: every window a batch references is in the residency set before the batch
//    is committed; windows idle for long enough, or the least recently used ones beyond the budget,
//    leave the residency set and are released once no in-flight batch references them.
// Nothing is ever copied: a window is a view of the guest pages, so eviction loses no data.
#ifndef ANYPS5_GFX_METAL_CORE_GUESTMEMORYMAP_HPP
#define ANYPS5_GFX_METAL_CORE_GUESTMEMORYMAP_HPP

#include "BdaAbi.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace AgcDriver::Metal {

// One mapped guest range as the runtime reports it (fields of GuestAllocations::Range). The runtime
// guarantees each GPU range is one host VM region (item GX-MEM-VMREGION verifies that on the Mac,
// including after mprotect write-watching splits regions); a window may cover several of them.
struct GuestRange {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    bool readable = true;
    bool writable = true;
    bool gpu = false;
    // Which mapping this is (the runtime's GuestAllocations::Range object). A range unmapped and mapped
    // again at the same address and length is a different mapping: a NoCopy wrap made over the old one
    // keeps the old pages, so its windows must go (review G-1). 0 = unknown (compared like any value).
    std::uint64_t identity = 0;
};

struct GuestWindowConfig {
    std::uint64_t maxBufferLength = 0;     // MTLDevice.maxBufferLength
    std::uint64_t stride = 64ull << 20;    // canonical window stride (windows are 2 * stride long)
    std::uint64_t pageBytes = 16 * 1024;   // host page (Apple Silicon)
};

struct GuestWindow {
    std::uint64_t id = 0;          // never reused
    std::uint64_t guestBase = 0;   // host VA == guest VA (1:1 guest mapping)
    std::uint64_t bytes = 0;
    std::uint32_t permissions = 0; // BdaAbi::Read | BdaAbi::Write
    std::uint64_t gpuAddress = 0;  // set by the device after wrapping
    std::uint64_t lastUse = 0;     // newest batch serial that referenced it
    bool resident = false;         // in the residency set
};

struct MappingDiff {
    std::vector<GuestWindow> dropped;      // windows of unmapped/changed mappings: remove + release after `lastUse` completes
    std::vector<std::uint64_t> permissionsChanged;
    std::vector<std::string> refused;      // ranges that cannot be GPU mapped (alignment, empty)
};

struct GuestReference {
    std::uint64_t window;
    std::uint64_t offset;      // of the referenced address inside the window
    std::uint64_t gpuAddress;  // window gpuAddress + offset (0 until the device wrapped the window)
    bool created;              // new window: wrap it (newBufferWithBytesNoCopy) before encoding
};

struct ResidencyPlan {
    std::vector<std::uint64_t> add;        // addAllocation before committing the batch
    std::vector<std::uint64_t> remove;     // removeAllocation + release the wrap (idle and not in flight)
    std::uint64_t residentBytes = 0;       // after the plan
    bool overBudget = false;               // the batch's own working set exceeds the budget
};

// What happens to a window whose mapping changed (MappingDiff::dropped), review G-1. A batch that
// referenced it may still run (lastUse > completedSerial) or be the open batch: removing it from the
// residency set now would take its pages away from that GPU work (removal makes allocations candidates
// for non-residency), and a window created in the open batch was never added (residency is added at
// Submit, after which the dropped window is no longer known). So: add it now if the open batch uses it
// and it is not resident, and remove + release it only when the open batch (which completes after every
// earlier one) completed. Idle windows go at once.
struct DroppedWindowPlan {
    bool addNow = false;            // residency->addAllocation before the open batch is committed
    bool removeAtOpenCompletion = false;  // else removeAllocation now
};
DroppedWindowPlan PlanDroppedWindow(const GuestWindow& window, std::uint64_t openSerial, std::uint64_t completedSerial);

// The GPU-visible guest mappings, read from the runtime's registry (review G-1). AnyPS5's GPU-map
// observer hands ImportGuestMemory only the ranges a mutation just GPU-mapped (GuestAllocationsEnd:
// ranges overlapping `gpuMapped`), never the whole set and never unmaps, and may call it from a helper
// thread without the GPU mutex; GuestMemoryMap::Update needs the whole current set. So the device reads
// the full registry lease (GuestAllocationsAcquire: readable ranges) under the GPU mutex whenever the
// registry generation moved. Identities: the same Range object keeps its identity token; a new object
// (a remap, even at the same place) gets a new one. Only weak references are kept: a lease's
// shared_ptr pins the range (GuestAllocationsRequireUnpinned waits for use_count == 1).
class GuestRangeIdentities {
public:
    std::vector<GuestRange> Collect(const GuestAllocations::Lease& lease);

private:
    struct Known {
        std::weak_ptr<const GuestAllocations::Range> range;
        std::uint64_t identity;
    };
    std::map<std::uint64_t, Known> known;  // by address
    std::uint64_t next = 1;
};

// item GX-BDA-RESIDENCY: finds the 64-bit guest pointers hiding in a shader's constant data (SRT / V# /
// push dwords) so the windows they point into can be referenced (and so listed in the BDA table) before
// the shader dereferences them through BDA. Pure: the mapping lookup is a callable. Allocation-free.
// A candidate is any two consecutive dwords (dword aligned, not 8-byte aligned: SRT pointers are dword
// pairs) forming a value inside [low, high) that `mappingEnd(value)` places in a GPU mapping; the emitted
// length is min(mappingEnd - value, cap). Candidates on an already emitted 16 KiB page are skipped
// (up to MaxSeen remembered; beyond that duplicates are emitted, which is harmless). At most `maxDwords`
// dwords are examined across all Scan calls; Truncated() reports an exceeded budget.
class BdaPointerCollector {
public:
    static constexpr std::size_t MaxSeen = 32;
    BdaPointerCollector(std::uint64_t low, std::uint64_t high, std::uint64_t cap, std::size_t maxDwords) : low(low), high(high), cap(cap), budget(maxDwords) {}
    template <class EndFn, class EmitFn>
    void Scan(std::span<const std::uint32_t> dwords, EndFn&& mappingEnd, EmitFn&& emit) {
        if (high <= low || dwords.size() < 2) return;
        std::size_t n = dwords.size();
        if (n > budget) {
            n = budget;
            truncated = true;
        }
        budget -= n;
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const std::uint64_t v = static_cast<std::uint64_t>(dwords[i]) | static_cast<std::uint64_t>(dwords[i + 1]) << 32;
            if (v < low || v >= high) continue;
            const auto page = v >> 14;
            bool dup = false;
            for (std::size_t k = 0; k < seenCount; ++k) dup = dup || seen[k] == page;
            if (dup) continue;
            const std::uint64_t end = mappingEnd(v);
            if (end <= v) continue;
            if (seenCount < MaxSeen) seen[seenCount++] = page;
            ++emitted;
            emit(v, std::min<std::uint64_t>(end - v, cap));
        }
    }
    bool Truncated() const { return truncated; }
    std::size_t Emitted() const { return emitted; }

private:
    std::uint64_t low, high, cap;
    std::size_t budget;
    bool truncated = false;
    std::size_t emitted = 0, seenCount = 0;
    std::uint64_t seen[MaxSeen]{};
};

class GuestMemoryMap {
public:
    explicit GuestMemoryMap(const GuestWindowConfig& config);
    // byBase points into `windows`: a copy would keep pointing into the source map. Moves keep the nodes.
    GuestMemoryMap(const GuestMemoryMap&) = delete;
    GuestMemoryMap& operator=(const GuestMemoryMap&) = delete;
    GuestMemoryMap(GuestMemoryMap&&) = default;
    GuestMemoryMap& operator=(GuestMemoryMap&&) = default;

    // Replaces the set of mapped ranges (AnyPS5 ImportGuestMemory receives the whole current set and the
    // registry generation). Registers GPU ranges only; creates no wraps. Overlapping GPU ranges throw.
    MappingDiff Update(std::span<const GuestRange> ranges, std::uint64_t generation);
    std::uint64_t Generation() const { return generation; }
    // GX-PREPARE-MEMO: advances only when the set of GPU mappings changes (Generation also moves with the registry's
    // CPU-only changes, which the update shortcut ignores).
    std::uint64_t MappingsVersion() const { return mappingsVersion; }
    bool IsGpuMapped(std::uint64_t address, std::uint64_t bytes) const;
    // End of the run of back-to-back, equal-permission GPU mappings from the one holding `address`, 0 when none.
    std::uint64_t MappingEnd(std::uint64_t address) const;
    // The whole run (back-to-back, equal-permission GPU mappings) holding `address`: [begin, end) and its
    // permissions; nullopt when `address` is in no GPU mapping (item GX-BDA-RESIDENCY diagnostics).
    struct Run {
        std::uint64_t begin, end;
        std::uint32_t permissions;
    };
    std::optional<Run> MappingRun(std::uint64_t address) const;
    // [lowest mapping address, highest mapping end) over every GPU mapping, {0, 0} when none: an O(1)
    // reject for values that cannot be pointers into GPU memory.
    std::pair<std::uint64_t, std::uint64_t> GpuBounds() const;
    // Identity of the GPU mapping holding all of [address, address + bytes) (GuestRange::identity); for a
    // range across back-to-back equal-permission mappings, a value derived from all of them (bit 63 set);
    // 0 when not covered: a host copy of guest bytes (texture cache) is valid only for the mapping it was made from,
    // since an unmap + map at the same address brings new pages without a guest write (review G-1 #4).
    std::uint64_t MappingIdentity(std::uint64_t address, std::uint64_t bytes) const;

    // A GPU reference of [address, address + bytes) by the batch with serial `serial`. Returns nullopt
    // when the range is not covered by back-to-back GPU mappings of equal permissions. Throws if a dedicated window would exceed
    // maxBufferLength.
    std::optional<GuestReference> Reference(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial);
    // Lookup without referencing: an existing window holding the range, if any.
    std::optional<GuestReference> Translate(std::uint64_t address, std::uint64_t bytes) const;
    void SetGpuAddress(std::uint64_t window, std::uint64_t gpuAddress);
    // GX-RT-NATIVE: drop a window `Reference` just created whose wrap failed (no MTLBuffer, gpuAddress 0). Left in
    // place, every later reference of its bytes would find it and get no buffer: label stores into it were skipped
    // silently (the native draw path swallows the wrap's exception). False when `window` is unknown or already wrapped.
    bool ForgetUnwrapped(std::uint64_t window);

    // Before committing batch `serial`: residency changes so that every window it referenced is
    // resident, windows idle since before `idleBefore` leave, and resident bytes stay within `budget`
    // by evicting least recently used windows. Never evicts a window referenced by a batch newer than
    // `completedSerial` (in flight) or by `serial` itself.
    ResidencyPlan PlanResidency(std::uint64_t serial, std::uint64_t completedSerial, std::uint64_t idleBefore, std::uint64_t budget);
    std::uint64_t BudgetFlexes() const { return budgetFlexes; }  // GX-GUEST-BUDGET-FLEX: plans whose budget stretched
    std::uint64_t ResidentBytes() const { return residentBytes; }

    // AnyPS5 BdaAbi range table (binding 59) over the resident windows: sorted, non-overlapping entries
    // partitioning their union, each entry inside one window. A BDA access to a non-resident window
    // misses the table and reaches AnyPS5's fault path (item GX-BDA-RESIDENCY). Throws if a listed
    // window has no GPU address.
    // Review G-1: built for a dispatch of batch `serial`, it lists the windows that are resident OR
    // already referenced by that batch (not resident until its Submit), and stamps every listed window
    // as referenced by `serial`, so the batch's PlanResidency cannot evict (and release) a window the
    // BDA dispatch may reach.
    std::vector<ShaderRecompiler::BdaAbi::Range> BdaTable(std::uint64_t serial);

    const GuestWindow* Window(std::uint64_t id) const;
    std::vector<GuestWindow> Windows() const;
    // The windows in id order without copying them (per-draw BDA uses).
    template <typename F> void ForEachWindow(F&& f) const {
        for (const auto& [id, w] : windows) f(w);
    }
    const GuestWindowConfig& Config() const { return config; }

private:
    struct Mapping {
        std::uint64_t address, bytes;
        std::uint32_t permissions;
        std::uint64_t identity;
        // GX-MAP-RUN-INDEX: [runBegin, runEnd) of the back-to-back, equal-permission mappings this one belongs to
        // (indexRuns, after every change of `mappings`). MappingEnd walked the run node by node on every call: the
        // native draw path and the V# binds call it per buffer, and a title's GPU pools are long runs of mappings.
        std::uint64_t runBegin = 0, runEnd = 0;
    };
    void indexRuns();
    // [begin, end) of the back-to-back, equal-permission mappings that hold a whole range, with their
    // permissions and identity (one mapping: its own; several: derived from all of them).
    struct Span {
        std::uint64_t begin, end;
        std::uint32_t permissions;
        std::uint64_t identity;
    };
    std::optional<Span> spanOf(std::uint64_t address, std::uint64_t bytes) const;
    std::pair<std::uint64_t, std::uint64_t> runAround(std::uint64_t address, std::uint64_t lo, std::uint64_t hi) const;
    const GuestWindow* findWindow(std::uint64_t address, std::uint64_t bytes) const;

    GuestWindowConfig config;
    std::uint64_t nextId = 1;
    std::uint64_t generation = 0;
    std::uint64_t mappingsVersion = 1;
    std::uint64_t residentBytes = 0;
    std::map<std::uint64_t, Mapping> mappings;              // by address
    std::map<std::uint64_t, GuestWindow> windows;           // by id
    // guestBase -> window. Pointers into `windows` (std::map nodes never move) so findWindow does not pay a
    // map lookup per candidate; every erase from `windows` removes the matching entry first.
    std::multimap<std::uint64_t, GuestWindow*> byBase;
    // perf (GX-FINDWINDOW-BOUND): the longest window ever created. A window holding [address, address + bytes)
    // starts at most this far below `address`, so findWindow's backward walk stops there instead of at
    // maxBufferLength (many GiB): with ~100-200 resident 128 MiB windows the old walk visited every window
    // below the address (1248 of 7633 command-processor samples in the q3-data gameplay sample).
    // Only ever grows: a stale larger value costs a longer walk, never a wrong answer.
    std::uint64_t maxWindowBytes = 0;
    // perf (GX-BDA-TABLE-CACHE): BdaTable is O(cuts x windows) and ran once per BDA stage per draw (~1.2 ms
    // per mesh draw in gi1-4's sample). Its result depends only on (serial, the window set, resident flags,
    // lastUse stamps, gpu addresses, permissions); `bdaEpoch` moves with every change of those, so a table
    // built for (serial, epoch) is returned again as is. APS5_NO_BDA_TABLE_CACHE=1 rebuilds every call.
    std::uint64_t bdaEpoch = 0;
    std::uint64_t budgetFlexes = 0;
    std::uint64_t bdaPropsEpoch = 0;  // window properties a table entry copies (permissions, GPU address) changed
    struct BdaCache {
        bool valid = false;
        std::uint64_t serial = 0, epoch = 0;
        std::uint64_t listed = 0;  // signature of the listed window ids (resident, or used by the batch)
        std::uint64_t propsEpoch = 0;
        std::vector<ShaderRecompiler::BdaAbi::Range> table;
    } bdaCache;
};

}

#endif
