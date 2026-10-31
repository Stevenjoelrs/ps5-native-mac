// SPDX-License-Identifier: GPL-2.0-only
// GX-RT-RESIDENT: the resident render-target state machine and plans (core/ResidentTargets.hpp), plus a model of the
// device's ordering rules that replays the recycled-memory sequence behind the zero-PM4 crashes.
#include "ResidentTargets.hpp"
#include "TestMain.hpp"
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace AgcDriver::Metal;

namespace {
constexpr std::uint64_t MiB = 1ull << 20;
using State = ResidentTargets::State;
}

TEST(RtModeParsing) {
    CHECK(RtModeFrom(nullptr, nullptr) == RtMode::Resident);
    CHECK(RtModeFrom("1", nullptr) == RtMode::Eager);
    CHECK(RtModeFrom("1", "1") == RtMode::Eager);  // the kill switch wins
    CHECK(RtModeFrom(nullptr, "1") == RtMode::Verify);
    CHECK(RtModeFrom("0", "0") == RtMode::Resident);
    CHECK(RtModeFrom("", nullptr) == RtMode::Resident);
    CHECK_EQ(std::string(RtModeName(RtMode::Verify)), std::string("verify"));
}

TEST(RtClassifyGuestUses) {
    // A buffer bind inside a 128 MiB window: precise.
    CHECK(ClassifyGuestUse(false, false, 0x1000, 0x2000, false, 0, 128 * MiB) == UseKind::Read);
    CHECK(ClassifyGuestUse(false, false, 0x1000, 0x2000, true, 0, 128 * MiB) == UseKind::Write);
    // The BDA table's whole-window use: broad.
    CHECK(ClassifyGuestUse(false, false, 64 * MiB, 192 * MiB, false, 64 * MiB, 192 * MiB) == UseKind::BroadRead);
    CHECK(ClassifyGuestUse(false, false, 64 * MiB, 192 * MiB, true, 64 * MiB, 192 * MiB) == UseKind::BroadWrite);
    // Labels' ordering-only use, textures, host buffers: nothing.
    CHECK(ClassifyGuestUse(false, false, 0, UINT64_MAX, true, 0, 128 * MiB) == UseKind::Ignore);
    CHECK(ClassifyGuestUse(true, false, 0x1000, 0x2000, true, 0, 0) == UseKind::Ignore);
    CHECK(ClassifyGuestUse(false, true, 0x1000, 0x2000, true, 0, 0) == UseKind::Ignore);
    // Unknown window: precise.
    CHECK(ClassifyGuestUse(false, false, 0x1000, 0x2000, false, 0, 0) == UseKind::Read);
}

TEST(RtStateMachineParkCleanRelease) {
    ResidentTargets t;
    t.NoteRendered(7, 0x100000, 0x200000, 5);
    CHECK(t.Find(7)->state == State::Dirty);
    CHECK(t.Parked(0x100000, 0x200000).empty());  // the open batch's own targets are never written back for a use
    std::size_t parked = 0;
    auto toGuard = t.Park(5, &parked);
    CHECK_EQ(parked, std::size_t{1});
    CHECK_EQ(toGuard.size(), std::size_t{1});
    t.NoteGuarded(7, true);
    CHECK(t.Find(7)->state == State::Parked);
    CHECK_EQ(t.Parked(0x1ff000, 0x300000).size(), std::size_t{1});
    CHECK(t.Parked(0x200000, 0x300000).empty());  // end exclusive
    // Rendered again while parked: Dirty, guard kept, next park needs no new guard.
    t.NoteRendered(7, 0x100000, 0x200000, 6);
    CHECK(t.Find(7)->state == State::Dirty && t.Find(7)->guarded);
    CHECK(t.Park(6).empty());
    // Written back in batch 9: Releasing; released only once 9 completed.
    t.NoteClean(7, 9, true);
    CHECK(t.Find(7)->state == State::Releasing);
    CHECK(t.Parked(0x100000, 0x200000).empty());
    CHECK_EQ(t.Guarded(0x100000, 0x100001).size(), std::size_t{1});  // a CPU access still waits for it
    CHECK(t.Release(8).empty());
    const auto released = t.Release(9);
    CHECK_EQ(released.size(), std::size_t{1});
    CHECK(released[0].guarded && released[0].cpuTouched && released[0].handle == 7);
    CHECK(!t.Tracked(7));
}

TEST(RtReleasingRenderedAgainCancelsTheRelease) {
    ResidentTargets t;
    t.NoteRendered(1, 0, 0x10000, 1);
    t.Park(1);
    t.NoteGuarded(1, true);
    t.NoteClean(1, 2);
    t.NoteRendered(1, 0, 0x10000, 2);  // re-rendered in the batch holding its write-back
    CHECK(t.Release(5).empty());       // still Dirty: the guard stays
    CHECK(t.Find(1)->guarded && t.Find(1)->state == State::Dirty);
}

TEST(RtForgetKeepsAPendingGuardAsOrphan) {
    ResidentTargets t;
    t.NoteRendered(3, 0x40000, 0x80000, 1);
    t.Park(1);
    t.NoteGuarded(3, true);
    bool threw = false;
    try {
        t.Forget(3);  // parked: GPU results not in guest memory
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    t.NoteClean(3, 4);
    t.Forget(3);
    CHECK(t.Tracked(3) && t.Find(3)->orphan);
    CHECK_EQ(t.Guarded(0x40000, 0x80000).size(), std::size_t{1});
    CHECK_EQ(t.Release(4).size(), std::size_t{1});
    CHECK(!t.Tracked(3));
    // An unguarded clean target goes at once.
    t.NoteRendered(4, 0, 0x1000, 5);
    t.NoteClean(4, 5);
    t.Forget(4);
    CHECK(!t.Tracked(4));
}

TEST(RtUseWriteBacksPlan) {
    ResidentTargets t;
    t.NoteRendered(1, 0x200000, 0x300000, 1);  // parked
    t.NoteRendered(2, 0x100000, 0x180000, 1);  // parked, lower address
    t.Park(1);
    t.NoteRendered(3, 0x400000, 0x500000, 2);  // dirty in the open batch: never planned
    const std::vector<GuestUseView> uses = {
        {0x250000, 0x251000, UseKind::Read},
        {0x170000, 0x171000, UseKind::Write},
        {0x200000, 0x210000, UseKind::Write},  // same target as the first: once, cause upgraded to the store
        {0x400000, 0x500000, UseKind::Write},
        {0, 0x1000, UseKind::Ignore},
    };
    const auto plan = PlanUseWriteBacks(t, uses, false);
    CHECK_EQ(plan.handles.size(), std::size_t{2});
    CHECK(plan.handles[0].first == 2 && plan.handles[0].second == RtFlush::GpuWrite);
    CHECK(plan.handles[1].first == 1 && plan.handles[1].second == RtFlush::GpuWrite);
    // Broad: reads skipped (counted), writes flush.
    const std::vector<GuestUseView> broad = {{0, 64 * MiB, UseKind::BroadRead}};
    const auto skipped = PlanUseWriteBacks(t, broad, false);
    CHECK(skipped.handles.empty());
    CHECK_EQ(skipped.broadReadsSkipped, std::uint64_t{1});
    CHECK_EQ(PlanUseWriteBacks(t, broad, true).handles.size(), std::size_t{2});
    const std::vector<GuestUseView> broadWrite = {{0, 64 * MiB, UseKind::BroadWrite}};
    const auto bw = PlanUseWriteBacks(t, broadWrite, false);
    CHECK_EQ(bw.handles.size(), std::size_t{2});
    CHECK(bw.handles[0].second == RtFlush::BroadWrite);
}

TEST(RtGpuStorePlan) {
    ResidentTargets t;
    t.NoteRendered(1, 0x10000, 0x20000, 1);
    t.NoteRendered(2, 0x20000, 0x40000, 1);
    t.Park(1);
    const auto whole = PlanGpuStore(t, 0x10000, 0x20000);
    CHECK_EQ(whole.discard.size(), std::size_t{1});
    CHECK(whole.writeBack.empty());
    const auto partial = PlanGpuStore(t, 0x18000, 0x28000);
    CHECK(partial.discard.empty());
    CHECK_EQ(partial.writeBack.size(), std::size_t{2});
    const auto both = PlanGpuStore(t, 0, 0x100000);
    CHECK_EQ(both.discard.size(), std::size_t{2});
}

TEST(RtCounterLine) {
    RtCounters c;
    c.deferred = 10;
    c.flushed[static_cast<std::size_t>(RtFlush::Fault)] = 2;
    c.discarded[static_cast<std::size_t>(RtDiscard::Remap)] = 1;
    c.faults = 3;
    const auto line = FormatRtCounters(RtMode::Resident, c, 4, 64 * MiB, 4, 4096);
    CHECK(line.find("[rt-resident] mode=resident deferred 10 flushed 2 discarded 1 faults 3") == 0);
    CHECK(line.find("fault=2") != std::string::npos);
    CHECK(line.find("remap=1") != std::string::npos);
}

// ---------------------------------------------------------------------------------------------------------------
// Ordering model. One guest page of command-buffer memory that a render target also covered. The GPU executes
// batches in order; a batch's stores (retiles, labels) reach "memory" when it completes. The CPU only touches the page
// when it is not guarded (else it "faults" and the device's resolution runs first). This is the order of the
// zero-PM4 failure: target rendered -> label (fence) visible -> guest recycles the memory as a command buffer (CPU
// store) -> a later trigger retiles the stale target over it.
namespace {
struct Model {
    enum class Policy { Eager, Resident, LazyUnguarded };
    Policy policy = Policy::Eager;
    ResidentTargets targets;
    std::set<std::uint64_t> guarded;            // owners
    std::uint64_t open = 1, completed = 0;
    std::map<std::uint64_t, std::vector<std::string>> stores;  // batch -> stores it makes
    std::string memory = "old";
    bool authoritative = false;
    static constexpr std::uint64_t Target = 1, Begin = 0x10000, End = 0x20000;

    void render() {
        authoritative = true;
        if (policy != Policy::Eager) targets.NoteRendered(Target, Begin, End, open);
    }
    void writeBack() {
        stores[open].push_back("texels");
        authoritative = false;
        targets.NoteClean(Target, open);
    }
    void submit() {
        if (policy == Policy::Eager) {
            if (authoritative) writeBack();
        } else {
            for (const auto h : targets.Park(open)) {
                if (policy == Policy::Resident) {
                    guarded.insert(h);
                    targets.NoteGuarded(h, true);
                }
            }
        }
        ++open;
    }
    void complete() {
        while (completed + 1 < open) {
            ++completed;
            for (const auto& s : stores[completed]) memory = s;
        }
        for (const auto& r : targets.Release(completed))
            if (r.guarded) guarded.erase(r.handle);
    }
    // The device's CPU-access resolution (fault / waitForAccess / hooks): write back, submit, wait, release.
    void cpuStore(const std::string& bytes) {
        if (!guarded.empty()) {
            if (authoritative) writeBack();
            submit();
            complete();
        }
        CHECK(guarded.empty());
        memory = bytes;
    }
    // A later trigger (a GPU use, an alias upload) for whatever is still pending.
    void laterTrigger() {
        if (policy == Policy::Eager) return;
        if (!targets.Parked(Begin, End).empty() && authoritative) writeBack();
        submit();
        complete();
    }
};

std::string Replay(Model::Policy policy) {
    Model m;
    m.policy = policy;
    m.render();         // batch 1 renders the target over the page
    m.submit();         // its label is recorded in batch 1 too
    m.complete();       // the guest sees the label: the GPU is done with the target
    m.cpuStore("pm4");  // the guest recycles the page for a command buffer
    m.laterTrigger();   // some later batch touches the range
    m.laterTrigger();
    return m.memory;
}
}

TEST(RtRecycledMemoryNeverClobbered) {
    // Eager: retile at batch 1's end, before its label; the guest's store lands after it.
    CHECK_EQ(Replay(Model::Policy::Eager), std::string("pm4"));
    // Resident: the store faults, the retile lands first, nothing is pending afterwards.
    CHECK_EQ(Replay(Model::Policy::Resident), std::string("pm4"));
    // The unsafe lazy write-back (no guard; today's host-only depth/stencil planes behave like this): the late
    // retile overwrites the command buffer. The test documents the failure the guard removes.
    CHECK_EQ(Replay(Model::Policy::LazyUnguarded), std::string("texels"));
}
