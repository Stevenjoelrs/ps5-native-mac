// SPDX-License-Identifier: GPL-2.0-only
#include "MemoryBudget.hpp"
#include "Common.hpp"
#include <algorithm>

namespace AgcDriver::Metal {

BudgetPlan PlanBudget(std::uint64_t physicalMemory, std::uint64_t workingSet, std::uint64_t renderTargetBytes) {
    Require(physicalMemory >= 8 * GiB, "the Metal backend's memory plan needs at least 8 GiB of RAM");
    Require(workingSet != 0, "recommendedMaxWorkingSetSize is zero");
    BudgetPlan plan{};
    // §3.4 reference for 16 GiB: 10.5 GB process ceiling (macOS + WindowServer keep ~3.5-4 GB), of
    // which 6.0 resident guest working set, 0.6 code, render targets as measured, up to 2.0 texture
    // cache, 0.4 pipelines, 0.25 rings, 0.25 headroom. Scale the ceiling with RAM, but never beyond the GPU working set: every
    // GPU-visible byte (guest wraps + heaps + rings) must fit in recommendedMaxWorkingSetSize.
    const std::uint64_t reserveForSystem = 4 * GiB + (physicalMemory > 16 * GiB ? (physicalMemory - 16 * GiB) / 4 : 0);
    plan.processCeiling = std::min<std::uint64_t>(physicalMemory - std::min(physicalMemory, reserveForSystem), 10752 * MiB + (physicalMemory > 16 * GiB ? (physicalMemory - 16 * GiB) / 2 : 0));
    plan.guestMemory = 6 * GiB;
    plan.codeAndLibraries = 614 * MiB;
    plan.renderTargets = renderTargetBytes;
    plan.pipelines = 410 * MiB;
    plan.rings = 256 * MiB;
    plan.transients = TransientBudgetBytes;
    plan.headroom = 256 * MiB;
    const std::uint64_t fixed = plan.guestMemory + plan.codeAndLibraries + plan.renderTargets + plan.pipelines + plan.rings + plan.transients + plan.headroom;
    Require(plan.processCeiling > fixed + 256 * MiB, "render targets of " + std::to_string(renderTargetBytes / MiB) + " MiB leave no room for the texture cache within the process ceiling");
    plan.textureCache = std::min<std::uint64_t>(2 * GiB, plan.processCeiling - fixed);
    // GPU-visible part: guest wraps, render targets, texture cache, rings, transients (pipelines' binaries too).
    const std::uint64_t gpuVisible = plan.guestMemory + plan.renderTargets + plan.textureCache + plan.rings + plan.transients + plan.pipelines;
    if (gpuVisible > workingSet) {
        const auto excess = gpuVisible - workingSet;
        Require(excess <= plan.textureCache, "recommendedMaxWorkingSetSize cannot hold guest memory, render targets and rings; refusing to start rather than evicting authoritative data");
        plan.textureCache -= excess;
    }
    Require(plan.textureCache >= 256 * MiB, "texture cache budget below 256 MiB; the working set is too small");
    return plan;
}

BudgetAction EvaluateBudget(const BudgetPlan& plan, MemoryPressure pressure, std::uint64_t currentAllocated, std::uint64_t physFootprint, std::uint64_t textureCacheBytes) {
    BudgetAction action{};
    action.textureCacheTarget = plan.textureCache;
    switch (pressure) {
        case MemoryPressure::Normal: break;
        case MemoryPressure::Warning:
            action.textureCacheTarget = std::min(plan.textureCache, textureCacheBytes) / 2;
            action.reason = "memory pressure warning: texture cache to 50%";
            break;
        case MemoryPressure::Critical:
            action.textureCacheTarget = 0;
            action.dropPurgeableStaging = true;
            action.reason = "memory pressure critical: drop clean cached textures and purgeable staging";
            break;
    }
    // Measured overshoot: take it out of the texture cache first.
    const auto measured = std::max(currentAllocated, physFootprint);
    if (measured > plan.processCeiling) {
        const auto excess = measured - plan.processCeiling;
        const auto cacheTarget = textureCacheBytes > excess ? textureCacheBytes - excess : 0;
        if (cacheTarget < action.textureCacheTarget) {
            action.textureCacheTarget = cacheTarget;
            if (action.reason.empty()) action.reason = "process above its ceiling: shrink texture cache";
        }
        action.overCeiling = excess > textureCacheBytes;
        if (action.overCeiling) action.reason += action.reason.empty() ? "process above its ceiling even without cached textures" : "; still above the ceiling without cached textures";
    }
    return action;
}

TransientBudget::TransientBudget(std::uint64_t budgetBytes) : budget(budgetBytes) {
    Require(budget != 0, "transient budget is zero");
}

std::uint64_t TransientBudget::BatchBytes(std::uint64_t serial) const {
    const auto found = bySerial.find(serial);
    return found != bySerial.end() ? found->second : 0;
}

std::optional<std::uint64_t> TransientBudget::WaitTarget(std::uint64_t bytes, std::uint64_t openSerial) const {
    if (total + bytes <= budget) return std::nullopt;
    std::uint64_t freed = 0;
    std::optional<std::uint64_t> newestSubmitted;
    for (const auto& [serial, held] : bySerial) {
        if (serial >= openSerial) break;  // the open batch (and nothing newer exists)
        freed += held;
        newestSubmitted = serial;
        if (total - freed + bytes <= budget) return serial;
    }
    return newestSubmitted;
}

void TransientBudget::Allocated(std::uint64_t serial, std::uint64_t bytes) {
    Require(bySerial.empty() || serial >= bySerial.rbegin()->first, "transient allocation for a batch older than the newest one holding transients");
    bySerial[serial] += bytes;
    total += bytes;
    peak = std::max(peak, total);
}

void TransientBudget::Retire(std::uint64_t completedSerial) {
    while (!bySerial.empty() && bySerial.begin()->first <= completedSerial) {
        total -= bySerial.begin()->second;
        bySerial.erase(bySerial.begin());
    }
}

}
