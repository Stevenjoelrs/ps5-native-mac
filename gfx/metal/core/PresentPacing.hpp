// VideoOut flip pacing (METAL_DESIGN §6.9, VulkanDevice::FlipInFlight / RetirePresents semantics):
// presentation slots map to in-flight CAMetalLayer drawables.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_PRESENTPACING_HPP
#define ANYPS5_GFX_METAL_CORE_PRESENTPACING_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace AgcDriver::Metal {

// APS5_FLIP_INFLIGHT=<n>: 0, 1 (default) or 2; larger values are refused; APS5_SYNC_FLIP forces 0.
std::size_t ParseFlipInFlight(const char* flipInFlight, const char* syncFlip);
// CAMetalLayer.maximumDrawableCount for an in-flight count: one drawable on screen, one being
// presented per in-flight slot, at least 2 and at most 3 (the layer's limits).
std::size_t DrawableCountFor(std::size_t inFlight);

class PresentSlots {
public:
    explicit PresentSlots(std::size_t inFlight) : inFlight(inFlight) {}
    // A presentation was committed in the command buffer with batch serial `serial`.
    void Submitted(std::uint64_t serial);
    // Batches up to `completedSerial` finished: their slots retire (oldest first). Returns how many.
    std::size_t Retire(std::uint64_t completedSerial);
    // RetirePresents(keep): the serial the presenter must wait for so that at most `keep` presentations
    // stay in flight, or nullopt when no wait is needed.
    std::optional<std::uint64_t> WaitTarget(std::size_t keep) const;
    // A new presentation may be recorded only while fewer than inFlight + 1 slots are busy.
    bool CanRecord() const { return busy.size() <= inFlight; }
    std::size_t Busy() const { return busy.size(); }
    std::size_t InFlight() const { return inFlight; }

private:
    std::size_t inFlight;
    std::deque<std::uint64_t> busy;
};

}

#endif
