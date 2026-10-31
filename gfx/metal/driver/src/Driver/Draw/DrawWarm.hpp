// PAR-STEP1 (internal design notes (not included), step 1): a speculative draw-translation cache warmer.
//
// One worker thread walks the queue-0 submission the command processor (CP) thread is executing, a bounded number
// of draws ahead of it, on its own copy of the register state. For each plain draw it decodes the state and the
// programs and runs, per stage, exactly the translation the CP's Driver::materializeDrawStage runs (InvocationFor,
// ShaderMemory::Capture, PreparedShaderInvocation::Materialize). Materialize inserts its result into the
// recompiler's result memo (materializePreparedMemoized, keyed by the variant and the hash of everything the result
// is built from), so when the CP reaches the draw its own Materialize is a memo hit.
//
// Correctness does not depend on the worker: it only adds memo entries under the memo's own exact key. A worker
// capture that read other bytes than the CP's (memory written in between, a pending GPU write the CP's hook serves,
// register state the worker did not model) has another hash and is never returned to the CP. The worker records no
// GPU work, takes no device lock, lands no wait or label and never writes guest memory.
//
// Opt-in: APS5_DRAW_WARM=1 (off by default). APS5_DRAW_WARM_AHEAD=<n> (default 16, 1..256) bounds how many draws
// the worker may have warmed beyond the CP's current draw (the memo keeps 256 results per shader).
// APS5_DRAW_WARM_STATS=1 (or APS5_PROFILE_DRAW) prints a [draw-warm] line every 10 s.
//
// DA-FIX (ahead mode): APS5_DRAW_AHEAD_WORKERS=<n> (default 2, 1..4) workers walk the submission, worker k translating
// the draws whose ordinal is k mod n; APS5_DRAW_AHEAD_QOS=utility|background|default|initiated|interactive (default
// utility: the workers prefer the efficiency cores and never take a performance core from the CP or the game's
// threads). A worker at its lead limit sleeps until the CP has passed half of its lead (one wake per lead/2 draws, not
// one per draw), and the CP only signals a worker whose wake point it has reached.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace ShaderRecompiler {
struct SpirvTarget;
}

namespace AgcDriver {
struct QueueState;
}

namespace AgcDriver::DriverDetail {

struct Submission;

namespace DrawAhead {
struct Hooks;
struct Slot;
}

namespace DrawWarm {

// APS5_DRAW_WARM, read once.
bool Enabled();

// CP thread, at the start of a submission's packet loop: hands the worker the submission and a copy of the queue's
// register state. `target` and `fixedSlots` are the device's Target() and GraphicsPipelineLibraries(). The
// submission must stay alive and unchanged until End() returns.
void Begin(const Submission& submission, const QueueState& start, const ShaderRecompiler::SpirvTarget& target, bool fixedSlots);

// PAR-STEP2 (DrawAhead.hpp, APS5_DRAW_AHEAD=1): as Begin, but the worker translates each draw with the driver's own
// functions (`hooks`, copied) and publishes a slot per translated draw instead of only warming the memo.
void BeginAhead(const Submission& submission, const QueueState& start, const DrawAhead::Hooks& hooks);

// CP thread, before it executes the draw packet at `cursor` (its dword offset in submission.commands). `active`: a
// Begin/BeginAhead is running for this submission; `queue0`: the queue-0 CP (counted by the [cp-time] line).
void Progress(std::size_t cursor, bool active, bool queue0);

// CP thread, after Progress(cursor): the slot the worker published for the draw at `cursor`, or nullptr (not
// translated yet, not translatable, or not in ahead mode). Never waits; drops the slots of draws before `cursor`.
std::shared_ptr<DrawAhead::Slot> Take(std::size_t cursor);

// CP thread, when the submission's packet loop ends (normally or by an exception): returns once the worker no
// longer reads the submission. Safe to call without a Begin.
void End();

// DA-FIX: the CP hands what it consumed (the slot, the erased draw entry and everything they own) to the workers,
// which destroy it between draws: no worker-allocated memory is freed on the CP thread.
void Retire(std::shared_ptr<const void> garbage);

// DA-FIX instrumentation ([cp-time] every 10 s; APS5_CP_TIME=1, APS5_DRAW_AHEAD_STATS=1 or APS5_PROFILE_DRAW, with
// draw-ahead on or off, so one A/B pair of boots compares the same numbers). CpScope brackets one queue-0 packet
// loop (outermost Driver::execute only): wall time, the CP thread's CPU time, the submission count.
bool CpTimeEnabled();
void NoteConsumeNs(std::uint64_t nanoseconds);
struct CpScope {
    explicit CpScope(bool queue0);
    ~CpScope();
    CpScope(const CpScope&) = delete;
    CpScope& operator=(const CpScope&) = delete;

private:
    bool counted = false;
    bool active = false;
    std::uint64_t wallStart = 0;
    std::uint64_t cpuStart = 0;
};

// RAII form of End() for the packet loop.
struct Scope {
    bool active = false;
    ~Scope() {
        if (active) End();
    }
};

}

}
