// gfx command processor (item GX-CP-PM4): see CommandStream.hpp. copySegment is AnyPS5's Driver::copySegment
// (Submission.cpp rev 7181fe9) as a free function over CommandStream, with COND_INDIRECT_BUFFER comparisons added.
// SPDX-License-Identifier: GPL-2.0-only
#include "prx/libSceAgcDriver/Execution/include/CommandStream.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>

namespace AgcDriver::Pm4 {

namespace {

void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}

const std::uint32_t* target(std::uint32_t low, std::uint32_t high) {
    return reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(low & ~3u) | (static_cast<std::uintptr_t>(high & 0xffffu) << 32u));
}

void requireNoFlips(const CommandStream& stream, std::size_t begin, std::size_t end, const char* what) {
    for (auto inner = begin; inner < end; inner += PacketWords(stream.commands[inner])) {
        const auto header = stream.commands[inner];
        if (header == StreamFlipPacketHeader || header == StreamRenderingWaitPacketHeader) throw std::runtime_error(what);
    }
}

// Nested buffers (jumps, branch and predicated targets) recurse; chains do not (a chain replaces the buffer, so
// it continues the same level: a long chain of buffers costs no stack). The CP nests IB1 -> IB2; 32 levels is
// far beyond any real stream and stops a self-jump before the stack does (AnyPS5 recursed for both until the
// 2^26-dword budget, which a 4-dword self-jump reaches only after 2^24 frames).
constexpr int MaxNesting = 32;

// Returns true when a REWIND ended the copy (the rest of the submission is the rewind tail).
bool copySegment(CommandStream& stream, const std::uint32_t* guest, std::size_t words, std::size_t& budget, int depth) {
    require(depth <= MaxNesting, "INDIRECT_BUFFER nesting deeper than 32 levels (a jump loop?)");
    require(words <= budget, "command buffer jumps exceed the copy limit (a jump loop?)");
    budget -= words;
    std::vector<std::pair<std::size_t, std::size_t>> guarded;  // COND_EXEC: guest end of the range, flattened packet offset
    const auto reach = [&](std::size_t cursor, std::size_t next) {
        std::erase_if(guarded, [&](const auto& range) {
            if (range.first != cursor) return false;
            stream.conditionalEnds.emplace(range.second, stream.commands.size());
            return true;
        });
        for (const auto& range : guarded) require(range.first >= next, "conditional execution range ends inside a packet");
    };
    for (std::size_t cursor = 0; cursor < words;) {
        const auto header = guest[cursor];
        if (FillerPacket(header)) {
            reach(cursor, cursor + 1);
            stream.commands.push_back(header);
            ++cursor;
            continue;
        }
        const auto count = (header & 0xc0000000u) == 0xc0000000u ? PacketWords(header) : words - cursor;
        if ((header & 0xc0000000u) != 0xc0000000u || count > words - cursor) {
            // Not a type-3 packet or truncated: copied as is, so validation names it at execution (AnyPS5).
            stream.commands.insert(stream.commands.end(), guest + cursor, guest + words);
            return false;
        }
        reach(cursor, cursor + count);
        const auto opcode = (header >> 8u) & 0xffu;
        if (opcode == 0x3fu && count == 14) {
            const auto packet = std::span(guest + cursor, count);
            Validate(packet, 0);
            const auto mode = packet[1] & 3u;
            const auto function = (packet[1] >> 8u) & 7u;
            const auto* first = target(packet[8], packet[9]);
            const std::size_t firstWords = packet[10] & 0xfffffu;
            const auto* second = target(packet[11], packet[12]);
            const std::size_t secondWords = mode == 2 ? packet[13] & 0xfffffu : 0;
            if (firstWords != 0) GuestMemory::CheckRange(first, firstWords * sizeof(std::uint32_t), alignof(std::uint32_t));
            if (secondWords != 0) GuestMemory::CheckRange(second, secondWords * sizeof(std::uint32_t), alignof(std::uint32_t));
            if (function == 0) {
                // Always passes: the first buffer runs (AnyPS5 copies it in place).
                if (firstWords != 0 && copySegment(stream, first, firstWords, budget, depth + 1)) {
                    require(guarded.empty(), "a REWIND inside a conditional execution range is not implemented");
                    return true;
                }
                cursor += count;
                continue;
            }
            const auto start = stream.commands.size();
            stream.commands.insert(stream.commands.end(), packet.begin(), packet.end());
            CommandStream::Branch branch;
            branch.thenBegin = stream.commands.size();
            if (firstWords != 0) require(!copySegment(stream, first, firstWords, budget, depth + 1), "a REWIND inside a COND_INDIRECT_BUFFER buffer is not implemented");
            branch.thenEnd = stream.commands.size();
            if (secondWords != 0) require(!copySegment(stream, second, secondWords, budget, depth + 1), "a REWIND inside a COND_INDIRECT_BUFFER buffer is not implemented");
            branch.elseEnd = stream.commands.size();
            requireNoFlips(stream, branch.thenBegin, branch.elseEnd, "flips and rendering waits in COND_INDIRECT_BUFFER buffers are not implemented");
            stream.branches.emplace(start, branch);
            cursor += count;
            continue;
        }
        if (opcode == 0x3fu) {
            require(count == 4, "invalid INDIRECT_BUFFER size");
            Validate(std::span(guest + cursor, count), 0);
            const auto* ib = target(guest[cursor + 1], guest[cursor + 2]);
            const std::size_t targetWords = guest[cursor + 3] & 0xfffffu;
            const bool chain = (guest[cursor + 3] & (1u << 20u)) != 0;
            require(!chain || guarded.empty(), "a chained INDIRECT_BUFFER inside a conditional execution range is not implemented");
            GuestMemory::CheckRange(ib, targetWords * sizeof(std::uint32_t), alignof(std::uint32_t));
            if (Predicated(header)) {
                const auto start = stream.commands.size();
                stream.commands.insert(stream.commands.end(), guest + cursor, guest + cursor + count);
                require(!copySegment(stream, ib, targetWords, budget, depth + 1), "a REWIND inside a predicated command buffer is not implemented");
                requireNoFlips(stream, start + count, stream.commands.size(), "flips and rendering waits in predicated command buffers are not implemented");
                stream.conditionalEnds.emplace(start, stream.commands.size());
                cursor += count;
                continue;
            }
            if (chain) {
                // A chain replaces the rest of this buffer: continue in the target at the same level.
                require(targetWords <= budget, "command buffer jumps exceed the copy limit (a jump loop?)");
                budget -= targetWords;
                guest = ib;
                words = targetWords;
                cursor = 0;
                continue;
            }
            if (copySegment(stream, ib, targetWords, budget, depth + 1)) {
                require(guarded.empty(), "a REWIND inside a conditional execution range is not implemented");
                return true;
            }
            cursor += count;
            continue;
        }
        if (opcode == 0x22u && count == 5) guarded.emplace_back(cursor + count + ConditionalWords(std::span(guest + cursor, count)), stream.commands.size());
        stream.commands.insert(stream.commands.end(), guest + cursor, guest + cursor + count);
        cursor += count;
        if (opcode == 0x59u) {
            require(guarded.empty(), "a REWIND inside a conditional execution range is not implemented");
            stream.rewindTail = guest + cursor;
            stream.rewindWords = words - cursor;
            return true;
        }
    }
    reach(words, words);
    require(guarded.empty(), "conditional execution range exceeds its command buffer");
    return false;
}

}

void FlattenCommands(CommandStream& stream, const std::uint32_t* guest, std::size_t words) {
    stream = CommandStream{};
    std::size_t budget = std::size_t{1} << 26u;
    copySegment(stream, guest, words, budget, 0);
}

StreamWalker::StreamWalker(const CommandStream& stream) : StreamWalker(stream.commands, stream.conditionalEnds, stream.branches) {}

StreamWalker::StreamWalker(std::span<const std::uint32_t> commands, const std::map<std::size_t, std::size_t>& conditionalEnds,
                           const std::map<std::size_t, CommandStream::Branch>& branches)
    : commands(commands), conditionalEnds(conditionalEnds), branches(branches) {}

std::optional<std::size_t> StreamWalker::Next(const QueueState& queue) {
    for (;;) {
        while (!joins.empty() && cursor == joins.back()) {
            // The THEN buffer that ran is over: its ELSE buffer is skipped.
            cursor = joinTargets.back();
            joins.pop_back();
            joinTargets.pop_back();
        }
        if (cursor >= commands.size()) return std::nullopt;
        const auto header = commands[cursor];
        if (FillerPacket(header)) {
            ++cursor;
            continue;
        }
        const auto count = PacketWords(header);
        require(count <= commands.size() - cursor, "truncated PM4 packet at the end of the command stream");
        const auto packet = commands.subspan(cursor, count);
        const auto opcode = (header >> 8u) & 0xffu;
        if (Predicated(header) && queue.predication.operation != 0) {
            landBeforeRead();
            if (!PredicationPasses(queue)) {
                cursor = opcode == 0x3fu ? conditionalEnds.at(cursor) : cursor + count;
                continue;
            }
        }
        if (opcode == 0x3fu && count == 4) {
            // A predicated INDIRECT_BUFFER that runs: its target follows in place.
            require(conditionalEnds.contains(cursor), "unflattened INDIRECT_BUFFER in the command stream");
            cursor += count;
            continue;
        }
        if (opcode == 0x3fu && count == 14) {
            const auto found = branches.find(cursor);
            require(found != branches.end(), "unflattened COND_INDIRECT_BUFFER in the command stream");
            const auto& branch = found->second;
            landBeforeRead();
            if (BranchTaken(packet)) {
                cursor = branch.thenBegin;
                if (branch.elseEnd != branch.thenEnd) {
                    joins.push_back(branch.thenEnd);
                    joinTargets.push_back(branch.elseEnd);
                }
            } else {
                cursor = branch.thenEnd;
            }
            continue;
        }
        if (opcode == 0x22u && count == 5) {
            const auto end = conditionalEnds.at(cursor);
            landBeforeRead();
            cursor = ReadCondition(packet) == 0 ? end : cursor + count;
            continue;
        }
        return cursor;
    }
}

void StreamWalker::Advance() {
    require(cursor < commands.size(), "StreamWalker::Advance past the end of the command stream");
    cursor += PacketWords(commands[cursor]);
}

}
