// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <cstdlib>
namespace AgcDriver::Metal {
inline std::array<std::atomic<std::uint64_t>, 64> recordedWork{};
inline std::size_t WorkIndex(std::uint32_t queue) { return queue == 0 ? 0 : std::min<std::size_t>(queue - 0x20u + 1u, recordedWork.size() - 1); }
inline std::uint64_t RecordedWorkSinceSubmit(std::uint32_t queue) { return recordedWork[WorkIndex(queue)].load(std::memory_order_relaxed); }
// GX-BATCH-WORK-RESET: counted work of every queue in the open batch (reset at every commit; diagnostics).
inline std::atomic<std::uint64_t> batchWork{0};
inline std::atomic<std::uint64_t> earlyCapCuts{0};  // cap submits whose batch held fewer than the cap (stale per-queue count)
inline void CountRecordedWork(std::uint32_t queue) {
    recordedWork[WorkIndex(queue)].fetch_add(1, std::memory_order_relaxed);
    batchWork.fetch_add(1, std::memory_order_relaxed);
}
inline std::uint64_t BatchWorkSinceCommit() { return batchWork.load(std::memory_order_relaxed); }
inline void NoteCapCut(std::uint64_t cap) {
    if (BatchWorkSinceCommit() < cap) earlyCapCuts.fetch_add(1, std::memory_order_relaxed);
}
// A colour target of a draw dropped at decode time for mismatched layer counts (MetalDevice.cpp NoteLayerMismatchDraw).
struct LayerMismatchTarget {
    std::uint32_t slot, format, width, height, depth, layers;
    bool dcc;
};
void NoteLayerMismatchDraw(const LayerMismatchTarget* targets, std::size_t count);
// A compute dispatch dropped for 'guest texture descriptor has a base mip level past its last mip level' (GX-CS-MIPTAIL); `message` is the
// exception text ('compute shader 0x<addr>: ...'). Counts it and logs once per distinct shader address.
void NoteComputeFatalDrop(const char* message);
// GX-CARRIER-SUBMIT: what the guest can wait for that was recorded into the open batch since the last submit, per queue:
// GPU label stores (deferred labels, RELEASE_MEM / EOP labels, sample dumps) and EOP interrupts riding the batch's
// completion. Not recorded work (the batch cap ignores them). AnyPS5's Vulkan recorder put such a batch under a 1 ms
// label deadline (Recorder::PendingLabelSince); the Metal device never sets that deadline, so a submission that left them
// in the open batch with no counted work (a label- or interrupt-only command buffer, or one after a cap flush) was not
// submitted at its end: the label and the interrupt waited for the next unrelated submit while the command processor
// idled, and a guest thread blocked on them (BlockUntilGPUIdle, a fence) stalled. APS5_NO_CARRIER_SUBMIT=1: old behaviour.
inline std::array<std::atomic<std::uint64_t>, 64> carriedWork{};
inline bool CarrierSubmitOn() {
    static const bool off = [] { const char* v = std::getenv("APS5_NO_CARRIER_SUBMIT"); return v != nullptr && v[0] == '1'; }();
    return !off;
}
inline std::uint64_t CarriedSinceSubmit(std::uint32_t queue) { return CarrierSubmitOn() ? carriedWork[WorkIndex(queue)].load(std::memory_order_relaxed) : 0; }
inline void NoteCarried(std::uint32_t queue) { carriedWork[WorkIndex(queue)].fetch_add(1, std::memory_order_relaxed); }
inline void ClearCarried(std::uint32_t queue) { carriedWork[WorkIndex(queue)].store(0, std::memory_order_relaxed); }  // the open batch was submitted
inline void ResetRecordedWork(std::uint32_t queue) {
    recordedWork[WorkIndex(queue)].store(0, std::memory_order_relaxed);
    carriedWork[WorkIndex(queue)].store(0, std::memory_order_relaxed);
}
// GX-BATCH-WORK-RESET: the counters above describe the ONE open batch every queue records into, but only the driver sites
// that submit for their own queue (cap, suspend, flip, submission end) reset that queue's slot. Every other commit (another
// queue's submission end, an EOP interrupt, an untagged submit, a CPU wait, the presenter, staging back-pressure) left the
// other queues' counts of work already committed in place: their next cap check cut the fresh batch early (a "cap" batch
// with fewer than APS5_BATCH_CAP counted packets in it; up to APS5_BATCH_CAP_MAX less work than the adaptive cap allows)
// and a submission end submitted for a stale carried count. MetalRuntime::Submit calls this after every commit (under
// GpuMutex): all slots restart at zero. Work counted after its batch was committed lands in the next batch's count
// (harmless: at most one early cut); a carried label is never cleared while it is still in the open batch.
// APS5_NO_BATCH_WORK_RESET=1: per-queue resets only, as before.
inline bool BatchWorkResetOn() {
    static const bool on = [] { const char* v = std::getenv("APS5_NO_BATCH_WORK_RESET"); return v == nullptr || v[0] != '1'; }();
    return on;
}
inline void NoteBatchCommitted() {
    batchWork.store(0, std::memory_order_relaxed);
    if (!BatchWorkResetOn()) return;
    for (auto& w : recordedWork) w.store(0, std::memory_order_relaxed);
    for (auto& w : carriedWork) w.store(0, std::memory_order_relaxed);
}
// The end of a submission submits the open batch when it holds counted work, deferred labels, a Vulkan-recorder label
// or (GX-CARRIER-SUBMIT) something the guest waits for. Pure: the driver's decision, unit-tested.
inline bool SubmissionEndSubmits(bool deferredLabels, bool recorderLabel, std::uint64_t recorded, std::uint64_t carried) {
    return deferredLabels || recorderLabel || recorded != 0 || carried != 0;
}
// GX-GPU-PASS / GX-GPU-CAPTURE: guest flip packets the driver executed (the n-th flip is the n-th [flip] line of
// APS5_TRACE_FLIP), counted after the flip's batch was submitted. One relaxed add per flip.
inline std::atomic<std::uint64_t> guestFlips{0};
inline void NoteGuestFlip() { guestFlips.fetch_add(1, std::memory_order_relaxed); }

// GX-BATCH-WHY: why the open batch (one command buffer shared by every guest queue) is committed. A caller about to submit
// names the reason with a BatchEndScope; MetalRuntime::Submit counts the batch under the reason of the OUTERMOST scope
// of its thread (the packet-level cause, not the helper that ran the submit), else Other. One relaxed thread-local store
// per scope, nothing per draw. The counts are printed as one [batch-end] line per 10 s (APS5_PROFILE_GPU, APS5_PROFILE_DRAW
// or APS5_TRACE_BATCH_ENDS).
enum class BatchEnd : std::uint8_t {
    Other,            // untagged (shutdown, tests, unported AnyPS5 callers)
    Cap,              // flushBetweenPackets: RecordedWorkSinceSubmit reached APS5_BATCH_CAP
    LabelDeadline,    // flushBetweenPackets: a queued label older than APS5_LABEL_FLUSH_US
    LabelPacket,      // a label packet's own flush (APS5_NO_LABEL_BATCH_SUBMIT modes only)
    SubmissionEnd,    // end of a queue-0 submission with work or labels recorded
    SubmissionEndAsync,  // end of a submission of another queue (compute / async): it ends queue 0's batch too
    Suspend,          // a suspend point of a submission
    Flip,             // the flip packet
    Interrupt,        // RELEASE_MEM / EOP with an interrupt while work is open
    Drain,            // a packet the GPU cannot order (CPU fallback): submit and wait
    UntaggedSubmitRecorded,  // VulkanDevice::SubmitRecorded from untagged code (AnyPS5 WaitMemory poll loop, ...)
    CpuWait,          // MetalRuntime::Wait on the open batch (waitForAccess, transient back-pressure, ...)
    Idle,             // VulkanDevice::WaitIdle
    StagingFull,      // staging ring / transient budget more than half used by the open batch
    Carrier,          // AfterRecordedWork: an empty batch carries a completion action
    Present,          // MetalPresenter: the presentation batch
    Count
};
inline constexpr const char* BatchEndNames[] = {"other", "cap", "label-deadline", "label-packet", "submission-end", "submission-end-async", "suspend", "flip", "interrupt", "drain",
                                                 "untagged-submit-recorded", "cpu-wait", "idle", "staging-full", "carrier", "present"};
static_assert(sizeof(BatchEndNames) / sizeof(BatchEndNames[0]) == static_cast<std::size_t>(BatchEnd::Count));
inline thread_local BatchEnd batchEndReason = BatchEnd::Other;
struct BatchEndScope {
    explicit BatchEndScope(BatchEnd reason) : set(batchEndReason == BatchEnd::Other) {
        if (set) batchEndReason = reason;
    }
    ~BatchEndScope() {
        if (set) batchEndReason = BatchEnd::Other;
    }
    BatchEndScope(const BatchEndScope&) = delete;
    BatchEndScope& operator=(const BatchEndScope&) = delete;
    bool set;
};
}
