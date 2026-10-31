// gfx command processor (item GX-CP-PM4): command-buffer control flow. Port of AnyPS5 Driver::copyCommands /
// copySegment (Execution/src/Driver/Queues/Submission.cpp rev 7181fe9: INDIRECT_BUFFER jumps and chains,
// predicated INDIRECT_BUFFER ranges, COND_EXEC guarded ranges, REWIND, the jump budget) plus what AnyPS5
// refuses there: COND_INDIRECT_BUFFER with a comparison (PM4_PFP_COND_INDIRECT_BUFFER: MODE 1 if-then / 2
// if-then-else, FUNCTION over the masked 64-bit value at COMPARE_ADDR against REFERENCE), decided when the packet
// executes, not when the buffer is copied (earlier packets of the same submission may write the compared value).
//
// Flattened layout (`commands`): a jump copies the target in place; a chain copies the target and ends the
// current buffer; a predicated INDIRECT_BUFFER keeps its 4-dword packet followed by the target, and
// `conditionalEnds` maps the packet to the end of the target (skipped when predication fails, as AnyPS5); a
// COND_EXEC maps to the end of its guarded range; a COND_INDIRECT_BUFFER whose FUNCTION is "always" copies its
// first buffer in place (AnyPS5); with a comparison it keeps its 14-dword packet, then the THEN buffer, then the
// ELSE buffer (empty for if-then), described by `branches`.
//
// StreamWalker is the executor's cursor over that layout: it resolves the control-flow packets and hands every
// other packet to the caller, which executes it (Pm4::Execute or the driver's handlers). The driver's queue
// worker uses it in place of its own cursor loop (item GX-CP-DRIVER-WIRE).
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_CP_COMMANDSTREAM_HPP
#define ANYPS5_GFX_CP_COMMANDSTREAM_HPP

#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Pm4 {

// AnyPS5 VideoOutput.hpp: the custom flip and rendering-wait packets (never inside a skippable range).
inline constexpr std::uint32_t StreamFlipPacketHeader = 0xc004105cu;
inline constexpr std::uint32_t StreamRenderingWaitPacketHeader = 0xc0021018u;

struct CommandStream {
    struct Branch {
        std::size_t thenBegin = 0;  // first dword of the THEN buffer (right after the 14-dword packet)
        std::size_t thenEnd = 0;    // end of the THEN buffer = first dword of the ELSE buffer
        std::size_t elseEnd = 0;    // end of the ELSE buffer (== thenEnd for if-then)
    };
    std::vector<std::uint32_t> commands;
    std::map<std::size_t, std::size_t> conditionalEnds;  // predicated INDIRECT_BUFFER / COND_EXEC offset -> range end
    std::map<std::size_t, Branch> branches;              // COND_INDIRECT_BUFFER (with a comparison) offset -> its buffers
    // REWIND: the guest words after it, re-read when the rewind becomes valid (AnyPS5 Submission rewindTail).
    const std::uint32_t* rewindTail = nullptr;
    std::size_t rewindWords = 0;
};

// Copies `words` guest dwords at `guest` and every buffer they jump, chain or branch to. Target ranges are checked
// with GuestMemory::CheckRange; at most 2^26 dwords are copied in total (a jump loop throws). Throws for what is
// not implemented: a REWIND inside a conditional range or branch buffer, flips or rendering waits inside a
// skippable range, chained or predicated COND_INDIRECT_BUFFERs.
void FlattenCommands(CommandStream& stream, const std::uint32_t* guest, std::size_t words);

class StreamWalker {
public:
    explicit StreamWalker(const CommandStream& stream);
    // Over a flattened stream whose parts live elsewhere (the driver's Submission keeps commands, conditionalEnds and
    // branches as separate members, item GX-CP-DRIVER-WIRE). The referenced containers must outlive the walker.
    StreamWalker(std::span<const std::uint32_t> commands, const std::map<std::size_t, std::size_t>& conditionalEnds,
                 const std::map<std::size_t, CommandStream::Branch>& branches);
    // Called right before Next reads guest memory to decide control flow (a predicated packet while predication is
    // active, COND_EXEC's condition, COND_INDIRECT_BUFFER's compared value), at most once per such read. The driver
    // lands its pending GPU work and queued labels there, as AnyPS5's packet loop did before predication and
    // COND_EXEC (landPendingWaits + recordQueuedLabelsBeforeRead), so the read sees every earlier write.
    void SetBeforeRead(std::function<void()> hook) { beforeRead = std::move(hook); }
    // The offset of the next packet to execute, nullopt at the end of the stream. Resolves on the way: fillers;
    // predicated packets when predication is active and fails (a predicated INDIRECT_BUFFER skips its whole
    // target, any other packet itself); the 4-dword predicated INDIRECT_BUFFER marker when it runs; COND_EXEC
    // (reads its condition; 0 skips the guarded range); COND_INDIRECT_BUFFER (BranchTaken: THEN, else the ELSE
    // buffer); the end of a THEN buffer that ran (skips its ELSE buffer). Memory reads go through the checked
    // guest path, after the before-read hook.
    std::optional<std::size_t> Next(const QueueState& queue);
    // Moves past the packet Next returned (call once per packet executed).
    void Advance();
    std::size_t Cursor() const { return cursor; }

private:
    void landBeforeRead() const {
        if (beforeRead) beforeRead();
    }
    std::span<const std::uint32_t> commands;
    const std::map<std::size_t, std::size_t>& conditionalEnds;
    const std::map<std::size_t, CommandStream::Branch>& branches;
    std::function<void()> beforeRead;
    std::size_t cursor = 0;
    std::vector<std::size_t> joins;  // THEN-buffer ends that skip to their ELSE end, innermost last
    std::vector<std::size_t> joinTargets;
};

}

#endif
