// PAR-STEP4: the device half of the run-ahead draw planning (core/DrawPrep.hpp has the design). Implemented in
// MetalDevice.cpp beside VulkanDevice::Draw, from the same helpers Draw plans with.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "DrawPrep.hpp"
#include <memory>
#include <span>

namespace AgcDriver::Graphics {
struct State;
struct CompiledShader;
}

namespace AgcDriver::Metal::DrawPrep {

// Worker thread: what VulkanDevice::Draw would plan for a classic vertex-path draw of `graphics` with these stages
// (exactly as Driver::draw hands them to the device), or nullptr when it would not plan one this way (another path,
// a refusal, a throw: the CP then plans, and refuses, itself). Pure: takes only the GX-VALIDATE-MEMO's leaf lock.
std::shared_ptr<const Prep> Prepare(const Graphics::State& graphics, std::span<const Graphics::CompiledShader> shaders, bool indexed, std::uint32_t subgroupStages);

}
