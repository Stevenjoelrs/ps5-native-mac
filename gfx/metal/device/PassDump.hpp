// Opt-in render-pass colour-target dump (debug aid, GX-DIAG-PASSDUMP).
//   APS5_DUMP_PASSES=<n>        dump every render pass of the frame after the n-th presented frame
//   APS5_DUMP_PASSES_FILE=<f>   or: dump the frame after the one during which file <f> appears (it is deleted)
//   APS5_DUMP_PASSES_FRAMES=<k> number of consecutive frames to dump (default 1)
//   APS5_DUMP_PASSES_TARGET=<hex>[,<hex>...]
//                               only dump passes writing one of these guest colour target addresses (the whole
//                               pass, all its colour attachments); keeps a 4K frame's dump to the few targets
//                               that matter instead of paying a readback for every pass
//   APS5_DUMP_DIR=<dir>         output directory (default /tmp/aps5-passdump)
// For each render pass of a dumped frame, every single-sample 2D/2D-array colour attachment (the level and
// slice the pass renders) is copied to a shared buffer by a blit encoded right after the pass (ordered by the
// pass's own fence, which the blit then signals again so later writers wait for it), and on completion is
// written as a box-downscaled PNG plus one stats line (mean/max per channel, non-black share) in
// <dir>/passes.txt. Floating-point targets are clamped to [0,1] and gamma-encoded; sRGB/unorm bytes are
// written as stored. Off by default: no cost unless enabled.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_DEVICE_PASSDUMP_HPP
#define ANYPS5_GFX_METAL_DEVICE_PASSDUMP_HPP

#include <Metal/Metal.hpp>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace AgcDriver::Metal {

class PassDump {
public:
    struct Attachment {
        MTL::Texture* texture = nullptr;
        std::uint32_t level = 0, slice = 0;
        int index = 0;
        std::uint64_t guestAddress = 0;
    };
    static PassDump* Get();  // nullptr unless enabled
    void OnPresent();        // frame boundary
    bool Active() const { return active; }
    void OnPassOpen(std::vector<Attachment> colours, std::string description);
    // Per-draw notes (bound textures/buffers, shader identity). Notes recorded while a draw binds its resources
    // are pending until the draw reaches its pass (OnDraw), then printed with that pass at OnPassClose.
    void Note(std::string text) { if (active) pending.push_back(std::move(text)); }
    void OnDraw() {
        ++draws;
        for (auto& n : pending) if (notes.size() < 160) notes.push_back(std::move(n));
        pending.clear();
    }
    // A compute dispatch: its header and pending notes are written at once (labelled with the next pass index).
    void FlushDispatch(const std::string& head);
    // APS5_DUMP_CS: is this compute entry selected for an image dump?
    bool WantsCompute(const std::string& entry) const;
    // Copies level 0 / slice 0 of `texture` with `blit` (encoded by the caller after the dispatch) and returns
    // the completion work that writes the stats line and a PNG. Empty when the format is not decoded.
    std::function<void()> CopyImage(MTL::BlitCommandEncoder* blit, MTL::Device* device, MTL::Texture* texture, const std::string& entry, const std::string& label);
    // Encodes the copies of the open pass's attachments after it ended; returns the completion work.
    std::function<void()> OnPassClose(MTL::CommandBuffer* commandBuffer, MTL::Device* device, MTL::Fence* fence);

private:
    PassDump();
    bool active = false;
    int framesLeft = 0;
    std::uint64_t presents = 0, at = 0, frame = 0;
    int framesToDump = 1;
    std::string triggerFile, dir;
    std::vector<Attachment> open;
    std::string openDescription;
    int pass = 0, draws = 0;
    std::vector<std::string> pending, notes;
    std::vector<std::string> computeFilter;
    int computeCopies = 0;
};

}  // namespace AgcDriver::Metal

#endif
