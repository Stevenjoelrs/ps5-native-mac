// GX-OCCLUSION-REAL: real occlusion query results from Metal visibility counters (platform-independent bookkeeping;
// the Metal half is MetalRuntime's visibility buffer and VulkanDevice::DumpSamplesOnGpu).
// SPDX-License-Identifier: GPL-2.0-only
//
// PS5 occlusion queries are ZPASS_DONE sample-counter dumps (EVENT_WRITE). The title's RHI (f_48f0b50 / f_48f0c20,
// internal design notes (not included) section 4) zero-fills a 256-byte block A, dumps at A (begin) and at A + 8 (end),
// then writes an end-of-pipe label at A + 0x100. A dump stores one 8-byte counter per render backend (16 blocks,
// stride 16, bit 63 = ready); the result is sum(end slots) - sum(begin slots).
//
// Metal model: one 8-byte COUNTER per query in a shared visibility-result buffer. At the begin dump the counter is
// preset to `ready | 0`, and while the query is open every guest draw counts samples into it with
// MTLVisibilityResultModeCounting. The render passes use MTLVisibilityResultTypeAccumulate, so every encoder and every
// command buffer of the bracket ADDS to the preset value (measured on the M5: untouched offsets are kept, a second pass
// at the same offset adds): the counter holds `ready | samples` however many encoders/batches the query spans. At the
// end dump the device publishes the guest block in the label stream (behind the title's zero-fill, ahead of its
// end-of-pipe label) as one blit encoder: `ready | 0` in every slot, the counter copied by the GPU into block 0's end
// slot (A + 8): sum(end) - sum(begin) = samples.
//
// GX-OCCLUSION-OFFSET: Metal visibility offsets wrap at 256 KiB (OcclusionVisibilityOffsetLimit; measured on the M5:
// counting at offset 262144 + x writes offset x). The first version kept 256-byte block images (4096 = 1 MiB), so
// every query past image 1023 counted into another query's slot and read back its preset 0: ~75% zeros in the menu.
// Counters are 8 bytes, so up to 32768 queries are in flight below the limit.
//
// This class owns the counter ring (a counter is reused only after the batch that copied it completed), the bracket
// state (one counting query at a time; a begin while one is open supersedes it) and the statistics.
#ifndef ANYPS5_GFX_METAL_CORE_OCCLUSIONQUERIES_HPP
#define ANYPS5_GFX_METAL_CORE_OCCLUSIONQUERIES_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Metal {

inline constexpr std::uint64_t OcclusionBlocks = 16;     // render backends (Pm4::SampleDumpBlocks)
inline constexpr std::uint64_t OcclusionStride = 16;     // begin slot +0, end slot +8 (Pm4::SampleDumpStride)
inline constexpr std::uint64_t OcclusionImageBytes = OcclusionBlocks * OcclusionStride;  // 256
inline constexpr std::uint64_t OcclusionReady = 1ull << 63u;
inline constexpr std::uint64_t OcclusionCounterSlot = 8;  // block 0's end slot inside a query block
inline constexpr std::uint64_t OcclusionCounterBytes = 8;  // one counter per query in the visibility buffer
// Metal wraps setVisibilityResultMode offsets at 256 KiB (Apple GPUs, measured on the M5): every counter lies below.
inline constexpr std::uint64_t OcclusionVisibilityOffsetLimit = 256ull << 10u;
inline constexpr std::uint32_t OcclusionMaxCounters = static_cast<std::uint32_t>(OcclusionVisibilityOffsetLimit / OcclusionCounterBytes);
// The synthesized "visible" result of a query that cannot be measured.
inline constexpr std::uint64_t OcclusionVisibleSamples = 1ull << 20u;
// APS5_OCCLUSION_ZERO_AS_VISIBLE: a measured 0 rewritten on the GPU (odd, so the statistics can tell it from a count).
inline constexpr std::uint64_t OcclusionZeroAsVisibleSamples = (1ull << 20u) + 1;

enum class OcclusionDump : std::uint8_t { Begin, End, Unaligned };
// The begin dump targets the 16-byte aligned block, the end dump its second half (+8).
constexpr OcclusionDump ClassifyOcclusionDump(std::uint64_t address) {
    return address % OcclusionStride == 0 ? OcclusionDump::Begin : address % OcclusionStride == 8 ? OcclusionDump::End : OcclusionDump::Unaligned;
}

// Why an end dump is answered with a synthesized "visible" image instead of the measured one.
enum class OcclusionFallback : std::uint8_t {
    None,
    NoBegin,     // no open query at this block (never begun, superseded by a later begin, or begun on another path)
    RingFull,    // no free image at the begin dump (every image still in flight)
    Tainted,     // a draw inside the bracket left before it was encoded (refused, dropped): its samples are unknown
    Unpublished, // the image could not be copied to the guest block (range not GPU mapped)
    Empty,       // no draw was counted inside the bracket (the box draw never reached the encoder): 0 is not a measurement
    Count
};

// sum(end slots) - sum(begin slots) of a 256-byte query block, as the title computes it (no ready-bit masking).
std::uint64_t OcclusionResult(std::span<const std::byte> image);
// Every slot `ready | 0`; block 0's end slot `ready | samples`.
void WriteOcclusionImage(std::span<std::byte> image, std::uint64_t samples);

class OcclusionQueries {
public:
    // `counters` is clamped to [1, OcclusionMaxCounters].
    explicit OcclusionQueries(std::uint32_t counters);
    std::uint64_t BufferBytes() const { return static_cast<std::uint64_t>(busyUntil.size()) * OcclusionCounterBytes; }

    // A begin dump at `base` (16-byte aligned). Harvests completed results, then presets a free image in `contents`
    // (the visibility buffer's CPU view, BufferBytes() long) and makes it the counting query. `openSerial`: the batch
    // that records from now on (an open query superseded here may have counted in it). Returns whether a query counts.
    bool Begin(std::uint64_t base, std::uint64_t completedSerial, std::uint64_t openSerial, std::span<std::byte> contents);

    struct Ended {
        OcclusionFallback fallback = OcclusionFallback::None;  // None: publish the counter at `counterOffset`
        std::uint64_t counterOffset = 0;  // the closed bracket's counter (also for Tainted / Empty)
        std::uint64_t draws = 0;        // draws counted in the bracket
    };
    // The end dump of the query at `base` (end address - 8). A matching counting query is closed; its image stays
    // busy until `releaseSerial` (the batch whose blit reads it) completed.
    Ended End(std::uint64_t base, std::uint64_t releaseSerial);
    // The copy of an ended image could not be recorded: the image is free again, the query counted as a fallback.
    void Unpublished(std::uint64_t counterOffset);
    // A draw of the counting query was not encoded: its end reports "visible".
    void Taint();
    // A draw was encoded with the counting offset (a bracket that ends without one reports "visible": Empty).
    void NoteCountedDraw();

    // The byte offset guest draws count at (the counting query's counter), nullopt outside a bracket.
    std::optional<std::uint64_t> CountingOffset() const;
    bool Counting() const { return active.has_value() && active->image.has_value(); }

    // Reads the results of ended queries whose batch completed (statistics only; the guest gets them from the blit).
    // `results` (optional): (counter offset, samples) of every result read.
    void Harvest(std::uint64_t completedSerial, std::span<const std::byte> contents, std::vector<std::pair<std::uint64_t, std::uint64_t>>* results = nullptr);

    struct Stats {
        std::uint64_t begun = 0, ended = 0, measured = 0, zero = 0, samples = 0, superseded = 0;
        std::uint64_t countedDraws = 0;  // draws encoded with a counting offset (all brackets)
        std::uint64_t zeroAsVisible = 0; // measured zeros the GPU rewrote to OcclusionZeroAsVisibleSamples (also in `zero`)
        std::array<std::uint64_t, static_cast<std::size_t>(OcclusionFallback::Count)> fallbacks{};
    };
    const Stats& Totals() const { return totals; }
    // The statistics since the previous call (one report window).
    Stats TakeWindow();

private:
    struct Active {
        std::uint64_t base;
        std::optional<std::uint32_t> image;
        bool tainted = false;
        std::uint64_t draws = 0;
    };
    struct Pending {
        std::uint64_t serial;
        std::uint32_t image;
    };
    void count(OcclusionFallback fallback);
    std::vector<std::uint64_t> busyUntil;  // per image: the batch serial that must complete before reuse (0: free)
    std::uint32_t cursor = 0;
    std::optional<Active> active;
    std::deque<Pending> pending;  // ended images whose result the statistics have not read yet
    Stats totals, window;
};

}

#endif
