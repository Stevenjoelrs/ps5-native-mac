// Metal driver build: AnyPS5 Execution/src/Driver/Queues/Submission.cpp rev 7181fe9, ported (item GX-CP-DRIVER-WIRE):
// copyCommands is the gfx command processor's CommandStream flattening. The rest is AnyPS5's, unchanged.
// SPDX-License-Identifier: GPL-2.0-only
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include "prx/libSceAgcDriver/Execution/include/CommandStream.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/Submission.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/SynchronizationStatistics.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/SubmissionCapture.hpp"
#include "prx/libSceAgcDriver/Execution/include/ThreadPriority.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "GuestWriteTrace.hpp"
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace AgcDriver::DriverDetail {

namespace {

std::uint64_t captureTime() {
    return static_cast<std::uint64_t>(std::llround(TraceMs() * 1000.0));
}

// GX-ZEROPM4-TRACE: the guest allocation holding an address (APS5_TRACE_ZEROPM4).
bool lookupAllocation(std::uint64_t address, std::uint64_t& begin, std::uint64_t& end, std::string& text) {
    const auto range = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(address), false);
    if (range == nullptr || address < range->address || address >= range->address + range->bytes) return false;
    begin = range->address;
    end = range->address + range->bytes;
    char line[256];
    std::snprintf(line, sizeof line, "range 0x%llx+0x%llx (allocation 0x%llx+0x%llx) readable %d writable %d gpu %d; offset of the buffer in it 0x%llx", static_cast<unsigned long long>(range->address),
                  static_cast<unsigned long long>(range->bytes), static_cast<unsigned long long>(range->allocationAddress), static_cast<unsigned long long>(range->allocationBytes), range->readable ? 1 : 0,
                  range->writable ? 1 : 0, range->gpu ? 1 : 0, static_cast<unsigned long long>(address - range->address));
    text = line;
    return true;
}

void writeCaptured(Driver& driver, SubmissionCapture& capture, const CapturedSubmission& captured) {
    try {
        capture.Write(captured);
    } catch (...) {
        driver.ReportFailure(std::current_exception());
        throw;
    }
}

}

// Port (GX-CP-DRIVER-WIRE): the copy is the gfx command processor's FlattenCommands (cp/src/CommandStream.cpp), the
// same flattening as AnyPS5's copySegment (jumps, chains, predicated INDIRECT_BUFFER ranges, COND_EXEC guards, REWIND,
// the 2^26-dword budget) plus COND_INDIRECT_BUFFER with a comparison (kept with its THEN/ELSE buffers, decided at
// execution by the StreamWalker in PacketExecution.cpp) and an iterative chain walk with a 32-level nesting cap.
// Driver::copySegment is no longer defined: nothing calls it on this build.
void Driver::copyCommands(Submission& submission, const std::uint32_t* guest, std::size_t words) {
    Pm4::CommandStream stream;
    Pm4::FlattenCommands(stream, guest, words);
    submission.commands = std::move(stream.commands);
    submission.conditionalEnds = std::move(stream.conditionalEnds);
    submission.branches = std::move(stream.branches);
    submission.rewindTail = stream.rewindTail;
    submission.rewindWords = stream.rewindWords;
}

void Driver::readRegisterLists(Submission& submission) {
    submission.registerLists.clear();
    for (std::size_t cursor = 0; cursor < submission.commands.size(); cursor += Pm4::PacketWords(submission.commands[cursor])) {
        const auto header = submission.commands[cursor];
        if ((header >> 30u) != 3u || !Pm4::IndirectRegisterOpcode((header >> 8u) & 0xffu)) continue;
        try {
            submission.registerLists.emplace(cursor, Pm4::ReadIndirectRegisters(std::span<const std::uint32_t>(submission.commands).subspan(cursor, Pm4::PacketWords(header))));
        } catch (const std::exception& error) {
            throw std::runtime_error("AGC driver: " + Pm4::Name(header) + " at DWORD " + std::to_string(cursor) + ": " + error.what());
        }
    }
}

void Driver::waitForFlipRoom(const Submission& submission) {
    for (std::size_t cursor = 0; cursor < submission.commands.size(); cursor += Pm4::PacketWords(submission.commands[cursor])) {
        if (submission.commands[cursor] != FlipPacketHeader) continue;
        std::shared_ptr<IVideoOutput> output;
        {
            std::lock_guard lock(mutex);
            const auto found = outputs.find(submission.commands[cursor + 1]);
            require(found != outputs.end(), "flip references an unregistered video output");
            output = found->second;
        }
        output->WaitForFlipRoom();
    }
}

bool Driver::awaitsTitle(std::uint64_t awaited) const {
    return runningWorkers.load(std::memory_order_acquire) == 0 && orderHolders.load(std::memory_order_acquire) == 0 && !completionsPending() && !Graphics::Recorder::SnapshotWriteOverlaps(awaited, 4);
}

void Driver::noteAwaitingTitle(std::uint32_t queue, std::uint64_t awaited) {
    if (queue != 0 || flipHolders.load(std::memory_order_acquire) == 0 || queue0AwaitsTitle.load(std::memory_order_acquire) || !awaitsTitle(awaited)) return;
    std::lock_guard lock(mutex);
    queue0AwaitsTitle.store(true, std::memory_order_release);
    changed.notify_all();
}

void Driver::holdFlipBehindWorker(const Submission& submission) {
    if (submission.queue != 0 || onWorkerThread()) return;
    bool flips = false;
    for (std::size_t cursor = 0; cursor < submission.commands.size() && !flips; cursor += Pm4::PacketWords(submission.commands[cursor])) flips = submission.commands[cursor] == FlipPacketHeader;
    if (!flips) return;
    std::unique_lock lock(mutex);
    flipHolders.fetch_add(1, std::memory_order_acq_rel);
    changed.wait(lock, [&] { return failure != nullptr || stopping.load(std::memory_order_acquire) || shutdownToken.stop_requested() || flipsAhead.load(std::memory_order_acquire) == 0 || queue0AwaitsTitle.load(std::memory_order_acquire); });
    flipHolders.fetch_sub(1, std::memory_order_acq_rel);
}

void Driver::releaseFlipHold() {
    std::lock_guard lock(mutex);
    flipsAhead.fetch_sub(1, std::memory_order_acq_rel);
    if (flipHolders.load(std::memory_order_acquire) != 0) changed.notify_all();
}

void Driver::reserveOutputs(Submission& submission) {
    for (std::size_t cursor = 0; cursor < submission.commands.size();) {
        const auto* words = submission.commands.data() + cursor;
        if (words[0] == RenderingWaitPacketHeader) {
            const auto output = outputs.find(words[1]);
            require(output != outputs.end(), "rendering wait references an unregistered video output");
            auto wait = output->second->CaptureRenderingWait(words[2]);
            require(wait != nullptr, "video output returned a null rendering wait");
            submission.renderingWaits.emplace(cursor, std::move(wait));
        }
        noteHeldAtSubmit(submission, cursor);
        if (words[0] == FlipPacketHeader) {
            const auto output = outputs.find(words[1]);
            require(output != outputs.end(), "flip references an unregistered video output");
            const FlipInfo info{words[1], std::bit_cast<std::int32_t>(words[2]), words[3], std::bit_cast<std::int64_t>(static_cast<std::uint64_t>(words[4]) | (static_cast<std::uint64_t>(words[5]) << 32u))};
            auto request = output->second->Reserve(info);
            require(request != nullptr, "video output returned a null flip reservation");
            submission.flips.emplace(cursor, std::move(request));
        }
        cursor += Pm4::PacketWords(words[0]);
    }
}

void Driver::executeRewindTail(const Submission& stalled) {
    PerformanceTimer timing("Driver.Rewind");
    std::atomic_ref<std::uint32_t> control(*const_cast<std::uint32_t*>(stalled.rewindTail - 1));
    if ((control.load(std::memory_order_acquire) & Pm4::RewindValid) == 0) {
        noteWaitBlocked(stalled.queue, reinterpret_cast<std::uint64_t>(stalled.rewindTail - 1), true);
        struct BlockedWait {
            Driver& driver;
            std::uint32_t queue;
            ~BlockedWait() { driver.noteWaitBlocked(queue, 0, false); }
        } blocked{*this, stalled.queue};
        while ((control.load(std::memory_order_acquire) & Pm4::RewindValid) == 0) {
            CheckFailure();
            checkStopping();
            noteAwaitingTitle(stalled.queue, reinterpret_cast<std::uint64_t>(stalled.rewindTail - 1));
            PollSleep();
        }
    }
    Submission tail{};
    tail.queue = stalled.queue;
    if (APS5_ENABLE_TIMING_LOG) tail.receivedAt = std::chrono::steady_clock::now();
    copyCommands(tail, stalled.rewindTail, stalled.rewindWords);
    if (APS5_ENABLE_TIMING_LOG) tail.copiedAt = std::chrono::steady_clock::now();
    if (Metal::ZeroPm4::Enabled()) {
        char note[96];
        std::snprintf(note, sizeof note, "serial %llu queue 0x%x control 0x%08x", static_cast<unsigned long long>(stalled.serial), stalled.queue, control.load(std::memory_order_relaxed));
        Metal::ZeroPm4::NoteGuestBuffer("rewind-tail", stalled.rewindTail, stalled.rewindWords, tail.commands.size(), note);
    }
    try {
        validate(tail, stalled.rewindTail);
    } catch (const std::exception& error) {
        char note[96];
        std::snprintf(note, sizeof note, "REWIND tail of serial %llu, queue 0x%x, control dword 0x%08x", static_cast<unsigned long long>(stalled.serial), stalled.queue, control.load(std::memory_order_relaxed));
        Metal::ZeroPm4::OnReject("rewind-tail", stalled.rewindTail, stalled.rewindWords, tail.commands.size(), error.what(), note, &lookupAllocation);
        throw;
    }
    readRegisterLists(tail);
    if (APS5_ENABLE_TIMING_LOG) tail.validatedAt = std::chrono::steady_clock::now();
    waitForFlipRoom(tail);
    if (APS5_ENABLE_TIMING_LOG) tail.roomReadyAt = std::chrono::steady_clock::now();
    auto* const capture = SubmissionCapture::Active();
    auto captured = capture != nullptr ? SubmissionCapture::Prepare(tail.queue, SubmissionKind::Rewind, tail.commands, tail.conditionalEnds) : CapturedSubmission{};
    {
        std::lock_guard lock(mutex);
        rethrowFailure();
        checkStopping();
        reserveOutputs(tail);
        tail.shaders = shaders;
        tail.serial = stalled.serial;
        tail.received = ++eventSerial;
        if (capture != nullptr) capture->Take(captured, tail.serial, captureTime(), tail.heldAtSubmit);
    }
    if (capture != nullptr) writeCaptured(*this, *capture, captured);
    if (APS5_ENABLE_TIMING_LOG) tail.enqueuedAt = tail.dequeuedAt = tail.orderedAt = std::chrono::steady_clock::now();
    timing.Finish();
    execute(tail);
}

void Driver::Submit(const Packet* packet, std::uint32_t queue) {
    const auto receivedAt = APS5_ENABLE_TIMING_LOG ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    CheckFailure();
    require(queue == 0 || (queue >= 0x20 && queue < 0x58), "unsupported compute queue");
    GuestMemory::CheckRange(packet, sizeof(Packet), alignof(Packet));
    const auto descriptor = *packet;
    require(descriptor.flags == 0, "nonzero submission flags are not implemented");
    Submission submission{};
    submission.queue = queue;
    submission.receivedAt = receivedAt;
    static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    auto& costs = submissionCosts(queue);
    const auto start = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (descriptor.dw_num != 0) {
        // dw_num is a 32-bit guest count.  The overflow guard matters on a 32-bit
        // host only; spelling it as if constexpr keeps AppleClang's -Werror build
        // from warning that the comparison is tautologically true on arm64.
        if constexpr (sizeof(std::size_t) < sizeof(std::uint32_t))
            require(descriptor.dw_num <= std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t), "command size overflow");
        GuestMemory::CheckRange(descriptor.addr, static_cast<std::size_t>(descriptor.dw_num) * sizeof(std::uint32_t), alignof(std::uint32_t));
        copyCommands(submission, descriptor.addr, descriptor.dw_num);
    }
    const auto copied = profile ? std::chrono::steady_clock::now() : start;
    if (APS5_ENABLE_TIMING_LOG) submission.copiedAt = std::chrono::steady_clock::now();
    if (Metal::ZeroPm4::Enabled()) Metal::ZeroPm4::NoteGuestBuffer("submit", descriptor.addr, descriptor.dw_num, submission.commands.size(), "");
    try {
        validate(submission, descriptor.addr);
    } catch (const std::exception& error) {
        char note[64];
        std::snprintf(note, sizeof note, "queue 0x%x, rewind tail %s", queue, submission.rewindTail != nullptr ? "yes" : "no");
        Metal::ZeroPm4::OnReject("submit", descriptor.addr, descriptor.dw_num, submission.commands.size(), error.what(), note, &lookupAllocation);
        throw;
    }
    readRegisterLists(submission);
    if (APS5_ENABLE_TIMING_LOG) submission.validatedAt = std::chrono::steady_clock::now();
    waitForFlipRoom(submission);
    holdFlipBehindWorker(submission);
    if (APS5_ENABLE_TIMING_LOG) submission.roomReadyAt = std::chrono::steady_clock::now();
    static const bool trace = std::getenv("APS5_TRACE_GPU") != nullptr;
    if (trace) std::fprintf(stderr, "[gpu] %.1f submit queue=0x%x dwords=%zu at %p\n", TraceMs(), queue, submission.commands.size(), static_cast<const void*>(descriptor.addr));
    const auto validated = profile ? std::chrono::steady_clock::now() : start;
    auto* const capture = SubmissionCapture::Active();
    auto captured = capture != nullptr ? SubmissionCapture::Prepare(queue, SubmissionKind::Submit, submission.commands, submission.conditionalEnds) : CapturedSubmission{};
    {
        std::lock_guard lock(mutex);
        rethrowFailure();
        checkStopping();
        require(accepted != std::numeric_limits<std::uint64_t>::max(), "submission serial overflow");
        reserveOutputs(submission);
        submission.shaders = shaders;
        submission.serial = accepted + 1;

        submission.received = ++eventSerial;
        if (capture != nullptr) capture->Take(captured, submission.serial, captureTime(), submission.heldAtSubmit);
        if (profile) {
            const auto now = std::chrono::steady_clock::now();
            submission.enqueuedAt = now;
            ++costs.submissions;
            costs.validateNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(validated - copied).count());
            costs.copyNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>((copied - start) + (now - validated)).count());
        }
        if (APS5_ENABLE_TIMING_LOG) submission.enqueuedAt = std::chrono::steady_clock::now();
        if (queue == 0 && !submission.flips.empty()) {
            submission.holdsFlip = true;
            flipsAhead.fetch_add(1, std::memory_order_acq_rel);
        }
        enqueue(std::move(submission));
        ++accepted;
    }
    changed.notify_all();
    if (capture != nullptr) writeCaptured(*this, *capture, captured);
}

void Driver::SuspendPoint() {
    const auto receivedAt = APS5_ENABLE_TIMING_LOG ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    require(!onWorkerThread(), "worker cannot suspend itself");
    auto* const capture = SubmissionCapture::Active();
    auto captured = capture != nullptr ? SubmissionCapture::Prepare(0, SubmissionKind::Suspend, {}, {}) : CapturedSubmission{};
    std::unique_lock lock(mutex);
    rethrowFailure();
    checkStopping();
    require(accepted != std::numeric_limits<std::uint64_t>::max(), "submission serial overflow");
    Submission boundary{};
    boundary.serial = accepted + 1;
    boundary.suspend = true;

    boundary.queue = 0;
    boundary.receivedAt = receivedAt;
    boundary.enqueuedAt = std::chrono::steady_clock::now();
    if (capture != nullptr) capture->Take(captured, boundary.serial, captureTime(), boundary.heldAtSubmit);
    enqueue(std::move(boundary));
    ++accepted;

    changed.notify_all();
    if (capture == nullptr) return;
    lock.unlock();
    writeCaptured(*this, *capture, captured);
}

bool Driver::waitFree(const Submission& submission) {
    if (submission.queue == 0 || submission.suspend || !submission.flips.empty() || !submission.renderingWaits.empty() || submission.rewindTail != nullptr) return false;
    for (std::size_t at = 0; at < submission.commands.size(); at += std::max<std::size_t>(1, Pm4::PacketWords(submission.commands[at]))) {
        const auto header = submission.commands[at];
        const auto opcode = (header >> 8u) & 0xffu;
        if ((header >> 30u) == 3u && (opcode == 0x3c || opcode == 0x93)) return false;
    }
    return true;
}

bool Driver::queue0Before(std::uint64_t received) const {
    if (queue0Executing != 0 && queue0Executing < received) return true;
    const auto worker = workers.find(0);
    if (worker == workers.end()) return false;
    for (const auto& pending : worker->second.pending) {
        if (pending.suspend) continue;
        return pending.received < received;
    }
    return false;
}

bool Driver::orderReleased(std::uint32_t queue, std::uint64_t received) const {
    if (!queue0Before(received)) return true;
    const auto awaited = queue0Awaited.load(std::memory_order_acquire);
    if (awaited == 0) return false;
    if (workers.at(queue).unfinishedWrites.contains(awaited & ~std::uint64_t{3})) return true;
    return runningWorkers.load(std::memory_order_acquire) == 0 && !completionsPending() && !Graphics::Recorder::SnapshotWriteOverlaps(awaited, 4);
}

void Driver::noteWaitBlocked(std::uint32_t queue, std::uint64_t awaited, bool blocked) {
    if (blocked) {
        if (runningWorkers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            idleEpoch.fetch_add(1, std::memory_order_release);
            changed.notify_all();
        }
    } else runningWorkers.fetch_add(1, std::memory_order_acq_rel);
    if (queue == 0) queue0Awaited.store(blocked ? awaited : 0, std::memory_order_release);
    if (queue == 0 && !blocked) queue0AwaitsTitle.store(false, std::memory_order_release);
    if (blocked && orderHolders.load(std::memory_order_acquire) != 0) {
        std::lock_guard lock(mutex);
        changed.notify_all();
    }
}

void Driver::enqueue(Submission submission) {
    const auto queue = submission.queue;
    submission.waitFree = waitFree(submission);
    auto& worker = workers[queue];
    for (const auto dword : submission.labelWrites) ++worker.unfinishedWrites[dword];
    worker.pending.push_back(std::move(submission));
    worker.queued.fetch_add(1, std::memory_order_acq_rel);
    if (!worker.thread.joinable()) worker.thread = std::thread([this, queue] {
        char role[32];
        std::snprintf(role, sizeof(role), "queue 0x%x worker", queue);
        try {
            RaiseWorkerThreadPriority(role);
        } catch (...) {
            ReportFailure(std::current_exception());
            return;
        }
        run(queue);
    });
}

void Driver::noteHeldAtSubmit(Submission& submission, std::size_t cursor) {
    const auto packet = std::span<const std::uint32_t>(submission.commands).subspan(cursor, std::min<std::size_t>(Pm4::PacketWords(submission.commands[cursor]), submission.commands.size() - cursor));
    const auto opcode = (packet[0] >> 8u) & 0xffu;
    if ((packet[0] >> 30u) != 3u) return;
    if (opcode == 0x49 || opcode == 0x37) {
        if (const auto label = Pm4::DecodeLabelWrite(packet)) {
            const auto bytes = label->Bytes();
            if (label->address % 4 == 0 && bytes.size() <= 64) {
                for (std::size_t offset = 0; offset < bytes.size(); offset += 4) submission.labelWrites.push_back(label->address + offset);
            }
        }
        return;
    }
    if ((opcode != 0x3c && opcode != 0x93) || packet.size() < 7 || ((packet[1] >> 4u) & 3u) != 1u) return;
    const auto wait = Pm4::DecodeWait(packet);
    const auto address = wait.address;
    const std::size_t bytes = wait.bytes;
    if (address % 4 != 0 || !GuestMemory::Accessible(reinterpret_cast<const void*>(address), bytes)) return;
    const auto worker = workers.find(submission.queue);
    for (std::size_t offset = 0; offset < bytes; offset += 4) {
        const auto dword = address + offset;
        if (std::find(submission.labelWrites.begin(), submission.labelWrites.end(), dword) != submission.labelWrites.end()) return;
        if (worker != workers.end() && worker->second.unfinishedWrites.contains(dword)) return;
    }
    std::uint64_t value = *reinterpret_cast<const volatile std::uint32_t*>(address);
    if (bytes == 8) value |= static_cast<std::uint64_t>(*reinterpret_cast<const volatile std::uint32_t*>(address + 4)) << 32u;
    if (Pm4::WaitComparesValue(packet, value)) submission.heldAtSubmit.insert(cursor);
}

void Driver::forgetUnfinishedWrites(QueueWorker& worker, const Submission& submission) {
    for (const auto dword : submission.labelWrites) {
        const auto found = worker.unfinishedWrites.find(dword);
        if (found == worker.unfinishedWrites.end()) continue;
        if (--found->second == 0) worker.unfinishedWrites.erase(found);
    }
}

}
