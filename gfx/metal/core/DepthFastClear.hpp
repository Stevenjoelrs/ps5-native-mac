// Depth/stencil fast-clear (HTILE) state for draws (item GX-DRAW-HTILE-CLEAR): the API-neutral halves of
// AnyPS5's Graphics/src/DepthSurface.cpp (HtileFillClears, HtileMetadataBytes, HtileFillCovers,
// HtileDepthClearAddress, MatchMemoryValueFill; DepthSurface pendingClear bookkeeping driven by
// NoteDepthMetadataFill / NoteHtileDepthClear and consumed by DepthSurfaceView), rev 7181fe9.
// SPDX-License-Identifier: GPL-2.0-only
//
// AnyPS5 keeps the clear state of a depth surface in host bookkeeping, not in the guest's HTILE bytes:
// a uniform fill (CP DMA_DATA fill, the engine's fill kernel, the memory-value fill kernel) covering the
// whole HTILE of a surface sets each aspect it writes to "cleared" (ZMask 0 / SMem 0) or "holds data"
// (anything else); the HTILE mask kernel (compute) clears the Z aspect; the next draw that binds the
// surface applies the clear with DB_DEPTH_CLEAR / DB_STENCIL_CLEAR of that draw (DepthSurfaceView), and
// from then on the host image holds the data. The Metal backend keeps the same bookkeeping per HTILE
// surface and maps it to the pass's load action: Clear with the exact register value, or Load.
//
// Where AnyPS5 is silent, this tracker refuses instead of guessing (the fail-loudly rule):
// - A fill that overlaps only part of a known surface's HTILE (AnyPS5 ignores it) leaves the aspects it
//   writes Partial: the next draw throws NotImplemented GX-DRAW-HTILE-PARTIAL.
// - A surface seen for the first time (AnyPS5 creates it pre-cleared to the clear value) takes its state
//   from the guest HTILE words, which hold every clear the guest made before (fills, DMA, the mask kernel
//   all run for real on this backend): all ZMask 0 = cleared, all non-zero = data, a mix = Partial. The
//   guest bytes are stale for a surface whose clear the host already consumed (the host never writes
//   HTILE back); a first sight whose HTILE overlaps such a surface, or whose bytes are not readable, is
//   Unknown and throws NotImplemented GX-DRAW-HTILE-UNKNOWN until a full-cover clear refreshes it.
#ifndef ANYPS5_GFX_METAL_CORE_DEPTHFASTCLEAR_HPP
#define ANYPS5_GFX_METAL_CORE_DEPTHFASTCLEAR_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>

namespace AgcDriver::Metal {

inline constexpr std::uint32_t HtileAspectDepth = 2u;    // VK_IMAGE_ASPECT_DEPTH_BIT
inline constexpr std::uint32_t HtileAspectStencil = 4u;  // VK_IMAGE_ASPECT_STENCIL_BIT

// AnyPS5 HtileFillClears: the aspects a uniform HTILE word clears (ZMask [3:0] == 0; SMem [9:8] == 0 when
// the stencil lives in HTILE).
std::uint32_t HtileFillClears(std::uint32_t pattern, bool stencilInHtile);
// AnyPS5 HtileMetadataBytes: 32 KiB per 1024x512 pixel block.
std::uint64_t HtileMetadataBytes(std::uint32_t width, std::uint32_t height);
// AnyPS5 HtileFillCovers: [address, address + bytes) contains the surface's whole HTILE.
bool HtileFillCovers(std::uint64_t htile, std::uint32_t width, std::uint32_t height, std::uint64_t address, std::uint64_t bytes);
// AnyPS5 HtileDepthClearAddress: the HTILE base the engine's HTILE mask kernel clears the Z aspect of
// (0: not that kernel, or it does not clear ZMask).
std::uint64_t HtileDepthClearAddress(std::span<const std::uint32_t> code, std::span<const std::uint32_t> userData, const std::array<std::uint32_t, 3>& numThreads);
// AnyPS5 MatchMemoryValueFill: the engine's fill-with-a-value-from-memory kernel.
struct HtileValueFill {
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t valueAddress = 0;
};
std::optional<HtileValueFill> MatchMemoryValueFill(std::span<const std::uint32_t> code, std::span<const std::uint32_t> userData, const std::array<std::uint32_t, 3>& numThreads, const std::array<std::uint32_t, 3>& groups);

// What one aspect of a depth surface holds before its next pass.
enum class PlaneClear : std::uint8_t {
    Data,     // the attachment (or, never rendered, the guest plane) holds the texels: Load
    Cleared,  // fast cleared: Clear with DB_DEPTH_CLEAR / DB_STENCIL_CLEAR of the draw
    Partial,  // some tiles cleared, some not: refused (GX-DRAW-HTILE-PARTIAL)
    Unknown,  // no trustworthy record: refused (GX-DRAW-HTILE-UNKNOWN)
};
struct HtilePlanes {
    PlaneClear depth = PlaneClear::Unknown;
    PlaneClear stencil = PlaneClear::Unknown;
};
// Guest HTILE words of a surface (little-endian dwords), classified word by word with HtileFillClears.
// Stencil is Data when the stencil is not in HTILE (it is never fast cleared then). An empty or
// non-dword span is Unknown.
HtilePlanes ReadHtile(std::span<const std::byte> words, bool stencilInHtile);

// The depth target of a draw as the tracker sees it (Graphics::DepthTarget + the planes the pass binds).
struct HtileTarget {
    std::uint64_t htileAddress = 0;  // DB_HTILE_DATA_BASE when DB_Z_INFO.TILE_SURFACE_ENABLE, else 0
    std::uint32_t width = 0, height = 0;
    bool htileStencil = false;       // stencil in HTILE (!DB_STENCIL_INFO.TILE_STENCIL_DISABLE)
    bool hasDepth = false;           // the pass binds a depth attachment
    bool hasStencil = false;         // the pass binds a stencil attachment
    float clearDepth = 1.0f;         // DB_DEPTH_CLEAR
    std::uint8_t clearStencil = 0;   // DB_STENCIL_CLEAR
};

// The load decision for the next pass of a depth target.
struct DepthLoad {
    bool depthClear = false;    // depth attachment: MTLLoadActionClear with clearDepth
    bool stencilClear = false;  // stencil attachment: MTLLoadActionClear with clearStencil
    float clearDepth = 1.0f;
    std::uint8_t clearStencil = 0;
    bool fromGuestBytes = false;  // first sight: the state came from the guest HTILE words
    bool firstSight = false;      // no record of this surface (geometry) existed: Commit creates one
    HtilePlanes planes;           // the surface's state before the pass
};

class DepthClearTracker {
public:
    // Reads `bytes` guest bytes at `address` after their GPU writers; nullopt when they are not readable.
    using ReadGuest = std::function<std::optional<std::span<const std::byte>>(std::uint64_t address, std::uint64_t bytes)>;

    // AnyPS5 NoteDepthMetadataFill: a uniform 32-bit `pattern` stored over [address, address + bytes).
    void NoteFill(std::uint64_t address, std::uint64_t bytes, std::uint32_t pattern);
    // AnyPS5 NoteHtileDepthClear: the HTILE mask kernel cleared the Z aspect of the HTILE at `htileAddress`.
    void NoteMaskClear(std::uint64_t htileAddress);

    // The load actions of the next pass over `target` (no state change). Throws NotImplemented
    // GX-DRAW-HTILE-PARTIAL / GX-DRAW-HTILE-UNKNOWN for an aspect the pass binds whose state is not exact.
    DepthLoad Plan(const HtileTarget& target, const ReadGuest& read) const;
    // Plan would read the guest HTILE words (first sight of the surface). Lets a caller read them before
    // taking the lock that guards the tracker (the read may wait for the GPU).
    bool NeedsGuestRead(const HtileTarget& target) const;
    // The pass planned by `Plan` was recorded: the attachments it binds hold data from now on.
    void Commit(const HtileTarget& target, const DepthLoad& load);

    // The host attachments are gone (device teardown): surfaces whose guest bytes are current are
    // forgotten (the next sight reads them again); the others become Unknown.
    void Invalidate();

    struct Record {
        std::uint32_t width = 0, height = 0;
        bool htileStencil = false;
        HtilePlanes planes;
        // The guest HTILE words still describe `planes` (false once the host consumed a clear, until a
        // full-cover fill rewrites them).
        bool bytesCurrent = true;
        // DB_DEPTH_CLEAR / DB_STENCIL_CLEAR of the last pass that applied a clear.
        float clearDepth = 1.0f;
        std::uint8_t clearStencil = 0;
    };
    const Record* Find(std::uint64_t htileAddress) const;
    std::size_t Surfaces() const { return records.size(); }
    // Guest HTILE bytes known to be stale without a record describing them (review: a record whose clear the
    // host consumed was replaced by an overlapping surface); a full-cover fill rewrites them.
    bool StaleBytes(std::uint64_t address, std::uint64_t bytes) const;

private:
    void forgetRecord(std::map<std::uint64_t, Record>::iterator it);
    std::map<std::uint64_t, Record> records;  // by HTILE base
    std::map<std::uint64_t, std::uint64_t> staleRanges;  // [begin, end) of stale guest HTILE bytes, disjoint
};

}

#endif
