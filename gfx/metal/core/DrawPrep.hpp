// PAR-STEP4 (internal design notes (not included), step 4): the pure planning half of VulkanDevice::Draw,
// computed by the draw run-ahead worker for a draw it translated, handed to the command processor (CP) thread.
// SPDX-License-Identifier: GPL-2.0-only
//
// What is planned ahead is a pure function of the decoded Graphics::State, the compiled stages and the draw's
// indexed flag (MetalDevice.cpp VertexPathFragmentOutputs + DrawStateInputOf + Metal::PlanDraw):
//   - the fragment output locations (Graphics::ValidateShaders through the GX-VALIDATE-MEMO), and
//   - the DrawPlan (core/DrawState PlanDraw).
// Nothing ahead reads guest memory, the texture cache, the runtime, the access tracker or any device lock.
//
// Hand-off (identity, not equality): a run-ahead hit draws with the worker's own objects, Driver::draw takes the
// Graphics::State from the injected draw entry's decode and the stages' RecompileResults from its variants. A prep
// applies only to a VulkanDevice::Draw whose state is that very object, whose stages are those very results at the
// same push offsets and whose indexed flag is the same (Matches); anything else (a CP-side translation, a rect list,
// a generated geometry stage, the indirect expansion) plans as before. The CP sets Current() around one
// Driver::draw and clears it after.
//
// Kill switch: APS5_NO_DRAW_PREP=1. Verify: APS5_VERIFY_DRAW_AHEAD=1 plans again in the device and compares
// (Counts::verifyMismatches; the fresh plan is used on a mismatch).
#ifndef ANYPS5_GFX_METAL_CORE_DRAWPREP_HPP
#define ANYPS5_GFX_METAL_CORE_DRAWPREP_HPP

#include "DrawState.hpp"
#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

namespace AgcDriver::Metal::DrawPrep {

// One compiled stage as VulkanDevice::Draw receives it (Graphics::CompiledShader, without the Vulkan-side types).
struct Stage {
    std::uint32_t stage = 0;             // ShaderRecompiler::ShaderStage
    const void* program = nullptr;       // the RecompileResult
    std::uint32_t pushOffset = 0;        // CompiledShader::pushConstantOffset
    bool operator==(const Stage&) const = default;
};

struct Prep {
    const void* graphics = nullptr;      // the Graphics::State planned from (identity)
    bool indexed = false;
    DrawPath path = DrawPath::Vertex;
    std::vector<Stage> stages;
    std::uint32_t fragmentOutputs = 0;
    DrawPlan plan;
};

// Whether `prep` was planned for exactly this draw.
inline bool Matches(const Prep& prep, const void* graphics, bool indexed, DrawPath path, std::span<const Stage> stages) {
    if (prep.graphics != graphics || prep.indexed != indexed || prep.path != path || prep.stages.size() != stages.size()) return false;
    for (std::size_t i = 0; i < stages.size(); ++i) {
        if (!(prep.stages[i] == stages[i])) return false;
    }
    return true;
}

// Field-by-field DrawPlan equality (verify mode).
bool SamePlan(const DrawPlan& a, const DrawPlan& b);

// The CP thread's prep for its next VulkanDevice::Draw (nullptr: none). Set and cleared around one Driver::draw.
const Prep*& Current();

struct Counts {
    std::uint64_t used = 0;              // a VulkanDevice::Draw planned from the prep
    std::uint64_t unmatched = 0;         // a prep was current but did not match the draw (identity / stages / flags)
    std::uint64_t verified = 0;          // verify mode: planned again and compared
    std::uint64_t verifyMismatches = 0;  // ... and differed (the fresh plan was used)
};
void Count(std::uint64_t Counts::*which);
// The counts since the previous call (for the driver's [draw-ahead] line).
Counts TakeCounts();

}

#endif
