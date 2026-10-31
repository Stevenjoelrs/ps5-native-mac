// Command encoding policy (METAL_DESIGN §5.1, §5.2, §5.4): when a render encoder may stay open, which
// load/store actions an attachment gets, and the barriers/fences untracked resources need.
// SPDX-License-Identifier: GPL-2.0-only
//
// All resources are created with MTLHazardTrackingModeUntracked, so ordering is computed here
// (METAL_DESIGN §5.4 as corrected by review G-0):
//  - inside a compute encoder (MTLDispatchTypeConcurrent): memoryBarrierWithScope between dependent
//    dispatches;
//  - inside a render encoder: never a barrier. Apple3-Apple10 (M5 included) cannot put the fragment
//    stage in a render barrier's `after`, so any dependency between draws of one pass (storage writes
//    read or overwritten by a later draw) ends the pass and starts a new encoder;
//  - between encoders, in the same or in different command buffers: MTLFence. Submission order is not
//    enough for untracked resources (Apple, "Synchronizing passes with a fence"). Every encoder updates
//    its own fence when it ends (render: after the fragment stage) and every new encoder waits for the
//    fence of the encoder begun before it (render: before the vertex stage) until that encoder's
//    command buffer is known complete. Fence waits only take effect at encoder starts, and later
//    commands of an encoder are not known when it begins, so the wait cannot be narrowed to the
//    hazards of the first command; the chain makes every encoder ordered after all earlier ones
//    (transitively), which is AnyPS5's own model (ALL_COMMANDS barriers merged by MarkCovered).
//    item GX-SYNC-FINE tracks hazard-class fences that allow overlap.
//  - one queue for all guest queues (§2), so no MTLEvent is needed between queues.
#ifndef ANYPS5_GFX_METAL_CORE_ENCODERPOLICY_HPP
#define ANYPS5_GFX_METAL_CORE_ENCODERPOLICY_HPP

#include "ApiValues.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Metal {

// Fence stages of render encoders (review G-1). The update must follow EVERY stage that can write
// memory: a pass whose last draws run vertex/object/mesh work only (rasterization off, or no fragments)
// would otherwise signal the fence after a fragment stage that waited for nothing. Waits go before
// the first stage that can read memory.
inline constexpr std::uint32_t RenderFenceUpdateStages = Mtl::RenderStageVertex | Mtl::RenderStageObject | Mtl::RenderStageMesh | Mtl::RenderStageFragment;
inline constexpr std::uint32_t RenderFenceWaitStages = Mtl::RenderStageVertex | Mtl::RenderStageObject | Mtl::RenderStageMesh;

struct AttachmentRef {
    std::uint64_t texture = 0;   // texture handle, 0 = unused
    std::uint32_t level = 0;
    std::uint32_t slice = 0;
    std::uint32_t depthPlane = 0;
    std::uint64_t resolve = 0;   // MSAA resolve target handle (CB1 resolve), 0 = none
    bool operator==(const AttachmentRef&) const = default;
};

struct RenderPassKey {
    std::array<AttachmentRef, 8> colors{};
    AttachmentRef depth{};
    AttachmentRef stencil{};
    std::uint32_t width = 0, height = 0, layers = 1, samples = 1;
    bool operator==(const RenderPassKey&) const = default;
};

struct ClearValue {
    std::array<double, 4> color{};
    double depth = 1.0;
    std::uint32_t stencil = 0;
};

struct AttachmentActions {
    Mtl::LoadAction load;
    Mtl::StoreAction store;
    std::optional<ClearValue> clear;
};

// A resource touched by an encoded command:
//  - guest memory (texture = host = false): [begin, end) are GUEST ADDRESSES and `resource` is the
//    window it was reached through (informational). Windows overlap (canonical windows by `stride`,
//    dedicated windows anywhere), so guest uses conflict by address alone, whatever window (review G-1);
//  - a whole host texture (texture = true; id with begin = 0, end = UINT64_MAX), compared by id;
//  - a non-guest device buffer (host = true, e.g. the LDS-overflow scratch), compared by id and range.
struct ResourceUse {
    std::uint64_t resource;  // window id, texture handle or host buffer id, tagged by `texture`/`host`
    bool texture;
    std::uint64_t begin, end;
    bool write;
    bool host = false;
};

enum class EncoderKind : std::uint8_t { None, Render, Compute, Blit };

struct EncodeStep {
    bool endCurrent = false;          // end the open encoder; its fence (id endingEncoder) is updated first
    std::uint64_t endingEncoder = 0;
    EncoderKind begin = EncoderKind::None;  // begin a new encoder of this kind (None: keep the open one)
    std::uint64_t encoder = 0;        // id of the new encoder (its fence slot), when begin != None
    std::vector<std::uint64_t> waitForEncoders;  // fences of earlier encoders to wait for at its start
    bool memoryBarrier = false;       // compute: memoryBarrierWithScope before this dispatch
    bool barrierBuffers = false, barrierTextures = false;
    // Render pass descriptor actions for a new render encoder (index 0-7 colour, 8 depth, 9 stencil).
    std::array<std::optional<AttachmentActions>, 10> actions{};
};

class EncoderPolicy {
public:
    // A draw into `pass` touching `uses` (its textures/buffers, NOT the attachments themselves). A use
    // that reads one of the pass's attachments as a texture (feedback) always splits the pass.
    EncodeStep Draw(const RenderPassKey& pass, const std::vector<ResourceUse>& uses);
    EncodeStep Dispatch(const std::vector<ResourceUse>& uses);
    EncodeStep Blit(const std::vector<ResourceUse>& uses);
    // A label/readback point or the end of a command buffer: closes the open encoder.
    EncodeStep Close();
    // Every encoder with id <= `encoder` belongs to a completed command buffer: no fence wait needed.
    void Retire(std::uint64_t encoder);
    std::uint64_t LastEncoder() const { return nextEncoder - 1; }

    // The next pass that starts with `texture` as an attachment clears it (CMASK fast clear / HTILE
    // clear noted by AnyPS5's NoteColorMetadataFill / NoteDepthMetadataFill).
    void NoteClear(std::uint64_t texture, const ClearValue& value);
    // The next pass may discard the previous contents (proven fully overwritten).
    void NoteDiscard(std::uint64_t texture);

    EncoderKind Open() const { return open; }
    std::uint64_t OpenEncoder() const { return open == EncoderKind::None ? 0 : current; }
    bool OpenWrote() const { return openWrote; }
    const std::optional<RenderPassKey>& OpenPass() const { return pass; }

private:
    EncodeStep beginEncoder(EncoderKind kind);
    void record(const std::vector<ResourceUse>& uses);
    AttachmentActions actionsFor(const AttachmentRef& a, bool msaa);

    EncoderKind open = EncoderKind::None;
    std::uint64_t current = 0;       // id of the open encoder
    std::uint64_t nextEncoder = 1;
    std::uint64_t retired = 0;       // encoders <= retired are complete
    bool openWrote = false;
    std::optional<RenderPassKey> pass;
    std::vector<ResourceUse> passWrites;  // writes of the open encoder (render: whole pass)
    std::vector<ResourceUse> openUses;    // uses since the last barrier inside the open compute/blit encoder
    std::unordered_map<std::uint64_t, ClearValue> clears;
    std::unordered_map<std::uint64_t, bool> discards;
};

}

#endif
