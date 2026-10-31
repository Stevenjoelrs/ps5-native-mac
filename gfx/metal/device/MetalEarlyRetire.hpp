// GX-EARLY-RETIRE: the device half of the early no-effect draw retirement (core/EarlyRetire.hpp has the design, the
// driver half is driver/src/Driver/Draw/EarlyRetire.cpp). Implemented in MetalDevice.cpp, beside GX-NOEFFECT-DRAW.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "EarlyRetire.hpp"

namespace AgcDriver::Graphics {
struct State;
}

namespace AgcDriver::Metal::EarlyRetire {

// GX-NOEFFECT-DRAW is active: neither APS5_NO_NOEFFECT_DRAW nor APS5_TARGET_ALWAYS_DIRTY is set. With real occlusion
// counts (GX-OCCLUSION-REAL) both rules also refuse every draw inside an open query bracket (TargetsQuiet says so).
// The early rule never retires what the late one would not.
bool LateRuleEnabled();

// The attachments half of GX-NOEFFECT-DRAW, decided from the decoded state and the depth fast-clear records instead
// of the device's target plan: nullptr when the draw's attachments cannot be stored (classic vertex path; no colour
// target; no depth target, or one without a depth write, without a stencil test that writes and whose HTILE planes
// the tracker knows hold data, i.e. no pending fast clear), else the reason it may store.
const char* TargetsQuiet(const Graphics::State& graphics);

// The calling thread's next VulkanDevice::Draw calls report what the late rule saw (LateObservation) until Disarm,
// which returns it. CP thread, around one Driver::draw.
void Arm();
LateObservation Disarm();

// A draw packet retired by the early rule: the counters the late retirement would have bumped (draws, direct /
// indexed, skipped before encode, the no_effect drop) and the once-per-boot notice.
void NoteRetired(bool indexed);

}
