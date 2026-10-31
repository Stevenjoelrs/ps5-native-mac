// Metal driver build override of AnyPS5 Execution/include/Driver/Queues/Submission.hpp (rev 7181fe9; tracker
// GX-CP-DRIVER-WIRE). gfx/metal/driver/include is ahead of AnyPS5 on every include path of the driver build, so every
// driver TU sees this layout. One addition: `branches`, the COND_INDIRECT_BUFFER buffers of the flattened stream
// (Pm4::CommandStream, gfx/metal/cp), which the packet loop's StreamWalker resolves at execution. commands,
// conditionalEnds and the rewind tail keep AnyPS5's meaning (CommandStream fills them), so the unchanged driver TUs
// that read them (CommandValidation, DispatchAhead, QueueWorker, SubmissionCapture) compile and behave as before.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_SUBMISSION_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_SUBMISSION_HPP

#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/CommandStream.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace AgcDriver::DriverDetail {

struct Submission {
    std::uint64_t serial;
    std::uint32_t queue;
    std::vector<std::uint32_t> commands;

    std::shared_ptr<const ShaderRegistry> shaders;
    std::map<std::size_t, std::shared_ptr<IFlipRequest>> flips;
    std::map<std::size_t, std::shared_ptr<IRenderingWait>> renderingWaits;
    std::map<std::size_t, std::size_t> conditionalEnds;
    std::map<std::size_t, Pm4::CommandStream::Branch> branches;  // COND_INDIRECT_BUFFER with a comparison -> its buffers
    std::map<std::size_t, std::vector<std::uint32_t>> registerLists;
    bool suspend = false;
    bool waitFree = false;
    bool holdsFlip = false;

    std::uint64_t received = 0;
    std::vector<std::uint64_t> labelWrites;
    std::set<std::size_t> heldAtSubmit;
    std::chrono::steady_clock::time_point receivedAt{};
    std::chrono::steady_clock::time_point copiedAt{};
    std::chrono::steady_clock::time_point validatedAt{};
    std::chrono::steady_clock::time_point roomReadyAt{};
    std::chrono::steady_clock::time_point enqueuedAt{};
    std::chrono::steady_clock::time_point dequeuedAt{};
    std::chrono::steady_clock::time_point orderedAt{};
    const std::uint32_t* rewindTail = nullptr;
    std::size_t rewindWords = 0;
};

struct QueueWorker {
    std::deque<Submission> pending;

    std::atomic<std::uint64_t> queued{0};
    std::unordered_map<std::uint64_t, std::uint32_t> unfinishedWrites;
    std::thread thread;
};

}

#endif
