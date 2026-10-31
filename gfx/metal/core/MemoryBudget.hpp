// 16 GB unified-memory budget (METAL_DESIGN §3.4): bucket sizes from the device's real limits and the
// policy that reacts to memory pressure and to measured usage.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_MEMORYBUDGET_HPP
#define ANYPS5_GFX_METAL_CORE_MEMORYBUDGET_HPP

#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace AgcDriver::Metal {

inline constexpr std::uint64_t MiB = 1024ull * 1024ull;
inline constexpr std::uint64_t GiB = 1024ull * MiB;

struct BudgetPlan {
    std::uint64_t processCeiling;      // whole process (CPU + GPU) target
    std::uint64_t guestMemory;         // guest pages resident for the GPU: GuestMemoryMap residency budget
                                       // (working set of referenced windows, not what the title maps)
    std::uint64_t codeAndLibraries;
    std::uint64_t renderTargets;       // private heaps: colour/depth/MSAA, from the guest's own targets
    std::uint64_t textureCache;        // private heaps: detiled sampled textures (evictable)
    std::uint64_t pipelines;
    std::uint64_t rings;               // argument buffers, staging, labels, ICBs, BDA tables
    std::uint64_t transients;          // per-batch private linear buffers of texture detile/retile (MetalRuntime::Transient)
    std::uint64_t headroom;
};

// GX-TRANSIENT-BUDGET: the bucket for MetalRuntime::Transient (one private linear buffer per texture upload,
// storage write-back and render-target write-back, freed when its batch completed). 256 MiB holds several 4K
// RGBA16F surfaces (66 MB each) in flight.
inline constexpr std::uint64_t TransientBudgetBytes = 256 * 1024ull * 1024ull;

// Plan for a machine with `physicalMemory` bytes of RAM whose Metal device reports
// `recommendedMaxWorkingSetSize`. `renderTargetBytes` is the size of the host render targets the guest
// actually uses (review G-0: the guest picks its targets, e.g. 4K RGBA16F = 66 MB each; the earlier
// fixed 1440p bucket is gone); it grows as targets are created and the plan is recomputed. The
// texture cache absorbs the difference; when even an empty cache cannot make room the plan is refused
// rather than evicting authoritative data.
BudgetPlan PlanBudget(std::uint64_t physicalMemory, std::uint64_t recommendedMaxWorkingSetSize, std::uint64_t renderTargetBytes);

// GX-TRANSIENT-BUDGET: transient bytes per batch against BudgetPlan::transients. Allocation back-pressure waits for
// the oldest submitted batches holding transients, never for the open batch (submitting it mid-command would
// split a dispatch or draw across batches, as with the staging ring): when the open batch alone holds more than
// half the budget the device submits it at its next safe point (NearlyFull), and an open batch that still
// outgrows the budget is counted (OpenOverBudget) rather than refused - one surface's upload needs its buffer.
class TransientBudget {
public:
    explicit TransientBudget(std::uint64_t budgetBytes);
    // Before `bytes` are allocated for batch `openSerial`: the submitted batch to wait for so they fit (the oldest
    // whose completion frees enough; the newest submitted one when even all of them do not), or nullopt when they
    // fit now or only the open batch holds transients.
    std::optional<std::uint64_t> WaitTarget(std::uint64_t bytes, std::uint64_t openSerial) const;
    void Allocated(std::uint64_t serial, std::uint64_t bytes);
    // Batches up to `completedSerial` released their transients.
    void Retire(std::uint64_t completedSerial);
    bool NearlyFull(std::uint64_t openSerial) const { return BatchBytes(openSerial) > budget / 2; }
    bool OpenOverBudget(std::uint64_t openSerial) const { return BatchBytes(openSerial) > budget; }
    std::uint64_t BatchBytes(std::uint64_t serial) const;
    std::uint64_t InFlight() const { return total; }
    std::uint64_t Peak() const { return peak; }
    std::uint64_t Budget() const { return budget; }

private:
    std::map<std::uint64_t, std::uint64_t> bySerial;  // batch serial -> transient bytes
    std::uint64_t budget;
    std::uint64_t total = 0;
    std::uint64_t peak = 0;
};

enum class MemoryPressure : std::uint8_t { Normal, Warning, Critical };

struct BudgetAction {
    std::uint64_t textureCacheTarget;  // evict clean cached textures down to this many bytes
    bool dropPurgeableStaging;         // set purgeable state on staging rings beyond their minimum
    bool overCeiling;                  // phys_footprint above the process ceiling after eviction targets
    std::string reason;
};

// Per frame: `pressure` from DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, `currentAllocated` =
// MTLDevice.currentAllocatedSize, `physFootprint` = task_info(TASK_VM_INFO).phys_footprint,
// `textureCacheBytes` = the cache's resident bytes. Warning halves the cache, Critical drops every clean
// cached texture; authoritative render targets are never part of the cache's evictable bytes.
BudgetAction EvaluateBudget(const BudgetPlan& plan, MemoryPressure pressure, std::uint64_t currentAllocated, std::uint64_t physFootprint, std::uint64_t textureCacheBytes);

}

#endif
