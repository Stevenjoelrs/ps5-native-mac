// SPDX-License-Identifier: GPL-2.0-only
#include "MemoryBudget.hpp"
#include "TestMain.hpp"

using namespace AgcDriver::Metal;

TEST(budget_16gb_matches_design_table) {
    // M-series 16 GB: recommendedMaxWorkingSetSize is about two thirds of RAM.
    const auto plan = PlanBudget(16 * GiB, 16 * GiB * 2 / 3, 1 * GiB);
    CHECK_EQ(plan.processCeiling, 10752 * MiB);  // 10.5 GiB (§3.4)
    CHECK_EQ(plan.guestMemory, 6 * GiB);
    // GX-TRANSIENT-BUDGET: with 1 GiB of targets the buckets fill the ceiling, so the transient bucket comes out of
    // the texture cache (2 GiB with smaller targets: budget_render_targets_come_from_the_guest).
    CHECK_EQ(plan.transients, TransientBudgetBytes);
    CHECK_EQ(plan.textureCache, 2 * GiB - TransientBudgetBytes);
    CHECK_EQ(plan.renderTargets, 1 * GiB);
    const auto sum = plan.guestMemory + plan.codeAndLibraries + plan.renderTargets + plan.textureCache + plan.pipelines + plan.rings + plan.transients + plan.headroom;
    CHECK_EQ(sum, plan.processCeiling);
}

TEST(budget_small_working_set_shrinks_texture_cache_first) {
    const auto plan = PlanBudget(16 * GiB, 9 * GiB, 1 * GiB);
    CHECK(plan.textureCache < 2 * GiB);
    CHECK_EQ(plan.guestMemory, 6 * GiB);
    CHECK_EQ(plan.renderTargets, 1 * GiB);
    CHECK(plan.guestMemory + plan.renderTargets + plan.textureCache + plan.rings + plan.transients + plan.pipelines <= 9 * GiB);
    // A working set that cannot hold the authoritative buckets is refused, not papered over.
    CHECK_THROWS(PlanBudget(16 * GiB, 7 * GiB, 1 * GiB));
    CHECK_THROWS(PlanBudget(4 * GiB, 3 * GiB, 1 * GiB));
}

TEST(budget_render_targets_come_from_the_guest) {
    // 4K output: e.g. eight RGBA16F 3840x2160 targets (66 MB each) + depth: about 600 MB.
    const auto small = PlanBudget(16 * GiB, 16 * GiB * 2 / 3, 256 * MiB);
    const auto big = PlanBudget(16 * GiB, 16 * GiB * 2 / 3, 2 * GiB);
    CHECK_EQ(small.renderTargets, 256 * MiB);
    CHECK_EQ(small.textureCache, 2 * GiB);
    CHECK_EQ(big.renderTargets, 2 * GiB);
    CHECK(big.textureCache < 2 * GiB);  // the cache gives way, the guest's targets do not
    CHECK(big.guestMemory + big.codeAndLibraries + big.renderTargets + big.textureCache + big.pipelines + big.rings + big.transients + big.headroom <= big.processCeiling);
    CHECK_THROWS(PlanBudget(16 * GiB, 16 * GiB * 2 / 3, 4 * GiB));
}

TEST(budget_pressure_and_overshoot_policy) {
    const auto plan = PlanBudget(16 * GiB, 16 * GiB * 2 / 3, 1 * GiB);
    auto a = EvaluateBudget(plan, MemoryPressure::Normal, 4 * GiB, 8 * GiB, 1 * GiB);
    CHECK_EQ(a.textureCacheTarget, plan.textureCache);
    CHECK(!a.overCeiling && !a.dropPurgeableStaging);
    a = EvaluateBudget(plan, MemoryPressure::Warning, 4 * GiB, 8 * GiB, 1 * GiB);
    CHECK_EQ(a.textureCacheTarget, 512 * MiB);
    a = EvaluateBudget(plan, MemoryPressure::Critical, 4 * GiB, 8 * GiB, 1 * GiB);
    CHECK_EQ(a.textureCacheTarget, 0ull);
    CHECK(a.dropPurgeableStaging);
    // 11 GiB footprint with 1.5 GiB of cache: shrink the cache by the 0.5 GiB excess.
    a = EvaluateBudget(plan, MemoryPressure::Normal, 4 * GiB, 11 * GiB, 1536 * MiB);
    CHECK_EQ(a.textureCacheTarget, 1024 * MiB);
    CHECK(!a.overCeiling);
    a = EvaluateBudget(plan, MemoryPressure::Normal, 4 * GiB, 12 * GiB, 256 * MiB);
    CHECK(a.overCeiling);
    CHECK_EQ(a.textureCacheTarget, 0ull);
}

TEST(budget_transients_wait_for_older_batches_never_the_open_one) {
    TransientBudget t(100);
    CHECK(!t.WaitTarget(100, 1).has_value());  // fits
    t.Allocated(1, 30);
    t.Allocated(2, 30);
    t.Allocated(2, 10);
    CHECK_EQ(t.InFlight(), 70ull);
    CHECK_EQ(t.BatchBytes(2), 40ull);
    CHECK(!t.WaitTarget(30, 3).has_value());
    CHECK_EQ(*t.WaitTarget(50, 3), 1ull);   // batch 1 frees 30: 40 + 50 fits
    CHECK_EQ(*t.WaitTarget(80, 3), 2ull);   // needs both submitted batches
    CHECK_EQ(*t.WaitTarget(500, 3), 2ull);  // larger than the budget: wait for every submitted batch, then allocate
    // The open batch itself is never a wait target.
    CHECK_EQ(*t.WaitTarget(50, 2), 1ull);
    CHECK(!t.WaitTarget(80, 1).has_value());  // only batch 1 (open) holds transients
    t.Retire(1);
    CHECK_EQ(t.InFlight(), 40ull);
    CHECK_EQ(t.Peak(), 70ull);
    CHECK(!t.NearlyFull(2));
    t.Allocated(3, 51);
    CHECK(t.NearlyFull(3));  // the device submits batch 3 at its next safe point
    CHECK(!t.OpenOverBudget(3));
    t.Allocated(3, 50);
    CHECK(t.OpenOverBudget(3));  // counted, not refused
    CHECK_THROWS(t.Allocated(2, 1));  // allocations follow batch order
    t.Retire(3);
    CHECK_EQ(t.InFlight(), 0ull);
    CHECK_THROWS(TransientBudget(0));
}
