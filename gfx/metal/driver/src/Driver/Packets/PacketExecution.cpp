#include "MetalWorkCounter.hpp"
#include "../Draw/DrawWarm.hpp"
#include "../Draw/DrawAhead.hpp"
#include "../Draw/EarlyRetireDraw.hpp"
#include "MetalEarlyRetire.hpp"
#include "RhiShadow.hpp"
#include <time.h>
#include <optional>
#include <utility>
// Metal driver build: AnyPS5 Execution/src/Driver/Packets/PacketExecution.cpp rev 7181fe9, ported (tracker
// GX-CP-DRIVER-WIRE):
//  * the packet loop walks the flattened submission with the gfx command processor's Pm4::StreamWalker
//    (cp/src/CommandStream.cpp) instead of its own cursor: predication, predicated INDIRECT_BUFFER ranges, COND_EXEC
//    and COND_INDIRECT_BUFFER (THEN/ELSE decided here, at execution) are resolved by the walker. Before the walker
//    reads guest memory for a decision it calls back into the driver, which lands pending waits and queued labels
//    first, exactly where AnyPS5 did before predication and COND_EXEC, under the device-replacement shared lock as
//    AnyPS5 held it there.
//  * MEM_SEMAPHORE waits (0x39, SEM_SEL wait) poll without the device-replacement lock, like WAIT_REG_MEM: the
//    semaphore is signalled by the CPU or another queue's packet, which may need that lock to make progress. The
//    poll reports the queue blocked (noteWaitBlocked) and honours failures and shutdown. Signals still run in
//    Pm4::Execute (cp/src/Pm4.cpp) after their GPU writers.
// Everything else is AnyPS5's, unchanged.
// SPDX-License-Identifier: GPL-2.0-only
#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/CommandStream.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "ThreadOwned.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/SynchronizationStatistics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Synchronization/DeferredLabels.hpp"
#include "prx/libSceAgcDriver/Execution/include/CaptureTrace.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/PerformanceTimer.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Eq/include/Event.hpp"
#include <array>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <shared_mutex>
#include <mutex>
#include <string>
#include <unordered_map>

namespace AgcDriver::Metal {
// GX-DROP-TOTALS (device/MetalDevice.cpp): per-reason totals of the best-effort drops below, in the 10 s skip-count report.
void NoteBestEffortDrop(const char* kind, const char* reason);
}  // namespace AgcDriver::Metal

namespace AgcDriver::DriverDetail {
namespace {
// GX-DEVICE-ERROR-FATAL: 'Metal device error ...' (a GPU hang / "victim of GPU error recovery" seen while waiting for
// guest memory) means the device is gone; the best-effort catches turned it into a silent stream of dropped draws and
// dispatches. It now propagates (the process ends with the error). APS5_DROP_DEVICE_ERRORS=1 restores the drop.
bool DeviceErrorIsFatal(const std::exception& error) {
    static const bool keepDropping = std::getenv("APS5_DROP_DEVICE_ERRORS") != nullptr;
    return !keepDropping && std::strstr(error.what(), "Metal device error") != nullptr;
}
}  // namespace

template <typename TWork>
void Driver::timed(double WorkerProfile::*bucket, TWork&& work) {
    static thread_local WorkerProfile profile;
    static const bool report = std::getenv("APS5_PROFILE_DRAW") != nullptr;
    // GX-TELEMETRY-FREE: the buckets are only ever printed by the APS5_PROFILE_DRAW report below; without it no clock is
    // read (two per draw / dispatch / wait packet before).
    if (!report) {
        work();
        return;
    }
    const auto begin = std::chrono::steady_clock::now();
    work();
    const auto end = std::chrono::steady_clock::now();
    profile.*bucket += std::chrono::duration<double, std::milli>(end - begin).count();
    if (end - profile.reported > std::chrono::seconds(10)) {
        profile.reported = end;
        AgcDriver::ProfilePrint_nid_no_patch( "[gpu] worker at %.0f s: dispatch %.1f s, draw %.1f s, wait %.1f s\n", std::chrono::duration<double>(end - profile.start).count(), profile.dispatchMs / 1000, profile.drawMs / 1000, profile.waitMs / 1000);
    }
}

void Driver::execute(const Submission& submission) {
    auto* submissionTiming = includeTimingSubmission(submission, true);
    struct FlipHold {
        Driver& driver;
        bool held;
        void Release() {
            if (!held) return;
            held = false;
            driver.releaseFlipHold();
        }
        ~FlipHold() { Release(); }
    } flipHold{*this, submission.holdsFlip};
    if (submission.suspend) {
        PerformanceContext timingContext(submissionTiming);
        PerformanceTimer timing("Driver.Suspend");

        static const bool suspendDrain = std::getenv("APS5_SUSPEND_DRAIN") != nullptr;
        static const bool profile = std::getenv("APS5_PROFILE_DRAW") != nullptr;
        ++suspendPoints;
        auto& costs = submissionCosts(submission.queue);

        if (suspendDrain || Metal::SubmissionEndSubmits(!deferredLabels().labels.empty(), Graphics::Recorder::PendingLabelSince().has_value(), Metal::RecordedWorkSinceSubmit(submission.queue), Metal::CarriedSinceSubmit(submission.queue))) {
            const auto start = profile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Flush);
            std::lock_guard gpuLock(GuestMemory::GpuMutex());
            const auto localDevice = device.Load();
            recordDeferredLabels(localDevice.get(), submission.queue);
            if (localDevice != nullptr) {
                const Metal::BatchEndScope why(Metal::BatchEnd::Suspend);  // GX-BATCH-WHY
                if (suspendDrain) localDevice->WaitIdle();
                else {
                    localDevice->SubmitRecorded(submission.queue == 0);
                    Metal::ResetRecordedWork(submission.queue);
                }
            }
            ++costs.suspends;
            if (profile) costs.suspendNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        } else {
            ++costs.suspendsSkipped;
        }
        resetGraphics = true;
        return;
    }
    QueueState* state = nullptr;
    {
        std::lock_guard lock(mutex);
        if (submission.queue == 0 && resetGraphics) {
            queues.erase(0);
            resetGraphics = false;
        }
        state = &queues[submission.queue];
    }
    auto& queue = *state;
    static const bool traceGpu = std::getenv("APS5_TRACE_GPU") != nullptr;
    if (traceGpu) std::fprintf(stderr, "[gpu] %.1f execute serial=%llu queue=0x%x dwords=%zu\n", TraceMs(), static_cast<unsigned long long>(submission.serial), submission.queue, submission.commands.size());

    static const long dumpQueue = [] { const char* text = std::getenv("APS5_DUMP_QUEUE"); return text ? std::strtol(text, nullptr, 16) : -1L; }();
    if (static_cast<long>(submission.queue) == dumpQueue) {

        static int dumped = 0;
        if (dumped++ < 40) {
            std::string text = "[queue] submission " + std::to_string(submission.serial) + ":\n";
            for (std::size_t cursor = 0; cursor < submission.commands.size();) {
                const auto header = submission.commands[cursor];
                const auto count = Pm4::PacketWords(header);
                char line[200];
                int length = std::snprintf(line, sizeof(line), "[queue]   %s", Pm4::Name(header).c_str());
                for (std::size_t i = 1; i < count && i < 10 && length < 180; ++i) length += std::snprintf(line + length, sizeof(line) - length, " %08x", submission.commands[cursor + i]);
                text += line;
                text += "\n";
                cursor += count;
            }
            std::fputs(text.c_str(), stderr);
        }
    }
    PacketHistory recent{submission.commands};

    static const bool profilePackets = std::getenv("APS5_PROFILE_DRAW") != nullptr;

    thread_local PacketProfile* packetProfileSlot = nullptr;
    auto& packetProfile = ShaderRecompiler::ThreadOwned(packetProfileSlot);
    ++packetProfile.submissions;

    bumpEpoch(&EpochBumps::submissions);
    clearResolvedAhead();
    gateOpened() = true;
    struct ClearAhead {
        ~ClearAhead() { clearResolvedAhead(); }
    } clearAhead;
    // PAR-STEP1 (APS5_DRAW_WARM=1, off by default): a worker translates the next draws of this submission ahead of
    // this thread into the recompiler's result memo (Draw/DrawWarm.hpp). It only reads the submission and guest
    // memory; it is told each draw this thread starts and let go of the submission before the loop's end.
    // DA-FIX: [cp-time] (APS5_CP_TIME=1 / APS5_DRAW_AHEAD_STATS=1): this packet loop's wall and CPU time (queue 0).
    const DrawWarm::CpScope cpTime(submission.queue == 0);
    DrawWarm::Scope warmScope;
    // PAR-STEP2..4 (APS5_DRAW_AHEAD=1, off by default): the same worker translates the draws ahead with this driver's
    // own functions and publishes them; each draw packet below offers its slot to Driver::draw through the draw-entry
    // cache, where the usual validation decides (Draw/DrawAhead.hpp). Needs the register-keyed draw entries.
    DrawAhead::Hooks aheadHooks;
    if (submission.queue == 0 && DrawAhead::Enabled() && drawEntries() && registerKeyEnabled()) {
        if (auto aheadDevice = device.Load(); aheadDevice != nullptr) {
            aheadHooks = DrawAhead::Hooks{this, &Driver::decodeDraw, &Driver::materializeDrawStage, &Driver::validateVariant, &Driver::drawRegisterKey, &Driver::sameDecode,
                &Driver::queryPendingWrite, &Driver::observePendingWrite, hookWaitCounter(), &drawCache, &drawOrder, &drawCacheMutex, &drawCacheHits, &drawCacheVariants,
                &drawCacheVariantBytes, &Driver::variantBytes, drawCacheEntries(), std::move(aheadDevice)};
            DrawWarm::BeginAhead(submission, queue, aheadHooks);
            warmScope.active = true;
        }
    }
    if (!warmScope.active && submission.queue == 0 && DrawWarm::Enabled()) {
        if (const auto warmDevice = device.Load(); warmDevice != nullptr) {
            DrawWarm::Begin(submission, queue, warmDevice->Target(), warmDevice->GraphicsPipelineLibraries());
            warmScope.active = true;
        }
    }
    Pm4::StreamWalker walker(submission.commands, submission.conditionalEnds, submission.branches);
    walker.SetBeforeRead([&] {
        // Review fix: the walker decides before the packet's device lock is taken, but AnyPS5 landed the waits and
        // recorded the queued labels (on device.Load()) under that shared lock, so a device replacement
        // (Presentation.cpp) cannot run concurrently with the recording. Take it for the hook.
        std::shared_lock deviceUse(deviceReplacement);
        landPendingWaits(submission.queue);
        recordQueuedLabelsBeforeRead(submission.queue);
    });
    for (;;) {
        if (packetEpoch()) bumpEpoch(&EpochBumps::packets);
        CheckFailure();
        const auto resolved = walker.Next(queue);
        if (!resolved) break;
        const std::size_t cursor = *resolved;
        const auto header = submission.commands[cursor];
        const auto count = Pm4::PacketWords(header);
        const auto packet = std::span(submission.commands).subspan(cursor, count);
        const auto opcode = (header >> 8u) & 0xffu;
        if (APS5_ENABLE_TIMING_LOG && submission.queue == 0 && pendingFrameTiming == nullptr) includeTimingSubmission(submission, false);
        PerformanceContext timingContext(submission.queue == 0 ? pendingFrameTiming.get() : FrameTiming::Async());
        PerformanceTimer timing("Driver.Packet");
        std::shared_lock deviceUse(deviceReplacement, std::defer_lock);
        const bool semaphoreWait = opcode == 0x39 && Pm4::DecodeMemSemaphore(packet).wait;
        if (opcode != 0x3c && opcode != 0x93 && !semaphoreWait && header != RenderingWaitPacketHeader && header != FlipPacketHeader) deviceUse.lock();

        timing.Mark("device_lock");
        GuestMemory::SetCurrentPacket(header == FlipPacketHeader ? 0xffffu : opcode, submission.queue);
        CaptureTrace::Log("packet submission=%llu queue=%x offset=%zu header=%08x words=%zu", static_cast<unsigned long long>(submission.serial), submission.queue, cursor, header, packet.size());

        const auto flushStart = profilePackets ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        flushBetweenPackets(submission.queue, header, opcode == 0x49 || opcode == 0x37);
        timing.Mark("flush_between_packets");
        // GX-TELEMETRY-FREE: the start stamp is read by the profile only (one clock read per packet otherwise).
        PacketTimer packetTimer{profilePackets, header == FlipPacketHeader ? 0xffffu : opcode, submission.queue, packetProfile, profilePackets ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};

        if (profilePackets) {
            packetStartedAt() = packetTimer.start;
            pendingDispatchPhases() = {};
            pendingDrawPhases() = {};
        }
        const auto finishDispatchPacket = [&](bool indirect) {
            if (!profilePackets) return;
            const auto now = std::chrono::steady_clock::now();
            auto& pending = pendingDispatchPhases();
            if (pending.phases) {
                pending.ms[PhaseEpilogue] = std::chrono::duration<double, std::milli>(now - pending.tailAt).count();
                addDriverPhases(submission.queue != 0 ? OtherQueues : indirect ? Queue0Indirect : Queue0Direct, pending.ms, pending.hit, pending.validated);
            }
            if (indirect) return;
            auto& row = packetProfile.dispatchOutcomes[static_cast<std::size_t>(pending.outcome)];
            ++row.first;
            row.second += std::chrono::duration<double, std::milli>(now - packetTimer.start).count();
        };
        const auto finishDrawPacket = [&](bool drawn) {
            if (!profilePackets) return;
            const auto now = std::chrono::steady_clock::now();
            auto& pending = pendingDrawPhases();
            std::array<double, DrawDriverPhaseCount> ms{};
            if (drawn && pending.phases) {
                ms = pending.ms;
                ms[DrawRowEpilogue] = std::chrono::duration<double, std::milli>(now - pending.tailAt).count();
            } else {
                ms[DrawRowSkipped] = std::chrono::duration<double, std::milli>(now - packetTimer.start).count();
            }
            addDrawPhases(ms, drawn && pending.phases, pending.captures);
        };
        if (profilePackets) packetProfile.flushMs += std::chrono::duration<double, std::milli>(packetTimer.start - flushStart).count();

        bool wroteOnGpu = false, endOfPipeInterrupt = false, interruptDeferred = false, drawPacket = false, sampleDump = false;
        const bool drains = preparePacketMemory(submission, queue, packet, header, opcode, wroteOnGpu, endOfPipeInterrupt, interruptDeferred, drawPacket, sampleDump);
        traceLabel(packet, submission.queue);
        timing.Mark("prepare_memory");

        const bool waitPacket = opcode == 0x3c || opcode == 0x93 || semaphoreWait || header == RenderingWaitPacketHeader;
        struct Progress {
            Driver& driver;
            bool counted;
            ~Progress() {
                if (!counted) return;
                --driver.packetsInFlight;
                ++driver.packetsDone;
            }
        } progress{*this, !waitPacket};
        if (!waitPacket) ++packetsInFlight;
        recent.Record(cursor);
        if (header == RenderingWaitPacketHeader) {
            timed(&WorkerProfile::waitMs, [&] { submission.renderingWaits.at(cursor)->Wait(); });
        } else if (header == FlipPacketHeader) {
            CheckFailure();
            // Bench aid (opt-in): one line per guest flip with wall-clock ms, read by bench scripts.
            static const bool traceFlip = std::getenv("APS5_TRACE_FLIP") != nullptr;
            if (traceFlip)
                std::fprintf(stderr, "[flip] wall_ms=%lld queue=%u\n",
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()),
                             static_cast<unsigned>(submission.queue));
            std::uint64_t batchesAtFlip = 0, unsignaledAtFlip = 0;
            bool flipInterruptDeferred = false;
            if (!drains) {

                GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Flush);
                std::lock_guard gpuLock(GuestMemory::GpuMutex());
                const auto localDevice = device.Load();
                const Metal::BatchEndScope why(Metal::BatchEnd::Flip);  // GX-BATCH-WHY

                if (!recordLabelsForPacket(localDevice.get(), submission.queue) && localDevice != nullptr) {
                    localDevice->SubmitRecorded(submission.queue == 0);
                    Metal::ResetRecordedWork(submission.queue);
                }
                if (localDevice != nullptr) {
                    localDevice->FlipBatches(batchesAtFlip, unsignaledAtFlip);
                    const auto queueId = submission.queue;
                    flipInterruptDeferred = localDevice->AfterRecordedWork([queueId] { AgcDriverDeliverEopInterrupt(queueId); }, false);
                }
            }
            Metal::NoteGuestFlip();  // GX-GPU-PASS / GX-GPU-CAPTURE frame boundary: after the flip's batch was submitted
            if (!flipInterruptDeferred) AgcDriverDeliverEopInterrupt(submission.queue);
            ++flipsCounted;
            if (batchesAtFlip != 0) flipSerial = batchesAtFlip;
            flipBatchesUnsignaled += unsignaledAtFlip;

            timing.Mark("flip_flush");
            timing.FinishPacket(submission.serial, cursor, 0xffffu, count);
            auto frame = APS5_ENABLE_TIMING_LOG ? std::move(pendingFrameTiming) : std::make_shared<FrameTiming>(++frameSerial);
            require(frame != nullptr, "flip has no frame timing");
            const auto now = FrameTiming::Clock::now();
            if (!APS5_ENABLE_TIMING_LOG) frame->IncludeSubmission(submission.serial, now, now, now, true);
            frame->SetFlip(submission.serial, cursor, APS5_ENABLE_TIMING_LOG ? submission.receivedAt : now, now);
            if (APS5_ENABLE_TIMING_LOG) frame->CollectBackground();
            frame->NoteFlipBatches(batchesAtFlip, unsignaledAtFlip);
            CaptureTrace::Log("flip frame=%llu submission=%llu offset=%zu batch=%llu unsignaled=%llu", static_cast<unsigned long long>(frameSerial), static_cast<unsigned long long>(submission.serial), cursor, static_cast<unsigned long long>(batchesAtFlip), static_cast<unsigned long long>(unsignaledAtFlip));
            flipHold.Release();
            submission.flips.at(cursor)->GpuReady(frame);
        } else if (opcode == 0x15 || opcode == 0x16) {
            landPendingWaits(submission.queue);
            currentPacketOffset() = cursor;
            if (gateOpened()) {
                gateOpened() = false;
                timed(&WorkerProfile::dispatchMs, [&] { resolveGroupAhead(submission, queue, cursor); });
            }
            // GX-CS-MIPTAIL: AnyPS5's dispatch path throws 'compute shader 0x<addr>: ... guest texture descriptor has a
            // base mip level past its last mip level' (Graphics/src/GuestTextureResource.cpp:140, rethrown with the
            // shader address by Dispatch.cpp) while binding a sampled image, before any work of this dispatch is
            // recorded. Drop that dispatch like the draw-side recoverable errors (counted, logged once per shader
            // address; MetalDevice.cpp NoteComputeFatalDrop) instead of ending the process. Every other error still
            // propagates. APS5_THROW_ON_COMPUTE_MIPTAIL=1 restores the throw.
            bool computeDropped = false;
            const auto dropComputeMipTail = [&](const std::exception& error) {
                static const bool keepThrow = [] {
                    const char* v = std::getenv("APS5_THROW_ON_COMPUTE_MIPTAIL");
                    return v != nullptr && v[0] != '\0' && v[0] != '0';
                }();
                // GX-CS-GATHER-UNNORM: 'DescriptorBindingBuilder::Populate unnormalized guest sampler is used by a gather,
                // which is not implemented' is thrown the same way (binding population, nothing recorded yet); it ended
                // the menu boot menu3 at t148. Dropped likewise unless APS5_THROW_ON_COMPUTE_GATHER_UNNORM=1.
                static const bool keepGatherThrow = [] {
                    const char* v = std::getenv("APS5_THROW_ON_COMPUTE_GATHER_UNNORM");
                    return v != nullptr && v[0] != '\0' && v[0] != '0';
                }();
                const bool mipTail = !keepThrow && std::strstr(error.what(), "guest texture descriptor has a base mip level past its last mip level") != nullptr;
                const bool gatherUnnorm = !keepGatherThrow && std::strstr(error.what(), "unnormalized guest sampler is used by a gather, which is not implemented") != nullptr;
                // GX-CS-BEST-EFFORT: any other refused compute dispatch (e.g. "buffer descriptor uses an unsupported type")
                // is dropped too, each distinct reason logged once. APS5_STRICT_DRAWS=1 ends the process as before.
                static const bool strict = std::getenv("APS5_STRICT_DRAWS") != nullptr;
                if (DeviceErrorIsFatal(error)) return false;  // GX-DEVICE-ERROR-FATAL
                if (!mipTail && !gatherUnnorm && !strict) {
                    static std::mutex reasonsMutex;
                    static std::unordered_map<std::string, std::uint64_t> reasons;
                    std::string reason(error.what());
                    if (reason.size() > 160) reason.resize(160);
                    std::uint64_t n = 0;
                    {
                        const std::lock_guard lock(reasonsMutex);
                        n = reasons[reason]++;
                    }
                    if (n == 0 || (n + 1) % 1000 == 0) std::fprintf(stderr, "[gpu] dropped dispatch #%llu (GX-CS-BEST-EFFORT): %s\n", static_cast<unsigned long long>(n + 1), reason.c_str());
                    Metal::NoteBestEffortDrop("dispatch", reason.c_str());  // GX-DROP-TOTALS (was counted as a mip-tail drop)
                    computeDropped = true;
                    return true;
                }
                if ((!mipTail && !gatherUnnorm) || std::strstr(error.what(), "compute shader 0x") == nullptr) return false;
                Metal::NoteComputeFatalDrop(error.what());
                CaptureTrace::Log("dispatch-dropped submission=%llu offset=%zu reason=%.256s", static_cast<unsigned long long>(submission.serial), cursor, error.what());
                computeDropped = true;
                return true;
            };
            timed(&WorkerProfile::dispatchMs, [&] {
                try {
                    if (opcode == 0x15) dispatch(queue, packet, submission);
                    else dispatchIndirect(queue, packet, submission);
                } catch (const std::exception& error) {
                    if (!dropComputeMipTail(error)) throw;
                }
            });
            if (!computeDropped) Metal::CountRecordedWork(submission.queue);
            finishDispatchPacket(opcode == 0x16);
        } else if (opcode == 0x3c || opcode == 0x93) {
            static const bool traceGpu = std::getenv("APS5_TRACE_GPU") != nullptr;
            const auto waitStart = std::chrono::steady_clock::now();
            timed(&WorkerProfile::waitMs, [&] { waitMemory(packet, submission.queue, recent, submission.received, submission.heldAtSubmit.contains(cursor)); });
            gateOpened() = true;
            if (traceGpu && std::chrono::steady_clock::now() - waitStart > std::chrono::milliseconds(200)) {

                for (std::size_t next = cursor + count, shown = 0; next < submission.commands.size() && shown < 48; ++shown) {
                    const auto nextHeader = submission.commands[next];
                    const auto nextCount = Pm4::PacketWords(nextHeader);
                    const auto nextPacket = std::span(submission.commands).subspan(next, nextCount);
                    std::fprintf(stderr, "[gpu]   then %s", Pm4::Name(nextHeader).c_str());
                    for (std::size_t i = 1; i < nextPacket.size() && i < 7; ++i) std::fprintf(stderr, " %08x", nextPacket[i]);
                    std::fprintf(stderr, "\n");
                    next += nextCount;
                }
            }
        } else if (drawPacket) {
            DrawWarm::Progress(cursor, warmScope.active, submission.queue == 0);
            landPendingWaits(submission.queue);
            bool drawn = false;
            timed(&WorkerProfile::drawMs, [&] {
                static const bool traceDraws = std::getenv("APS5_TRACE_DRAWS") != nullptr;
                static const bool profileDraws = std::getenv("APS5_PROFILE_DRAW") != nullptr;
                const auto color = (static_cast<std::uint64_t>(readRegister(queue.context, 0x390)) << 40u) | (static_cast<std::uint64_t>(readRegister(queue.context, 0x318)) << 8u);
                const auto started = profileDraws ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                const auto countSkip = [&](Graphics::DrawSkip kind) {
                    if (profileDraws) Graphics::CountDrawSkip(kind, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count());
                };

                // RHI-P3 (device/RhiShadow.hpp, APS5_RHI_NATIVE): a depth-only draw the title's RHI hooks recorded is encoded
                // natively here, before any translation, with the packet's labels recorded first under the GPU mutex (as
                // the full path does). Fallback draws of that class are timed through the full path for the CP comparison.
                struct RhiClassTimer {
                    std::uint64_t t0 = 0;
                    ~RhiClassTimer() {
                        if (t0 != 0) Metal::RhiShadow::NotePm4ClassNs(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
                    }
                } rhiClassTimer;
                if (Metal::RhiShadow::On() && opcode != 0x2d) try {
                    // cheap, unlocked probe first: only a recorded depth-only draw costs more (user data, GPU mutex)
                    const auto t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    std::optional<Pm4::DrawParameters> params;
                    try {
                        params = Pm4::ResolveDraw(packet, queue);
                    } catch (const std::exception&) {
                    }
                    if (params) {
                        const Metal::RhiShadow::NativeDrawInput in{params->indexAddress, params->indexCount, params->instanceCount, params->indexed, params->indirect.has_value()};
                        auto probe = Metal::RhiShadow::NativeResult::NotCandidate;
                        if (Metal::RhiShadow::Recorded(in)) {
                            // raw register files: an unset register is "absent" (readRegister throws on it: P3b crash).
                            // SH: the user data the binding recipe sources from; context: the registers the
                            // fixed-function state is decoded from (P3e: the pass-context key).
                            std::array<std::uint32_t, Metal::RhiShadow::PacketShRegisters> sh{};
                            std::array<bool, Metal::RhiShadow::PacketShRegisters> present{};
                            // (rhix: the present registers only, not 512 contains + at)
                            std::as_const(queue.shader).ForEach([&](std::uint32_t r, std::uint32_t value) {
                                if (r < sh.size()) sh[r] = value, present[r] = true;
                            });
                            const auto ffOffsets = Metal::RhiShadow::FixedFunctionRegisters();
                            std::array<std::uint32_t, 128> ff{};
                            std::array<bool, 128> ffPresent{};
                            const auto& context = std::as_const(queue.context);
                            for (std::size_t i = 0; i < ffOffsets.size() && i < ff.size(); ++i)
                                if (context.contains(ffOffsets[i])) {
                                    ff[i] = context.at(ffOffsets[i]);
                                    ffPresent[i] = true;
                                }
                            Metal::RhiShadow::SetPacketUserData(in, sh.data(), present.data(), ff.data(), ffPresent.data());
                            {  // (rhix GX-RHI-PGM-PICK: the pixel-skip registers outside the fixed-function set)
                                const auto pgmOffsets = Metal::RhiShadow::ProgramRegisters();
                                std::array<std::uint32_t, 4> pv{};
                                std::array<bool, 4> pp{};
                                for (std::size_t i = 0; i < pgmOffsets.size() && i < pv.size(); ++i)
                                    if (context.contains(pgmOffsets[i])) pv[i] = context.at(pgmOffsets[i]), pp[i] = true;
                                Metal::RhiShadow::SetPacketProgramRegisters(pv.data(), pp.data());
                            }
                            rhiClassTimer.t0 = t0;
                            probe = Metal::RhiShadow::Probe(in);
                        }
                        if (probe == Metal::RhiShadow::NativeResult::Drawn) {
                            if (const auto rhiDevice = device.Load()) {
                                int rhi = 0;
                                try {
                                    GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Draw);
                                    std::lock_guard gpuLock(GuestMemory::GpuMutex());
                                    recordLabelsForPacket(rhiDevice.get(), submission.queue);
                                    rhi = rhiDevice->RhiNativeDraw(*params);
                                } catch (const std::exception& error) {
                                    rhi = 0;  // anything unusual: the full path decides
                                    // GX-RT-NATIVE: say so (a swallowed wrap failure here once left a window without a buffer)
                                    static std::atomic<unsigned> thrown{0};
                                    if (thrown.fetch_add(1, std::memory_order_relaxed) < 16) std::fprintf(stderr, "[rhi-native] native draw threw, the PM4 path draws it: %s\n", error.what());
                                }
                                if (rhi == 2) {
                                    rhiClassTimer.t0 = 0;
                                    Metal::RhiShadow::NoteNativeNs(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
                                    drawn = true;
                                    CaptureTrace::Log("draw submission=%llu queue=%x offset=%zu target=%llx mask=%x verdict=%d reason=rhi-native", static_cast<unsigned long long>(submission.serial), submission.queue, cursor, static_cast<unsigned long long>(color), readRegister(queue.context, 0x8e), static_cast<int>(DrawVerdict::Drawn));
                                    return;
                                }
                            }
                        }
                    }
                } catch (const std::exception& error) {
                    // the RHI path is an optimisation: whatever it trips over, the full path draws the packet
                    static std::atomic<unsigned> logged{0};
                    if (logged.fetch_add(1) < 8) std::fprintf(stderr, "[rhi-native] packet hook skipped: %s\n", error.what());
                    rhiClassTimer.t0 = 0;
                }
                // GX-EARLY-RETIRE (Draw/EarlyRetireDraw.hpp): a draw packet that can store no attachment and whose
                // programs are known not to store memory is retired here, before Driver::draw translates it. What
                // the full path does for such a draw before GX-NOEFFECT-DRAW retires it in the device, and that is
                // visible outside this draw, is repeated: the queued labels are recorded (lockForDraw ->
                // recordLabelsForPacket, under the GPU mutex), the device counters are bumped, the trace line
                // reports the Drawn verdict. Otherwise the full path runs with the device observation armed, which
                // teaches the program cache (and, with APS5_VERIFY_EARLY_RETIRE=1, checks the early decision).
                EarlyRetireDraw::Decision early;
                if (EarlyRetireDraw::Enabled()) {
                    EarlyRetireDraw::Report();
                    early = EarlyRetireDraw::Evaluate(queue, submission, opcode);
                    if (early.retire) {
                        const auto retireDevice = device.Load();
                        if (retireDevice == nullptr) {
                            early.retire = false;  // the full path creates the device first
                        } else {
                            EarlyRetireDraw::CountRetired();
                            if (!EarlyRetireDraw::VerifyMode()) {
                                if (!deferredLabels().labels.empty() || Graphics::Recorder::PendingLabelSince().has_value()) {
                                    GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Draw);
                                    std::lock_guard gpuLock(GuestMemory::GpuMutex());
                                    recordLabelsForPacket(retireDevice.get(), submission.queue);
                                }
                                Metal::EarlyRetire::NoteRetired(opcode != 0x2d);
                                drawn = true;
                                CaptureTrace::Log("draw submission=%llu queue=%x offset=%zu target=%llx mask=%x verdict=%d reason=early-retire", static_cast<unsigned long long>(submission.serial), submission.queue, cursor, static_cast<unsigned long long>(color), readRegister(queue.context, 0x8e), static_cast<int>(DrawVerdict::Drawn));
                                return;
                            }
                        }
                    }
                }
                // Disarms the observation on every exit of the full path (also a throw: what the late rule saw
                // before a later failure is still the stages' store property) and hands it to the program cache.
                struct EarlyObservation {
                    const EarlyRetireDraw::Decision& decision;
                    std::uint64_t serial;
                    std::size_t cursor;
                    bool armed;
                    ~EarlyObservation() {
                        if (armed) EarlyRetireDraw::Observe(decision, Metal::EarlyRetire::Disarm(), serial, cursor);
                    }
                } earlyObservation{early, submission.serial, cursor, early.evaluated};
                if (earlyObservation.armed) Metal::EarlyRetire::Arm();

                try {
                    std::string rejected;
                    std::optional<DrawAhead::Consume> ahead;
                    if (aheadHooks.driver != nullptr) ahead.emplace(aheadHooks, cursor, packet, queue, submission);
                    const auto verdict = draw(queue, packet, submission, rejected);
                    drawn = verdict == DrawVerdict::Drawn;
                    CaptureTrace::Log("draw submission=%llu queue=%x offset=%zu target=%llx mask=%x verdict=%d reason=%.256s", static_cast<unsigned long long>(submission.serial), submission.queue, cursor, static_cast<unsigned long long>(color), readRegister(queue.context, 0x8e), static_cast<int>(verdict), rejected.c_str());
                    if (verdict == DrawVerdict::Rejected) {
                        countSkip(Graphics::DrawSkip::Prechecked);
                        throw std::runtime_error(rejected);
                    } else if (verdict == DrawVerdict::Nothing) {
                        countSkip(Graphics::DrawSkip::Nothing);
                    } else if (traceDraws) {
                        std::fprintf(stderr, "[draw] target 0x%llx mask 0x%x ok\n",static_cast<unsigned long long>(color), readRegister(queue.context, 0x8e));
                    }
                } catch (const std::exception& error) {
                    // GX-RT-LAYERED: AnyPS5's DecodeState (Graphics/src/State.cpp, Require on colour layer counts) refuses
                    // colour targets with different layer counts before the device sees the draw. Recoverable: drop this
                    // draw, count and log it (MetalDevice.cpp NoteLayerMismatchDraw), keep running. Every other decode
                    // failure still ends the process.
                    if (std::strstr(error.what(), "color targets with different layer counts") != nullptr) {
                        std::array<Metal::LayerMismatchTarget, 8> targets{};
                        std::size_t found = 0;
                        const auto shaderMask = readRegister(queue.context, 0x8f);
                        const auto written = Graphics::ColorWriteMask(queue.context);
                        for (std::uint32_t slot = 0; slot < 8; ++slot) {
                            if (((shaderMask >> (4u * slot)) & 0xfu) == 0 || ((written >> (4u * slot)) & 0xfu) == 0) continue;
                            try {
                                const auto target = Graphics::DecodeColorBuffer(queue.context, slot);
                                targets[found++] = {slot, static_cast<std::uint32_t>(target.format), target.extent.width, target.extent.height, target.depth, target.layers, target.dccAddress != 0};
                            } catch (const std::exception&) {
                            }
                        }
                        Metal::NoteLayerMismatchDraw(targets.data(), found);
                        CaptureTrace::Log("draw-dropped submission=%llu offset=%zu reason=%.256s", static_cast<unsigned long long>(submission.serial), cursor, error.what());
                        countSkip(Graphics::DrawSkip::Thrown);
                        return;
                    }
                    // GX-EXPORT-UINT16: DecodeState refuses a UINT16_ABGR colour export into a non-integer target (seen on
                    // the menu at t58, i9). Dropped like the layer mismatch; APS5_THROW_ON_EXPORT_UINT16=1 keeps the throw.
                    static const bool throwUint16 = std::getenv("APS5_THROW_ON_EXPORT_UINT16") != nullptr;
                    if (!throwUint16 && std::strstr(error.what(), "color export format 7 (UINT16_ABGR) into a target that is not unsigned integer") != nullptr) {
                        static std::atomic<unsigned> logged{0};
                        if (logged.fetch_add(1) < 8) std::fprintf(stderr, "[gpu] dropped draw (GX-EXPORT-UINT16): %s\n", error.what());
                        CaptureTrace::Log("draw-dropped submission=%llu offset=%zu reason=%.256s", static_cast<unsigned long long>(submission.serial), cursor, error.what());
                        countSkip(Graphics::DrawSkip::Thrown);
                        return;
                    }
                    // GX-VB-NULL: a vertex buffer descriptor with a null base or an empty / overflowing range (AnyPS5
                    // VertexInput.hpp Require; gameplay at 720p low quality, t96) ended the process. The draw cannot
                    // fetch its vertices, so it is dropped. APS5_THROW_ON_BAD_VB=1 keeps the throw.
                    // GX-DRAW-INDIRECT (fallback): the device expands classic-path indirect draws on the CPU; what still
                    // refuses them (APS5_NO_DRAW_INDIRECT=1) is dropped and counted here;
                    // APS5_THROW_ON_DRAW_INDIRECT=1 keeps the throw.
                    static const bool throwIndirect = std::getenv("APS5_THROW_ON_DRAW_INDIRECT") != nullptr;
                    if (!throwIndirect && std::strstr(error.what(), "[GX-DRAW-INDIRECT]") != nullptr) {
                        static std::atomic<std::uint64_t> dropped{0};
                        const auto n = dropped.fetch_add(1);
                        if (n < 4 || n % 1000 == 0) std::fprintf(stderr, "[gpu] dropped indirect draw #%llu (GX-DRAW-INDIRECT)\n", static_cast<unsigned long long>(n));
                        countSkip(Graphics::DrawSkip::Thrown);
                        return;
                    }
                    static const bool throwBadVb = std::getenv("APS5_THROW_ON_BAD_VB") != nullptr;
                    if (!throwBadVb && (std::strstr(error.what(), "invalid vertex buffer address range") != nullptr || std::strstr(error.what(), "empty or oversized vertex buffer descriptor") != nullptr)) {
                        static std::atomic<unsigned> logged{0};
                        if (logged.fetch_add(1) < 8) std::fprintf(stderr, "[gpu] dropped draw (GX-VB-NULL): %s\n", error.what());
                        CaptureTrace::Log("draw-dropped submission=%llu offset=%zu reason=%.256s", static_cast<unsigned long long>(submission.serial), cursor, error.what());
                        countSkip(Graphics::DrawSkip::Thrown);
                        return;
                    }
                    // GX-DRAW-BEST-EFFORT: any other refused draw (unsupported feature, e.g. layered rendering with a
                    // depth target) is dropped; each distinct reason is logged once with a running count every 1000.
                    // APS5_STRICT_DRAWS=1 ends the process as before.
                    static const bool strictDraws = std::getenv("APS5_STRICT_DRAWS") != nullptr;
                    if (!strictDraws && !DeviceErrorIsFatal(error)) {  // GX-DEVICE-ERROR-FATAL: a dead device is not a refused draw
                        static std::mutex reasonsMutex;
                        static std::unordered_map<std::string, std::uint64_t> reasons;
                        std::string reason(error.what());
                        if (reason.size() > 160) reason.resize(160);
                        std::uint64_t n = 0;
                        {
                            const std::lock_guard lock(reasonsMutex);
                            n = reasons[reason]++;
                        }
                        if (n == 0 || (n + 1) % 1000 == 0) std::fprintf(stderr, "[gpu] dropped draw #%llu (GX-DRAW-BEST-EFFORT): %s\n", static_cast<unsigned long long>(n + 1), reason.c_str());
                        Metal::NoteBestEffortDrop("draw", reason.c_str());  // GX-DROP-TOTALS
                        CaptureTrace::Log("draw-dropped submission=%llu offset=%zu reason=%.256s", static_cast<unsigned long long>(submission.serial), cursor, error.what());
                        countSkip(Graphics::DrawSkip::Thrown);
                        return;
                    }
                    CaptureTrace::Log("draw-error submission=%llu offset=%zu reason=%.256s", static_cast<unsigned long long>(submission.serial), cursor, error.what());
                    countSkip(Graphics::DrawSkip::Thrown);
                    throw;
                }
            });
            finishDrawPacket(drawn);
        } else if (semaphoreWait) {
            // Port: one decrement once the 64-bit semaphore is non-zero (Pm4::TryMemSemaphoreWait, after the GPU work
            // that writes it), polled like WAIT_REG_MEM: the queue is reported blocked so other queues' ordering and
            // the idle detection see it; failures and shutdown end the wait.
            timed(&WorkerProfile::waitMs, [&] {
                if (Pm4::TryMemSemaphoreWait(packet)) return;
                const auto address = Pm4::DecodeMemSemaphore(packet).address;
                noteWaitBlocked(submission.queue, address, true);
                struct BlockedWait {
                    Driver& driver;
                    std::uint32_t queue;
                    ~BlockedWait() { driver.noteWaitBlocked(queue, 0, false); }
                } blocked{*this, submission.queue};
                const auto start = std::chrono::steady_clock::now();
                bool warned = false;
                while (!Pm4::TryMemSemaphoreWait(packet)) {
                    CheckFailure();
                    checkStopping();
                    noteAwaitingTitle(submission.queue, address);
                    PollSleep();
                    if (!warned && std::chrono::steady_clock::now() - start > std::chrono::milliseconds(waitTimeoutMs())) {
                        warned = true;
                        std::fprintf(stderr, "[gpu] queue 0x%x MEM_SEMAPHORE wait at 0x%llx still waiting after %dms\n", submission.queue, static_cast<unsigned long long>(address), waitTimeoutMs());
                    }
                }
            });
            gateOpened() = true;
        } else if (opcode == 0x91) {
            landPendingWaits(submission.queue);
            recordQueuedLabelsBeforeRead(submission.queue);
            Pm4::Execute(packet, queue);
        } else if (sampleDump && !wroteOnGpu) {
            dumpSampleCounters(Pm4::SampleDumpAddress(packet));
        } else if (opcode != 0x42 && opcode != 0x46 && opcode != 0x58) {
            if (!wroteOnGpu) {
                if (Pm4::IndirectRegisterOpcode(opcode)) Pm4::ExecuteIndirectRegisters(packet, submission.registerLists.at(cursor), queue);
                else Pm4::Execute(packet, queue);
                if (opcode == 0x49 || opcode == 0x37) {
                    if (const auto label = Pm4::DecodeLabelWrite(packet)) noteLabelStore(label->address, label->Bytes(), ++eventSerial, submission.queue);
                }
            }
            if (endOfPipeInterrupt && !interruptDeferred) AgcDriverDeliverEopInterrupt(submission.queue);
        }
        // APS5_BATCH_CAP counts GPU work recorded since the last submit. A sample-counter dump (occlusion query
        // ZPASS_DONE) is published on the CPU by VulkanDevice::DumpSamplesOnGpu (a synthesized "visible" result,
        // GX-OCCLUSION-VISIBLE), so it records nothing in the open command buffer, yet it advanced the cap. Gameplay
        // frame (q3, t136): 2245 draws and 212 batches at cap 16 = 3392 work units, ~1150 more than the draws
        // (consistent with ~2 dumps for each of the ~527 query boxes; UNVERIFIED, count them with
        // APS5_PROFILE_DRAW). Every extra batch ends with a FlushTargets of the dirty colour targets.
        // APS5_COUNT_SAMPLE_DUMPS=1 restores the old count (required once a dump really records a GPU store).
        static const bool countSampleDumps = std::getenv("APS5_COUNT_SAMPLE_DUMPS") != nullptr;
        if (drawPacket || (countSampleDumps && sampleDump && wroteOnGpu)) Metal::CountRecordedWork(submission.queue);
        timing.Mark(header == RenderingWaitPacketHeader ? "rendering_wait" : opcode == 0x3c || opcode == 0x93 ? "memory_wait" : opcode == 0x15 || opcode == 0x16 ? "dispatch" : drawPacket ? "draw" : "execute");
        if (submission.queue == 0) timing.FinishPacket(submission.serial, cursor, opcode, count);
        else timing.Finish();
        walker.Advance();
    }
    if (warmScope.active) {
        warmScope.active = false;
        DrawWarm::End();
    }

    PerformanceContext endContext(submission.queue == 0 ? frameTiming() : FrameTiming::Async());
    PerformanceTimer endTiming("Driver.EndSubmission");
    static const bool submitAtEnd = std::getenv("APS5_SUBMIT_AT_END") != nullptr;
    const bool labelsDeferred = !deferredLabels().labels.empty(), recorderLabel = Graphics::Recorder::PendingLabelSince().has_value();
    const auto recorded = Metal::RecordedWorkSinceSubmit(submission.queue), carried = Metal::CarriedSinceSubmit(submission.queue);
    if (Metal::SubmissionEndSubmits(labelsDeferred, recorderLabel, recorded, carried)) {
        if (!labelsDeferred && !recorderLabel && recorded == 0) {
            // GX-CARRIER-SUBMIT detector: before, this submission's labels / interrupts stayed in the open batch.
            static std::atomic<std::uint64_t> carriers{0};
            const auto n = carriers.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8 || n % 1000 == 0)
                std::fprintf(stderr, "[metal] GX-CARRIER-SUBMIT: %llu submissions ended with labels or interrupts in the open batch and no counted work (queue 0x%x, %llu this time); submitted now (before: left open until another submit)\n",
                             static_cast<unsigned long long>(n), submission.queue, static_cast<unsigned long long>(carried));
        }
        auto& costs = submissionCosts(submission.queue);
        if (!submitAtEnd && submission.rewindTail == nullptr && submission.queue == 0 && workerQueued() != nullptr && workerQueued()->load(std::memory_order_acquire) != 0) {
            ++costs.endSkipped;
            return;
        }
        ++costs.endSubmits;
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::End);
        std::lock_guard gpuLock(GuestMemory::GpuMutex());
        const auto localDevice = device.Load();

        recordDeferredLabels(localDevice.get(), submission.queue);
        if (localDevice != nullptr) {
            const Metal::BatchEndScope why(submission.queue == 0 ? Metal::BatchEnd::SubmissionEnd : Metal::BatchEnd::SubmissionEndAsync);  // GX-BATCH-WHY
            localDevice->SubmitRecorded(submission.queue == 0);
            Metal::ResetRecordedWork(submission.queue);
        }
    }
    endTiming.Finish();
    if (submission.rewindTail != nullptr) executeRewindTail(submission);
}

}
