// Labels, waits and batch serials (METAL_DESIGN §5.3): the pending-label table ported from AnyPS5's
// Recorder (Graphics/src/Recorder.cpp rev 7181fe9: NoteLabel, NoteQueuedLabel, CloseLabelGroup,
// noteWrite/markOverwritten, lookupLabel, batch retirement) without Vulkan, and the decision function
// behind VulkanDevice::WriteLabelOnGpu's return codes, which MetalDevice keeps unchanged.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_LABELTABLE_HPP
#define ANYPS5_GFX_METAL_CORE_LABELTABLE_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Metal {

// Same shape as AgcDriver::Graphics::Recorder::LabelHit / LabelRefusal.
struct LabelHit {
    std::uint64_t value;
    std::uint32_t queue;
    std::uint64_t stamp;
    bool late;
    std::uint64_t generation;
};
enum class LabelRefusal : std::uint8_t { None = 0, TrustOff, Queued, Overwritten, Unclosed, BehindCompletion };

class LabelTable {
public:
    // Recorder::LabelTableBytes: labels wider than this are not tabled (a range note only).
    static constexpr std::size_t LabelTableBytes = 64;
    explicit LabelTable(bool lateTrust = false) : lateTrust(lateTrust) {}

    // A GPU label recorded into batch `batchSerial` (open, not submitted). Wider than LabelTableBytes:
    // existing entries in the range are dropped and nothing is tabled (AnyPS5 wide labels).
    // `groupThread` collects the dwords for CloseLabelGroup on the recording thread.
    void NoteLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, std::uint64_t batchSerial);
    // A label that will be stored by the batch's completion action (WriteLabelOnGpu return 5).
    void NoteCompletionLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, std::uint64_t batchSerial);
    // A label a queue worker decoded but has not recorded: only that queue's own lookups take it.
    void NoteQueuedLabel(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue);
    void ForgetQueuedLabels(std::uint32_t queue);
    // A recorded non-label GPU write over the range: memory will not end with the tabled values.
    void NoteWrite(std::uint64_t address, std::size_t bytes);
    // Stamps the group's entries with the write tracker's generation (0 leaves them unclosed). Entries of
    // a batch already submitted at the close stay unclosed (its value may have landed before the
    // generation was taken).
    void CloseLabelGroup(std::span<const std::pair<std::uint64_t, std::uint64_t>> groupDwordStamps, std::uint64_t trackerGeneration);
    void MarkSubmitted(std::uint64_t batchSerial);
    // The batch completed and its completions ran: its entries leave the table.
    void RetireBatch(std::uint64_t batchSerial);

    // Recorder::lookupLabel: the 4- or 8-byte value when every dword is present with a stamp newer than
    // `afterStamp` or trustable under the late rule. `callerQueue` is the waiting queue (queued labels).
    std::optional<LabelHit> Lookup(std::uint64_t address, std::size_t bytes, std::uint64_t afterStamp, std::uint32_t callerQueue, LabelRefusal* refusal = nullptr) const;
    bool PendingLabelIn(std::uint64_t address, std::size_t bytes) const;
    std::size_t Size() const;

    // The dwords (address, stamp) a NoteLabel tabled, for the caller's group bookkeeping.
    static std::vector<std::pair<std::uint64_t, std::uint64_t>> GroupDwords(std::uint64_t address, std::size_t bytes, std::uint64_t stamp);

private:
    struct Entry {
        std::uint32_t value;
        std::uint32_t queue;
        std::uint64_t stamp;
        std::uint64_t batch;  // 0: queued (not recorded)
        std::uint64_t generation = 0;
        bool overwritten = false;
        bool behindCompletion = false;
    };
    void note(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t stamp, std::uint32_t queue, std::uint64_t batch, bool behindCompletion);
    mutable std::mutex mutex;
    bool lateTrust;
    std::map<std::uint64_t, Entry> labels;
    std::map<std::uint64_t, Entry> queued;
    std::map<std::uint64_t, bool> submitted;  // batch serial -> submitted
};

// VulkanDevice::WriteLabelOnGpu's decision, codes unchanged: 0 recorded on the GPU, 5 recorded and kept
// as a completion action behind pending write-backs, else the CPU must store it: 1 nothing recorded,
// 2 write-backs pending and drain mode, 3 memory not imported (not wrapped), 4 unsuitable size/alignment.
struct LabelWriteFacts {
    bool recorderPresent;
    std::size_t bytes;
    std::uint64_t address;
    bool recorderIdle;
    bool imported;                 // GuestMemoryMap::Translate succeeded for the range
    bool copiedWriterOverlaps;     // a pending write-back can land over these bytes
    bool drainCompletionLabels;    // APS5_DRAIN_COMPLETION_LABELS
};
int DecideLabelWrite(const LabelWriteFacts& facts);

}

#endif
